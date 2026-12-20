/* gs_hw.c -- the hardware back end's front end: GS state, vertices,
 * textures, render-target tracking and the display, for a GPU back end
 * (gs_hw.h). Portable C99; the PICA200 back end is
 * platform/3ds-ygo/gs_pica.c, the unit tests' mock is in gs/tests. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "gs_hw.h"

int gs_hw_on;
static const GSHwBackend *be;
static GSHwStats st;
static gs_hw_log_fn logfn;
static u32 tex_budget = 8u << 20;
static float min_size = 1.0f;   /* lines and points, GS pixels (gs_hw_set_min_size) */

static void logf_(const char *msg, u32 a, u32 b, u32 c)
{
    char line[160];
    if (!logfn) return;
    snprintf(line, sizeof line, msg, (unsigned)a, (unsigned)b, (unsigned)c);
    logfn(line);
}

/* ---- render targets and depth buffers ---- */

typedef struct Target {
    u32 bp, bw;          /* bp in 256-byte blocks */
    int psm, isz;
    void *h;
    int maxy;            /* rows in use (from the scissor) - 1 */
    int dirty;           /* the GPU drew: local memory is stale (2: and the
                          * back end's copy, target_texture, is current) */
    int up, ux0, uy0, ux1, uy1;   /* a pending upload from local memory */
} Target;

#define NTG 8
static Target tg[NTG];
static int ntg;

static int page_h(int psm)
{
    switch (psm) {
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 64;
    case GS_PSMT8: return 64;
    case GS_PSMT4: return 128;
    default: return 32;
    }
}

static int page_w(int psm) { return psm == GS_PSMT8 || psm == GS_PSMT4 ? 128 : 64; }

/* the pages [*p0, *p1) a rectangle of a buffer spans (rows of pages are
 * contiguous in between: an over-estimate for narrow rectangles) */
static void span(u32 bp, u32 bw, int psm, int x0, int y0, int x1, int y1, u32 *p0, u32 *p1)
{
    u32 stride = (psm == GS_PSMT8 || psm == GS_PSMT4) ? bw >> 1 : bw;
    int ph = page_h(psm), pw = page_w(psm);
    if (!stride) stride = 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    *p0 = (bp >> 5) + (u32)(y0 / ph) * stride + (u32)(x0 / pw);
    *p1 = (bp >> 5) + (u32)(y1 / ph) * stride + (u32)(x1 / pw) + 1 + ((bp & 31) != 0);
}

static void tg_span(const Target *t, u32 *p0, u32 *p1)
{
    span(t->bp, t->bw, t->psm, 0, 0, (int)t->bw * 64 - 1, t->maxy, p0, p1);
}

static u32 rgba_from_mem(const Target *t, int x, int y)
{
    u32 v = gs_mem_read(t->psm == GS_PSMCT24 ? GS_PSMCT32 : t->psm, t->bp, t->bw, x, y), a;
    switch (t->psm) {
    case GS_PSMCT16: case GS_PSMCT16S:
        v = ((v & 0x1f) << 3) | (((v >> 5) & 0x1f) << 11) | (((v >> 10) & 0x1f) << 19) |
            ((v & 0x8000) ? 0x80000000u : 0);
        break;
    case GS_PSMCT24: v = (v & 0xffffff) | 0x80000000u; break;
    default: break;
    }
    a = (v >> 24) * 2;
    return (v & 0xffffff) | (a > 255 ? 255u : a) << 24;
}

/* an open batch is closed before any other back-end call (gs_hw.h) */
static void batch_close(void);

static void do_upload(Target *t)
{
    int w = t->ux1 - t->ux0 + 1, h = t->uy1 - t->uy0 + 1, x, y;
    u32 *buf;
    t->up = 0;
    if (w <= 0 || h <= 0 || !t->h || t->isz) return;
    buf = (u32 *)malloc((size_t)w * h * 4);
    if (!buf) return;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            buf[y * w + x] = rgba_from_mem(t, t->ux0 + x, t->uy0 + y);
    batch_close();
    be->upload(t->h, t->ux0, t->uy0, w, h, buf);
    free(buf);
    st.uploads++;
}

static void do_download(Target *t)
{
    int w = (int)t->bw * 64, h = t->maxy + 1, x, y;
    u32 *buf;
    t->dirty = 0;
    if (t->isz || !t->h || w <= 0) return;
    buf = (u32 *)malloc((size_t)w * h * 4);
    if (!buf) return;
    batch_close();
    if (be->download(t->h, 0, 0, w, h, buf)) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                u32 v = buf[y * w + x], a = ((v >> 24) + 1) >> 1;
                v = (v & 0xffffff) | a << 24;
                if (t->psm == GS_PSMCT16 || t->psm == GS_PSMCT16S)
                    v = ((v >> 3) & 0x1f) | ((v >> 11) & 0x1f) << 5 | ((v >> 19) & 0x1f) << 10 |
                        (a >= 0x80 ? 0x8000u : 0);
                gs_mem_write(t->psm, t->bp, t->bw, x, y, v);
            }
        st.downloads++;
    }
    free(buf);
}

static Target *target(u32 bp, u32 bw, int psm, int isz, int maxy)
{
    int i;
    Target *t;
    for (i = 0; i < ntg; i++) {
        t = &tg[i];
        if (t->bp == bp && t->bw == bw && t->psm == psm && t->isz == isz) {
            if (maxy > t->maxy) t->maxy = maxy;
            return t;
        }
    }
    if (ntg == NTG) return NULL;
    t = &tg[ntg];
    memset(t, 0, sizeof *t);
    t->bp = bp; t->bw = bw; t->psm = psm; t->isz = isz; t->maxy = maxy;
    batch_close();
    t->h = isz ? be->depth_create(bp, bw, psm) : be->target_create(bp, bw, psm);
    if (!t->h) return NULL;
    ntg++;
    logf_(isz ? "gshw: depth buffer ZBP %#x FBW %u PSM %#x" : "gshw: render target FBP %#x FBW %u PSM %#x",
          bp, bw, (u32)psm);
    if (!isz) {
        /* local memory written before the GPU's first draw: copy it in */
        u32 p0, p1, p;
        tg_span(t, &p0, &p1);
        for (p = p0; p < p1; p++)
            if (gs_page_gen[p & (GS_PAGES - 1)]) {
                t->up = 1; t->ux0 = 0; t->uy0 = 0;
                t->ux1 = (int)bw * 64 - 1; t->uy1 = maxy;
                break;
            }
    }
    return t;
}

void gs_hw_vram_read(int why, u32 bp, u32 bw, int psm, int x0, int y0, int x1, int y1)
{
    static const char *const what[] = { "texture", "CLUT", "local->host", "local->local" };
    u32 a0, a1, b0, b1;
    int i;
    if (!be) return;
    span(bp, bw, psm, x0, y0, x1, y1, &a0, &a1);
    for (i = 0; i < ntg; i++) {
        Target *t = &tg[i];
        if (!t->dirty) continue;
        tg_span(t, &b0, &b1);
        if (a1 <= b0 || b1 <= a0) continue;
        switch (why) {
        case GSHW_RD_TEXTURE: st.rb_texture++; break;
        case GSHW_RD_CLUT: st.rb_clut++; break;
        case GSHW_RD_LOCAL_HOST: st.rb_local_host++; break;
        default: st.rb_local_local++; break;
        }
        if (logfn && st.downloads < 16) {
            char line[160];
            snprintf(line, sizeof line, "gshw: %s read (BP %#x PSM %#x) of %s %#x: %s",
                     what[why & 3], (unsigned)bp, (unsigned)psm,
                     t->isz ? "Z buffer" : "render target", (unsigned)t->bp,
                     t->isz ? "not downloadable" : "download");
            logfn(line);
        }
        do_download(t);
    }
}

void gs_hw_vram_write(int why, u32 bp, u32 bw, int psm, int x0, int y0, int x1, int y1)
{
    u32 a0, a1, b0, b1;
    int i;
    if (!be) return;
    span(bp, bw, psm, x0, y0, x1, y1, &a0, &a1);
    for (i = 0; i < ntg; i++) {
        Target *t = &tg[i];
        if (t->isz) continue;
        tg_span(t, &b0, &b1);
        if (a1 <= b0 || b1 <= a0) continue;
        if (why == GSHW_WR_HOST_LOCAL) st.wr_host_local++;
        else st.wr_local_local++;
        if (st.uploads < 16)
            logf_(why == GSHW_WR_HOST_LOCAL ? "gshw: host->local write (BP %#x) into render target %#x: upload%.0u"
                                            : "gshw: local->local write (BP %#x) into render target %#x: upload%.0u",
                  bp, t->bp, 0);
        /* the written pixels in the target's coordinates: whole target
         * unless it is the same buffer */
        if (bp == t->bp && bw == t->bw && psm == t->psm) {
            if (!t->up) { t->ux0 = x0; t->uy0 = y0; t->ux1 = x1; t->uy1 = y1; }
            else {
                if (x0 < t->ux0) t->ux0 = x0;
                if (y0 < t->uy0) t->uy0 = y0;
                if (x1 > t->ux1) t->ux1 = x1;
                if (y1 > t->uy1) t->uy1 = y1;
            }
            if (t->uy1 > t->maxy) t->uy1 = t->maxy;
            if (t->ux1 > (int)t->bw * 64 - 1) t->ux1 = (int)t->bw * 64 - 1;
        } else {
            t->ux0 = 0; t->uy0 = 0; t->ux1 = (int)t->bw * 64 - 1; t->uy1 = t->maxy;
        }
        /* GPU content outside the rectangle is kept: bring it back first */
        if (t->dirty) do_download(t);
        t->up = 1;
    }
}

