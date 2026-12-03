/*
 * memcard.c -- MCSERV (SIF RPC server 0x80000400, libmc 2.7.1 "xmcserv"
 * numbering) and a PS2 8 MB memory card in slot 1 backed by a host
 * directory. docs/ygo/bringup.md "Memory card" has the protocol as derived
 * from the EE library (0x0028f858..0x00291048) and the storage layout.
 *
 * Requests (libmc's two send buffers):
 *   desc, 48 bytes at 0x00484dc0: fd 0, port 4, slot 8, size 12, offset 16,
 *         origin 20, EE buffer 24, EE end-parameter block 28, data[16] 32
 *   name, 1044 bytes at 0x00484df0: port 0, slot 4, flags 8, maxent 12,
 *         EE table 16, name[1024] 20
 * Reply: 4 bytes at 0x00486300, word 0 = the result sceMcSync hands out.
 * Data the IOP would SIF-DMA to the EE (read data, directory tables, the
 * GetInfo/ChDir answers in the end-parameter block) is written straight to
 * EE memory here; the library's end function then copies it on.
 *
 * Card <-> host: "/A/B" on the card is <root>/A/B on the host, names as
 * the game gave them. Attributes and dates the game sets with
 * sceMcSetFileInfo go to a sidecar "<dir>/.mcmeta"; host entries whose
 * name starts with ".mc" are never shown on the card. "<root>/.mcunformatted"
 * marks a card the game unformatted.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"
#include "rt_fs.h"

/* sceMcRes* */
#define MC_OK            0
#define MC_CHANGED      -1
#define MC_NOFORMAT     -2
#define MC_FULL         -3
#define MC_NOENTRY      -4
#define MC_DENIED       -5
#define MC_NOTEMPTY     -6
#define MC_UPLIMIT      -7
#define MC_NOCARD      -10

/* open flags */
#define MC_RDONLY  0x0001
#define MC_WRONLY  0x0002
#define MC_RDWR    0x0003
#define MC_MKDIR   0x0040   /* sceMcMkdir = Open with this flag */
#define MC_CREAT   0x0200

/* attributes */
#define MC_ATTR_FILE_DEFAULT 0x8497   /* exists|closed|0x80|file|RWX */
#define MC_ATTR_DIR_DEFAULT  0x8427   /* exists|closed|dir|RWX */

/* 8 MB card: 8192 clusters of 1 KB; 41 hold the superblock, indirect FAT
 * and FAT, the 2 backup erase blocks (16 clusters) are reserved, which
 * leaves 8135 allocatable clusters (the superblock's alloc_end). A new
 * card's root directory ("." and "..") takes one of them. */
#define MC_CLUSTER       1024u
#define MC_ALLOC_CLUSTERS 8135u
#define MC_NAME_MAX      31
#define MC_MAX_FDS       8
#define MC_MAX_LIST      256

#define EE_ENDPAR_SIZE   192

typedef struct McFd {
    int      used, port, flags;
    rt_file *f;
    uint32_t pos;
    char     host[1024];
} McFd;

typedef struct McCard {
    int  present, reported;
    char root[768];
    char cwd[1024];                 /* card path, "/" or "/A/B" */
    /* sceMcGetDir continuation */
    char list_dir[1024];            /* card path of the listed directory */
    char list_pat[64];
    int  list_pos;
    /* card_formatted and free_clusters, kept until a call that may change
     * the card (rt_mc_rpc): the game polls sceMcGetInfo, and walking the
     * card's directory costs a file-system request per entry (~0.4 s a
     * call in Azahar, more on a console's SD card) */
    int  cached, formatted;
    uint32_t free;
} McCard;

static McCard cards[2];
static McFd fds[MC_MAX_FDS];

/* ---- small helpers ------------------------------------------------------ */

static uint32_t get32(const uint8_t *b, uint32_t off)
{
    uint32_t v;
    memcpy(&v, b + off, 4);
    return v;
}

static void put32(uint8_t *b, uint32_t rsize, uint32_t off, uint32_t v)
{
    if (off + 4 <= rsize)
        memcpy(b + off, &v, 4);
}

static uint32_t ee_addr(uint32_t a)
{
    return a & 0x1fffffffu;     /* cached / uncached / accelerated alias */
}

static int hidden(const char *name)
{
    return !strncmp(name, ".mc", 3);
}

static int is_dir(const char *host)
{
    rt_fs_stat st;
    return rt_fs_stat_path(host, &st) == 0 && st.is_dir;
}

static int exists(const char *host, rt_fs_stat *st)
{
    rt_fs_stat tmp;
    return rt_fs_stat_path(host, st ? st : &tmp) == 0;
}

