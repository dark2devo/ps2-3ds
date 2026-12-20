/* gs_draw.c -- the vertex queue and the rasterizer.
 *
 * Coordinates: XYZ X/Y are unsigned 12.4; the window position is
 * X - XYOFFSET.OFX (12.4). A pixel (px, py) is sampled at the window point
 * (px, py) exactly (16*px, 16*py in 12.4). Triangles cover a pixel when
 * the sample is inside, or on a top or left edge (the GS's top-left rule).
 * Sprites cover ceil(x0) <= px < ceil(x1), ceil(y0) <= py < ceil(y1).
 * Lines step the major axis over the same half-open range; a point covers
 * (ceil(x), ceil(y)).
 *
 * The per-pixel pipeline, in hardware order: texture (+ CLUT/TEXA,
 * nearest/bilinear) -> TFX/TCC -> fog -> alpha test -> depth test ->
 * destination alpha test -> blend (PABE) -> dither -> COLCLAMP -> FBA ->
 * FBMSK -> write; Z written when the tests (and AFAIL) allow and ZMSK=0.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"

typedef struct TexLevel { u32 bp, bw; int w, h; } TexLevel;

typedef struct Draw {
    int prim, iip, tme, fge, abe, fst;
    /* frame */
    int fpsm, f16;           /* f16: 16-bit frame */
    u16 (*ft32)[64], (*ft16)[64];
    u32 fbp, fbw, fbmsk, fbmsk16;
    int fa24;                /* frame has no alpha */
    /* z */
    int zpsm, z16, ztest, zwrite;
    u16 (*zt32)[64], (*zt16)[64];
    u32 zbp, zmax;
    int ztst;
    /* tests */
    int ate, atst, aref, afail, date, datm;
    int scx0, scx1, scy0, scy1;
    s32 ofx, ofy;
    /* blend */
    int ba, bb, bc, bd, fix, colclamp, pabe, fba;
    int dthe;
    int dm[4][4];
    /* texture */
    int tpsm, tcc, tfx, wms, wmt, minu, maxu, minv, maxv;
    int mmag, mmin, lcm, l, mxl;
    float k;
    int need_lod;
    TexLevel lv[7];
    int ta0, ta1, aem;
    u32 pal[256];
    int fogr, fogg, fogb;
    const struct TexEntry *tc;   /* level 0 decoded, or NULL: read VRAM */
} Draw;

static Draw D;

/* ---- texel decode ---- */

static inline u32 exp16(const Draw *restrict d, u32 c)
{
    u32 r = (c & 0x1f) << 3, g = ((c >> 5) & 0x1f) << 3, b = ((c >> 10) & 0x1f) << 3;
    u32 a;
    if (c & 0x8000) a = (u32)d->ta1;
    else a = (d->aem && !(c & 0x7fff)) ? 0 : (u32)d->ta0;
    return r | g << 8 | b << 16 | a << 24;
}

static inline u32 exp24(const Draw *restrict d, u32 c)
{
    c &= 0xffffff;
    return c | (u32)((d->aem && !c) ? 0 : d->ta0) << 24;
}

/* the palette for this primitive, from the CLUT buffer */
static void build_pal(Draw *d, u64 tex0)
{
    int psm = GS_BITS(tex0, 20, 6), cpsm = (int)GS_TEX0_CPSM(tex0), csa = GS_BITS(tex0, 56, 5);
    int eight = psm == GS_PSMT8 || psm == GS_PSMT8H;
    int n = eight ? 256 : 16, i;
    int off = eight ? 0 : (cpsm == GS_PSMCT32 ? (csa & 15) : csa) * 16;
    for (i = 0; i < n; i++) {
        if (cpsm == GS_PSMCT32 || cpsm == GS_PSMCT24) {
            int j = (off + i) & 255;
            d->pal[i] = gs.clut[j] | (u32)gs.clut[256 + j] << 16;
        } else {
            d->pal[i] = exp16(d, gs.clut[(off + i) & 511]);
        }
    }
}

static inline u32 texel(const Draw *restrict d, const TexLevel *t, int u, int v)
{
    u32 w;
    switch (d->tpsm) {
    case GS_PSMCT32: return gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
    case GS_PSMZ32: return gs_mem.w[gs_a32(gs_tabz32, t->bp, t->bw, u, v)];
    case GS_PSMCT24: return exp24(d, gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)]);
    case GS_PSMZ24: return exp24(d, gs_mem.w[gs_a32(gs_tabz32, t->bp, t->bw, u, v)]);
    case GS_PSMCT16: return exp16(d, gs_mem.h[gs_a16(gs_tab16, t->bp, t->bw, u, v)]);
    case GS_PSMCT16S: return exp16(d, gs_mem.h[gs_a16(gs_tab16s, t->bp, t->bw, u, v)]);
    case GS_PSMZ16: return exp16(d, gs_mem.h[gs_a16(gs_tabz16, t->bp, t->bw, u, v)]);
    case GS_PSMZ16S: return exp16(d, gs_mem.h[gs_a16(gs_tabz16s, t->bp, t->bw, u, v)]);
    case GS_PSMT8: return d->pal[gs_mem.b[gs_a8(t->bp, t->bw, u, v)]];
    case GS_PSMT4: {
        u32 a = gs_a4(t->bp, t->bw, u, v);
        return d->pal[(gs_mem.b[a >> 1] >> ((a & 1) * 4)) & 15];
    }
    case GS_PSMT8H:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return d->pal[w >> 24];
    case GS_PSMT4HL:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return d->pal[(w >> 24) & 15];
    case GS_PSMT4HH:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return d->pal[w >> 28];
    default: return 0;
    }
}

/* ---- the decoded-texture cache ----
 *
 * Level 0 of a texture, read out of the swizzled VRAM into a linear array
 * of its raw stored values (palette indices, 16-bit or 32-bit words): the
 * palette, TEXA and the 24-bit alpha are still applied per texel, exactly
 * as texel() does, so an entry depends on VRAM alone. It is valid while
 * none of the pages it covers was written (gs_page_gen); a primitive whose
 * own frame or Z pages overlap its texture reads VRAM directly. */

#define TC_N 32
#define TC_MAX_BYTES (8u << 20)
static TexEntry tc[TC_N];
static u64 tc_tick;
static size_t tc_bytes;
u64 gs_tc_texels;
u32 gs_tc_short, gs_tc_fails;
int (*gs_tc_make_room)(void);

static int psm_size(int psm)
{
    switch (psm) {
    case GS_PSMT8: case GS_PSMT4: return 1;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 2;
    default: return 4;
    }
}

/* page geometry: width, height (pixels) and pages per row of a buffer */
static void page_geom(int psm, u32 bw, int *pw, int *ph, u32 *stride)
{
    switch (psm) {
    case GS_PSMT8: *pw = 128; *ph = 64; *stride = bw >> 1; break;
    case GS_PSMT4: *pw = 128; *ph = 128; *stride = bw >> 1; break;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        *pw = 64; *ph = 64; *stride = bw; break;
    default: *pw = 64; *ph = 32; *stride = bw; break;
    }
}