/* ---- textures ---- */

typedef struct HwTex {
    u32 bp, bw;
    u32 stamp;           /* a gs_gen value: valid at bp while no page of it
                          * has a newer generation */
    int psm, tw, th;
    u64 pal;             /* palette / TEXA hash */
    void *h;
    u32 bytes;
    u64 used;
    /* the VRAM blocks they were decoded from (tex_blocks), so the same
     * contents found again elsewhere or later (a game that streams its
     * textures through one VRAM area every frame) reuse the entry */
    u64 chash;           /* content_hash() of copy */
    u64 tkey;            /* gs_trx_key of the transfer it was decoded
                          * from (or found again by), 0 if none */
    u8 *copy;            /* nblocks * BLOCK_BYTES, NULL if none */
    u32 nblocks;
    u32 id;              /* no other texture's, before or after it */
} HwTex;

#define NHT 192
static HwTex ht[NHT];
/* what the lookups scan instead of the entries (a 16 KB L1 would hold
 * little else afterwards): a mix of bp, bw, psm, tw, th, 0 for no entry,
 * and one of tkey */
static u32 ht_sig[NHT], ht_tsig[NHT];
static inline u32 tex_sig(u32 bp, u32 bw, int psm, int tw, int th)
{
    return bp << 17 | bw << 12 | (u32)tw << 8 | (u32)th << 4 | (((u32)psm ^ (u32)psm >> 4) & 7u) << 1 | 1u;
}
static inline u32 key_sig(u64 k) { return (u32)k ^ (u32)(k >> 32); }
static u64 ht_tick;
static u32 ht_bytes;

/* Where textures were found, several places for one if need be: the game
 * has the same picture in VRAM more than once, and an entry's own bp would
 * change with each use, compared byte by byte again every time. One look
 * here also stands for the scan. A place holds while the entry is the one
 * it was (id) and its blocks have not been written since the stamp. */
#define NPL 512
static struct { u32 bp, stamp, id, at; } pl[NPL];
static u32 ht_id;
static inline u32 pl_slot(u32 sig, u64 key)
{
    return (sig ^ (u32)key ^ (u32)(key >> 32)) * 2654435761u >> 23;
}
static void pl_put(u32 slot, u32 bp, const HwTex *e)
{
    pl[slot].bp = bp; pl[slot].stamp = e->stamp; pl[slot].id = e->id;
    pl[slot].at = (u32)(e - ht);
}
uint32_t (*gs_hw_tex_bytes)(int w, int h);
static u32 *scratch;
static size_t scratch_n;

static u32 pal[256];
static u64 pal_hash;
static u64 pal_key_tex, pal_key_texa, pal_key_gen;
static int pal_ok;