static int card_formatted(const McCard *c)
{
    char p[1024];
    if (c->cached & 1)
        return c->formatted;
    snprintf(p, sizeof p, "%s/.mcunformatted", c->root);
    McCard *w = (McCard *)c;
    w->formatted = c->present && !exists(p, NULL);
    w->cached |= 1;
    return c->formatted;
}

/* card path (absolute or relative to the port's current directory) ->
 * normalised absolute card path; -1 on a bad name */
static int mc_resolve(const McCard *c, const char *name, char *out, size_t cap)
{
    char tmp[2048];
    if (name[0] == '/')
        snprintf(tmp, sizeof tmp, "%s", name);
    else
        snprintf(tmp, sizeof tmp, "%s/%s", c->cwd, name);
    char res[1024];
    size_t n = 0;
    res[0] = 0;
    char *save = NULL;
    for (char *t = strtok_r(tmp, "/", &save); t; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, "."))
            continue;
        if (!strcmp(t, "..")) {
            while (n > 0 && res[n - 1] != '/')
                n--;
            if (n > 0)
                n--;
            res[n] = 0;
            continue;
        }
        size_t l = strlen(t);
        if (l > MC_NAME_MAX || n + 1 + l + 1 > sizeof res)
            return -1;
        res[n++] = '/';
        memcpy(res + n, t, l + 1);
        n += l;
    }
    if (n == 0)
        snprintf(res, sizeof res, "/");
    if (strlen(res) + 1 > cap)
        return -1;
    memcpy(out, res, strlen(res) + 1);
    return 0;
}

static void host_path(const McCard *c, const char *mcpath, char *out,
                      size_t cap)
{
    if (!strcmp(mcpath, "/"))
        snprintf(out, cap, "%s", c->root);
    else
        snprintf(out, cap, "%s%s", c->root, mcpath);
}

/* split "/A/B" into the parent's card path and "B" */
static void split_path(const char *mcpath, char *parent, size_t pcap,
                       char *leaf, size_t lcap)
{
    const char *s = strrchr(mcpath, '/');
    size_t pl = (size_t)(s - mcpath);
    if (pl == 0)
        snprintf(parent, pcap, "/");
    else
        snprintf(parent, pcap, "%.*s", (int)pl, mcpath);
    snprintf(leaf, lcap, "%s", s + 1);
}

static int wildmatch(const char *p, const char *s)
{
    for (; *p; p++, s++) {
        if (*p == '*') {
            for (const char *t = s;; t++) {
                if (wildmatch(p + 1, t))
                    return 1;
                if (!*t)
                    return 0;
            }
        }
        if (!*s || (*p != '?' && *p != *s))
            return 0;
    }
    return *s == 0;
}

/* ---- the sidecar: attributes and dates set by sceMcSetFileInfo --------- */

typedef struct McMeta {
    char    name[MC_NAME_MAX + 1];
    int     has_attr, has_create, has_modify;
    uint16_t attr;
    uint8_t create[8], modify[8];
} McMeta;

static int meta_load(const char *dirhost, McMeta *m, int cap)
{
    char p[1100];
    snprintf(p, sizeof p, "%s/.mcmeta", dirhost);
    rt_file *f = rt_fs_open(p, "rb");
    if (!f)
        return 0;
    static char buf[16384];
    int32_t len = rt_fs_read(f, buf, sizeof buf - 1);
    rt_fs_close(f);
    if (len < 0)
        len = 0;
    buf[len] = 0;
    int n = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && n < cap;
         line = strtok_r(NULL, "\n", &save)) {
        char *fld[4];
        int k = 0;
        char *s2 = NULL;
        for (char *t = strtok_r(line, "\t", &s2); t && k < 4;
             t = strtok_r(NULL, "\t", &s2))
            fld[k++] = t;
        if (k != 4)
            continue;
        McMeta *e = &m[n];
        memset(e, 0, sizeof *e);
        snprintf(e->name, sizeof e->name, "%s", fld[0]);
        if (fld[1][0] != '-') {
            e->has_attr = 1;
            e->attr = (uint16_t)strtoul(fld[1], NULL, 16);
        }
        for (int j = 0; j < 2; j++) {
            const char *h = fld[2 + j];
            uint8_t *d = j ? e->modify : e->create;
            if (h[0] == '-' || strlen(h) != 16)
                continue;
            for (int b = 0; b < 8; b++) {
                char x[3] = { h[2 * b], h[2 * b + 1], 0 };
                d[b] = (uint8_t)strtoul(x, NULL, 16);
            }
            if (j) e->has_modify = 1; else e->has_create = 1;
        }
        n++;
    }
    return n;
}