/* the pages of the rectangle x0..x1, y0..y1 (inclusive, 0..2047) of a
 * buffer at bp (256-byte blocks): touch them (touch=1) or return the
 * newest generation among them */
static u32 rect_pages(u32 bp, u32 bw, int psm, int x0, int x1, int y0, int y1, int touch)
{
    int pw, ph, px, py;
    u32 stride, base = bp >> 5, newest = 0, k;
    int extra = (bp & 31) != 0;
    page_geom(psm, bw, &pw, &ph, &stride);
    for (py = y0 / ph; py <= y1 / ph; py++)
        for (px = x0 / pw; px <= x1 / pw; px++) {
            u32 pg = base + (u32)py * stride + (u32)px;
            for (k = 0; k <= (u32)extra; k++) {
                u32 i = (pg + k) & (GS_PAGES - 1);
                if (touch) gs_page_gen[i] = gs_gen;
                else if (gs_page_gen[i] > newest) newest = gs_page_gen[i];
            }
        }
    return newest;
}

u32 gs_rect_newest(u32 bp, u32 bw, int psm, int x0, int x1, int y0, int y1)
{
    return rect_pages(bp, bw, psm, x0, x1, y0, y1, 0);
}

static u32 raw_texel(int psm, u32 bp, u32 bw, int u, int v)
{
    switch (psm) {
    case GS_PSMZ32: case GS_PSMZ24: return gs_mem.w[gs_a32(gs_tabz32, bp, bw, u, v)];
    case GS_PSMCT16: return gs_mem.h[gs_a16(gs_tab16, bp, bw, u, v)];
    case GS_PSMCT16S: return gs_mem.h[gs_a16(gs_tab16s, bp, bw, u, v)];
    case GS_PSMZ16: return gs_mem.h[gs_a16(gs_tabz16, bp, bw, u, v)];
    case GS_PSMZ16S: return gs_mem.h[gs_a16(gs_tabz16s, bp, bw, u, v)];
    case GS_PSMT8: return gs_mem.b[gs_a8(bp, bw, u, v)];
    case GS_PSMT4: {
        u32 a = gs_a4(bp, bw, u, v);
        return (gs_mem.b[a >> 1] >> ((a & 1) * 4)) & 15;
    }
    default: return gs_mem.w[gs_a32(gs_tab32, bp, bw, u, v)];
    }
}

static int tc_known(int psm)
{
    switch (psm) {
    case GS_PSMCT32: case GS_PSMCT24: case GS_PSMCT16: case GS_PSMCT16S:
    case GS_PSMZ32: case GS_PSMZ24: case GS_PSMZ16: case GS_PSMZ16S:
    case GS_PSMT8: case GS_PSMT4: case GS_PSMT8H: case GS_PSMT4HL: case GS_PSMT4HH:
        return 1;
    default: return 0;
    }
}

static void tc_free(TexEntry *e)
{
    if (e->data) { free(e->data); tc_bytes -= (size_t)e->size << (e->tw + e->th); }
    memset(e, 0, sizeof *e);
}

/* the valid entry of a texture's level 0 (w x h texels, powers of two),
 * decoded now if needed; NULL if it is not cacheable */
const TexEntry *gs_tc_get(int psm, u32 bp, u32 bw, int w, int h)
{
    int tw = 0, th = 0, i, u, v, size = psm_size(psm);
    TexEntry *e = NULL, *victim = NULL;
    size_t bytes;
    while ((1 << tw) < w) tw++;
    while ((1 << th) < h) th++;
    if (!tc_known(psm) || tw + th > 20) return NULL;
    bytes = (size_t)size << (tw + th);
    for (i = 0; i < TC_N; i++) {
        TexEntry *c = &tc[i];
        if (c->data && c->bp == bp && c->bw == bw && c->psm == psm &&
            c->tw == tw && c->th == th) { e = c; break; }
    }
    if (e && rect_pages(e->bp, e->bw, e->psm, 0, w - 1, 0, h - 1, 0) <= e->gen) {
        e->used = ++tc_tick;
        return e;
    }
    if (e) tc_free(e);
    /* a free slot, evicting the least recently used until it fits */
    for (;;) {
        victim = NULL;
        for (i = 0; i < TC_N; i++) {
            if (!tc[i].data) { if (!e) e = &tc[i]; continue; }
            if (!victim || tc[i].used < victim->used) victim = &tc[i];
        }
        if (e && tc_bytes + bytes <= TC_MAX_BYTES) break;
        if (!victim) return NULL;
        tc_free(victim);
    }
    /* out of memory (run 36: the text drawn as grey boxes): what is kept
     * here goes first, then what the back end keeps besides */
    while (!(e->data = malloc(bytes))) {
        victim = NULL;
        for (i = 0; i < TC_N; i++)
            if (tc[i].data && (!victim || tc[i].used < victim->used)) victim = &tc[i];
        if (victim) tc_free(victim);
        else if (!gs_tc_make_room || !gs_tc_make_room()) {
            gs_tc_fails++;
            return NULL;
        }
        gs_tc_short++;
    }
    tc_bytes += bytes;
    e->bp = bp; e->bw = bw; e->psm = psm; e->tw = tw; e->th = th;
    e->size = size;
    e->gen = gs_gen++;
    e->used = ++tc_tick;
    gs_tc_texels += (u64)w * (u64)h;
    gs_lazy_rect(psm, bp, bw, 0, 0, (u32)w, (u32)h);
    if ((psm == GS_PSMT8 || psm == GS_PSMT4) && w <= 2048 && h <= 2048) {
        /* raw_texel's addresses, the row's part once */
        for (v = 0; v < h; v++) {
            u8 *o = (u8 *)e->data + ((size_t)v << tw);
            if (psm == GS_PSMT8) {
                u32 base = bp * 256u + ((u32)v >> 6) * (bw >> 1) * 8192u;
                const u16 *tab = gs_tab8[v & 63];
                for (u = 0; u < w; u += 128) {
                    /* a page's row: the same addresses behind one pointer */
                    u32 a = (base + ((u32)u >> 7) * 8192u) & GS_MASK8;
                    int k, n = w - u < 128 ? w - u : 128;
                    if (a + 8192u <= GS_VRAM_SIZE) {
                        const u8 *p = gs_mem.b + a;
                        for (k = 0; k + 4 <= n; k += 4) {
                            u32 q = p[tab[k]], r = p[tab[k + 1]], s = p[tab[k + 2]], t = p[tab[k + 3]];
                            q |= r << 8 | s << 16 | t << 24;
                            memcpy(o + u + k, &q, 4);
                        }
                        for (; k < n; k++)
                            o[u + k] = p[tab[k]];
                    } else
                        for (k = 0; k < n; k++)
                            o[u + k] = gs_mem.b[(a + tab[k]) & GS_MASK8];
                }
            } else {
                u32 base = bp * 512u + ((u32)v >> 7) * (bw >> 1) * 16384u;
                const u16 *tab = gs_tab4[v & 127];
                for (u = 0; u < w; u += 128) {
                    u32 a = (base + ((u32)u >> 7) * 16384u) & GS_MASK4;
                    int k, n = w - u < 128 ? w - u : 128;
                    if (a + 16384u <= 2u * GS_VRAM_SIZE) {      /* (a is even) */
                        const u8 *p = gs_mem.b + (a >> 1);
                        for (k = 0; k < n; k++)
                            o[u + k] = (u8)(p[tab[k] >> 1] >> ((tab[k] & 1) * 4) & 15);
                    } else
                        for (k = 0; k < n; k++) {
                            u32 b = (a + tab[k]) & GS_MASK4;
                            o[u + k] = (u8)(gs_mem.b[b >> 1] >> ((b & 1) * 4) & 15);
                        }
                }
            }
        }
        return e;
    }
    for (v = 0; v < h; v++)
        for (u = 0; u < w; u++) {
            u32 r = raw_texel(psm, bp, bw, u, v), k = ((u32)v << tw) | (u32)u;
            if (size == 1) ((u8 *)e->data)[k] = (u8)r;
            else if (size == 2) ((u16 *)e->data)[k] = (u16)r;
            else ((u32 *)e->data)[k] = r;
        }
    return e;
}