static u64 fnv(const u32 *p, int n, u64 h)
{
    int i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

static inline u32 exp16(u32 c, int ta0, int ta1, int aem)
{
    u32 r = (c & 0x1f) << 3, g = ((c >> 5) & 0x1f) << 3, b = ((c >> 10) & 0x1f) << 3, a;
    if (c & 0x8000) a = (u32)ta1;
    else a = (aem && !(c & 0x7fff)) ? 0 : (u32)ta0;
    return r | g << 8 | b << 16 | a << 24;
}

static int indexed(int psm)
{
    return psm == GS_PSMT8 || psm == GS_PSMT4 || psm == GS_PSMT8H ||
           psm == GS_PSMT4HL || psm == GS_PSMT4HH;
}

static int pal_made;             /* pal holds what pal_hash is of */

static void build_pal(u64 tex0)
{
    int psm = GS_BITS(tex0, 20, 6), cpsm = (int)GS_TEX0_CPSM(tex0), csa = GS_BITS(tex0, 56, 5);
    int eight = psm == GS_PSMT8 || psm == GS_PSMT8H, n = eight ? 256 : 16, i;
    int off = eight ? 0 : (cpsm == GS_PSMCT32 ? (csa & 15) : csa) * 16;
    int ta0 = (int)(gs.texa & 255), aem = (int)(gs.texa >> 15) & 1, ta1 = (int)((gs.texa >> 32) & 255);
    for (i = 0; i < n; i++) {
        if (cpsm == GS_PSMCT32 || cpsm == GS_PSMCT24) {
            int j = (off + i) & 255;
            pal[i] = gs.clut[j] | (u32)gs.clut[256 + j] << 16;
        } else {
            pal[i] = exp16(gs.clut[(off + i) & 511], ta0, ta1, aem);
        }
    }
    pal_hash = fnv(pal, n, 0xcbf29ce484222325ull);
    pal_made = 1;
}

/* pal_hash for TEX0, and pal (pal_made) unless the CLUT is a transfer's
 * 256 entries (gs.clut_key) whose hash is known: pal is then made only if
 * a texture is decoded with it */
#define NPH 256
static struct { u64 key, hash; } ph[NPH];
static void palette(u64 tex0)
{
    int psm = GS_BITS(tex0, 20, 6), cpsm = (int)GS_TEX0_CPSM(tex0);
    u32 i = (u32)gs.clut_key % NPH;
    int known = gs.clut_key && cpsm == GS_PSMCT32 && (psm == GS_PSMT8 || psm == GS_PSMT8H);
    if (known && ph[i].key == gs.clut_key) {
        pal_hash = ph[i].hash;
        pal_made = 0;
        return;
    }
    build_pal(tex0);
    if (known) {
        ph[i].key = gs.clut_key;
        ph[i].hash = pal_hash;
    }
}

#define BLOCK_BYTES 256u
#define NBLOCKS (GS_VRAM_SIZE / BLOCK_BYTES)
#define COPY_BUDGET (12u << 20)     /* all entries' block copies */
static u32 ht_copy_bytes;

static void tex_drop(HwTex *e)
{
    if (e->h) { batch_close(); be->tex_free(e->h); ht_bytes -= e->bytes; st.tex_evictions++; }
    if (e->copy) { free(e->copy); ht_copy_bytes -= e->nblocks * BLOCK_BYTES; }
    memset(e, 0, sizeof *e);
    ht_sig[e - ht] = ht_tsig[e - ht] = 0;
}

/* gs_tc_get out of memory: the least recently used texture with a copy of
 * its blocks goes (0: none left) */
static int tex_make_room(void)
{
    HwTex *v = NULL;
    for (int i = 0; i < NHT; i++)
        if (ht[i].copy && (!v || ht[i].used < v->used)) v = &ht[i];
    if (!v) return 0;
    tex_drop(v);
    return 1;
}

/* The 256-byte blocks a texture's level 0 reads, in a fixed order. Every
 * swizzle adds BP to an offset that depends on (PSM, BW, x, y) only
 * (gs_internal.h, gs_a32...gs_a4), so a texel at (x, y) is byte
 * (x, y)'s offset of block number BP + rel(block) for every BP: two
 * textures with the same PSM, BW, TW, TH whose blocks hold the same bytes
 * decode to the same texels, wherever they lie. Only the texture's own
 * blocks count, not the rest of its pages, which the game fills with
 * other textures (a 64x64 PSMT8 is 16 blocks; its two pages are 64). */
#define TEX_MAX_BLOCKS 4096         /* 1 MB: larger ones are not kept */
static u16 tb_rel[TEX_MAX_BLOCKS];
static u32 tb_n;
static int tb_psm = -1, tb_tw, tb_th;
static u32 tb_bw;

static u32 blk_rel(int psm, u32 bw, u32 x, u32 y)
{
    switch (psm) {
    case GS_PSMZ32: case GS_PSMZ24: return gs_a32(gs_tabz32, 0, bw, x, y) >> 6;
    case GS_PSMCT16: return gs_a16(gs_tab16, 0, bw, x, y) >> 7;
    case GS_PSMCT16S: return gs_a16(gs_tab16s, 0, bw, x, y) >> 7;
    case GS_PSMZ16: return gs_a16(gs_tabz16, 0, bw, x, y) >> 7;
    case GS_PSMZ16S: return gs_a16(gs_tabz16s, 0, bw, x, y) >> 7;
    case GS_PSMT8: return gs_a8(0, bw, x, y) >> 8;
    case GS_PSMT4: return gs_a4(0, bw, x, y) >> 9;
    default: return gs_a32(gs_tab32, 0, bw, x, y) >> 6;
    }
}

/* tb_rel[0..tb_n) for (psm, bw, 2^tw x 2^th); 0 if too many blocks */
static u32 tex_blocks(int psm, u32 bw, int tw, int th)
{
    int bwid, bhgt, w = 1 << tw, h = 1 << th, x, y;
    if (psm == tb_psm && bw == tb_bw && tw == tb_tw && th == tb_th) return tb_n;
    switch (psm) {
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: bwid = 16; bhgt = 8; break;
    case GS_PSMT8: bwid = 16; bhgt = 16; break;
    case GS_PSMT4: bwid = 32; bhgt = 16; break;
    default: bwid = 8; bhgt = 8; break;
    }
    tb_psm = psm; tb_bw = bw; tb_tw = tw; tb_th = th; tb_n = 0;
    if ((u32)((w + bwid - 1) / bwid) * (u32)((h + bhgt - 1) / bhgt) > TEX_MAX_BLOCKS) return 0;
    for (y = 0; y < h; y += bhgt)
        for (x = 0; x < w; x += bwid)
            tb_rel[tb_n++] = (u16)blk_rel(psm, bw, (u32)x, (u32)y);
    return tb_n;
}

static const u32 *blk_ptr(u32 bp, u32 i)
{
    u32 b = (bp + tb_rel[i]) & (NBLOCKS - 1);
    /* a block not copied into VRAM yet is read where it is */
    if (gs_lazy[b]) return (const u32 *)(const void *)gs_lazy[b];
    return gs_mem.w + (size_t)b * (BLOCK_BYTES / 4);
}

/* the newest write to the blocks of the texture (psm, bw, tw, th) at bp
 * (gs_blk_gen, and gs_page_cgen for writes that know only pages); ~0 if
 * it has too many blocks to say */
static u32 blocks_newest(u32 bp, int psm, u32 bw, int tw, int th)
{
    u32 n = tex_blocks(psm, bw, tw, th), i, newest = 0;
    if (!n) return ~0u;
    for (i = 0; i < n; i++) {
        u32 b = (bp + tb_rel[i]) & (NBLOCKS - 1), g = gs_blk_gen[b], c = gs_page_cgen[b >> 5];
        if (g < c) g = c;
        if (g > newest) newest = g;
    }
    return newest;
}

/* a quick hash of the blocks' contents at bp: two words of each block (in
 * different cache lines), so that it reads a quarter of the lines; a
 * match is confirmed by content_equal */
static u64 content_hash(u32 bp, u32 n)
{
    u32 a = 0x811c9dc5u, b = 0x9e3779b9u, i;
    for (i = 0; i < n; i++) {
        const u32 *p = blk_ptr(bp, i);
        a = (a ^ p[0]) * 0x01000193u;
        b = (b + p[33]) * 0x85ebca6bu;
        b ^= b >> 13;
    }
    return (u64)a << 32 | b;
}

/* (word compares, 8 at a time: the C library's memcmp is slow on the
 * 3DS's ARM11, and only equality matters) */
static int content_equal(const HwTex *e, u32 bp, u32 n)
{
    u32 i, j;
    if (e->nblocks != n) return 0;
    for (i = 0; i < n; i++) {
        const u32 *a = (const u32 *)(const void *)(e->copy + (size_t)i * BLOCK_BYTES);
        const u32 *b = blk_ptr(bp, i);
        for (j = 0; j < BLOCK_BYTES / 4; j += 8)
            if ((a[j] ^ b[j]) | (a[j + 1] ^ b[j + 1]) | (a[j + 2] ^ b[j + 2]) |
                (a[j + 3] ^ b[j + 3]) | (a[j + 4] ^ b[j + 4]) | (a[j + 5] ^ b[j + 5]) |
                (a[j + 6] ^ b[j + 6]) | (a[j + 7] ^ b[j + 7]))
                return 0;
    }
    return 1;
}

/* the texture path's clock (gs_hw_set_clock): lap() charges the time
 * since *t to part k */
static uint64_t (*tclk)(void);
static void lap(int k, uint64_t *t)
{
    uint64_t n;
    if (!tclk) return;
    n = tclk();
    st.tex_ticks[k] += n - *t;
    *t = n;
}

/* TEX0 is a render target itself (the battle scenes draw the last picture
 * over the new one): copied by the GPU. Through local memory each took
 * ~140 ms (run 28: a download, the pixels swizzled in, a decode). Only
 * what the target holds is there: its own buffer, the same width and
 * format, newer than local memory (dirty). */
static Target *tcopy_t;          /* what the back end's last copy is of */
static int tcopy_w, tcopy_h;
static void *tcopy_h_;

static void *target_texture(u32 bp, u32 bw, int psm, int w, int h)
{
    int i;
    if (!be->target_tex || psm != GS_PSMCT32) return NULL;
    for (i = 0; i < ntg; i++) {
        Target *t = &tg[i];
        if (t->isz || !t->dirty || !t->h || t->bp != bp || t->bw != bw || t->psm != psm) continue;
        if (t->up) { do_upload(t); t->dirty = 1; }
        if (tcopy_h_ && tcopy_t == t && t->dirty == 2 && tcopy_w == w && tcopy_h == h)
            return tcopy_h_;
        batch_close();
        tcopy_h_ = be->target_tex(t->h, w, h);
        tcopy_t = t; tcopy_w = w; tcopy_h = h;
        if (tcopy_h_) { st.target_copies++; t->dirty = 2; }
        return tcopy_h_;
    }
    return NULL;
}

/* the back-end texture for TEX0 (level 0), NULL when not decodable */
/* the back end's texture from raw's indices and pal, or (raw NULL) from
 * scratch */
static void *tex_make(const TexEntry *raw, int psm, int w, int h)
{
    if (raw)
        return be->tex_create_pal((const u8 *)raw->data, pal, psm == GS_PSMT8 ? 256 : 16, w, h);
    return be->tex_create(scratch, w, h);
}

static void *texture(u64 t0)
{
    int psm = GS_BITS(t0, 20, 6), tw = GS_BITS(t0, 26, 4), th = GS_BITS(t0, 30, 4);
    u32 bp = GS_TEX0_TBP(t0), bw = GS_TEX0_TBW(t0), n, k, kept;
    int w, h, i, ta0 = (int)(gs.texa & 255), aem = (int)(gs.texa >> 15) & 1;
    int ta1 = (int)((gs.texa >> 32) & 255), why;
    const TexEntry *raw;
    int pald;                   /* from the indices (tex_create_pal) */
    HwTex *e = NULL, *victim;
    u64 key, chash = 0, tkey = 0, tt = tclk ? tclk() : 0;
    u32 newest, nb = 0, bnewest = 0;
    int bchecked = 0;
    st.tex_lookups++;
    if (tw > 10) tw = 10;
    if (th > 10) th = 10;
    w = 1 << tw; h = 1 << th;
    {
        void *c = target_texture(bp, bw, psm, w, h);
        if (c) return c;
    }
    gs_hw_vram_read(GSHW_RD_TEXTURE, bp, bw, psm, 0, 0, w - 1, h - 1);
    newest = gs_rect_newest(bp, bw, psm, 0, w - 1, 0, h - 1);
    if (indexed(psm)) {
        u64 kt = t0 & ((0x3full << 20) | (0xbull << 51) | (0x1full << 56));
        if (!pal_ok || kt != pal_key_tex || gs.texa != pal_key_texa || gs.clut_gen != pal_key_gen) {
            palette(t0);
            pal_key_tex = kt; pal_key_texa = gs.texa; pal_key_gen = gs.clut_gen; pal_ok = 1;
        }
        key = pal_hash;
    } else if (psm == GS_PSMCT32 || psm == GS_PSMZ32) {
        key = 0;
    } else {
        key = gs.texa & 0xff000080ffull;
    }
    why = 0;    /* 0 new, 1 stale, 2 palette */
    const u32 sig = tex_sig(bp, bw, psm, tw, th), slot = pl_slot(sig, key);
    {
        HwTex *c = &ht[pl[slot].at];
        if (pl[slot].id && c->id == pl[slot].id && pl[slot].bp == bp && c->bw == bw &&
            c->psm == psm && c->tw == tw && c->th == th && c->pal == key) {
            int fresh = newest <= pl[slot].stamp;
            if (!fresh) {
                bnewest = blocks_newest(bp, psm, bw, tw, th);
                bchecked = 1;
                fresh = bnewest <= pl[slot].stamp;
                if (fresh) {
                    /* (its pages' other textures need no second look) */
                    pl[slot].stamp = gs_gen++;
                    st.tex_hit_block++;
                }
            }
            if (fresh) {
                c->used = ++ht_tick;
                st.tex_hits++;
                st.tex_hit_place++;
                lap(GSHW_TT_LOOKUP, &tt);
                return c->h;
            }
        }
    }
    for (i = 0; i < NHT; i++) {
        HwTex *c = &ht[i];
        if (ht_sig[i] == sig && c->h && c->bp == bp && c->bw == bw && c->psm == psm && c->tw == tw && c->th == th) {
            int fresh = newest <= c->stamp;
            if (c->pal == key && !fresh) {
                /* its pages were written: were its own blocks? */
                if (!bchecked) { bnewest = blocks_newest(bp, psm, bw, tw, th); bchecked = 1; }
                fresh = bnewest <= c->stamp;
                if (fresh) st.tex_hit_block++;
            }
            if (c->pal == key && fresh) {
                c->used = ++ht_tick;
                pl_put(slot, bp, c);
                st.tex_hits++;
                st.tex_hit_place++;
                lap(GSHW_TT_LOOKUP, &tt);
                return c->h;
            }
            if (why < 2) why = newest > c->stamp ? 1 : 2;
        }
    }
    lap(GSHW_TT_LOOKUP, &tt);
    nb = tex_blocks(psm, bw, tw, th);
    {
        /* a transfer of exactly this rectangle, none of the texture's
         * blocks written since: its bytes, by their hash */
        u32 tgen;
        if (nb && gs_trx_key(bp, bw, psm, (u32)w, (u32)h, &tkey, &tgen)) {
            if (!bchecked) { bnewest = blocks_newest(bp, psm, bw, tw, th); bchecked = 1; }
            if (bnewest > tgen) tkey = 0;
        }
    }
    if (tkey) {
        const u32 ts = key_sig(tkey);
        for (i = 0; i < NHT; i++) {
            HwTex *c = &ht[i];
            if (ht_tsig[i] == ts && c->h && c->tkey == tkey && c->psm == psm && c->tw == tw && c->th == th &&
                c->bw == bw && c->pal == key) {
                c->bp = bp;
                ht_sig[i] = sig;
                c->stamp = gs_gen++;
                c->used = ++ht_tick;
                pl_put(slot, bp, c);
                st.tex_hits++;
                st.tex_hit_content++;
                st.tex_hit_trx++;
                lap(GSHW_TT_HASH, &tt);
                return c->h;
            }
        }
    }
    if (nb) {
        /* the same blocks' contents decoded before (here or elsewhere):
         * that entry now stands for this place */
        chash = content_hash(bp, nb);
        st.tex_hashes++;
        st.tex_hash_bytes += (u64)nb * 8;
        lap(GSHW_TT_HASH, &tt);
        for (i = 0; i < NHT; i++) {
            HwTex *c = &ht[i];
            if (c->h && c->copy && c->chash == chash && c->psm == psm && c->tw == tw &&
                c->th == th && c->bw == bw && c->pal == key) {
                int eq = content_equal(c, bp, nb);
                st.tex_compares++;
                st.tex_compare_bytes += (u64)nb * BLOCK_BYTES;
                if (!eq) { st.tex_compare_fails++; continue; }
                if (tkey) { c->tkey = tkey; ht_tsig[i] = key_sig(tkey); }
                c->bp = bp;
                ht_sig[i] = sig;
                c->stamp = gs_gen++;
                c->used = ++ht_tick;
                pl_put(slot, bp, c);
                st.tex_hits++;
                st.tex_hit_content++;
                lap(GSHW_TT_COMPARE, &tt);
                return c->h;
            }
        }
        lap(GSHW_TT_COMPARE, &tt);
    }
    st.tex_misses++;
    if (why == 0) st.tex_miss_new++;
    else if (why == 1) st.tex_miss_stale++;
    else st.tex_miss_pal++;
    {
        u64 rt0 = gs_tc_texels;
        gs_tc_make_room = tex_make_room;
        raw = gs_tc_get(psm, bp, bw, w, h);
        st.tex_raw_texels += gs_tc_texels - rt0;
    }
    lap(GSHW_TT_RAW, &tt);
    if (!raw) return NULL;
    /* decode to RGBA8 */
    if (indexed(psm) && !pal_made) build_pal(t0);
    n = (u32)w * (u32)h;
    st.tex_texels += n;
    kept = gs_hw_tex_bytes ? gs_hw_tex_bytes(w, h) : n * 4;
    pald = (psm == GS_PSMT8 || psm == GS_PSMT4) && be->tex_create_pal;
    if (!pald && scratch_n < n) {
        free(scratch);
        do
            scratch = (u32 *)malloc((size_t)n * 4);
        while (!scratch && tex_make_room());
        scratch_n = scratch ? n : 0;
        if (!scratch) return NULL;
    }
    if (pald) {
        ;                       /* the back end takes the indices */
    } else if (psm == GS_PSMT8 || psm == GS_PSMT4) {
        const u8 *q = (const u8 *)raw->data;
        for (k = 0; k < n; k++) scratch[k] = pal[q[k]];
    } else for (k = 0; k < n; k++) {
        u32 v;
        switch (psm) {
        case GS_PSMT8: case GS_PSMT4: v = pal[((const u8 *)raw->data)[k]]; break;
        case GS_PSMT8H: v = pal[((const u32 *)raw->data)[k] >> 24]; break;
        case GS_PSMT4HL: v = pal[(((const u32 *)raw->data)[k] >> 24) & 15]; break;
        case GS_PSMT4HH: v = pal[((const u32 *)raw->data)[k] >> 28]; break;
        case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
            v = exp16(((const u16 *)raw->data)[k], ta0, ta1, aem); break;
        case GS_PSMCT24: case GS_PSMZ24:
            v = ((const u32 *)raw->data)[k] & 0xffffff;
            v |= (u32)((aem && !v) ? 0 : ta0) << 24;
            break;
        default: v = ((const u32 *)raw->data)[k]; break;
        }
        scratch[k] = v;
    }
    lap(GSHW_TT_CONVERT, &tt);
    /* a slot: free, or the least recently used; keep within the budget */
    for (;;) {
        victim = NULL;
        e = NULL;
        for (i = 0; i < NHT; i++) {
            if (!ht[i].h) { if (!e) e = &ht[i]; continue; }
            if (!ht[i].copy && ht[i].bp == bp && ht[i].bw == bw && ht[i].psm == psm &&
                ht[i].tw == tw && ht[i].th == th && newest > ht[i].stamp) {
                tex_drop(&ht[i]); if (!e) e = &ht[i]; continue;
            }
            if (!victim || ht[i].used < victim->used) victim = &ht[i];
        }
        if (e && ht_bytes + kept <= tex_budget &&
            ht_copy_bytes + nb * BLOCK_BYTES <= COPY_BUDGET) break;
        if (!victim) break;
        tex_drop(victim);
    }
    if (!e) { lap(GSHW_TT_CREATE, &tt); return NULL; }
    batch_close();
    e->h = tex_make(pald ? raw : NULL, psm, w, h);
    /* out of the back end's memory: the least recently used go first */
    for (i = 0; !e->h && i < 16; i++) {
        HwTex *v = NULL;
        for (int j = 0; j < NHT; j++)
            if (ht[j].h && &ht[j] != e && (!v || ht[j].used < v->used)) v = &ht[j];
        if (!v) break;
        tex_drop(v);
        e->h = tex_make(pald ? raw : NULL, psm, w, h);
    }
    lap(GSHW_TT_CREATE, &tt);
    if (!e->h) return NULL;
    e->bp = bp; e->bw = bw; e->psm = psm; e->tw = tw; e->th = th;
    e->stamp = gs_gen++; e->pal = key; e->bytes = kept; e->used = ++ht_tick;
    e->tkey = tkey;
    e->id = ++ht_id;
    pl_put(slot, bp, e);
    ht_sig[e - ht] = sig;
    ht_tsig[e - ht] = tkey ? key_sig(tkey) : 0;
    if (nb) {
        e->copy = (u8 *)malloc((size_t)nb * BLOCK_BYTES);
        if (e->copy) {
            for (k = 0; k < nb; k++)
                memcpy(e->copy + (size_t)k * BLOCK_BYTES, blk_ptr(bp, k), BLOCK_BYTES);
            e->nblocks = nb;
            e->chash = chash;
            ht_copy_bytes += nb * BLOCK_BYTES;
        }
    }
    ht_bytes += e->bytes;
    st.tex_bytes += e->bytes;
    lap(GSHW_TT_COPY, &tt);
    return e->h;
}

/* ---- state ---- */

static GSHwState S;
static u32 S_gen = ~0u;
static int S_ok, S_iip, S_fst;
static s32 S_ofx, S_ofy;
static float S_zscale;
static u32 S_zmax;
static Target *S_t;
static u32 approx_seen;
static u32 S_nprims;             /* primitives drawn with S since its
                                   approximations were counted */
static u32 S_serial, S_conv;    /* S.serial's counter; S.serial at the
                                   last build (what conv() depends on) */

/* converted vertices by GSVertex id, for the state they were converted
 * in: a strip or fan vertex is converted once, not once per triangle */
typedef struct HvCache { u32 id, serial; GSHwVertex v; } HvCache;
static HvCache hvc[4];
static unsigned hvc_next;

/* ((A - B) * C >> 7) + D as src*f op dst*f. Index A*9 + B*3 + D with
 * 0 = Cs, 1 = Cd, 2 = 0. Each entry: [?][S] op src dst, where op is
 * a(dd), s(ub: src - dst), r(everse: dst - src); factors 0, 1, X (the C
 * alpha), I (1 - X); 'S': the combiner outputs Cs*(1+X) (C = As or FIX
 * only); '?': no GPU equation (a destination factor above one), the
 * nearest one is used. */
static const char *const blend_tab[27] = {
    /* A=Cs B=Cs */ "a10", "a01", "a00",
    /* A=Cs B=Cd */ "Ss1X", "aXI", "sXX",
    /* A=Cs B=0  */ "Sa10", "aX1", "aX0",
    /* A=Cd B=Cs */ "aIX", "?rX1", "rXX",
    /* A=Cd B=Cd */ "a10", "a01", "a00",
    /* A=Cd B=0  */ "a1X", "?a01", "a0X",
    /* A=0  B=Cs */ "aI0", "rX1", "a00",
    /* A=0  B=Cd */ "s1X", "a0I", "a00",
    /* A=0  B=0  */ "a10", "a01", "a00",
};

static void map_blend(int a, int b, int c, int d)
{
    const char *e = blend_tab[a * 9 + b * 3 + d];
    int x = c == 0 ? GSHW_BF_SRC_ALPHA : c == 1 ? GSHW_BF_DST_ALPHA : GSHW_BF_CONST_ALPHA;
    int i, f[2];
    if (*e == '?') { S.approx |= GSHW_APPROX_BLEND; e++; }
    if (*e == 'S') {
        if (c == 1) S.approx |= GSHW_APPROX_BLEND;   /* Cs*(1+Ad) */
        else S.src_scale = (u8)(c == 0 ? 1 : 2);
        e++;
    }
    S.bop = *e == 's' ? GSHW_BOP_SUB : *e == 'r' ? GSHW_BOP_REVSUB : GSHW_BOP_ADD;
    e++;
    for (i = 0; i < 2; i++) {
        switch (e[i]) {
        case '0': f[i] = GSHW_BF_ZERO; break;
        case '1': f[i] = GSHW_BF_ONE; break;
        case 'X': f[i] = x; break;
        default: f[i] = x + 1; break;   /* 'I' */
        }
    }
    S.bsrc = (u8)f[0];
    S.bdst = (u8)f[1];
}

static void apply_pending_upload(Target *t)
{
    if (t && t->up) do_upload(t);
}

/* the primitives drawn with S into st.approx (per state, not per
 * primitive) */
static void approx_count(void)
{
    int k;
    if (S_nprims && S.approx)
        for (k = 0; k < GSHW_APPROX_COUNT; k++)
            if (S.approx & (1u << k))
                st.approx[k] += S_nprims;
    S_nprims = 0;
}

/* the first time an approximation is in a state: say so */
static void approx_log(void)
{
    static const char *const nm[GSHW_APPROX_COUNT] = {
        "blend equation", "COLCLAMP=0 (wrap)", "AFAIL", "DATE", "PABE", "FBA",
        "partial FBMSK", "dither", "16/24-bit frame", "region clamp/repeat",
        "mipmaps", "fog", "texture format", "lines/points" };
    int k;
    for (k = 0; k < GSHW_APPROX_COUNT; k++)
        if ((S.approx & ~approx_seen) & (1u << k)) {
            char line[160];
            u64 al = gs.ctx[0].alpha;
            approx_seen |= 1u << k;
            if (logfn) {
                snprintf(line, sizeof line,
                         "gshw: approximated: %s (ALPHA_1 %08x%08x TEST_1 %08x)",
                         nm[k], (unsigned)(al >> 32), (unsigned)al,
                         (unsigned)gs.ctx[0].test);
                logfn(line);
            }
        }
}

void gs_hw_display_regs(GSHwDisplayRegs *r)
{
    r->pmode = gs.pmode;
    r->smode2 = gs.smode2;
    r->dispfb[0] = gs.dispfb[0]; r->dispfb[1] = gs.dispfb[1];
    r->display[0] = gs.display[0]; r->display[1] = gs.display[1];
    r->bgcolor = gs.bgcolor;
}

static int build_state_(void)
{
    u64 attr = (gs.prmodecont & 1) ? gs.prim : gs.prmode;
    const GSContext *c = &gs.ctx[(attr >> 9) & 1];
    u64 f = c->frame, z = c->zbuf, te = c->test, al = c->alpha;
    int fpsm = GS_BITS(f, 24, 6), zpsm = GS_BITS(z, 24, 4) | 0x30;
    int zte = GS_BITS(te, 16, 1), ztst = GS_BITS(te, 17, 2), zmsk = GS_BITS(z, 32, 1);
    int ate = GS_BITS(te, 0, 1), atst = GS_BITS(te, 1, 3), afail = GS_BITS(te, 12, 2);
    u32 fbmsk = (u32)(f >> 32), i;
    Target *t, *zt = NULL;

    st.state_builds++;
    approx_count();
    memset(&S, 0, sizeof S);
    S.serial = S_conv = ++S_serial;
    S_iip = (int)(attr >> 3) & 1;
    S_fst = (int)(attr >> 8) & 1;
    S.sc_x0 = (int16_t)GS_BITS(c->scissor, 0, 11);
    S.sc_x1 = (int16_t)GS_BITS(c->scissor, 16, 11);
    S.sc_y0 = (int16_t)GS_BITS(c->scissor, 32, 11);
    S.sc_y1 = (int16_t)GS_BITS(c->scissor, 48, 11);
    S_ofx = (s32)GS_BITS(c->xyoffset, 0, 16);
    S_ofy = (s32)GS_BITS(c->xyoffset, 32, 16);

    t = target(GS_BITS(f, 0, 9) * 32, GS_BITS(f, 16, 6), fpsm, 0, S.sc_y1);
    if (!t) return 0;
    S_t = t;
    S.target = t->h;
    if (fpsm != GS_PSMCT32) S.approx |= GSHW_APPROX_FRAME16;

    /* colour write mask, per byte */
    S.color_mask = 0;
    for (i = 0; i < 4; i++) {
        u32 m = (fbmsk >> (i * 8)) & 255;
        if (m != 255) S.color_mask |= (u8)(1u << i);
        if (m != 0 && m != 255) S.approx |= GSHW_APPROX_FBMSK;
    }
    if (fpsm == GS_PSMCT24) S.color_mask &= 7;

    /* depth */
    S.ztest = GSHW_ALWAYS;
    if (zte) {
        static const u8 zf[4] = { GSHW_NEVER, GSHW_ALWAYS, GSHW_GEQUAL, GSHW_GREATER };
        S.ztest = zf[ztst];
        S.zwrite = !zmsk;
        if (S.ztest != GSHW_ALWAYS || S.zwrite) {
            zt = target(GS_BITS(z, 0, 9) * 32, GS_BITS(f, 16, 6), zpsm, 1, S.sc_y1);
            if (zt) S.depth = zt->h;
            else { S.ztest = GSHW_ALWAYS; S.zwrite = 0; }
        }
    }
    S_zmax = zpsm == GS_PSMZ32 ? 0xffffffffu : zpsm == GS_PSMZ24 ? 0xffffffu : 0xffffu;
    S_zscale = (float)(1.0 / ((double)S_zmax + 1.0));

    /* alpha test */
    S.atest = GSHW_ALWAYS;
    if (ate) {
        S.atest = (u8)atst;
        S.aref = (u8)GS_BITS(te, 4, 8);
        if (atst == GSHW_NEVER) {
            /* everything fails: AFAIL says what is written */
            S.atest = GSHW_ALWAYS;
            switch (afail) {
            case 0: S.color_mask = 0; S.zwrite = 0; break;
            case 1: S.zwrite = 0; break;                 /* FB_ONLY */
            case 2: S.color_mask = 0; break;             /* ZB_ONLY */
            default: S.color_mask &= 7; S.zwrite = 0; break;   /* RGB_ONLY */
            }
        } else if (afail && atst != GSHW_ALWAYS) {
            S.approx |= GSHW_APPROX_AFAIL;
        }
    }
    if (GS_BITS(te, 14, 1)) S.approx |= GSHW_APPROX_DATE;

    /* blending */
    S.bop = GSHW_BOP_ADD; S.bsrc = GSHW_BF_ONE; S.bdst = GSHW_BF_ZERO;
    if (((attr >> 6) & 1) || ((attr >> 7) & 1)) {
        int a = GS_BITS(al, 0, 2), b = GS_BITS(al, 2, 2), cc = GS_BITS(al, 4, 2), d = GS_BITS(al, 6, 2);
        if (a == 3) a = 2;
        if (b == 3) b = 2;
        if (cc == 3) cc = 2;
        if (d == 3) d = 2;
        S.blend = 1;
        S.bfix = (u8)GS_BITS(al, 32, 8);
        map_blend(a, b, cc, d);
        if (!(gs.colclamp & 1)) S.approx |= GSHW_APPROX_COLCLAMP;
        if (gs.pabe & 1) S.approx |= GSHW_APPROX_PABE;
    }
    if ((c->fba & 1) && fpsm != GS_PSMCT24) S.approx |= GSHW_APPROX_FBA;

    /* texture */
    S.tme = (u8)((attr >> 4) & 1);
    if (S.tme) {
        u64 t0 = c->tex0;
        int wms = GS_BITS(c->clamp, 0, 2), wmt = GS_BITS(c->clamp, 2, 2);
        int mmag = GS_BITS(c->tex1, 5, 1), mmin = GS_BITS(c->tex1, 6, 3);
        int tw = GS_BITS(t0, 26, 4), th = GS_BITS(t0, 30, 4);
        S.tfx = (u8)GS_BITS(t0, 35, 2);
        S.tcc = (u8)GS_BITS(t0, 34, 1);
        S.linear = (u8)(mmag | ((mmin == 1 || mmin >= 4) ? 2 : 0));
        if (GS_BITS(c->tex1, 2, 3)) S.approx |= GSHW_APPROX_MIPMAP;
        if (wms >= 2 || wmt >= 2) S.approx |= GSHW_APPROX_REGION;
        S.clamp_s = (u8)(wms == 1 || wms == 2);
        S.clamp_t = (u8)(wmt == 1 || wmt == 2);
        S.tex_w = (float)(1 << (tw > 10 ? 10 : tw));
        S.tex_h = (float)(1 << (th > 10 ? 10 : th));
        int pc = gs_cat_enter(GS_CAT_TEX);
        S.tex = texture(t0);
        gs_cat_leave(pc);
        if (!S.tex) { S.tme = 0; S.approx |= GSHW_APPROX_TEXTURE; }
    }
    if ((attr >> 5) & 1) {
        S.fog = 1;
        S.fogcol = (u32)(gs.fogcol & 0xffffff);
    }
    apply_pending_upload(t);
    if (S.approx & ~approx_seen) approx_log();
    S_gen = gs.regs_gen;
    S_ok = 1;
    return 1;
}

/* the state build, timed as STATE (its texture lookup as TEX) */
static int build_state(void)
{
    int pc = gs_cat_enter(GS_CAT_STATE);
    gs_cat_where = "state build";
    int r = build_state_();
    gs_cat_leave(pc);
    return r;
}

/* ---- vertices ---- */

static void conv(GSHwVertex *o, const GSVertex *g, const GSVertex *col)
{
    o->x = (float)(g->x - S_ofx) * (1.0f / 16.0f);
    o->y = (float)(g->y - S_ofy) * (1.0f / 16.0f);
    o->z = (float)(g->z > S_zmax ? S_zmax : g->z) * S_zscale;
    o->r = col->r; o->g = col->g; o->b = col->b; o->a = col->a;
    o->f = S.fog ? g->f : 255;   /* F is interpolated, also with flat shading */
    o->id = 0;
    if (!S.tme) {
        o->q = 1.0f; o->u = 0.0f; o->v = 0.0f;
    } else if (S_fst) {
        o->q = 1.0f;
        o->u = (float)g->u * (1.0f / 16.0f);
        o->v = (float)g->v * (1.0f / 16.0f);
    } else {
        float s = g->s, t = g->t, q = g->q;
        if (q < 0.0f) { s = -s; t = -t; q = -q; }
        if (!(q > 1e-20f)) { q = 1.0f; }
        o->q = q;
        o->u = s / q * S.tex_w;
        o->v = t / q * S.tex_h;
    }
}

/* conv() of g in its own colour, through the cache */
static void conv_cached(GSHwVertex *o, const GSVertex *g)
{
    int k;
    for (k = 0; k < 4; k++)
        if (hvc[k].id == g->id && hvc[k].serial == S_conv) {
            *o = hvc[k].v;
            return;
        }
    conv(o, g, g);
    o->id = g->id;
    hvc[hvc_next & 3].id = g->id;
    hvc[hvc_next & 3].serial = S_conv;
    hvc[hvc_next & 3].v = *o;
    hvc_next++;
}

static void quad(GSHwVertex *o, float x0, float y0, float x1, float y1, const GSHwVertex *a,
                 const GSHwVertex *b)
{
    GSHwVertex c[4];
    int k;
    for (k = 0; k < 4; k++) {
        c[k] = *b;
        c[k].q = 1.0f;
        c[k].x = (k & 1) ? x1 : x0;
        c[k].y = (k & 2) ? y1 : y0;
        c[k].u = (k & 1) ? b->u : a->u;
        c[k].v = (k & 2) ? b->v : a->v;
    }
    o[0] = c[0]; o[1] = c[1]; o[2] = c[2];
    o[3] = c[1]; o[4] = c[3]; o[5] = c[2];
}

void gs_hw_kick(int prim, const GSVertex *const *vq)
{
    GSHwVertex v[6], a, b;
    int n = prim == GS_TRIANGLE || prim == GS_TRISTRIP || prim == GS_TRIFAN ? 3
          : prim == GS_POINT ? 1 : 2, k;
    const GSVertex *last = vq[n - 1];
    if (!be) return;
    batch_close();
    if (!S_ok || S_gen != gs.regs_gen) {
        S_ok = 0;
        if (!build_state()) return;
    }
    if (S_t->up) apply_pending_upload(S_t);
    if (prim == GS_SPRITE || prim == GS_POINT || prim == GS_LINE || prim == GS_LINESTRIP) {
        conv(&a, vq[0], S_iip ? vq[0] : last);
        conv(&b, last, last);
    }
    switch (prim) {
    case GS_TRIANGLE: case GS_TRISTRIP: case GS_TRIFAN:
        for (k = 0; k < 3; k++) {
            conv_cached(&v[k], vq[k]);
            if (!S_iip) {
                v[k].r = last->r; v[k].g = last->g;
                v[k].b = last->b; v[k].a = last->a;
            }
        }
        be->draw(&S, v, 3);
        st.tris++;
        break;
    case GS_SPRITE:
        quad(v, a.x, a.y, b.x, b.y, &a, &b);
        be->draw(&S, v, 6);
        st.tris += 2;
        break;
    case GS_POINT:
        quad(v, b.x, b.y, b.x + min_size, b.y + min_size, &b, &b);
        be->draw(&S, v, 6);
        st.approx[13]++;
        break;
    default: {   /* lines: a one-pixel band along the major axis */
        float dx = b.x - a.x, dy = b.y - a.y;
        GSHwVertex c[4];
        int horiz = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy);
        for (k = 0; k < 4; k++) {
            c[k] = (k & 1) ? b : a;
            if (horiz) c[k].y += (k & 2) ? 0.5f * min_size : -0.5f * min_size;
            else c[k].x += (k & 2) ? 0.5f * min_size : -0.5f * min_size;
        }
        v[0] = c[0]; v[1] = c[1]; v[2] = c[2];
        v[3] = c[1]; v[4] = c[3]; v[5] = c[2];
        be->draw(&S, v, 6);
        st.approx[13]++;
        break;
    }
    }
    st.prims++;
    S_t->dirty = 1;
    S_nprims++;
}