static void meta_save(const char *dirhost, const McMeta *m, int n)
{
    char p[1100];
    snprintf(p, sizeof p, "%s/.mcmeta", dirhost);
    if (n == 0) {
        rt_fs_remove(p);
        return;
    }
    rt_file *f = rt_fs_open(p, "wb");
    if (!f) {
        rt_log("memcard: cannot write %s\n", p);
        return;
    }
    for (int i = 0; i < n; i++) {
        char line[128], a[8] = "-", t[2][17];
        if (m[i].has_attr)
            snprintf(a, sizeof a, "%04x", m[i].attr);
        for (int j = 0; j < 2; j++) {
            const uint8_t *d = j ? m[i].modify : m[i].create;
            if (!(j ? m[i].has_modify : m[i].has_create)) {
                snprintf(t[j], sizeof t[j], "-");
                continue;
            }
            for (int b = 0; b < 8; b++)
                snprintf(t[j] + 2 * b, 3, "%02x", d[b]);
        }
        int l = snprintf(line, sizeof line, "%s\t%s\t%s\t%s\n", m[i].name, a,
                         t[0], t[1]);
        rt_fs_write(f, line, (uint32_t)l);
    }
    rt_fs_close(f);
}

static int meta_find(McMeta *m, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(m[i].name, name))
            return i;
    return -1;
}

static void meta_drop(const char *dirhost, const char *name)
{
    McMeta m[64];
    int n = meta_load(dirhost, m, 64);
    int i = meta_find(m, n, name);
    if (i < 0)
        return;
    m[i] = m[--n];
    meta_save(dirhost, m, n);
}

/* ---- space accounting -------------------------------------------------- */

static int list_dir(const char *host, char names[][MC_NAME_MAX + 1], int cap);

/* clusters of a directory: its entries (512 bytes each, "." and ".."
 * included) and everything below it */
static uint32_t dir_clusters(const char *host, int depth)
{
    static char names[8][MC_MAX_LIST][MC_NAME_MAX + 1];
    if (depth >= 8)
        return 1;
    int n = list_dir(host, names[depth], MC_MAX_LIST);
    uint32_t c = ((uint32_t)n + 2 + 1) / 2;
    for (int i = 0; i < n; i++) {
        char p[1100];
        rt_fs_stat st;
        snprintf(p, sizeof p, "%s/%s", host, names[depth][i]);
        if (rt_fs_stat_path(p, &st) < 0)
            continue;
        if (st.is_dir)
            c += dir_clusters(p, depth + 1);
        else
            c += (st.size + MC_CLUSTER - 1) / MC_CLUSTER;
    }
    return c;
}

static uint32_t free_clusters(const McCard *c)
{
    if (c->cached & 2)
        return c->free;
    uint32_t used = dir_clusters(c->root, 0);
    McCard *w = (McCard *)c;
    w->free = used >= MC_ALLOC_CLUSTERS ? 0 : MC_ALLOC_CLUSTERS - used;
    w->cached |= 2;
    return c->free;
}

/* ---- directory listing (sorted: deterministic on every host) ----------- */

static int cmp_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static int list_dir(const char *host, char names[][MC_NAME_MAX + 1], int cap)
{
    rt_dir *d = rt_fs_opendir(host);
    if (!d)
        return 0;
    int n = 0;
    const char *e;
    while ((e = rt_fs_readdir(d)) != NULL && n < cap) {
        if (hidden(e) || strlen(e) > MC_NAME_MAX)
            continue;
        snprintf(names[n++], MC_NAME_MAX + 1, "%s", e);
    }
    rt_fs_closedir(d);
    qsort(names, (size_t)n, sizeof names[0], cmp_name);
    return n;
}

/* sceMcStDateTime (JST, like the PS2 clock): resv, sec, min, hour, day,
 * month, year (u16) */
static void mc_time(int64_t t, uint8_t out[8])
{
    time_t jst = (time_t)(t + 9 * 3600);
    struct tm tmv;
    struct tm *g = gmtime(&jst);
    if (!g) {
        memset(out, 0, 8);
        return;
    }
    tmv = *g;
    out[0] = 0;
    out[1] = (uint8_t)tmv.tm_sec;
    out[2] = (uint8_t)tmv.tm_min;
    out[3] = (uint8_t)tmv.tm_hour;
    out[4] = (uint8_t)tmv.tm_mday;
    out[5] = (uint8_t)(tmv.tm_mon + 1);
    uint16_t y = (uint16_t)(tmv.tm_year + 1900);
    memcpy(out + 6, &y, 2);
}

/* one sceMcTblGetDir (64 bytes): create 0, modify 8, size 16, attr 20,
 * reserve 22/24, PdaAplNo 28, name 32 */