static const TexEntry *tc_get(void)
{
    return gs_tc_get(D.tpsm, D.lv[0].bp, D.lv[0].bw, D.lv[0].w, D.lv[0].h);
}

/* texel() for level 0 through the cache entry; u < w, v < h */
static inline u32 texel_c(const Draw *restrict d, const TexEntry *e, int u, int v)
{
    u32 k = ((u32)v << e->tw) | (u32)u, w;
    switch (d->tpsm) {
    case GS_PSMCT32: case GS_PSMZ32: return ((const u32 *)e->data)[k];
    case GS_PSMCT24: case GS_PSMZ24: return exp24(d, ((const u32 *)e->data)[k]);
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        return exp16(d, ((const u16 *)e->data)[k]);
    case GS_PSMT8: case GS_PSMT4: return d->pal[((const u8 *)e->data)[k]];
    case GS_PSMT8H: w = ((const u32 *)e->data)[k]; return d->pal[w >> 24];
    case GS_PSMT4HL: w = ((const u32 *)e->data)[k]; return d->pal[(w >> 24) & 15];
    case GS_PSMT4HH: w = ((const u32 *)e->data)[k]; return d->pal[w >> 28];
    default: return 0;
    }
}

static inline u32 texel_l(const Draw *restrict d, const TexLevel *t, int lvl, int u, int v)
{
    if (lvl == 0 && d->tc && (u32)u < (u32)t->w && (u32)v < (u32)t->h)
        return texel_c(d, d->tc, u, v);
    return texel(d, t, u, v);
}

/* Before a primitive's pixels: its texture through the cache, and its
 * frame/Z pages marked written. A texture overlapping those pages is
 * read from VRAM for this primitive (the model reads what it writes). */
static void begin_prim(int x0, int x1, int y0, int y1)
{
    D.tc = D.tme ? tc_get() : NULL;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 2047) x1 = 2047;
    if (y1 > 2047) y1 = 2047;
    if (x0 > x1 || y0 > y1) return;
    rect_pages(D.fbp, D.fbw, D.fpsm, x0, x1, y0, y1, 1);
    if (D.zwrite)
        rect_pages(D.zbp, D.fbw, D.zpsm, x0, x1, y0, y1, 1);
    if (D.tc && rect_pages(D.tc->bp, D.tc->bw, D.tc->psm, 0, D.lv[0].w - 1, 0,
                           D.lv[0].h - 1, 0) > D.tc->gen)
        D.tc = NULL;
}

static inline int wrap(int c, int size, int wm, int mn, int mx)
{
    switch (wm) {
    case 0: return c & (size - 1);
    case 1: return c < 0 ? 0 : c >= size ? size - 1 : c;
    case 2: return c < mn ? mn : c > mx ? mx : c;
    default: return (c & mn) | mx;
    }
}

static inline s32 fdiv256(s32 v) { return v >> 8; }   /* floor (arithmetic shift) */