/* ---- the batched path: PACKED ST, RGBAQ, XYZ loops ---- */

int gs_hw_fast;
#define BATCH_MIN 256   /* triangles a new batch has room for */

/* The open batch (B_v NULL: none), drawn with B_s. It stays open across
 * GIFtags and transfers while the state stays the same, and is closed
 * before any other back-end call or a state with other GPU state. */
static GSHwOutVertex *B_v;
static GSHwState B_s;
static u16 *B_i;
static u32 B_base;
static int B_nv, B_ni, B_cv, B_ci;
static GSHwXform X;

static void batch_close(void)
{
    if (B_v) {
        be->batch_done(B_nv, B_ni);
        B_v = NULL;
    }
}

static float f32b(u32 bits) { float f; memcpy(&f, &bits, 4); return f; }

/* conv() then out() in one step: the same x, y, z, w, colour and F; for
 * STQ, s = S/Q and t = T/Q as S*(1/Q) (one division per vertex instead
 * of three: out()'s u*ku gives the same up to rounding) */
static inline void conv_out(GSHwOutVertex *o, const GSVertex *g, const GSVertex *col)
{
    float x = (float)(g->x - S_ofx) * (1.0f / 16.0f);
    float y = (float)(g->y - S_ofy) * (1.0f / 16.0f);
    float z = (float)(g->z > S_zmax ? S_zmax : g->z) * S_zscale;
    float w;
    if (!S.tme) {
        w = 1.0f;
        o->s = 0.0f;
        o->t = 0.0f;
    } else if (S_fst) {
        w = 1.0f;
        o->s = (float)g->u * (1.0f / 16.0f) * X.ku;
        o->t = (float)g->v * (1.0f / 16.0f) * X.kv;
    } else {
        float sv = g->s, tv = g->t, q = g->q;
        if (q < 0.0f) { sv = -sv; tv = -tv; q = -q; }
        if (!(q > 1e-20f)) { q = 1.0f; }
        w = 1.0f / q;
        o->s = sv * w;
        o->t = tv * w;
    }
    o->x = (x * X.kx + X.bx) * w;
    o->y = (y * X.ky + X.by) * w;
    o->z = z * X.kz * w;
    o->w = w;
    o->r = col->r; o->g = col->g; o->b = col->b; o->a = col->a;
    o->f = S.fog ? g->f : 255;
}