static void fill_entry(uint8_t e[64], const char *host, const char *shown,
                       const McMeta *meta)
{
    rt_fs_stat st;
    memset(e, 0, 64);
    if (rt_fs_stat_path(host, &st) < 0)
        return;
    uint32_t size = st.size;
    uint16_t attr = st.is_dir ? MC_ATTR_DIR_DEFAULT : MC_ATTR_FILE_DEFAULT;
    if (st.is_dir) {
        static char names[MC_MAX_LIST][MC_NAME_MAX + 1];
        size = (uint32_t)list_dir(host, names, MC_MAX_LIST) + 2;
    }
    mc_time(st.mtime, e);
    mc_time(st.mtime, e + 8);
    if (meta) {
        if (meta->has_create)
            memcpy(e, meta->create, 8);
        if (meta->has_modify)
            memcpy(e + 8, meta->modify, 8);
        if (meta->has_attr)
            attr = meta->attr;
    }
    memcpy(e + 16, &size, 4);
    memcpy(e + 20, &attr, 2);
    snprintf((char *)e + 32, 32, "%s", shown);
}

/* ---- fds ---------------------------------------------------------------- */

static McFd *get_fd(uint32_t fd)
{
    if (fd >= MC_MAX_FDS || !fds[fd].used)
        return NULL;
    return &fds[fd];
}

static void close_fd(McFd *f)
{
    rt_fs_close(f->f);
    memset(f, 0, sizeof *f);
}

/* ---- the calls ---------------------------------------------------------- */

static McCard *card_of(uint32_t port, uint32_t slot)
{
    if (port >= 2 || slot != 0 || !cards[port].present)
        return NULL;
    return &cards[port];
}

static int32_t mc_getinfo(uint32_t port, uint32_t slot, uint32_t endpar)
{
    McCard *c = card_of(port, slot);
    uint8_t ep[EE_ENDPAR_SIZE];
    memset(ep, 0, sizeof ep);
    int32_t r;
    if (!c) {
        r = MC_NOCARD;
    } else {
        int fmt = card_formatted(c);
        uint32_t type = 2, fr = fmt ? free_clusters(c) : 0, f1 = (uint32_t)fmt;
        memcpy(ep + 0, &type, 4);
        memcpy(ep + 4, &fr, 4);
        memcpy(ep + 144, &f1, 4);
        /* the first call after the card appears reports a new card */
        r = c->reported ? MC_OK : (fmt ? MC_CHANGED : MC_NOFORMAT);
        c->reported = 1;
    }
    if (endpar)
        rt_wrmem(ee_addr(endpar), ep, sizeof ep);
    return r;
}

static int32_t mc_open(McCard *c, uint32_t port, const char *name,
                       uint32_t flags)
{
    char mp[1024], hp[1100];
    if (!card_formatted(c))
        return MC_NOFORMAT;
    if (mc_resolve(c, name, mp, sizeof mp) < 0)
        return MC_NOENTRY;
    host_path(c, mp, hp, sizeof hp);
    char parent[1024], leaf[64], php[1100];
    split_path(mp, parent, sizeof parent, leaf, sizeof leaf);
    host_path(c, parent, php, sizeof php);
    rt_fs_stat st;
    int ex = exists(hp, &st);

    if (flags & MC_MKDIR) {
        if (!strcmp(mp, "/") || ex)
            return MC_NOENTRY;
        if (!is_dir(php) || hidden(leaf))
            return MC_NOENTRY;
        if (free_clusters(c) < 2)
            return MC_FULL;
        if (rt_fs_mkdir(hp) < 0)
            return MC_DENIED;
        return MC_OK;
    }
    if (ex && st.is_dir)
        return MC_DENIED;
    if (!ex) {
        if (!(flags & MC_CREAT) || !is_dir(php) || hidden(leaf) ||
            !strcmp(mp, "/"))
            return MC_NOENTRY;
        if (free_clusters(c) < 1)
            return MC_FULL;
    }
    int fd;
    for (fd = 0; fd < MC_MAX_FDS && fds[fd].used; fd++)
        ;
    if (fd == MC_MAX_FDS)
        return MC_UPLIMIT;
    rt_file *f = rt_fs_open(hp, ex ? ((flags & 3) == MC_RDONLY ? "rb" : "r+b")
                                   : "w+b");
    if (!f)
        return MC_DENIED;
    McFd *d = &fds[fd];
    d->used = 1;
    d->port = (int)port;
    d->flags = (int)flags;
    d->f = f;
    d->pos = 0;
    snprintf(d->host, sizeof d->host, "%s", hp);
    return fd;
}

