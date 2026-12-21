/*
 * cdvd.c -- the disc: a virtual ISO 9660 layout over the extracted disc
 * folder, and the CDVD RPC servers (libcdvd 2.7.1).
 *
 * Every file under the disc folder (sorted, directories included
 * recursively) gets a contiguous run of 2048-byte sectors starting at
 * LSN 1000; sceCdSearchFile answers with that LSN and sceCdRead reads the
 * sectors back from the host file. Names are matched case-insensitively,
 * ";1" and a "cdrom0:" prefix are ignored.
 *
 * Host files stay open (up to CD_OPEN_MAX, least recently used closed
 * first) and unbuffered: a read of n sectors is one fread straight into
 * EE memory, i.e. one read call on the host. With stdio's default buffer
 * (BUFSIZ, 1 KB on newlib) a 2 MB read became ~2 000 calls, each a file
 * system request on the 3DS -- fast on a PC, very slow on a real SD card.
 *
 * With a disc thread (Ps2rtThreadOps.start_io; the 3DS) sceCdRead only
 * starts the read, as on the PS2, and its end function runs when the data is
 * there: the game's request queue (002b1b10) asks once a frame.
 */
#include <stdarg.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ps2rt.h"
#include "rt.h"
#include "hle.h"

#define FIRST_LSN 1000u
#define MAX_FILES 256

#define CD_OPEN_MAX 8

typedef struct {
    char     name[128];     /* "\\IRX\\CDVDSTM.IRX" upper case */
    char     host[512];
    uint32_t lsn, size;
    FILE    *f;             /* open (unbuffered), or NULL */
    uint32_t pos;           /* f's position in bytes */
    uint32_t used;          /* last use (open_clock) */
} CdFile;

static CdFile files[MAX_FILES];
static int nfiles;
static uint32_t next_lsn = FIRST_LSN;
static int nopen;
static uint32_t open_clock;

/* ---- I/O timing ------------------------------------------------------------ */

uint64_t rt_io_begin(void)
{
    return rt.clock_hz ? rt.clock() : 0;
}

void rt_io_end(int kind, uint64_t t0, uint32_t bytes, const char *fmt, ...)
{
    if (!rt.clock_hz)
        return;
    uint64_t dt = rt.clock() - t0;
    rt.io_ticks[kind] += dt;
    rt.io_bytes[kind] += bytes;
    rt.io_calls[kind]++;
    if (dt < rt.clock_hz / 10)
        return;
    /* a call of 100 ms or more: one line (the first 200 of them) */
    if (++rt.io_slow > 200) {
        if (rt.io_slow == 201)
            rt_log("slow io: more than 200, no more logged\n");
        return;
    }
    char what[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    rt_log("slow io: %s: %u ms at vsync %u\n", what,
           (unsigned)(dt * 1000 / rt.clock_hz), rt.vsync_count);
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void scan(const char *host_dir, const char *disc_dir)
{
    DIR *d = opendir(host_dir);
    if (!d)
        return;
    char *names[MAX_FILES];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < MAX_FILES) {
        if (e->d_name[0] == '.')
            continue;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof names[0], cmp_names);
    for (int i = 0; i < n; i++) {
        char hp[512], dp[128];
        struct stat st;
        snprintf(hp, sizeof hp, "%s/%s", host_dir, names[i]);
        snprintf(dp, sizeof dp, "%s\\%s", disc_dir, names[i]);
        for (char *p = dp; *p; p++)
            *p = (char)toupper((unsigned char)*p);
        if (stat(hp, &st) == 0 && S_ISDIR(st.st_mode)) {
            scan(hp, dp);
        } else if (nfiles < MAX_FILES) {
            CdFile *f = &files[nfiles++];
            snprintf(f->name, sizeof f->name, "%s", dp);
            snprintf(f->host, sizeof f->host, "%s", hp);
            f->size = (uint32_t)st.st_size;
            f->lsn = next_lsn;
            next_lsn += (f->size + 2047u) / 2048u;
        }
        free(names[i]);
    }
}

int rt_cd_init(const char *disc_dir)
{
    nfiles = 0;
    next_lsn = FIRST_LSN;
    scan(disc_dir, "");
    rt_trace(RT_T_FILE, "disc: %d files, %u sectors\n", nfiles, next_lsn);
    return nfiles;
}

/* "cdrom0:\\IRX\\X.IRX;1" -> "\\IRX\\X.IRX" upper case */
static void norm(const char *in, char *out, size_t cap)
{
    const char *c = strchr(in, ':');
    if (c)
        in = c + 1;
    size_t n = 0;
    if (*in != '\\' && *in != '/' && n + 1 < cap)
        out[n++] = '\\';
    for (; *in && *in != ';' && n + 1 < cap; in++)
        out[n++] = *in == '/' ? '\\' : (char)toupper((unsigned char)*in);
    out[n] = 0;
}

static CdFile *find(const char *name)
{
    char nm[256];
    norm(name, nm, sizeof nm);
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(files[i].name, nm))
            return &files[i];
    return NULL;
}