/* loop j of a PACKED ST, RGBAQ, XYZ run as the register path's vertex()
 * would queue it (u, v from UV and F from FOG as they are: the run does
 * not change them, but XYZF2 sets F) */
static inline void decode(GSVertex *g, const gs_u128 *l, int xyz)
{
    u64 lo = l[2].lo, hi = l[2].hi;
    g->x = (s32)(lo & 0xffff);
    g->y = (s32)((lo >> 32) & 0xffff);
    if (xyz == 4) {
        g->z = (u32)(hi >> 4) & 0xffffff;
        g->f = (u8)(hi >> 36);
    } else {
        g->z = (u32)hi;
        g->f = (u8)(gs.fog >> 56);
    }
    g->r = (u8)l[1].lo; g->g = (u8)(l[1].lo >> 32);
    g->b = (u8)l[1].hi; g->a = (u8)(l[1].hi >> 32);
    g->q = f32b((u32)l[0].hi);
    g->s = f32b((u32)l[0].lo);
    g->t = f32b((u32)(l[0].lo >> 32));
    g->u = GS_BITS(gs.uv, 0, 14);
    g->v = GS_BITS(gs.uv, 16, 14);
}

/* decode() then conv_out() of a strip vertex straight from its loop, with
 * the state and mapping in a local copy (ConvK, conv_k): the same
 * operations in the same order, so the same bits. conv_out() reads them
 * from globals the stores into the arena may alias, so each vertex
 * reloaded them all. */
