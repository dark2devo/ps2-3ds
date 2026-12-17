/*
 * log3ds.c -- the log (stdout, sdmc:/ygocmc_log.txt) written to the SD card
 * by a thread of its own.
 *
 * stdout's device (devoptab_list[STD_OUT]) becomes a 256 KB ring in
 * memory: printf costs a memcpy, and the writer thread empties the ring
 * into the file every 5 s (sooner when 64 KB are waiting). On the
 * user's console every SD write request costs ~20-110 ms whatever its
 * size, and the file system does one request at a time: the game's disc
 * reads (from the same card) wait behind a log write, so the log is
 * written in few requests -- every 5 s, and without O_APPEND (libctru's
 * sdmc_write asks the file's size before every append: a second request
 * per write); the offset is kept here.
 *
 * The file is made long ahead of the text (RESERVE_FIRST, 4 MB, then 1 MB
 * more whenever the text reaches it), so a log write never makes the file grow
 * (no cluster allocation in the FAT per write). The reserve is a size
 * change (ftruncate: FSFILE_SetSize, which on FAT allocates the clusters
 * without writing them; run 11's 4 MB of newlines took 97 s at boot), so
 * what lies past the text is whatever the clusters held. Each write ends
 * with END_MARK, which the next write overwrites: a log cut short by a
 * crash or a power-off ends in that line, then old bytes. ygo_log_sync()
 * and ygo_log_close() cut the file at the text's real end (the next write
 * after a sync reserves again).
 * "log: N SD writes in the last N s ..." (once a minute) says what they
 * cost. On a console an SD write that makes the file
 * grow into a new cluster (every 32 KB on the user's card) took 17-21 s
 * twice in every run (hwlogs/: each Select Area "stall" started with the
 * speed report that crossed 32, 64 or 96 KB of log), and the main thread
 * that wrote it stood still all that time. Now only the writer waits; a
 * write of 100 ms or more is logged ("log: SD write ... took N ms"). When
 * the ring is full, text is dropped and counted ("log: N bytes dropped"),
 * never waited for. ygo_log_sync() writes the rest from the caller (fatal
 * errors, svcBreak, exit).
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/iosupport.h>
#include <unistd.h>

#include "ygo_game.h"

#define RING_SIZE (256u * 1024u)        /* power of two */
#define RESERVE (1024u * 1024u)         /* the file's length ahead of the text */
/* at boot: one size change in about three takes 12 s (the card's free
 * clusters searched), and the game's disc reads wait for it (run 28 stood
 * still for 11 s at 2 MB) */
#define RESERVE_FIRST (4u * RESERVE)
#define FLUSH_S 5                       /* seconds between writes */
#define TICKS_PER_MS ((u64)SYSCLOCK_ARM11 / 1000u)

static char s_ring[RING_SIZE];
static u32 s_head, s_tail;              /* bytes put / written, mod 2^32 */
static u32 s_dropped, s_dropped_told;
static LightLock s_put_lock;            /* producers (any thread) */
static LightLock s_write_lock;          /* the file (writer or sync) */
/* one drain's text in one piece with END_MARK after it: one SD request
 * per drain (the ring's two pieces and the mark together) */
#define END_MARK "~~ log: the text ends here (crash or power-off?) ~~\n"
#define END_LEN ((u32)sizeof END_MARK - 1)
static char s_out[RING_SIZE + sizeof END_MARK];
static int s_fd = -1;
static u32 s_file_off;                  /* the text's end */
static u32 s_file_size;                 /* the file's length on the card */
static u32 s_nw, s_nw_slow;            /* writes, of them >= 100 ms */
static u64 s_w_ticks, s_w_max;         /* since the last summary */
static u64 s_sum_t;
static unsigned s_slow;
static Thread s_thread;
static volatile int s_quit;
static int s_open;
static const devoptab_t *s_old_tab;