int rt_cd_host_path(const char *name, char *out, size_t cap)
{
    CdFile *f = find(name);
    if (!f)
        return -1;
    snprintf(out, cap, "%s", f->host);
    return 0;
}

int rt_cd_search(const char *name, uint32_t *lsn, uint32_t *size)
{
    CdFile *f = find(name);
    if (!f)
        return 0;
    *lsn = f->lsn;
    *size = f->size;
    return 1;
}

/* the host file of files[fi], open */
static FILE *cd_open(int fi)
{
    CdFile *f = &files[fi];
    f->used = ++open_clock;
    if (f->f)
        return f->f;
    if (nopen >= CD_OPEN_MAX) {
        int lru = -1;
        for (int i = 0; i < nfiles; i++)
            if (files[i].f && (lru < 0 || files[i].used < files[lru].used))
                lru = i;
        fclose(files[lru].f);
        files[lru].f = NULL;
        nopen--;
    }
    uint64_t t0 = rt_io_begin();
    f->f = fopen(f->host, "rb");
    rt_io_end(RT_IO_DISC, t0, 0, "cd open %s", f->name);
    if (!f->f)
        return NULL;
    setvbuf(f->f, NULL, _IONBF, 0);
    f->pos = 0;
    nopen++;
    return f->f;
}

int rt_cd_read(uint32_t lsn, uint32_t sectors, uint8_t *dst)
{
    while (sectors) {
        int fi = -1;
        for (int i = 0; i < nfiles; i++) {
            uint32_t ns = (files[i].size + 2047u) / 2048u;
            if (lsn >= files[i].lsn && lsn < files[i].lsn + ns) {
                fi = i;
                break;
            }
        }
        if (fi < 0) {
            memset(dst, 0, 2048);
            dst += 2048;
            lsn++;
            sectors--;
            continue;
        }
        CdFile *f = &files[fi];
        FILE *h = cd_open(fi);
        uint32_t ns = (f->size + 2047u) / 2048u;
        uint32_t k = f->lsn + ns - lsn;
        if (k > sectors)
            k = sectors;
        uint32_t off = (lsn - f->lsn) * 2048u, len = k * 2048u, got = 0;
        if (h) {
            uint64_t t0 = rt_io_begin();
            /* no seek when the last read ended here (sequential reads) */
            if (f->pos == off || fseek(h, (long)off, SEEK_SET) == 0)
                got = (uint32_t)fread(dst, 1, len, h);
            f->pos = got ? off + got : UINT32_MAX;
            rt_io_end(RT_IO_DISC, t0, got, "cd read %s +0x%x, %u sectors",
                      f->name, off, k);
            if (!got)
                rt_log("cd read: short read in %s\n", f->name);
        }
        /* the end of the file's last sector (or all of it, unread) */
        if (got < len)
            memset(dst + got, 0, len - got);
        rt_buttons_patch(f->name, f->host, off, dst, len);
        dst += len;
        lsn += k;
        sectors -= k;
    }
    return 0;
}

