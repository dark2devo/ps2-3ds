/*
 * log3ds.c -- the log (stdout, sdmc:/ygocmc_log.txt) written to the SD card
 * by a thread of its own.
 *
 * stdout's device (devoptab_list[STD_OUT]) becomes a 256 KB ring in
 * memory: printf costs a memcpy, and the writer thread empties the ring
 * into the file every 100 ms. On a console an SD write that makes the file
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
#include <sys/iosupport.h>

#include "ygo_game.h"

#define RING_SIZE (256u * 1024u)        /* power of two */
#define TICKS_PER_MS ((u64)SYSCLOCK_ARM11 / 1000u)

static char s_ring[RING_SIZE];
static u32 s_head, s_tail;              /* bytes put / written, mod 2^32 */
static u32 s_dropped, s_dropped_told;
static LightLock s_put_lock;            /* producers (any thread) */
static LightLock s_write_lock;          /* the file (writer or sync) */
static FILE *s_file;
static u32 s_file_off;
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

static const devoptab_t s_dotab = {
    .name = "ygolog",
    .write_r = log_write_r,
};

static void file_write(const char *p, u32 n)
{
    u64 t0 = svcGetSystemTick();
    fwrite(p, 1, n, s_file);
    u64 ms = (svcGetSystemTick() - t0) / TICKS_PER_MS;
    if (ms >= 100 && s_slow < 100) {
        s_slow++;
        char line[128];
        int k = snprintf(line, sizeof line, "log: SD write of %lu bytes at "
                         "offset %lu took %llu ms\n", (unsigned long)n,
                         (unsigned long)s_file_off, (unsigned long long)ms);
        put(line, (size_t)k);
    }
    s_file_off += n;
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
        while (tail != head) {
            u32 off = tail & (RING_SIZE - 1);
            u32 n = head - tail;
            if (n > RING_SIZE - off)
                n = RING_SIZE - off;
            file_write(s_ring + off, n);
            tail += n;
            __atomic_store_n(&s_tail, tail, __ATOMIC_RELEASE);
        }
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

static void writer(void *arg)
{
    (void)arg;
    while (!s_quit) {
        svcSleepThread(100 * 1000 * 1000LL);
        drain();
    }
}

void ygo_log_sync(void)
{
    if (!s_open)
        return;
    fflush(stdout);
    drain();
}

static void at_exit(void)
{
    ygo_log_close();
}

int ygo_log_open(const char *path)
{
    s_file = fopen(path, "a");
    if (!s_file)
        return -1;
    setvbuf(s_file, NULL, _IONBF, 0);   /* one FS write per drain piece */
    fseek(s_file, 0, SEEK_END);
    s_file_off = (u32)ftell(s_file);
    LightLock_Init(&s_put_lock);
    LightLock_Init(&s_write_lock);
    fflush(stdout);
    s_old_tab = devoptab_list[STD_OUT];
    devoptab_list[STD_OUT] = &s_dotab;
    setvbuf(stdout, NULL, _IOLBF, 1024);
    s_open = 1;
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
    devoptab_list[STD_OUT] = s_old_tab;
    fclose(s_file);
    s_file = NULL;
    s_open = 0;
}