typedef struct ConvK {
    float kx, bx, ky, by, kz, zscale, fs, ft;
    s32 ofx, ofy;
    u32 zmax;
    int mode;           /* 0 untextured, 1 FST (UV: s, t constant), 2 STQ */
    int xyzf;           /* XYZF2: Z in bits 4..27, F in 36..43 */
    int fxyz;           /* F from XYZF2 (with fog) */
    u8 fconst;          /* F otherwise */
} ConvK;

static void conv_k(ConvK *k, int xyz)
{
    k->kx = X.kx; k->bx = X.bx; k->ky = X.ky; k->by = X.by; k->kz = X.kz;
    k->zscale = S_zscale;
    k->zmax = S_zmax;
    k->ofx = S_ofx; k->ofy = S_ofy;
    k->mode = !S.tme ? 0 : S_fst ? 1 : 2;
    k->fs = (float)GS_BITS(gs.uv, 0, 14) * (1.0f / 16.0f) * X.ku;
    k->ft = (float)GS_BITS(gs.uv, 16, 14) * (1.0f / 16.0f) * X.kv;
    k->xyzf = xyz == 4;
    k->fxyz = S.fog && xyz == 4;
    k->fconst = S.fog ? (u8)(gs.fog >> 56) : 255;
}

static inline void conv_fast(GSHwOutVertex *o, const gs_u128 *l, const ConvK *k)
{
    u64 lo = l[2].lo, hi = l[2].hi, c0 = l[1].lo, c1 = l[1].hi;
    s32 gx = (s32)(lo & 0xffff), gy = (s32)((lo >> 32) & 0xffff);
    u32 gz = k->xyzf ? (u32)(hi >> 4) & 0xffffff : (u32)hi;
    float x = (float)(gx - k->ofx) * (1.0f / 16.0f);
    float y = (float)(gy - k->ofy) * (1.0f / 16.0f);
    float z = (float)(gz > k->zmax ? k->zmax : gz) * k->zscale;
    float w, s, t;
    if (k->mode == 2) {
        float sv = f32b((u32)l[0].lo), tv = f32b((u32)(l[0].lo >> 32)), q = f32b((u32)l[0].hi);
        if (q < 0.0f) { sv = -sv; tv = -tv; q = -q; }
        if (!(q > 1e-20f)) { q = 1.0f; }
        w = 1.0f / q;
        s = sv * w;
        t = tv * w;
    } else {
        w = 1.0f;
        s = k->mode ? k->fs : 0.0f;
        t = k->mode ? k->ft : 0.0f;
    }
    o->x = (x * k->kx + k->bx) * w;
    o->y = (y * k->ky + k->by) * w;
    o->z = z * k->kz * w;
    o->w = w;
    o->r = (u8)c0; o->g = (u8)(c0 >> 32); o->b = (u8)c1; o->a = (u8)(c1 >> 32);
    o->f = k->fxyz ? (u8)(hi >> 36) : k->fconst;
    o->s = s;
    o->t = t;
}