/* ---- reads beside the EE --------------------------------------------------- */

/* One read at a time, as the drive. The thread reads into a buffer of its
 * own: the EE goes on using the rest of its memory meanwhile. */
#define JOB_CHUNK 128u      /* sectors */

static struct {
    int      thread;        /* the disc thread runs */
    void    *go, *done;     /* events */
    uint8_t *buf;
    uint32_t lsn, sectors;
    uint8_t *dst;
    int      busy;          /* atomic: set by the EE, cleared by the thread */
    int      quit;
    int      late;          /* cd_delay: to be read by rt_cd_ready() */
    uint32_t taken;
} job;

static void cd_thread(void *arg)
{
    (void)arg;
    for (;;) {
        rt.gs_thread->event_wait(job.go);
        if (__atomic_load_n(&job.quit, __ATOMIC_ACQUIRE))
            return;
        if (!__atomic_load_n(&job.busy, __ATOMIC_ACQUIRE))
            continue;
        for (uint32_t i = 0; i < job.sectors; i += JOB_CHUNK) {
            uint32_t k = job.sectors - i < JOB_CHUNK ? job.sectors - i : JOB_CHUNK;
            rt_cd_read(job.lsn + i, k, job.buf);
            memcpy(job.dst + i * 2048u, job.buf, k * 2048u);
        }
        __atomic_store_n(&job.busy, 0, __ATOMIC_RELEASE);
        rt.gs_thread->event_signal(job.done);
    }
}

void rt_cd_thread_init(void)
{
    const Ps2rtThreadOps *th = rt.gs_thread;
    memset(&job, 0, sizeof job);
    if (!th || !th->start_io)
        return;
    job.go = th->event_new();
    job.done = th->event_new();
    job.buf = (uint8_t *)malloc(JOB_CHUNK * 2048u);
    job.thread = job.go && job.done && job.buf &&
                 th->start_io(cd_thread, NULL) == 0;
    if (!job.thread) {
        free(job.buf);
        job.buf = NULL;
    }
}

void rt_cd_thread_exit(void)
{
    if (!job.thread)
        return;
    rt_cd_finish();
    __atomic_store_n(&job.quit, 1, __ATOMIC_RELEASE);
    rt.gs_thread->event_signal(job.go);
    rt.gs_thread->join_io();
    job.thread = 0;
    free(job.buf);
    job.buf = NULL;
}

int rt_cd_ready(void)
{
    if (job.late) {
        job.late = 0;
        rt_cd_read(job.lsn, job.sectors, job.dst);
    }
    return !__atomic_load_n(&job.busy, __ATOMIC_ACQUIRE);
}

void rt_cd_finish(void)
{
    while (!rt_cd_ready())
        rt.gs_thread->event_wait(job.done);
}

uint32_t rt_cd_taken(void)
{
    uint32_t t = job.taken;
    job.taken = 0;
    return t;
}

uint32_t rt_cd_start(uint32_t lsn, uint32_t sectors, uint8_t *dst)
{
    if (!sectors || (!job.thread && !rt.cd_delay)) {
        rt_cd_read(lsn, sectors, dst);
        return 0;
    }
    rt_cd_finish();
    job.lsn = lsn;
    job.sectors = sectors;
    job.dst = dst;
    if (job.thread) {
        __atomic_store_n(&job.busy, 1, __ATOMIC_RELEASE);
        rt.gs_thread->event_signal(job.go);
        return job.taken = 1;
    }
    job.late = 1;
    return job.taken = sectors * rt.cd_delay;
}

