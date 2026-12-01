/*
 * cdvd.c -- the disc: a virtual ISO 9660 layout over the extracted disc
 * folder, and the CDVD RPC servers (libcdvd 2.7.1).
 *
 * Every file under the disc folder (sorted, directories included
 * recursively) gets a contiguous run of 2048-byte sectors starting at
 * LSN 1000; sceCdSearchFile answers with that LSN and sceCdRead reads the
 * sectors back from the host file. Names are matched case-insensitively,
 * ";1" and a "cdrom0:" prefix are ignored.
 */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "rt.h"
#include "hle.h"

#define FIRST_LSN 1000u
#define MAX_FILES 256

typedef struct {
    char     name[128];     /* "\\IRX\\CDVDSTM.IRX" upper case */
    char     host[512];
    uint32_t lsn, size;
} CdFile;

static CdFile files[MAX_FILES];
static int nfiles;
static uint32_t next_lsn = FIRST_LSN;
static FILE *cache_f;
static int cache_i = -1;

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
        if (cache_i != fi) {
            if (cache_f)
                fclose(cache_f);
            cache_f = fopen(f->host, "rb");
            cache_i = cache_f ? fi : -1;
        }
        uint32_t ns = (f->size + 2047u) / 2048u;
        uint32_t k = f->lsn + ns - lsn;
        if (k > sectors)
            k = sectors;
        memset(dst, 0, (size_t)k * 2048u);
        if (cache_f) {
            fseek(cache_f, (long)(lsn - f->lsn) * 2048L, SEEK_SET);
            if (fread(dst, 1, (size_t)k * 2048u, cache_f) == 0)
                rt_log("cd read: short read in %s\n", f->name);
        }
        dst += (size_t)k * 2048u;
        lsn += k;
        sectors -= k;
    }
    return 0;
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
            rt_cd_read(lsn, n, dst);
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