/* queue entry src (loop index >= 0, or -1 - slot of gs.vq) as a GSVertex */
static inline const GSVertex *qv(int src, GSVertex *tmp, const gs_u128 *q, int xyz, u32 vid0)
{
    if (src < 0) return &gs.vq[-1 - src];
    decode(tmp, q + 3 * src, xyz);
    tmp->id = vid0 + (u32)src + 1;
    return tmp;
}

int gs_hw_packed_stq(const gs_u128 *q, u32 loops, int xyz)
{
    int prim = (int)(gs.prim & 7), nq = gs.nv, k;
    int src[3], idx[3];        /* the queue: source, index in the batch (-1: none) */
    u32 j, vid0 = gs.vid;
    GSVertex tmp;
    ConvK K;
    int kok = 0;        /* K made (lazily: most runs are a loop or two) */
    if (prim < GS_TRIANGLE || prim > GS_TRIFAN || !be) return 0;
    /* the open batch's vertices are converted as they arrive: with the
     * current state */
    if (B_v && (!S_ok || S_gen != gs.regs_gen)) {
        S_ok = 0;
        if (!build_state() || memcmp(&S, &B_s, offsetof(GSHwState, serial))) batch_close();
    }
    for (k = 0; k < nq; k++) { src[k] = -1 - gs.qs[k]; idx[k] = -1; }
    for (j = 0; j < loops; j++) {
        const gs_u128 *l = q + 3 * j;
        int adc = (int)(l[2].hi >> 47) & 1;
        src[nq] = (int)j;
        idx[nq] = -1;
        if (B_v && S_iip && B_nv < B_cv) {
            /* converted once, as it arrives */
            if (!kok) { conv_k(&K, xyz); kok = 1; }
            conv_fast(&B_v[B_nv], l, &K);
            idx[nq] = (int)(B_base + (u32)B_nv++);
        }
        if (++nq < 3) continue;
        if (!adc) {
            const GSVertex *lastg;
            gs.stats.prims++;
            if (!S_ok || S_gen != gs.regs_gen) {
                S_ok = 0;
                if (!build_state()) { batch_close(); goto shift; }
                if (B_v && memcmp(&S, &B_s, offsetof(GSHwState, serial))) batch_close();
                kok = 0;
            }
            if (S_t->up) { batch_close(); apply_pending_upload(S_t); }
            if (B_v && (B_ni + 3 > B_ci || B_nv + 3 > B_cv)) batch_close();
            if (!B_v) {
                int left = (int)(loops - j), want;
                if (left > 4096) left = 4096;
                want = left < BATCH_MIN ? BATCH_MIN : left;   /* room for the next tags */
                memcpy(&B_s, &S, sizeof S);
                B_v = be->batch(&B_s, S_iip ? want + 3 : 3 * want, 3 * want, &B_i, &B_base, &X);
                if (!B_v && want > left)
                    B_v = be->batch(&B_s, S_iip ? left + 3 : 3 * left, 3 * left, &B_i, &B_base, &X);
                else
                    left = want;
                if (!B_v) goto shift;
                kok = 0;
                B_cv = S_iip ? left + 3 : 3 * left;
                B_ci = 3 * left;
                B_nv = B_ni = 0;
                idx[0] = idx[1] = idx[2] = -1;
            }
            if (S_iip) {
                for (k = 0; k < 3; k++) {
                    if (idx[k] < 0) {
                        if (src[k] >= 0) {
                            if (!kok) { conv_k(&K, xyz); kok = 1; }
                            conv_fast(&B_v[B_nv], q + 3 * src[k], &K);
                        } else {
                            const GSVertex *g = &gs.vq[-1 - src[k]];
                            conv_out(&B_v[B_nv], g, g);
                        }
                        idx[k] = (int)(B_base + (u32)B_nv++);
                    }
                    B_i[B_ni++] = (u16)idx[k];
                }
            } else {
                /* flat: each triangle's vertices in the last one's colour */
                GSVertex lg;
                lastg = qv(src[2], &lg, q, xyz, vid0);
                for (k = 0; k < 3; k++) {
                    const GSVertex *g = k == 2 ? lastg : qv(src[k], &tmp, q, xyz, vid0);
                    conv_out(&B_v[B_nv], g, lastg);
                    B_i[B_ni++] = (u16)(B_base + (u32)B_nv++);
                }
            }
            st.prims++;
            st.tris++;
            S_t->dirty = 1;
            S_nprims++;
        }
    shift:
        switch (prim) {
        case GS_TRISTRIP:
            src[0] = src[1]; idx[0] = idx[1];
            src[1] = src[2]; idx[1] = idx[2];
            nq = 2;
            break;
        case GS_TRIFAN:
            src[1] = src[2]; idx[1] = idx[2];
            nq = 2;
            break;
        default: nq = 0; break;
        }
    }
    /* the batch stays open */
    /* the registers and the queue as the register path leaves them */
    {
        const gs_u128 *l = q + 3 * (loops - 1);
        unsigned used = 0;
        u32 qb = (u32)l[0].hi;
        gs.st = l[0].lo;
        memcpy(&gs.packed_q, &qb, 4);
        gs.rgbaq = (l[1].lo & 0xff) | ((l[1].lo >> 32) & 0xff) << 8 | (l[1].hi & 0xff) << 16 |
                   ((l[1].hi >> 32) & 0xff) << 24 | (u64)qb << 32;
        if (xyz == 4) gs.fog = ((l[2].hi >> 36) & 0xff) << 56;
        gs.vid = vid0 + loops;
        for (k = 0; k < nq; k++)
            if (src[k] < 0) used |= 1u << (-1 - src[k]);
        for (k = 0; k < nq; k++)
            if (src[k] >= 0) {
                int slot = !(used & 1) ? 0 : !(used & 2) ? 1 : !(used & 4) ? 2 : 3;
                used |= 1u << slot;
                decode(&gs.vq[slot], q + 3 * src[k], xyz);
                gs.vq[slot].id = vid0 + (u32)src[k] + 1;
                gs.qs[k] = (u8)slot;
            } else {
                gs.qs[k] = (u8)(-1 - src[k]);
            }
        gs.nv = nq;
    }
    return 1;
}

