/*
 * Prepared textures (docs/ygo/gs.md, "Prepared textures").
 *
 * The game sends its textures to VRAM again every frame (Area 1: ~1.2 MB
 * a vsync, of ~2 MB that differ), and the model writes each one pixel by
 * pixel through the swizzle. A texture pack holds, for each transfer seen
 * on PC, the 256-byte blocks it leaves in VRAM, keyed by the hash of its
 * bytes (the transfer key, gs_mem.c tk_*): a host->local transfer that
 * comes whole, from 0, 0, whose key is in the pack, is a copy of whole
 * blocks to BP + their offsets instead. Every GS address is BP * 256 plus
 * an offset that depends only on (PSM, BW, x, y), so the blocks are the
 * same at any BP; only formats whose transfers write whole blocks are
 * kept (not 24-bit or T8H/T4HL/T4HH, which leave bytes alone), and the
 * capture checks that each block was written in full.
 *
 * Capture (gs_texpack_capture, ygo_pc --tex-capture): each such transfer
 * not seen yet in the run is appended to a file as it lands in VRAM:
 *   "YTC1", u64 key, u16 psm, bw, w, h, u32 nblk,
 *   nblk u16 block offsets (from BP; padded to 4 bytes), nblk * 256 bytes.
 * tools/ygo_texpack.py merges captures into a pack:
 *   "YTP1", u32 n, u32 0, u32 0,
 *   n entries: u64 key, u16 psm, bw, w, h, u32 nblk, u32 offsets, u32 data,
 *              u32 0 (offsets and data: from the file's start, 4-aligned),
 *   then the offsets and blocks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "../ps2rt/qcpy.h"

typedef struct TpEntry {
    u32 key_lo, key_hi;
    u16 psm, bw, w, h;
    u32 nblk, offs, data, run;      /* run: set at load, 1 if the blocks
                                     * are one run (sorted, see tp_sort) */
} TpEntry;

static u8 *tp_buf;                  /* the pack, whole */

/* a hit's one run of blocks: copied here, or by the platform's hook (the
 * 3DS: the GPU's DMA, gs_tp_copy_hook) */
void (*gs_tp_copy_hook)(u8 *dst, const u8 *src, u32 n);
static void gs_tp_copy(u8 *dst, const u8 *src, u32 n)
{
    if (gs_tp_copy_hook)
        gs_tp_copy_hook(dst, src, n);
    else
        qcpy(dst, src, n);
}
static size_t tp_size;
static const TpEntry *tp_ent;
static u32 tp_n;
static u32 *tp_tab, tp_mask;        /* open addressing: entry + 1, 0 empty */
static int tp_check;                /* also write by pixels and compare */
static const TpEntry *chk_e;        /* check: the hit to compare after */
gs_texpack_stats gs_tp_stats;

static FILE *cap_f;
static u64 *cap_seen;
static u32 cap_n, cap_cap;
static u16 *cap_cnt;                /* bits written per block */

int gs_texpack_on;

/* an entry's blocks put in the order of their GS blocks, data with them:
 * the same bytes to the same blocks, but the pack's textures each cover
 * one run of blocks, so a hit is one copy. 0 if they are not one run. */
static int tp_sort(TpEntry *e)
{
    u16 *bo = (u16 *)(void *)(tp_buf + e->offs);
    u8 *d = tp_buf + e->data, *tmp;
    u32 n = e->nblk, i, lo = 0xffff, hi = 0;
    u32 *at;
    if (!n)
        return 0;
    for (i = 0; i < n; i++) {
        lo = bo[i] < lo ? bo[i] : lo;
        hi = bo[i] > hi ? bo[i] : hi;
    }
    if (hi - lo + 1u != n)
        return 0;
    at = (u32 *)malloc(n * sizeof *at);
    if (!at)
        return 0;
    for (i = 0; i < n; i++)
        at[i] = ~0u;
    for (i = 0; i < n; i++) {
        if (at[bo[i] - lo] != ~0u) {        /* a block twice */
            free(at);
            return 0;
        }
        at[bo[i] - lo] = i;
    }
    tmp = (u8 *)malloc((size_t)n * 256u);
    if (!tmp) {
        free(at);
        return 0;
    }
    for (i = 0; i < n; i++)
        memcpy(tmp + i * 256u, d + at[i] * 256u, 256);
    memcpy(d, tmp, (size_t)n * 256u);
    for (i = 0; i < n; i++)
        bo[i] = (u16)(lo + i);
    free(tmp);
    free(at);
    return 1;
}