static int32_t mc_read(McFd *d, uint32_t buf, uint32_t size, uint32_t endpar)
{
    /* the end-parameter block's unaligned head/tail ("fastIO") sizes: 0,
     * everything goes straight into the buffer */
    if (endpar) {
        uint8_t z[16];
        memset(z, 0, sizeof z);
        rt_wrmem(ee_addr(endpar), z, sizeof z);
    }
    if ((d->flags & 3) == MC_WRONLY)
        return MC_DENIED;
    static uint8_t tmp[64 * 1024];
    uint32_t done = 0;
    while (done < size) {
        uint32_t n = size - done < sizeof tmp ? size - done : sizeof tmp;
        if (rt_fs_seek(d->f, d->pos) < 0)
            break;
        int32_t got = rt_fs_read(d->f, tmp, n);
        if (got <= 0)
            break;
        rt_wrmem(ee_addr(buf + done), tmp, (uint32_t)got);
        done += (uint32_t)got;
        d->pos += (uint32_t)got;
        if ((uint32_t)got < n)
            break;
    }
    return (int32_t)done;
}

static int32_t mc_write(McFd *d, const uint8_t *data, uint32_t len)
{
    if ((d->flags & 3) == MC_RDONLY)
        return MC_DENIED;
    rt_fs_stat st;
    if (rt_fs_stat_path(d->host, &st) < 0)
        return MC_NOENTRY;
    uint32_t end = d->pos + len;
    if (end > st.size) {
        uint32_t need = (end + MC_CLUSTER - 1) / MC_CLUSTER -
                        (st.size + MC_CLUSTER - 1) / MC_CLUSTER;
        if (need > free_clusters(&cards[d->port]))
            return MC_FULL;
    }
    if (rt_fs_seek(d->f, d->pos) < 0)
        return MC_DENIED;
    int32_t w = rt_fs_write(d->f, data, len);
    if (w < 0)
        return MC_DENIED;
    d->pos += (uint32_t)w;
    rt_fs_flush(d->f);
    return w;
}

static int32_t mc_seek(McFd *d, int32_t off, uint32_t origin)
{
    rt_fs_stat st;
    if (rt_fs_stat_path(d->host, &st) < 0)
        return MC_NOENTRY;
    int64_t base = origin == 0 ? 0 : origin == 1 ? (int64_t)d->pos
                                                 : (int64_t)st.size;
    int64_t np = base + off;
    if (np < 0)
        np = 0;
    d->pos = (uint32_t)np;
    return (int32_t)d->pos;
}

static void remove_tree(const char *host)
{
    rt_dir *d = rt_fs_opendir(host);
    static char names[MC_MAX_LIST][256];
    int n = 0;
    const char *e;
    if (d) {
        while ((e = rt_fs_readdir(d)) != NULL && n < MC_MAX_LIST)
            snprintf(names[n++], 256, "%s", e);
        rt_fs_closedir(d);
    }
    /* names[] is shared with the recursion: take a copy of each path first */
    char (*paths)[1100] = malloc((size_t)n * 1100);
    if (!paths && n)
        return;
    for (int i = 0; i < n; i++)
        snprintf(paths[i], 1100, "%s/%s", host, names[i]);
    for (int i = 0; i < n; i++) {
        if (is_dir(paths[i])) {
            remove_tree(paths[i]);
            rt_fs_rmdir(paths[i]);
        } else {
            rt_fs_remove(paths[i]);
        }
    }
    free(paths);
}

static int32_t mc_delete(McCard *c, const char *name)
{
    char mp[1024], hp[1100], parent[1024], leaf[64], php[1100];
    if (!card_formatted(c))
        return MC_NOFORMAT;
    if (mc_resolve(c, name, mp, sizeof mp) < 0 || !strcmp(mp, "/"))
        return MC_NOENTRY;
    host_path(c, mp, hp, sizeof hp);
    rt_fs_stat st;
    if (!exists(hp, &st))
        return MC_NOENTRY;
    for (int i = 0; i < MC_MAX_FDS; i++)
        if (fds[i].used && !strcmp(fds[i].host, hp))
            return MC_DENIED;
    if (st.is_dir) {
        static char names[MC_MAX_LIST][MC_NAME_MAX + 1];
        if (list_dir(hp, names, MC_MAX_LIST) > 0)
            return MC_NOTEMPTY;
        remove_tree(hp);        /* only the sidecar can be left */
        if (rt_fs_rmdir(hp) < 0)
            return MC_DENIED;
    } else if (rt_fs_remove(hp) < 0) {
        return MC_DENIED;
    }
    split_path(mp, parent, sizeof parent, leaf, sizeof leaf);
    host_path(c, parent, php, sizeof php);
    meta_drop(php, leaf);
    return MC_OK;
}