/* per-channel a + (b - a) * f / 256, two channels at a time */
static inline u32 lerp4(u32 a, u32 b, u32 f)
{
    u32 rb = (((a & 0x00ff00ffu) * (256 - f) + (b & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    u32 ga = ((((a >> 8) & 0x00ff00ffu) * (256 - f) + ((b >> 8) & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    return rb | ga << 8;
}

/* tu, tv: texel coordinates * 256 (texel i spans [i, i+1)) */
static inline u32 sample(const Draw *restrict d, s32 tu, s32 tv, int linear, int lvl)
{
    const TexLevel *t = &d->lv[lvl];
    int mnu = d->minu >> lvl, mxu = d->maxu >> lvl, mnv = d->minv >> lvl, mxv = d->maxv >> lvl;
    if (d->wms == 3) { mnu = d->minu; mxu = d->maxu >> lvl; }
    if (d->wmt == 3) { mnv = d->minv; mxv = d->maxv >> lvl; }
    tu >>= lvl; tv >>= lvl;
    if (!linear) {
        int u = wrap(fdiv256(tu), t->w, d->wms, mnu, mxu);
        int v = wrap(fdiv256(tv), t->h, d->wmt, mnv, mxv);
        return texel_l(d, t, lvl, u, v);
    } else {
        s32 uu = tu - 128, vv = tv - 128;
        int u0 = fdiv256(uu), v0 = fdiv256(vv);
        u32 fu = (u32)uu & 255, fv = (u32)vv & 255;
        int ua = wrap(u0, t->w, d->wms, mnu, mxu), ub = wrap(u0 + 1, t->w, d->wms, mnu, mxu);
        int va = wrap(v0, t->h, d->wmt, mnv, mxv), vb = wrap(v0 + 1, t->h, d->wmt, mnv, mxv);
        u32 c00 = texel_l(d, t, lvl, ua, va), c10 = texel_l(d, t, lvl, ub, va);
        u32 c01 = texel_l(d, t, lvl, ua, vb), c11 = texel_l(d, t, lvl, ub, vb);
        return lerp4(lerp4(c00, c10, fu), lerp4(c01, c11, fu), fv);
    }
}

/* ---- per-pixel pipeline ---- */

typedef struct Frag {
    int r, g, b, a, f;
    u32 z;
    s32 tu, tv;      /* texel * 256 */
    float lod;
} Frag;

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* zin: the Z address when the caller already passed the depth test,
 * else ~0u */
static inline void pixel_z(const Draw *restrict d, int x, int y, const Frag *fr, u32 zin)
{
    int r = fr->r, g = fr->g, b = fr->b, a = fr->a;
    int fbw = 1, zbw = d->zwrite, rgbonly = 0;
    u32 fa = 0, za = 0, dst = 0;
    int dr = 0, dg = 0, db = 0, da = 0;

    /* The depth test first: a pixel that fails it is discarded whatever
     * the texture, fog and alpha test give (AFAIL only ever removes
     * writes), so testing it before them changes nothing but the time. */
    if (zin != ~0u) {
        za = zin;
    } else if (d->ztest || d->zwrite) {
        u32 zd;
        za = d->z16 ? gs_a16(d->zt16, d->zbp, d->fbw, (u32)x, (u32)y)
                   : gs_a32(d->zt32, d->zbp, d->fbw, (u32)x, (u32)y);
        if (d->ztest) {
            zd = d->z16 ? gs_mem.h[za] : (gs_mem.w[za] & d->zmax);
            if (d->ztst == 0) return;
            if (d->ztst == 2 && !(fr->z >= zd)) return;
            if (d->ztst == 3 && !(fr->z > zd)) return;
        }
    }

    if (d->tme) {
        int linear, lvl = 0;
        u32 t;
        if (fr->lod > 0.0f) {
            linear = d->mmin == 1 || d->mmin >= 4;
            if (d->mmin >= 2 && d->mxl > 0) {
                lvl = (int)(fr->lod + 0.5f);
                if (lvl > d->mxl) lvl = d->mxl;
            }
        } else {
            linear = d->mmag;
        }
        t = sample(d, fr->tu, fr->tv, linear, lvl);
        {
            int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
            switch (d->tfx) {
            case 0: /* MODULATE */
                r = clamp255((tr * r) >> 7); g = clamp255((tg * g) >> 7);
                b = clamp255((tb * b) >> 7);
                if (d->tcc) a = clamp255((ta * a) >> 7);
                break;
            case 1: /* DECAL */
                r = tr; g = tg; b = tb;
                if (d->tcc) a = ta;
                break;
            case 2: /* HIGHLIGHT */
                r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a);
                b = clamp255(((tb * b) >> 7) + a);
                if (d->tcc) a = clamp255(ta + a);
                break;
            default: /* HIGHLIGHT2 */
                r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a);
                b = clamp255(((tb * b) >> 7) + a);
                if (d->tcc) a = ta;
                break;
            }
        }
    }
    if (d->fge) {
        int f = fr->f;
        r = (f * r + (255 - f) * d->fogr) >> 8;
        g = (f * g + (255 - f) * d->fogg) >> 8;
        b = (f * b + (255 - f) * d->fogb) >> 8;
    }
    /* alpha test */
    if (d->ate) {
        int pass;
        switch (d->atst) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = a < d->aref; break;
        case 3: pass = a <= d->aref; break;
        case 4: pass = a == d->aref; break;
        case 5: pass = a >= d->aref; break;
        case 6: pass = a > d->aref; break;
        default: pass = a != d->aref; break;
        }
        if (!pass) {
            switch (d->afail) {
            case 0: return;                       /* KEEP */
            case 1: zbw = 0; break;               /* FB_ONLY */
            case 2: fbw = 0; break;               /* ZB_ONLY */
            default: zbw = 0; rgbonly = 1; break; /* RGB_ONLY */
            }
        }
    }
    /* (the depth test is done above) */
    if (fbw) {
        fa = d->f16 ? gs_a16(d->ft16, d->fbp, d->fbw, (u32)x, (u32)y)
                   : gs_a32(d->ft32, d->fbp, d->fbw, (u32)x, (u32)y);
        if (d->f16) {
            dst = gs_mem.h[fa];
            dr = (dst & 0x1f) << 3; dg = ((dst >> 5) & 0x1f) << 3;
            db = ((dst >> 10) & 0x1f) << 3; da = (dst & 0x8000) ? 0x80 : 0;
        } else {
            dst = gs_mem.w[fa];
            dr = dst & 255; dg = (dst >> 8) & 255; db = (dst >> 16) & 255;
            da = d->fa24 ? 0x80 : (int)(dst >> 24);
        }
        /* destination alpha test */
        if (d->date && !d->fa24) {
            int bit = d->f16 ? (int)(dst >> 15) & 1 : (int)(dst >> 31);
            if (bit != d->datm) return;
        }
        if (d->abe && !(d->pabe && !(a & 0x80))) {
            int cs[3] = { r, g, b }, cd[3] = { dr, dg, db }, out[3];
            int c = d->bc == 0 ? a : d->bc == 1 ? da : d->fix;
            int i;
            for (i = 0; i < 3; i++) {
                int A = d->ba == 0 ? cs[i] : d->ba == 1 ? cd[i] : 0;
                int B = d->bb == 0 ? cs[i] : d->bb == 1 ? cd[i] : 0;
                int Dd = d->bd == 0 ? cs[i] : d->bd == 1 ? cd[i] : 0;
                out[i] = (((A - B) * c) >> 7) + Dd;
            }
            r = out[0]; g = out[1]; b = out[2];
        }
        if (d->dthe && d->f16) {
            int dd = d->dm[y & 3][x & 3];
            r += dd; g += dd; b += dd;
        }
        if (d->colclamp) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 255; g &= 255; b &= 255; }
        if (d->f16) {
            u32 v = (u32)(r >> 3) | (u32)(g >> 3) << 5 | (u32)(b >> 3) << 10 |
                    (u32)((a >> 7) & 1) << 15;
            u32 m = d->fbmsk16 | (rgbonly ? 0x8000u : 0);
            if (d->fba) v |= 0x8000;
            gs_mem.h[fa] = (u16)((v & ~m) | (dst & m));
        } else {
            u32 v = (u32)r | (u32)g << 8 | (u32)b << 16 | (u32)(a & 255) << 24;
            u32 m = d->fbmsk | ((rgbonly || d->fa24) ? 0xff000000u : 0);
            if (d->fba) v |= 0x80000000u;
            gs_mem.w[fa] = (v & ~m) | (dst & m);
        }
    }
    if (zbw) {
        u32 z = fr->z > d->zmax ? d->zmax : fr->z;
        if (d->z16) gs_mem.h[za] = (u16)z;
        else if (d->zmax != 0xffffffffu) gs_mem.w[za] = (gs_mem.w[za] & 0xff000000u) | z;
        else gs_mem.w[za] = z;
    }
}

static inline void pixel(const Draw *restrict d, int x, int y, const Frag *fr)
{
    pixel_z(d, x, y, fr, ~0u);
}

/* the depth test alone: the Z address if it passes (or there is no test
 * but a Z write), ~1u if the pixel is discarded, ~0u if Z is not used */
static inline u32 ztest_at(const Draw *restrict d, int x, int y, u32 z)
{
    u32 za, zd;
    if (!d->ztest && !d->zwrite) return ~0u;
    za = d->z16 ? gs_a16(d->zt16, d->zbp, d->fbw, (u32)x, (u32)y)
               : gs_a32(d->zt32, d->zbp, d->fbw, (u32)x, (u32)y);
    if (d->ztest) {
        zd = d->z16 ? gs_mem.h[za] : (gs_mem.w[za] & d->zmax);
        if (d->ztst == 0) return ~1u;
        if (d->ztst == 2 && !(z >= zd)) return ~1u;
        if (d->ztst == 3 && !(z > zd)) return ~1u;
    }
    return za;
}

/* ---- setup ---- */

static u16 (*tab32_for(int psm))[64]
{
    return (psm & 0x30) == 0x30 ? gs_tabz32 : gs_tab32;
}
static u16 (*tab16_for(int psm))[64]
{
    switch (psm) {
    case GS_PSMCT16S: return gs_tab16s;
    case GS_PSMZ16: return gs_tabz16;
    case GS_PSMZ16S: return gs_tabz16s;
    default: return gs_tab16;
    }
}

static int is16(int psm)
{
    return psm == GS_PSMCT16 || psm == GS_PSMCT16S || psm == GS_PSMZ16 || psm == GS_PSMZ16S;
}

static void setup(void)
{
    u64 attr = (gs.prmodecont & 1) ? gs.prim : gs.prmode;
    const GSContext *c;
    u64 t0, f, z, te, al;
    int i, j, tw, th;

    D.prim = (int)(gs.prim & 7);
    D.iip = (int)(attr >> 3) & 1;
    D.tme = (int)(attr >> 4) & 1;
    D.fge = (int)(attr >> 5) & 1;
    D.abe = (int)(attr >> 6) & 1;
    D.fst = (int)(attr >> 8) & 1;
    c = &gs.ctx[(attr >> 9) & 1];

    f = c->frame;
    D.fpsm = GS_BITS(f, 24, 6);
    D.f16 = is16(D.fpsm);
    D.ft32 = tab32_for(D.fpsm);
    D.ft16 = tab16_for(D.fpsm);
    D.fbp = GS_BITS(f, 0, 9) * 32;
    D.fbw = GS_BITS(f, 16, 6);
    D.fbmsk = (u32)(f >> 32);
    D.fbmsk16 = ((D.fbmsk >> 3) & 0x1f) | ((D.fbmsk >> 11) & 0x1f) << 5 |
                ((D.fbmsk >> 19) & 0x1f) << 10 | (D.fbmsk >> 31) << 15;
    D.fa24 = D.fpsm == GS_PSMCT24 || D.fpsm == GS_PSMZ24;

    z = c->zbuf;
    D.zpsm = GS_BITS(z, 24, 4) | 0x30;
    D.z16 = is16(D.zpsm);
    D.zt32 = tab32_for(D.zpsm);
    D.zt16 = tab16_for(D.zpsm);
    D.zbp = GS_BITS(z, 0, 9) * 32;
    D.zmax = D.zpsm == GS_PSMZ32 ? 0xffffffffu : D.zpsm == GS_PSMZ24 ? 0xffffffu : 0xffffu;

    te = c->test;
    D.ate = te & 1;
    D.atst = GS_BITS(te, 1, 3);
    D.aref = GS_BITS(te, 4, 8);
    D.afail = GS_BITS(te, 12, 2);
    D.date = GS_BITS(te, 14, 1);
    D.datm = GS_BITS(te, 15, 1);
    {
        int zte = GS_BITS(te, 16, 1);
        D.ztst = GS_BITS(te, 17, 2);
        /* ZTE=0 is prohibited on hardware; treat as no Z access at all */
        D.ztest = zte && D.ztst != 1;
        D.zwrite = zte && !GS_BITS(z, 32, 1);
    }

    D.scx0 = GS_BITS(c->scissor, 0, 11);
    D.scx1 = GS_BITS(c->scissor, 16, 11);
    D.scy0 = GS_BITS(c->scissor, 32, 11);
    D.scy1 = GS_BITS(c->scissor, 48, 11);
    D.ofx = GS_BITS(c->xyoffset, 0, 16);
    D.ofy = GS_BITS(c->xyoffset, 32, 16);

    al = c->alpha;
    D.ba = GS_BITS(al, 0, 2); D.bb = GS_BITS(al, 2, 2);
    D.bc = GS_BITS(al, 4, 2); D.bd = GS_BITS(al, 6, 2);
    D.fix = GS_BITS(al, 32, 8);
    if (D.ba == 3) D.ba = 2;
    if (D.bb == 3) D.bb = 2;
    if (D.bd == 3) D.bd = 2;
    if (D.bc == 3) D.bc = 2;
    /* AA1 (antialiasing) is treated as alpha blending on */
    if ((attr >> 7) & 1) D.abe = 1;
    D.colclamp = (int)(gs.colclamp & 1);
    D.pabe = (int)(gs.pabe & 1);
    D.fba = (int)(c->fba & 1) && !D.fa24;
    D.dthe = (int)(gs.dthe & 1);
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            int v = (int)((gs.dimx >> (i * 16 + j * 4)) & 7);
            D.dm[i][j] = v >= 4 ? v - 8 : v;
        }

    D.fogr = (int)(gs.fogcol & 255);
    D.fogg = (int)((gs.fogcol >> 8) & 255);
    D.fogb = (int)((gs.fogcol >> 16) & 255);

    D.need_lod = 0;
    if (D.tme) {
        t0 = c->tex0;
        D.tpsm = GS_BITS(t0, 20, 6);
        tw = GS_BITS(t0, 26, 4); th = GS_BITS(t0, 30, 4);
        if (tw > 10) tw = 10;
        if (th > 10) th = 10;
        D.lv[0].bp = GS_TEX0_TBP(t0);
        D.lv[0].bw = GS_TEX0_TBW(t0);
        D.lv[0].w = 1 << tw;
        D.lv[0].h = 1 << th;
        D.tcc = GS_BITS(t0, 34, 1);
        D.tfx = GS_BITS(t0, 35, 2);
        D.wms = GS_BITS(c->clamp, 0, 2);
        D.wmt = GS_BITS(c->clamp, 2, 2);
        D.minu = GS_BITS(c->clamp, 4, 10);
        D.maxu = GS_BITS(c->clamp, 14, 10);
        D.minv = GS_BITS(c->clamp, 24, 10);
        D.maxv = GS_BITS(c->clamp, 34, 10);
        D.lcm = GS_BITS(c->tex1, 0, 1);
        D.mxl = GS_BITS(c->tex1, 2, 3);
        D.mmag = GS_BITS(c->tex1, 5, 1);
        D.mmin = GS_BITS(c->tex1, 6, 3);
        D.l = GS_BITS(c->tex1, 19, 2);
        D.k = (float)((s32)(GS_BITS(c->tex1, 32, 12) << 20) >> 20) / 16.0f;
        if (D.mxl > 6) D.mxl = 6;
        for (i = 1; i <= D.mxl; i++) {
            u64 m = i <= 3 ? c->miptbp1 : c->miptbp2;
            int k = (i - 1) % 3;
            D.lv[i].bp = GS_BITS(m, k * 20, 14);
            D.lv[i].bw = GS_BITS(m, k * 20 + 14, 6);
            D.lv[i].w = D.lv[0].w >> i ? D.lv[0].w >> i : 1;
            D.lv[i].h = D.lv[0].h >> i ? D.lv[0].h >> i : 1;
        }
        /* the filter choice needs LOD unless MMAG and MMIN agree */
        D.need_lod = !(D.mmin <= 1 && D.mmin == D.mmag);
        D.ta0 = (int)(gs.texa & 255);
        D.aem = (int)(gs.texa >> 15) & 1;
        D.ta1 = (int)((gs.texa >> 32) & 255);
        if (D.tpsm == GS_PSMT8 || D.tpsm == GS_PSMT4 || D.tpsm == GS_PSMT8H ||
            D.tpsm == GS_PSMT4HL || D.tpsm == GS_PSMT4HH) {
            /* the palette depends on PSM, CPSM, CSA, TEXA and the CLUT */
            static u64 key_tex, key_texa, key_gen;
            static int key_ok;
            u64 kt = t0 & ((0x3full << 20) | (0xbull << 51) | (0x1full << 56));
            if (!key_ok || kt != key_tex || gs.texa != key_texa || gs.clut_gen != key_gen) {
                build_pal(&D, t0);
                key_tex = kt; key_texa = gs.texa; key_gen = gs.clut_gen; key_ok = 1;
            }
        }
    }
}

static inline float lod_of(float q)
{
    float lod;
    if (!D.need_lod) return 0.0f;
    if (D.lcm) return D.k;
    q = fabsf(q);
    if (q <= 0.0f) q = 1e-30f;
    lod = -log2f(q) * (float)(1 << D.l) + D.k;
    return lod;
}

/* ---- texture coordinates of a fragment ---- */

/* floor() for values in the s32 range, without the libm call (the same
 * result as (s32)floor(x) wherever that one is defined) */
static inline s32 ffloor(double x)
{
    s32 i = (s32)x;
    return i - (x < (double)i);
}

/* u, v in texels (FST=1); s, t, q the STQ values (FST=0) */
static inline void texcoord(Frag *fr, double s, double t, double q, double u, double v)
{
    if (D.fst) {
        fr->tu = ffloor(u * 256.0);
        fr->tv = ffloor(v * 256.0);
        fr->lod = D.need_lod ? lod_of(1.0f) : 0.0f;
    } else {
        double iq = q != 0.0 ? 1.0 / q : 0.0;
        fr->tu = ffloor(s * iq * D.lv[0].w * 256.0);
        fr->tv = ffloor(t * iq * D.lv[0].h * 256.0);
        fr->lod = D.need_lod ? lod_of((float)q) : 0.0f;
    }
}

/* ---- primitives ---- */

static inline s32 ceil16(s32 v) { return (v + 15) >> 4; }

static void draw_point(const GSVertex *v)
{
    Frag fr;
    s32 x = ceil16(v->x - D.ofx), y = ceil16(v->y - D.ofy);
    if (x < D.scx0 || x > D.scx1 || y < D.scy0 || y > D.scy1) return;
    begin_prim(x, x, y, y);
    fr.r = v->r; fr.g = v->g; fr.b = v->b; fr.a = v->a; fr.f = v->f; fr.z = v->z;
    fr.lod = 0; fr.tu = fr.tv = 0;
    if (D.tme) texcoord(&fr, v->s, v->t, v->q, v->u / 16.0, v->v / 16.0);
    gs.stats.pixels++;
    pixel(&D, x, y, &fr);
}

/* ceil(n / d) for d > 0 */
static inline s64 ceil_div(s64 n, s64 d) { return n >= 0 ? (n + d - 1) / d : -((-n) / d); }

/* A sprite that only stores one colour (and Z): no texture, fog, alpha
 * test, destination alpha test, blending, dithering, FBA or masks, a
 * 32-bit frame, no Z test. What pixel() does for it, without the
 * per-pixel pipeline: the clears of every frame. */
static int fill_only(void)
{
    return !D.tme && !D.fge && !D.abe && (!D.ate || D.atst == 1) &&
           !D.date && !D.fba && !D.fbmsk && D.fpsm == GS_PSMCT32 &&
           !D.ztest && (!D.zwrite || !D.z16);
}

static void fill_rect(s32 px0, s32 px1, s32 py0, s32 py1, const GSVertex *c)
{
    u32 col = (u32)c->r | (u32)c->g << 8 | (u32)c->b << 16 | (u32)c->a << 24;
    u32 z = c->z > D.zmax ? D.zmax : c->z;
    s32 px, py;
    for (py = py0; py <= py1; py++) {
        for (px = px0; px <= px1; px++)
            gs_mem.w[gs_a32(D.ft32, D.fbp, D.fbw, (u32)px, (u32)py)] = col;
        if (!D.zwrite)
            continue;
        for (px = px0; px <= px1; px++) {
            u32 za = gs_a32(D.zt32, D.zbp, D.fbw, (u32)px, (u32)py);
            if (D.zmax != 0xffffffffu)
                gs_mem.w[za] = (gs_mem.w[za] & 0xff000000u) | z;
            else
                gs_mem.w[za] = z;
        }
    }
}

static void draw_sprite(const GSVertex *a, const GSVertex *b)
{
    s32 x0 = a->x - D.ofx, x1 = b->x - D.ofx, y0 = a->y - D.ofy, y1 = b->y - D.ofy;
    double s0 = a->s, s1 = b->s, t0 = a->t, t1 = b->t;
    s32 u0 = a->u, u1 = b->u, v0 = a->v, v1 = b->v;
    s32 px0, px1, py0, py1, px, py;
    s64 su = 0, sv = 0;   /* 32.32 texel*256 steps per 1/16 pixel */
    Frag fr;
    if (x0 > x1) { s32 k = x0; double d; x0 = x1; x1 = k; k = u0; u0 = u1; u1 = k;
                   d = s0; s0 = s1; s1 = d; }
    if (y0 > y1) { s32 k = y0; double d; y0 = y1; y1 = k; k = v0; v0 = v1; v1 = k;
                   d = t0; t0 = t1; t1 = d; }
    px0 = ceil16(x0); px1 = ceil16(x1) - 1;
    py0 = ceil16(y0); py1 = ceil16(y1) - 1;
    if (px0 < D.scx0) px0 = D.scx0;
    if (px1 > D.scx1) px1 = D.scx1;
    if (py0 < D.scy0) py0 = D.scy0;
    if (py1 > D.scy1) py1 = D.scy1;
    if (px0 > px1 || py0 > py1) return;
    begin_prim(px0, px1, py0, py1);
    fr.r = b->r; fr.g = b->g; fr.b = b->b; fr.a = b->a; fr.f = b->f; fr.z = b->z;
    fr.lod = D.need_lod ? lod_of(D.fst ? 1.0f : b->q) : 0.0f;
    fr.tu = fr.tv = 0;
    gs.stats.pixels += (u64)(px1 - px0 + 1) * (u64)(py1 - py0 + 1);
    if (fill_only()) {
        fill_rect(px0, px1, py0, py1, b);
        return;
    }
    if (D.tme && D.fst) {
        /* UV (10.4) interpolated in 32.32 fixed point; the step is rounded
         * up so a texel boundary that is hit exactly is never missed */
        if (x1 > x0) su = ceil_div((s64)(u1 - u0) * 16 * 4294967296LL, x1 - x0);
        if (y1 > y0) sv = ceil_div((s64)(v1 - v0) * 16 * 4294967296LL, y1 - y0);
    }
    for (py = py0; py <= py1; py++) {
        s64 vv = ((s64)v0 * 16 << 32) + sv * (py * 16 - y0);
        s64 uu = ((s64)u0 * 16 << 32) + su * (px0 * 16 - x0), du = su * 16;
        double fy = y1 > y0 ? (double)(py * 16 - y0) / (double)(y1 - y0) : 0.0;
        fr.tv = (s32)(vv >> 32);
        if (!D.tme) {
            for (px = px0; px <= px1; px++) pixel(&D, px, py, &fr);
        } else if (D.fst) {
            for (px = px0; px <= px1; px++, uu += du) {
                fr.tu = (s32)(uu >> 32);
                pixel(&D, px, py, &fr);
            }
        } else {
            double q = b->q != 0.0f ? 1.0 / b->q : 0.0;
            double tv = (t0 + (t1 - t0) * fy) * q * D.lv[0].h * 256.0;
            double ds = x1 > x0 ? (s1 - s0) * 16.0 / (double)(x1 - x0) : 0.0;
            double s = s0 + ds / 16.0 * (double)(px0 * 16 - x0);
            double k = q * D.lv[0].w * 256.0;
            fr.tv = ffloor(tv);
            for (px = px0; px <= px1; px++, s += ds) {
                fr.tu = ffloor(s * k);
                pixel(&D, px, py, &fr);
            }
        }
    }
}

/* attribute indices for interpolation */
enum { AR, AG, AB, AA, AF, AZ, AS, AT, AQ, AN };

static void vattr(const GSVertex *v, double *o)
{
    o[AR] = v->r; o[AG] = v->g; o[AB] = v->b; o[AA] = v->a; o[AF] = v->f;
    o[AZ] = v->z;
    if (D.fst) { o[AS] = v->u / 16.0; o[AT] = v->v / 16.0; o[AQ] = 1.0; }
    else { o[AS] = v->s; o[AT] = v->t; o[AQ] = v->q; }
}

static void frag_from(Frag *fr, const double *a, const GSVertex *flat)
{
    double z = a[AZ];
    if (D.iip) {
        fr->r = clamp255((int)(a[AR] + 1e-3)); fr->g = clamp255((int)(a[AG] + 1e-3));
        fr->b = clamp255((int)(a[AB] + 1e-3)); fr->a = clamp255((int)(a[AA] + 1e-3));
    } else {
        fr->r = flat->r; fr->g = flat->g; fr->b = flat->b; fr->a = flat->a;
    }
    fr->f = clamp255((int)(a[AF] + 1e-3));
    fr->z = z <= 0.0 ? 0 : z >= 4294967295.0 ? 0xffffffffu : (u32)z;
    fr->lod = 0;
    fr->tu = fr->tv = 0;
    if (D.tme) {
        if (D.fst) texcoord(fr, 0, 0, 1, a[AS], a[AT]);
        else texcoord(fr, a[AS], a[AT], a[AQ], 0, 0);
    }
}

static void draw_line(const GSVertex *a, const GSVertex *b)
{
    s32 x0 = a->x - D.ofx, y0 = a->y - D.ofy, x1 = b->x - D.ofx, y1 = b->y - D.ofy;
    s32 dx = x1 - x0, dy = y1 - y0;
    double A0[AN], A1[AN], at[AN];
    int major_x = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy);
    s32 lo, hi, p;
    int i;
    Frag fr;
    vattr(a, A0); vattr(b, A1);
    begin_prim(D.scx0, D.scx1, D.scy0, D.scy1);
    if (major_x) {
        if (!dx) return;
        lo = ceil16(dx > 0 ? x0 : x1); hi = ceil16(dx > 0 ? x1 : x0);
    } else {
        if (!dy) return;
        lo = ceil16(dy > 0 ? y0 : y1); hi = ceil16(dy > 0 ? y1 : y0);
    }
    for (p = lo; p < hi; p++) {
        double f = major_x ? (double)(p * 16 - x0) / dx : (double)(p * 16 - y0) / dy;
        s32 px, py;
        if (major_x) { px = p; py = (s32)floor((y0 + f * dy) / 16.0 + 0.5); }
        else { py = p; px = (s32)floor((x0 + f * dx) / 16.0 + 0.5); }
        if (px < D.scx0 || px > D.scx1 || py < D.scy0 || py > D.scy1) continue;
        for (i = 0; i < AN; i++) at[i] = A0[i] + (A1[i] - A0[i]) * f;
        frag_from(&fr, at, b);
        gs.stats.pixels++;
        pixel(&D, px, py, &fr);
    }
}