static void put(const char *p, size_t n)
{
    LightLock_Lock(&s_put_lock);
    u32 head = s_head;
    u32 room = RING_SIZE - (head - __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE));
    if (n > room) {
        s_dropped += (u32)(n - room);
        n = room;
    }
    u32 off = head & (RING_SIZE - 1);
    u32 k = n < RING_SIZE - off ? (u32)n : RING_SIZE - off;
    memcpy(s_ring + off, p, k);
    memcpy(s_ring, p + k, n - k);
    __atomic_store_n(&s_head, head + (u32)n, __ATOMIC_RELEASE);
    LightLock_Unlock(&s_put_lock);
}

static ssize_t log_write_r(struct _reent *r, void *fd, const char *ptr,
                           size_t len)
{
    (void)r;
    (void)fd;
    put(ptr, len);
    return (ssize_t)len;
}

/* no log: the text goes nowhere */
static ssize_t drop_write_r(struct _reent *r, void *fd, const char *ptr,
                            size_t len)
{
    (void)r;
    (void)fd;
    (void)ptr;
    return (ssize_t)len;
}

static const devoptab_t s_dropdotab = {
    .name = "nolog",
    .write_r = drop_write_r,
};

static const devoptab_t s_dotab = {
    .name = "ygolog",
    .write_r = log_write_r,
};

/* the file made at least `need` bytes long, RESERVE at a time, by a size
 * change (no data written); 0 when the card refused (the text is then
 * written past the end, as before) */
static int s_no_reserve;

static int reserve(u32 need)
{
    if (need <= s_file_size || s_no_reserve)
        return 1;
    u32 to = (need + RESERVE - 1) / RESERVE * RESERVE;
    if (to < RESERVE_FIRST)
        to = RESERVE_FIRST;
    u64 t0 = svcGetSystemTick();
    u32 from = s_file_size;
    int ok = ftruncate(s_fd, (off_t)to) == 0;
    if (ok)
        s_file_size = to;
    s_no_reserve = !ok;
    char line[128];
    int k = snprintf(line, sizeof line, "log: file reserved to %lu KB "
                     "(from %lu KB) in %llu ms%s\n",
                     (unsigned long)(s_file_size >> 10), (unsigned long)(from >> 10),
                     (unsigned long long)((svcGetSystemTick() - t0) / TICKS_PER_MS),
                     ok ? "" : ", the card refused");
    put(line, (size_t)k);
    return ok;
}

/* the file cut at the text's end */
static void trim(void)
{
    if (s_file_size > s_file_off && ftruncate(s_fd, (off_t)s_file_off) == 0)
        s_file_size = s_file_off;
}

/* n bytes of text at p, followed in memory by `mark` bytes (END_MARK),
 * written after it but not counted: the next write starts on them */
static void file_write(const char *p, u32 n, u32 mark)
{
    reserve(s_file_off + n + mark);
    if (lseek(s_fd, (off_t)s_file_off, SEEK_SET) != (off_t)s_file_off)
        return;
    u64 t0 = svcGetSystemTick();
    u32 off = s_file_off, left = n + mark, done = 0;
    while (left) {
        ssize_t k = write(s_fd, p, left);
        if (k <= 0)
            break;
        p += k;
        left -= (u32)k;
        done += (u32)k;
    }
    s_file_off += done < n ? done : n;
    if (off + done > s_file_size)
        s_file_size = off + done;
    u64 dt = svcGetSystemTick() - t0, ms = dt / TICKS_PER_MS;
    s_nw++;
    s_w_ticks += dt;
    if (dt > s_w_max)
        s_w_max = dt;
    if (ms >= 100)
        s_nw_slow++;
    if (ms >= 100 && s_slow < 100) {
        s_slow++;
        char line[128];
        int k = snprintf(line, sizeof line, "log: SD write of %lu bytes at "
                         "offset %lu took %llu ms\n", (unsigned long)n,
                         (unsigned long)off, (unsigned long long)ms);
        put(line, (size_t)k);
    }
}