static int32_t mc_getdir(McCard *c, const char *name, uint32_t flags,
                         int32_t maxent, uint32_t table)
{
    if (!card_formatted(c))
        return MC_NOFORMAT;
    if (!flags) {
        char mp[1024], parent[1024], leaf[64];
        if (mc_resolve(c, name, mp, sizeof mp) < 0)
            return MC_NOENTRY;
        if (!strcmp(mp, "/")) {
            snprintf(c->list_dir, sizeof c->list_dir, "/");
            snprintf(c->list_pat, sizeof c->list_pat, "*");
        } else {
            split_path(mp, parent, sizeof parent, leaf, sizeof leaf);
            snprintf(c->list_dir, sizeof c->list_dir, "%s", parent);
            snprintf(c->list_pat, sizeof c->list_pat, "%s", leaf);
        }
        c->list_pos = 0;
        char hp[1100];
        host_path(c, c->list_dir, hp, sizeof hp);
        if (!is_dir(hp))
            return MC_NOENTRY;
    }
    char dh[1100];
    host_path(c, c->list_dir, dh, sizeof dh);
    static char names[MC_MAX_LIST + 2][MC_NAME_MAX + 1];
    snprintf(names[0], sizeof names[0], ".");
    snprintf(names[1], sizeof names[1], "..");
    int n = 2 + list_dir(dh, names + 2, MC_MAX_LIST);
    McMeta meta[64];
    int nm = meta_load(dh, meta, 64);
    int32_t count = 0;
    for (; c->list_pos < n && count < maxent; c->list_pos++) {
        const char *nm_ = names[c->list_pos];
        if (!wildmatch(c->list_pat, nm_))
            continue;
        char hp[1200];
        if (c->list_pos == 0)
            snprintf(hp, sizeof hp, "%s", dh);
        else if (c->list_pos == 1) {
            char parent[1024], leaf[64];
            if (!strcmp(c->list_dir, "/"))
                snprintf(hp, sizeof hp, "%s", dh);
            else {
                split_path(c->list_dir, parent, sizeof parent, leaf,
                           sizeof leaf);
                host_path(c, parent, hp, sizeof hp);
            }
        } else {
            snprintf(hp, sizeof hp, "%s/%s", dh, nm_);
        }
        int mi = c->list_pos >= 2 ? meta_find(meta, nm, nm_) : -1;
        uint8_t e[64];
        fill_entry(e, hp, nm_, mi >= 0 ? &meta[mi] : NULL);
        if (table)
            rt_wrmem(ee_addr(table + (uint32_t)count * 64), e, 64);
        count++;
    }
    return count;
}

static int32_t mc_setinfo(McCard *c, const char *name, uint32_t flags,
                          uint32_t info_addr)
{
    char mp[1024], hp[1100], parent[1024], leaf[64], php[1100];
    uint8_t info[64];
    if (!card_formatted(c))
        return MC_NOFORMAT;
    if (mc_resolve(c, name, mp, sizeof mp) < 0 || !strcmp(mp, "/"))
        return MC_NOENTRY;
    host_path(c, mp, hp, sizeof hp);
    if (!exists(hp, NULL))
        return MC_NOENTRY;
    rt_rdmem(info, ee_addr(info_addr), 64);
    split_path(mp, parent, sizeof parent, leaf, sizeof leaf);
    host_path(c, parent, php, sizeof php);
    McMeta m[64];
    int n = meta_load(php, m, 64);
    if (flags & 0x10) {             /* sceMcRename: new name at +32 */
        char nn[33];
        memcpy(nn, info + 32, 32);
        nn[32] = 0;
        if (!nn[0] || strchr(nn, '/') || strlen(nn) > MC_NAME_MAX ||
            hidden(nn))
            return MC_NOENTRY;
        char np[1200];
        snprintf(np, sizeof np, "%s/%s", php, nn);
        if (exists(np, NULL))
            return MC_NOENTRY;
        if (rt_fs_rename(hp, np) < 0)
            return MC_DENIED;
        int i = meta_find(m, n, leaf);
        if (i >= 0) {
            snprintf(m[i].name, sizeof m[i].name, "%s", nn);
            meta_save(php, m, n);
        }
        return MC_OK;
    }
    int i = meta_find(m, n, leaf);
    if (i < 0) {
        if (n == 64)
            return MC_FULL;
        i = n++;
        memset(&m[i], 0, sizeof m[i]);
        snprintf(m[i].name, sizeof m[i].name, "%s", leaf);
    }
    if (flags & 1) { m[i].has_create = 1; memcpy(m[i].create, info, 8); }
    if (flags & 2) { m[i].has_modify = 1; memcpy(m[i].modify, info + 8, 8); }
    if (flags & 4) { m[i].has_attr = 1; memcpy(&m[i].attr, info + 20, 2); }
    meta_save(php, m, n);
    return MC_OK;
}