/* ---- strips the back end transforms (gs_hw.h) ---- */

int gs_hw_hle_begin(uint64_t prim, GSHwHleInfo *h)
{
    int p;
    if (!be)
        return 0;
    gs_write_reg(GS_PRIM, prim);
    p = (int)(gs.prim & 7);
    if (p < GS_TRIANGLE || p > GS_TRIFAN)
        return 0;
    if (!S_ok || S_gen != gs.regs_gen) {
        S_ok = 0;
        if (!build_state())
            return 0;
    }
    if (!S_iip || (S.tme && S_fst))
        return 0;
    batch_close();
    if (S_t->up)
        apply_pending_upload(S_t);
    h->s = &S;
    h->ofx = (float)S_ofx * (1.0f / 16.0f);
    h->ofy = (float)S_ofy * (1.0f / 16.0f);
    h->zscale = S_zscale;
    return 1;
}

void gs_hw_hle_done(uint32_t tris)
{
    st.prims += tris;
    st.tris += tris;
    S_t->dirty = 1;
    S_nprims += tris;
}

/* ---- display ---- */

int gs_hw_present(void)
{
    GSHwCircuit cc[2];
    int i, n = 0, mindx = 1 << 30, mindy = 1 << 30, cw = 0, ch = 0;
    int interlaced = (int)(gs.smode2 & 1), ffmd = (int)(gs.smode2 >> 1) & 1;
    int mmod = (int)(gs.pmode >> 5) & 1, slbg = (int)(gs.pmode >> 7) & 1;
    int alp = (int)(gs.pmode >> 8) & 255;
    struct { int on, ox, oy, w, lines, dbx, dby; Target *t; } c[2];
    if (!be) return 0;
    batch_close();
    gs.regs_gen++;      /* a new picture builds its state anew */
    for (i = 0; i < 2; i++) {
        u64 fb = gs.dispfb[i], d = gs.display[i];
        int magh = GS_BITS(d, 23, 4) + 1, magv = GS_BITS(d, 27, 2) + 1;
        int half = interlaced && ffmd;
        c[i].on = (int)(gs.pmode >> i) & 1;
        c[i].w = (GS_BITS(d, 32, 12) + 1) / magh;
        c[i].lines = (GS_BITS(d, 44, 11) + 1) / magv;
        c[i].ox = GS_BITS(d, 0, 12) / magh;
        c[i].oy = GS_BITS(d, 12, 11);
        c[i].dbx = GS_BITS(fb, 32, 11);
        c[i].dby = GS_BITS(fb, 43, 11);
        c[i].t = NULL;
        if (c[i].on) {
            int rows = half ? c[i].lines / 2 : c[i].lines;
            c[i].t = target(GS_BITS(fb, 0, 9) * 32, GS_BITS(fb, 9, 6), GS_BITS(fb, 15, 5), 0,
                            c[i].dby + rows - 1);
            if (!c[i].t) c[i].on = 0;
            else apply_pending_upload(c[i].t);
            if (c[i].ox < mindx) mindx = c[i].ox;
            if (c[i].oy < mindy) mindy = c[i].oy;
        }
    }
    for (i = 0; i < 2; i++) {
        if (!c[i].on) continue;
        c[i].ox -= mindx;
        c[i].oy -= mindy;
        if (c[i].ox + c[i].w > cw) cw = c[i].ox + c[i].w;
        if (c[i].oy + c[i].lines > ch) ch = c[i].oy + c[i].lines;
    }
    for (i = 1; i >= 0; i--) {
        GSHwCircuit *o = &cc[n];
        if (!c[i].on || (i == 1 && slbg)) continue;
        o->target = c[i].t->h;
        o->x = (float)c[i].dbx;
        o->y = (float)c[i].dby;
        o->w = (float)c[i].w;
        o->h = (float)((interlaced && ffmd) ? c[i].lines / 2 : c[i].lines);
        o->dx = (float)c[i].ox / (float)cw;
        o->dy = (float)c[i].oy / (float)ch;
        o->dw = (float)c[i].w / (float)cw;
        o->dh = (float)c[i].lines / (float)ch;
        o->alpha = i == 1 ? 255 : mmod ? alp : -1;
        n++;
    }
    be->present(cc, n, (u32)(gs.bgcolor & 0xffffff));
    return n > 0;
}

void gs_hw_sync_all(void)
{
    int i;
    batch_close();
    for (i = 0; i < ntg; i++)
        if (tg[i].dirty) do_download(&tg[i]);
}

void gs_hw_flush(void) { if (be) batch_close(); }

/* ---- setup ---- */

void gs_hw_set_backend(const GSHwBackend *b)
{
    int i;
    gs_lazy_sync();             /* (the software rasteriser reads VRAM) */
    if (be) {
        batch_close();
        for (i = 0; i < NHT; i++) if (ht[i].h) tex_drop(&ht[i]);
    }
    memset(ht, 0, sizeof ht);
    memset(ht_sig, 0, sizeof ht_sig);
    memset(ht_tsig, 0, sizeof ht_tsig);
    ht_bytes = 0;
    ht_copy_bytes = 0;
    memset(tg, 0, sizeof tg);
    ntg = 0;
    memset(&st, 0, sizeof st);
    S_ok = 0;
    S_nprims = 0;
    pal_ok = 0;
    approx_seen = 0;
    be = b;
    gs_hw_on = b != NULL;
    gs_hw_fast = b && b->batch && b->batch_done;
    B_v = NULL;
}

int gs_hw_active(void) { return gs_hw_on; }
const GSHwStats *gs_hw_stats(void)
{
    approx_count();
    st.tex_short = gs_tc_short;
    st.tex_none = gs_tc_fails;
    return &st;
}
void gs_hw_set_log(gs_hw_log_fn fn) { logfn = fn; }
void gs_hw_set_tex_budget(uint32_t bytes) { tex_budget = bytes; }
void gs_hw_set_clock(uint64_t (*clock)(void)) { tclk = clock; }
void gs_hw_set_min_size(float px) { min_size = px < 1.0f ? 1.0f : px; }