static u32 tp_slot(u64 key)
{
    u64 h = key * 0x9e3779b97f4a7c15ull;
    return (u32)(h >> 32);
}

int gs_texpack_load(const char *path, int check)
{
    FILE *f = fopen(path, "rb");
    long sz;
    u32 i, cap;
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 16 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -2;
    }
    tp_buf = (u8 *)malloc((size_t)sz);
    if (!tp_buf) {
        fclose(f);
        return -3;
    }
    if (fread(tp_buf, 1, (size_t)sz, f) != (size_t)sz ||
        memcmp(tp_buf, "YTP1", 4) != 0) {
        fclose(f);
        free(tp_buf);
        tp_buf = NULL;
        return -4;
    }
    fclose(f);
    tp_size = (size_t)sz;
    memcpy(&tp_n, tp_buf + 4, 4);
    if (16u + (u64)tp_n * sizeof(TpEntry) > tp_size) {
        free(tp_buf);
        tp_buf = NULL;
        return -5;
    }
    tp_ent = (const TpEntry *)(const void *)(tp_buf + 16);
    for (cap = 16; cap < tp_n * 2u; cap <<= 1)
        ;
    tp_tab = (u32 *)calloc(cap, sizeof *tp_tab);
    if (!tp_tab) {
        free(tp_buf);
        tp_buf = NULL;
        return -3;
    }
    tp_mask = cap - 1;
    for (i = 0; i < tp_n; i++) {
        const TpEntry *e = &tp_ent[i];
        u64 key = (u64)e->key_hi << 32 | e->key_lo;
        u32 s;
        if ((u64)e->offs + e->nblk * 2u > tp_size ||
            (u64)e->data + (u64)e->nblk * 256u > tp_size || (e->data & 3))
            continue;
        ((TpEntry *)(void *)e)->run = (u32)tp_sort((TpEntry *)(void *)e);
        for (s = tp_slot(key) & tp_mask; tp_tab[s]; s = (s + 1) & tp_mask)
            ;
        tp_tab[s] = i + 1;
    }
    tp_check = check;
    gs_texpack_on = 1;
    gs_tp_stats.entries = tp_n;
    gs_tp_stats.bytes = tp_size;
    return (int)tp_n;
}

static const TpEntry *tp_find(u64 key)
{
    u32 s, i;
    for (s = tp_slot(key) & tp_mask; (i = tp_tab[s]) != 0; s = (s + 1) & tp_mask) {
        const TpEntry *e = &tp_ent[i - 1];
        if (e->key_lo == (u32)key && e->key_hi == (u32)(key >> 32))
            return e;
    }
    return NULL;
}

/* ---- transfers learnt while running (gs_texlearn) ---- */

/* the blocks of a whole transfer from 0, 0 (offsets from BP), by its
 * shape: those of its rows 0..hb, hb its height rounded down to whole
 * blocks (the rows below are written by pixels: gs_texpack_blit's 2); n 0
 * if its width is not whole blocks or a block comes twice */
#define SHAPES 64
typedef struct Shape {
    int psm;
    u32 bw, w, h, n, hb;
    int run;                        /* the blocks are one run, in order */
    u16 *off;
} Shape;
static Shape shapes[SHAPES];
static u32 nshapes;