static int32_t mc_format(McCard *c, int unformat)
{
    for (int i = 0; i < MC_MAX_FDS; i++)
        if (fds[i].used && fds[i].port == (int)(c - cards))
            close_fd(&fds[i]);
    remove_tree(c->root);
    snprintf(c->cwd, sizeof c->cwd, "/");
    if (unformat) {
        char p[1024];
        snprintf(p, sizeof p, "%s/.mcunformatted", c->root);
        rt_file *f = rt_fs_open(p, "wb");
        rt_fs_close(f);
    }
    return MC_OK;
}

/* ---- the RPC server ----------------------------------------------------- */

static const char *fno_name(uint32_t fno)
{
    switch (fno) {
    case 0x01: return "GetInfo";   case 0x02: return "Open";
    case 0x03: return "Close";     case 0x04: return "Seek";
    case 0x05: return "Read";      case 0x06: return "Write";
    case 0x0a: return "Flush";     case 0x0c: return "ChDir";
    case 0x0d: return "GetDir";    case 0x0e: return "SetFileInfo";
    case 0x0f: return "Delete";    case 0x10: return "Format";
    case 0x11: return "Unformat";  case 0x12: return "GetEntSpace";
    case 0x14: return "ChangeThreadPriority";
    case 0x15: return "GetSlotMax";
    case 0xfe: return "Init";
    }
    return "?";
}