/* ---- sceCdSearchFile(sceCdlFILE *fp, const char *name, mode) ------------- */
/* sceCdlFILE: lsn 0, size 4, name[16] 8, date[8] 24 */
void hle_0028c860(EECtx *ctx)
{
    char name[256];
    uint32_t fp = RT_ARG(ctx, 0), lsn = 0, size = 0;
    rt_rdstr(name, sizeof name, RT_ARG(ctx, 1));
    int ok = rt_cd_search(name, &lsn, &size);
    rt_trace(RT_T_FILE, "sceCdSearchFile(%s) = %d lsn %u size %u\n", name, ok,
             lsn, size);
    if (!ok)
        rt_log("sceCdSearchFile: %s not found\n", name);
    if (ok) {
        const char *b = strrchr(name, '\\');
        char base[16] = {0};
        snprintf(base, sizeof base, "%s", b ? b + 1 : name);
        rt_wr32(fp, lsn);
        rt_wr32(fp + 4, size);
        rt_wrmem(fp + 8, base, 16);
        rt_wrmem(fp + 24, "\0\0\0\x01\x01\x01\xd4\x07", 8);
    }
    rt_ret(ctx, ok);
}

/* ---- the RPC servers -------------------------------------------------------- */

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t get32(const uint8_t *b, uint32_t off)
{
    uint32_t v;
    memcpy(&v, b + off, 4);
    return v;
}

int rt_cd_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
              uint8_t *recv, uint32_t rsize)
{
    (void)ssize;
    switch (sid) {
    case 0x80000592:    /* init: reply word 3 = 0xff (version check off) */
        put32(recv, rsize, 12, 0xff);
        return 0;
    case 0x80000593:    /* S-commands */
        if (fno == 4) {         /* sceCdGetError: no error */
            put32(recv, rsize, 0, 0);
            return 0;
        }
        if (fno != 0x22)        /* 0x22 sceCdMmode: 1 = done */
            rt_unimpl(0x59300000u | fno, "CDVD S-cmd fno %x (reply 1)\n",
                      fno);
        put32(recv, rsize, 0, 1);
        return 0;
    case 0x80000595:    /* N-commands */
        if (fno == 1) {     /* read: lsn, sectors, buf, mode[3] */
            uint32_t lsn = get32(send, 0), n = get32(send, 4);
            uint32_t buf = get32(send, 8);
            rt_trace(RT_T_FILE, "sceCdRead(lsn %u, %u sectors) -> %08x\n",
                     lsn, n, buf);
            uint8_t *dst = rt_ptr(buf, n * 2048u);
            if (!dst) {
                rt_log("sceCdRead: bad buffer %08x\n", buf);
                return 0;
            }
            rt_cd_start(lsn, n, dst);
            return 0;
        }
        rt_unimpl(0x59500000u | fno, "CDVD N-cmd fno %x (reply 0)\n", fno);
        return 0;
    case 0x8000059a: case 0x8000059c:
        /* sceCdDiskReady (0x0028d5a8 returns reply word 0): 2 = ready,
         * 6 = not ready */
        put32(recv, rsize, 0, 2);
        return 0;
    }
    rt_unimpl(sid ^ (fno << 12), "CDVD server %08x fno %x\n", sid, fno);
    return 0;
}

/* ---- movies -------------------------------------------------------------- */

/* The PSS player 0x003bb040(player, ?, flags) runs a whole movie with its
 * own vsync waits (libmpeg + IPU + CDVD streaming). No IPU model yet: the
 * movie is skipped, as if it had played to the end; the caller's cleanup
 * (0x003bad20) still runs. The player's init (0x003baec0) sets PMODE to 1
 * (circuit 1 alone, blended by the pixels' alpha over black) and the
 * player restores the game's display at its end (0x003bb78c): PMODE
 * 0x8063 (both circuits, fixed alpha 0x80) and DISPLAY1/2. Without that
 * every frame-buffer pixel with alpha < 0x80 showed darkened (the black
 * box behind the title's "Push the START button"). */
void hle_003bb040(EECtx *ctx)
{
    const uint64_t display = (uint64_t)0x001be9ffu << 32 | 0x0183327cu;
    rt_log("movie skipped (player %08x) at vsync %u\n", RT_ARG(ctx, 0),
           rt.vsync_count);
    rt_gs_priv_write(0x0000, 0x8063);       /* PMODE */
    rt_gs_priv_write(0x0080, display);      /* DISPLAY1 */
    rt_gs_priv_write(0x00a0, display);      /* DISPLAY2 */
    rt_ret(ctx, 0);
}