static void draw_tri(const GSVertex *v0, const GSVertex *v1, const GSVertex *v2)
{
    s64 x0 = v0->x - D.ofx, y0 = v0->y - D.ofy;
    s64 x1 = v1->x - D.ofx, y1 = v1->y - D.ofy;
    s64 x2 = v2->x - D.ofx, y2 = v2->y - D.ofy;
    s64 area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    const GSVertex *flat = v2;
    double A0[AN], A1[AN], A2[AN], gx[AN], gy[AN], row[AN];
    s64 ex[3], ey[3], ec[3];   /* E(P) = ex*Px + ey*Py + ec, > 0 inside */
    int bias[3], i;
    s64 minx, maxx, miny, maxy;
    s32 px0, px1, py0, py1, px, py;
    Frag fr;

    if (area == 0) return;
    if (area < 0) {
        const GSVertex *t = v1; v1 = v2; v2 = t;
        { s64 k = x1; x1 = x2; x2 = k; k = y1; y1 = y2; y2 = k; }
        area = -area;
    }
    {
        s64 ax[3] = { x0, x1, x2 }, ay[3] = { y0, y1, y2 };
        for (i = 0; i < 3; i++) {
            int j = (i + 1) % 3;
            /* E = (bx-ax)(Py-ay) - (by-ay)(Px-ax) */
            ex[i] = -(ay[j] - ay[i]);
            ey[i] = ax[j] - ax[i];
            ec[i] = -(ex[i] * ax[i] + ey[i] * ay[i]);
            bias[i] = (ex[i] > 0 || (ex[i] == 0 && ey[i] > 0)) ? 0 : -1;
        }
    }
    vattr(v0, A0); vattr(v1, A1); vattr(v2, A2);
    for (i = 0; i < AN; i++) {
        double d1 = A1[i] - A0[i], d2 = A2[i] - A0[i];
        gx[i] = (d1 * (double)(y2 - y0) - d2 * (double)(y1 - y0)) / (double)area * 16.0;
        gy[i] = (d2 * (double)(x1 - x0) - d1 * (double)(x2 - x0)) / (double)area * 16.0;
    }
    minx = x0 < x1 ? x0 : x1; if (x2 < minx) minx = x2;
    maxx = x0 > x1 ? x0 : x1; if (x2 > maxx) maxx = x2;
    miny = y0 < y1 ? y0 : y1; if (y2 < miny) miny = y2;
    maxy = y0 > y1 ? y0 : y1; if (y2 > maxy) maxy = y2;
    px0 = (s32)((minx + 15) >> 4); px1 = (s32)(maxx >> 4);
    py0 = (s32)((miny + 15) >> 4); py1 = (s32)(maxy >> 4);
    if (px0 < D.scx0) px0 = D.scx0;
    if (px1 > D.scx1) px1 = D.scx1;
    if (py0 < D.scy0) py0 = D.scy0;
    if (py1 > D.scy1) py1 = D.scy1;
    if (px0 > px1 || py0 > py1) return;
    begin_prim(px0, px1, py0, py1);

    /* pixel() reads RGBA only with Gouraud (else the flat colour), F with
     * fog, Z with a Z test or write, STQ/UV with a texture */
    int need_c = D.iip, need_f = D.fge, need_z = D.ztest || D.zwrite;
    int need_t = D.tme;
    fr.r = flat->r; fr.g = flat->g; fr.b = flat->b; fr.a = flat->a;
    fr.f = 0; fr.z = 0; fr.lod = 0; fr.tu = fr.tv = 0;

    for (py = py0; py <= py1; py++) {
        s64 e[3];
        s64 P_y = (s64)py * 16, P_x = (s64)px0 * 16;
        s32 sx = px0, ex_end = px1;
        /* clip the span against each edge: E(px) = e0 + ex*16*(px-px0) */
        for (i = 0; i < 3; i++) {
            e[i] = ex[i] * P_x + ey[i] * P_y + ec[i] + bias[i];
            /* inside: e + 16*ex*k >= 0 (with bias folded: > 0 for non-topleft) */
        }
        {
            /* find the inclusive range of k where all e_i + 16*ex_i*k >= 0
             * (bias -1 turns >0 into >=0 for integer E) */
            s64 klo = 0, khi = (s64)px1 - px0;
            for (i = 0; i < 3 && klo <= khi; i++) {
                s64 s = 16 * ex[i];
                if (s == 0) { if (e[i] < 0) klo = khi + 1; }
                else if (s > 0) {
                    /* k >= ceil(-e/s) */
                    s64 n = -e[i], k;
                    k = n >= 0 ? (n + s - 1) / s : -((-n) / s);
                    if (k > klo) klo = k;
                } else {
                    /* e + s*k >= 0 -> k <= floor(e / -s) */
                    s64 d = -s, k;
                    k = e[i] >= 0 ? e[i] / d : -((-e[i] + d - 1) / d);
                    if (k < khi) khi = k;
                }
            }
            if (klo > khi) continue;
            sx = px0 + (s32)klo;
            ex_end = px0 + (s32)khi;
        }
        for (i = 0; i < AN; i++)
            row[i] = A0[i] + gx[i] * ((double)sx - (double)x0 / 16.0) +
                     gy[i] * ((double)py - (double)y0 / 16.0);
        gs.stats.pixels += (u64)(ex_end - sx + 1);
        for (px = sx; px <= ex_end; px++) {
            if (need_c) {
                fr.r = clamp255((int)(row[AR] + 1e-3));
                fr.g = clamp255((int)(row[AG] + 1e-3));
                fr.b = clamp255((int)(row[AB] + 1e-3));
                fr.a = clamp255((int)(row[AA] + 1e-3));
                row[AR] += gx[AR]; row[AG] += gx[AG];
                row[AB] += gx[AB]; row[AA] += gx[AA];
            }
            if (need_f) {
                fr.f = clamp255((int)(row[AF] + 1e-3));
                row[AF] += gx[AF];
            }
            u32 za = ~0u;
            if (need_z) {
                double z = row[AZ];
                fr.z = z <= 0.0 ? 0 : z >= 4294967295.0 ? 0xffffffffu : (u32)z;
                row[AZ] += gx[AZ];
                za = ztest_at(&D, px, py, fr.z);
                if (za == ~1u) {
                    if (need_t) { row[AS] += gx[AS]; row[AT] += gx[AT]; row[AQ] += gx[AQ]; }
                    continue;
                }
            }
            if (need_t) {
                if (D.fst) texcoord(&fr, 0, 0, 1, row[AS], row[AT]);
                else texcoord(&fr, row[AS], row[AT], row[AQ], 0, 0);
                row[AS] += gx[AS]; row[AT] += gx[AT]; row[AQ] += gx[AQ];
            }
            pixel_z(&D, px, py, &fr, za);
        }
    }
}