int rt_mc_rpc(uint32_t sid, uint32_t fno, uint8_t *send, uint32_t ssize,
              uint8_t *recv, uint32_t rsize)
{
    int32_t r = 0;
    char name[1024];
    /* the name-request fields */
    uint32_t nport = get32(send, 0), nslot = get32(send, 4);
    uint32_t nflags = get32(send, 8), nmax = get32(send, 12);
    uint32_t ntable = get32(send, 16);
    if (ssize >= 1044) {
        memcpy(name, send + 20, 1023);
        name[1023] = 0;
    } else {
        name[0] = 0;
    }
    /* the descriptor fields */
    uint32_t dfd = get32(send, 0), dport = get32(send, 4), dslot = get32(send, 8);
    uint32_t dsize = get32(send, 12), doff = get32(send, 16);
    uint32_t dorigin = get32(send, 20), dbuf = get32(send, 24);
    uint32_t dparam = get32(send, 28);
    McCard *c;
    McFd *d = NULL;
    uint64_t t0 = rt_io_begin();

    switch (fno) {
    case 0xfe:
        /* init: result, MCSERV and MCMAN versions (libmc wants >= 0x20a
         * and >= 0x20e) */
        put32(recv, rsize, 0, 0);
        put32(recv, rsize, 4, 0x20e);
        put32(recv, rsize, 8, 0x20e);
        return 0;
    case 0x01:
        r = mc_getinfo(dport, dslot, dparam);
        break;
    case 0x02:
        c = card_of(nport, nslot);
        r = c ? mc_open(c, nport, name, nflags) : MC_NOCARD;
        break;
    case 0x03:
        d = get_fd(dfd);
        if (d) close_fd(d);
        r = d ? MC_OK : MC_NOENTRY;
        break;
    case 0x04:
        d = get_fd(dfd);
        r = d ? mc_seek(d, (int32_t)doff, dorigin) : MC_NOENTRY;
        break;
    case 0x05:
        d = get_fd(dfd);
        r = d ? mc_read(d, dbuf, dsize, dparam) : MC_NOENTRY;
        break;
    case 0x06: {
        /* origin bytes from data[] (all of a write of <= 16 bytes, else the
         * unaligned head), then size bytes from the EE buffer */
        d = get_fd(dfd);
        if (!d) {
            r = MC_NOENTRY;
            break;
        }
        uint32_t head = dorigin > 16 ? 16 : dorigin, len = head + dsize;
        uint8_t *tmp = malloc(len ? len : 1);
        if (!tmp)
            rt_fatal("memcard: out of memory\n");
        memcpy(tmp, send + 32, head);
        if (dsize)
            rt_rdmem(tmp + head, ee_addr(dbuf), dsize);
        r = mc_write(d, tmp, len);
        free(tmp);
        break;
    }
    case 0x0a:
        d = get_fd(dfd);
        r = d ? (rt_fs_flush(d->f), MC_OK) : MC_NOENTRY;
        break;
    case 0x0c: {        /* ChDir: the new current directory goes to the EE
                         * table address, the end function copies it */
        char mp[1024], hp[1100];
        c = card_of(nport, nslot);
        if (!c) { r = MC_NOCARD; break; }
        if (!card_formatted(c)) { r = MC_NOFORMAT; break; }
        if (mc_resolve(c, name, mp, sizeof mp) < 0) { r = MC_NOENTRY; break; }
        host_path(c, mp, hp, sizeof hp);
        if (!is_dir(hp)) { r = MC_NOENTRY; break; }
        snprintf(c->cwd, sizeof c->cwd, "%s", mp);
        if (ntable)
            rt_wrmem(ee_addr(ntable), c->cwd, (uint32_t)strlen(c->cwd) + 1);
        r = MC_OK;
        break;
    }
    case 0x0d:
        c = card_of(nport, nslot);
        r = c ? mc_getdir(c, name, nflags, (int32_t)nmax, ntable) : MC_NOCARD;
        break;
    case 0x0e:
        c = card_of(nport, nslot);
        r = c ? mc_setinfo(c, name, nflags, ntable) : MC_NOCARD;
        break;
    case 0x0f:
        c = card_of(nport, nslot);
        r = c ? mc_delete(c, name) : MC_NOCARD;
        break;
    case 0x10: case 0x11:
        c = card_of(dport, dslot);
        r = c ? mc_format(c, fno == 0x11) : MC_NOCARD;
        break;
    case 0x12: {        /* free entries left in the directory's clusters */
        char mp[1024], hp[1100];
        c = card_of(nport, nslot);
        if (!c) { r = MC_NOCARD; break; }
        if (!card_formatted(c)) { r = MC_NOFORMAT; break; }
        if (mc_resolve(c, name, mp, sizeof mp) < 0) { r = MC_NOENTRY; break; }
        host_path(c, mp, hp, sizeof hp);
        if (!is_dir(hp)) { r = MC_NOENTRY; break; }
        static char names[MC_MAX_LIST][MC_NAME_MAX + 1];
        r = (list_dir(hp, names, MC_MAX_LIST) + 2) & 1;
        break;
    }
    case 0x14:
        r = MC_OK;
        break;
    case 0x15:
        r = 1;
        break;
    default:
        rt_unimpl(sid ^ (fno << 12), "MCSERV fno %x (zero reply)\n", fno);
        r = 0;
        break;
    }
    if (fno == 0x02 || fno == 0x0c || fno == 0x0d || fno == 0x0e ||
        fno == 0x0f || fno == 0x12)
        rt_trace(RT_T_FILE, "MC %s(port %u, \"%s\", flags %x) -> %d\n",
                 fno_name(fno), nport, name, nflags, r);
    else
        rt_trace(RT_T_FILE, "MC %s(fd/port %u/%u, size %u) -> %d\n",
                 fno_name(fno), dfd, dport, dsize, r);
    /* anything but GetInfo, Close, Seek, Read, ChDir, GetDir,
     * GetEntSpace, ChangeThreadPriority and GetSlotMax may have changed
     * the card */
    if (fno != 0x01 && fno != 0x03 && fno != 0x04 && fno != 0x05 &&
        fno != 0x0c && fno != 0x0d && fno != 0x12 && fno != 0x14 &&
        fno != 0x15)
        cards[0].cached = cards[1].cached = 0;
    rt_io_end(RT_IO_MC, t0, (fno == 0x05 || fno == 0x06) && r > 0 ?
              (uint32_t)r : 0, "mc %s %s", fno_name(fno),
              name[0] ? name : d ? d->host : "");
    put32(recv, rsize, 0, (uint32_t)r);
    return 0;
}

/* dir: the host directory of the card in slot 1, NULL for no card */
void rt_mc_init(const char *dir)
{
    memset(cards, 0, sizeof cards);
    for (int i = 0; i < MC_MAX_FDS; i++)
        if (fds[i].used)
            close_fd(&fds[i]);
    snprintf(cards[0].cwd, sizeof cards[0].cwd, "/");
    snprintf(cards[1].cwd, sizeof cards[1].cwd, "/");
    if (!dir)
        return;
    snprintf(cards[0].root, sizeof cards[0].root, "%s", dir);
    size_t n = strlen(cards[0].root);
    while (n > 1 && cards[0].root[n - 1] == '/')
        cards[0].root[--n] = 0;
    if (rt_fs_mkdirs(cards[0].root) < 0) {
        rt_log("memcard: cannot create %s: slot 1 stays empty\n",
               cards[0].root);
        return;
    }
    cards[0].present = 1;
    rt_log("memcard: slot 1 = %s (%s, %u free clusters)\n", cards[0].root,
           card_formatted(&cards[0]) ? "formatted" : "unformatted",
           free_clusters(&cards[0]));
}