static const Shape *shape_get(const GSTransfer *t)
{
    static u8 seen[GS_BLOCKS / 8];
    Shape *s;
    u32 i, n = 0, cw, ch, sh, x, y, twice = 0, hb;
    for (i = 0; i < nshapes; i++)
        if (shapes[i].psm == t->psm && shapes[i].bw == t->bw && shapes[i].w == t->w &&
            shapes[i].h == t->h)
            return &shapes[i];
    if (nshapes == SHAPES)
        return NULL;
    s = &shapes[nshapes];
    s->psm = t->psm; s->bw = t->bw; s->w = t->w; s->h = t->h; s->n = 0;
    gs_blk_geom(t->psm, &cw, &ch, &sh);
    hb = t->h & ~(ch - 1);
    s->hb = hb;
    if (!(t->w & (cw - 1)) && hb && t->w <= 2048 && t->h <= 2048 &&
        (u64)(t->w / cw) * (hb / ch) <= GS_BLOCKS) {
        n = (t->w / cw) * (hb / ch);
        s->off = (u16 *)malloc(n * sizeof *s->off);
        if (!s->off)
            return NULL;
        memset(seen, 0, sizeof seen);
        i = 0;
        for (y = 0; y < hb; y += ch)
            for (x = 0; x < t->w; x += cw) {
                u32 b = (gs_mem_addr(t->psm, 0, t->bw, (int)x, (int)y) >> sh) &
                        (GS_BLOCKS - 1);
                twice |= seen[b >> 3] >> (b & 7) & 1u;
                seen[b >> 3] |= (u8)(1u << (b & 7));
                s->off[i++] = (u16)b;
            }
        if (!twice) {
            /* in the blocks' order: one copy where they are one run */
            u32 k = 0;
            for (i = 0; i < GS_BLOCKS; i++)
                if (seen[i >> 3] >> (i & 7) & 1)
                    s->off[k++] = (u16)i;
            s->run = s->off[n - 1] - s->off[0] + 1u == n;
            s->n = n;
        }
    }
    nshapes++;
    return s;
}

typedef struct Learnt {
    u64 key;
    const Shape *s;
    u8 *data;
    u32 used;
    struct Learnt *next;            /* in its bucket */
} Learnt;
#define LBUCKETS 1024
#define LSEEN 4096
static Learnt *lt[LBUCKETS];
static size_t lt_budget, lt_bytes;
static u32 lt_tick, lt_seen[LSEEN]; /* keys seen once (their low words) */

void gs_texlearn(size_t bytes)
{
    lt_budget = bytes;
    if (bytes)
        gs_texpack_on = 1;
}

static Learnt *lt_find(u64 key)
{
    Learnt *e;
    for (e = lt[(u32)(key >> 32) % LBUCKETS]; e; e = e->next)
        if (e->key == key)
            return e;
    return NULL;
}

/* the least recently used one out; 0 if it is in use (within the last
 * LIVE prepared transfers: some frames): the scene's textures are more
 * than the budget, and learning would only copy them round and round */
#define LIVE 4096
static int lt_evict(void)
{
    Learnt **pv = NULL, **p, *v;
    u32 i;
    for (i = 0; i < LBUCKETS; i++)
        for (p = &lt[i]; *p; p = &(*p)->next)
            if (!pv || lt_tick - (*p)->used > lt_tick - (*pv)->used)
                pv = p;
    if (!pv || lt_tick - (*pv)->used < LIVE)
        return 0;
    v = *pv;
    for (i = 0; gs_lazy_n && i < GS_BLOCKS; i++)
        if (gs_lazy[i] >= v->data && gs_lazy[i] < v->data + v->s->n * 256u)
            gs_lazy_put(i);
    lt_bytes -= v->s->n * 256u;
    *pv = v->next;
    free(v->data);
    free(v);
    return 1;
}

/* why a transfer written by pixels was not learnt */
enum { LT_FIRST, LT_SHAPE, LT_BIG, LT_FULL, LT_PSM, LT_MEM };
static void lt_refuse(const GSTransfer *t, int why)
{
    gs_tp_stats.refused[why]++;
    if ((u64)t->w * t->h * (u32)gs_psm_bits(t->psm) >= 64u * 1024u * 8u) {
        gs_tp_stats.ref_psm = (u32)t->psm; gs_tp_stats.ref_bw = t->bw;
        gs_tp_stats.ref_w = t->w; gs_tp_stats.ref_h = t->h; gs_tp_stats.ref_why = (u32)why;
#ifndef __3DS__
        if (getenv("YGO_LEARNLOG"))
            fprintf(stderr, "LT refuse %d psm %d bw %u %ux%u bp %u\n", why, t->psm, t->bw, t->w, t->h, t->bp);
#endif
    }
}