/* ---- the vertex queue ---- */

void gs_vertex_kick(int draw)
{
    int prim = (int)(gs.prim & 7);
    static const int need[8] = { 1, 2, 2, 3, 3, 3, 2, 1 };
    const GSVertex *q[3];
    if (prim == 7) return;
    if (++gs.nv < need[prim]) return;
    if (draw) {
        int k;
        for (k = 0; k < gs.nv; k++) q[k] = &gs.vq[gs.qs[k]];
        gs.stats.prims++;
        if (gs_hw_on) {
            gs_hw_kick(prim, q);
        } else {
            setup();
            switch (prim) {
            case GS_POINT: draw_point(q[0]); break;
            case GS_LINE: case GS_LINESTRIP: draw_line(q[0], q[1]); break;
            case GS_TRIANGLE: case GS_TRISTRIP: case GS_TRIFAN:
                draw_tri(q[0], q[1], q[2]); break;
            case GS_SPRITE: draw_sprite(q[0], q[1]); break;
            }
        }
    }
    switch (prim) {
    case GS_LINESTRIP: gs.qs[0] = gs.qs[1]; gs.nv = 1; break;
    case GS_TRISTRIP: gs.qs[0] = gs.qs[1]; gs.qs[1] = gs.qs[2]; gs.nv = 2; break;
    case GS_TRIFAN: gs.qs[1] = gs.qs[2]; gs.nv = 2; break;
    default: gs.nv = 0; break;
    }
}