/* everything put so far into the file */
static void drain(void)
{
    LightLock_Lock(&s_write_lock);
    for (int round = 0; round < 4; round++) {
        u32 head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
        u32 tail = s_tail;
        if (head == tail)
            break;
        u32 n = head - tail, off = tail & (RING_SIZE - 1);
        u32 k = n < RING_SIZE - off ? n : RING_SIZE - off;
        memcpy(s_out, s_ring + off, k);
        memcpy(s_out + k, s_ring, n - k);
        memcpy(s_out + n, END_MARK, END_LEN);
        __atomic_store_n(&s_tail, head, __ATOMIC_RELEASE);
        file_write(s_out, n, END_LEN);
        u32 d = s_dropped;
        if (d != s_dropped_told) {
            char line[64];
            int k = snprintf(line, sizeof line, "log: %lu bytes dropped (ring "
                             "full)\n", (unsigned long)(d - s_dropped_told));
            s_dropped_told = d;
            put(line, (size_t)k);
        }
    }
    LightLock_Unlock(&s_write_lock);
}

/* once a minute: what the log's SD writes cost */
static void summary(void)
{
    u64 now = svcGetSystemTick();
    if (now - s_sum_t < 60ull * SYSCLOCK_ARM11 || !s_nw)
        return;
    char line[160];
    int k = snprintf(line, sizeof line, "log: %lu SD writes in the last %llu s, avg %.0f ms, "
                     "max %llu ms, %lu of them 100 ms or more; file %lu KB "
                     "(%lu KB reserved)\n",
                     (unsigned long)s_nw, (unsigned long long)((now - s_sum_t) / SYSCLOCK_ARM11),
                     (double)s_w_ticks / s_nw / TICKS_PER_MS,
                     (unsigned long long)(s_w_max / TICKS_PER_MS), (unsigned long)s_nw_slow,
                     (unsigned long)(s_file_off >> 10), (unsigned long)(s_file_size >> 10));
    put(line, (size_t)k);
    s_nw = s_nw_slow = 0;
    s_w_ticks = s_w_max = 0;
    s_sum_t = now;
}

static void writer(void *arg)
{
    (void)arg;
    u64 last = svcGetSystemTick();
    while (!s_quit) {
        svcSleepThread(100 * 1000 * 1000LL);
        u32 pending = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE) - s_tail;
        u64 now = svcGetSystemTick();
        if (now - last < FLUSH_S * (u64)SYSCLOCK_ARM11 && pending < 64u * 1024u)
            continue;
        last = now;
        summary();
        drain();
    }
}

void ygo_log_sync(void)
{
    if (!s_open)
        return;
    fflush(stdout);
    drain();
    LightLock_Lock(&s_write_lock);
    trim();
    LightLock_Unlock(&s_write_lock);
}

static void at_exit(void)
{
    ygo_log_close();
}

int ygo_log_open(const char *path)
{
    if (!path) {
        fflush(stdout);
        devoptab_list[STD_OUT] = &s_dropdotab;
        setvbuf(stdout, NULL, _IOFBF, 4096);
        return 0;
    }
    /* not O_APPEND: the offset is ours (one FS request per write) */
    s_fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (s_fd < 0)
        return -1;
    off_t end = lseek(s_fd, 0, SEEK_END);
    s_file_off = s_file_size = end > 0 ? (u32)end : 0;
    s_sum_t = svcGetSystemTick();
    LightLock_Init(&s_put_lock);
    LightLock_Init(&s_write_lock);
    fflush(stdout);
    s_old_tab = devoptab_list[STD_OUT];
    devoptab_list[STD_OUT] = &s_dotab;
    setvbuf(stdout, NULL, _IOLBF, 1024);
    s_open = 1;
    reserve(s_file_off + 1);            /* now, before the game reads the card */
    /* above the main thread on its core: it runs for a moment every
     * 100 ms (a memcpy's worth); its SD writes wait without the CPU */
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_thread = threadCreate(writer, NULL, 16 * 1024, prio > 0x18 ? prio - 1 : prio,
                            0, false);
    if (!s_thread)
        printf("log: no writer thread, the log is written at exit only\n");
    atexit(at_exit);
    return 0;
}

void ygo_log_close(void)
{
    if (!s_open)
        return;
    fflush(stdout);
    if (s_thread) {
        s_quit = 1;
        threadJoin(s_thread, U64_MAX);
        threadFree(s_thread);
        s_thread = NULL;
    }
    drain();
    trim();
    devoptab_list[STD_OUT] = s_old_tab;
    close(s_fd);
    s_fd = -1;
    s_open = 0;
}