/* a transfer just written to VRAM pixel by pixel */
static void lt_learn(const GSTransfer *t, u64 key)
{
    u32 *sn = &lt_seen[(u32)(key ^ key >> 32) % LSEEN], i;
    const Shape *s;
    Learnt *e;
    if (!lt_budget)
        return;
    lt_tick++;
    if (*sn != (u32)key) {
        *sn = (u32)key;
        lt_refuse(t, LT_FIRST);
        return;
    }
    s = shape_get(t);
    if (!s || !s->n) {
        lt_refuse(t, LT_SHAPE);
        return;
    }
    if (s->n * 256u > lt_budget / 4u) {
        lt_refuse(t, LT_BIG);
        return;
    }
    if (lt_find(key))
        return;
    while (lt_bytes + s->n * 256u > lt_budget)
        if (!lt_evict()) {
            lt_refuse(t, LT_FULL);
            return;
        }
    e = (Learnt *)malloc(sizeof *e);
    if (!e) {
        lt_refuse(t, LT_MEM);
        return;
    }
    e->data = (u8 *)malloc(s->n * 256u);
    if (!e->data) {
        free(e);
        lt_refuse(t, LT_MEM);
        return;
    }
    for (i = 0; i < s->n; i++)
        qcpy(e->data + i * 256u,
             gs_mem.b + ((t->bp + s->off[i]) & (GS_BLOCKS - 1)) * 256u, 256);
    e->key = key;
    e->s = s;
    e->used = lt_tick;
    i = (u32)(key >> 32) % LBUCKETS;
    e->next = lt[i];
    lt[i] = e;
    lt_bytes += s->n * 256u;
    gs_tp_stats.learnt++;
    gs_tp_stats.learnt_bytes = lt_bytes;
}

/* ---- prepared transfers, from the pack or learnt ---- */

typedef struct Prep {
    const u16 *off;
    const u8 *d;
    u32 n, hb;
    int run;
} Prep;

static int prep_get(const GSTransfer *t, u64 key, Prep *p)
{
    const TpEntry *e = tp_buf ? tp_find(key) : NULL;
    Learnt *l;
    if (e && e->psm == (u32)t->psm && e->bw == t->bw && e->w == t->w && e->h == t->h) {
        if (tp_check)
            chk_e = e;
        p->off = (const u16 *)(const void *)(tp_buf + e->offs);
        p->d = tp_buf + e->data;
        p->n = e->nblk;
        p->run = (int)e->run;
        p->hb = t->h;
        return 1;
    }
    l = lt_budget ? lt_find(key) : NULL;
    if (l && l->s->psm == t->psm && l->s->bw == t->bw && l->s->w == t->w &&
        l->s->h == t->h) {
        l->used = ++lt_tick;
        p->off = l->s->off;
        p->d = l->data;
        p->n = l->s->n;
        p->run = l->s->run;
        p->hb = l->s->hb;
        gs_tp_stats.learnt_hits++;
        return 1;
    }
    return 0;
}

u32 gs_tp_tail_y;

int gs_texpack_blit(const GSTransfer *t, u64 key)
{
    Prep p;
    u32 i, bp = t->bp;
    chk_e = NULL;
    if (!prep_get(t, key, &p)) {
        gs_tp_stats.misses++;
        return 0;
    }
    gs_tp_stats.hits++;
    if (tp_check)
        /* written by pixels all the same; compared in gs_texpack_record */
        return 0;
    if (gs_lazy_on && gs_hw_on) {
        u32 noted = 0;
        for (i = 0; i < p.n; i++) {
            u32 b = (bp + p.off[i]) & (GS_BLOCKS - 1);
            noted += !gs_lazy[b];
            gs_lazy[b] = p.d + i * 256u;
            gs_blk_touch(b);
        }
        gs_lazy_n += noted;
        gs_tp_stats.lazy_blocks += p.n;
    } else if (p.run && ((bp + p.off[0]) & (GS_BLOCKS - 1)) + p.n <= GS_BLOCKS) {
        u32 b0 = (bp + p.off[0]) & (GS_BLOCKS - 1);
        gs_tp_copy(gs_mem.b + b0 * 256u, p.d, p.n * 256u);
        for (i = 0; i < p.n; i++)
            gs_blk_touch(b0 + i);
    } else {
        for (i = 0; i < p.n; i++) {
            u32 b = (bp + p.off[i]) & (GS_BLOCKS - 1);
            qcpy(gs_mem.b + b * 256u, p.d + i * 256u, 256);
            gs_blk_touch(b);
        }
    }
    gs_tp_stats.hit_bytes += (u64)p.n * 256u;
    if (p.hb < t->h) {
        gs_tp_tail_y = p.hb;
        return 2;
    }
    return 1;
}

int gs_texpack_unchanged(const GSTransfer *t, u64 key, u32 g)
{
    Prep p;
    u32 i, bp = t->bp;
    if (tp_check || !prep_get(t, key, &p) || p.hb < t->h)
        return 0;
    for (i = 0; i < p.n; i++) {
        u32 b = (bp + p.off[i]) & (GS_BLOCKS - 1);
        if (gs_blk_gen[b] > g || gs_page_cgen[b >> 5] > g)
            return 0;
    }
    gs_tp_stats.hits++;
    gs_tp_stats.skips++;
    gs_tp_stats.skip_bytes += (u64)p.n * 256u;
    return 1;
}

int gs_texpack_capture(const char *path)
{
    cap_f = fopen(path, "ab");
    if (!cap_f)
        return -1;
    cap_cnt = (u16 *)calloc(GS_BLOCKS, sizeof *cap_cnt);
    if (!cap_cnt) {
        fclose(cap_f);
        cap_f = NULL;
        return -1;
    }
    gs_texpack_on = 1;
    return 0;
}

int gs_texpack_psm_ok(int psm)
{
    return psm == GS_PSMCT32 || psm == GS_PSMCT16 || psm == GS_PSMCT16S ||
           psm == GS_PSMT8 || psm == GS_PSMT4;
}

void gs_texpack_record(const GSTransfer *t, u64 key)
{
    static u16 order[GS_BLOCKS];
    u32 i, n = 0, x, y, bits, sh;
    u32 hdr[6];
    if (chk_e) {
        const u16 *bo = (const u16 *)(const void *)(tp_buf + chk_e->offs);
        for (i = 0; i < chk_e->nblk; i++)
            if (memcmp(gs_mem.b + ((t->bp + bo[i]) & (GS_BLOCKS - 1)) * 256u,
                       tp_buf + chk_e->data + i * 256u, 256) != 0) {
                gs_tp_stats.check_fails++;
                break;
            }
        chk_e = NULL;
    }
    if (!gs_texpack_psm_ok(t->psm))
        return;
    if (!tp_check)
        lt_learn(t, key);
    if (!cap_f)
        return;
    for (i = 0; i < cap_n; i++)
        if (cap_seen[i] == key)
            return;
    bits = (u32)gs_psm_bits(t->psm);
    /* gs_mem_addr's units: words, halfwords, bytes, nibbles */
    sh = bits == 32 ? 6 : bits == 16 ? 7 : bits == 8 ? 8 : 9;
    for (y = 0; y < t->h; y++)
        for (x = 0; x < t->w; x++) {
            u32 b = (gs_mem_addr(t->psm, t->bp, t->bw, (int)x, (int)y) >> sh) &
                    (GS_BLOCKS - 1);
            if (!cap_cnt[b])
                order[n++] = (u16)((b - t->bp) & (GS_BLOCKS - 1));
            cap_cnt[b] = (u16)(cap_cnt[b] + bits);
        }
    for (i = 0; i < n; i++) {
        u32 b = (t->bp + order[i]) & (GS_BLOCKS - 1);
        if (cap_cnt[b] != 2048)
            break;
    }
    if (i == n) {
        hdr[0] = 0x31435459u;               /* "YTC1" */
        hdr[1] = (u32)key;
        hdr[2] = (u32)(key >> 32);
        hdr[3] = (u32)t->psm | t->bw << 16;
        hdr[4] = t->w | t->h << 16;
        hdr[5] = n;
        fwrite(hdr, 4, 6, cap_f);
        fwrite(order, 2, n, cap_f);
        if (n & 1) {
            u16 z = 0;
            fwrite(&z, 2, 1, cap_f);
        }
        for (i = 0; i < n; i++)
            fwrite(gs_mem.b + ((t->bp + order[i]) & (GS_BLOCKS - 1)) * 256u,
                   1, 256, cap_f);
        gs_tp_stats.captured++;
    } else {
        gs_tp_stats.capture_partial++;
    }
    for (i = 0; i < n; i++)
        cap_cnt[(t->bp + order[i]) & (GS_BLOCKS - 1)] = 0;
    if (cap_n == cap_cap) {
        u32 c = cap_cap ? cap_cap * 2 : 256;
        u64 *p = (u64 *)realloc(cap_seen, c * sizeof *p);
        if (!p)
            return;
        cap_seen = p;
        cap_cap = c;
    }
    cap_seen[cap_n++] = key;
}

void gs_texpack_close(void)
{
    if (cap_f) {
        fclose(cap_f);
        cap_f = NULL;
    }
}
