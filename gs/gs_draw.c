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
} Draw;

static Draw D;

/* ---- texel decode ---- */

static inline u32 exp16(u32 c)
{
    u32 r = (c & 0x1f) << 3, g = ((c >> 5) & 0x1f) << 3, b = ((c >> 10) & 0x1f) << 3;
    u32 a;
    if (c & 0x8000) a = (u32)D.ta1;
    else a = (D.aem && !(c & 0x7fff)) ? 0 : (u32)D.ta0;
    return r | g << 8 | b << 16 | a << 24;
}

static inline u32 exp24(u32 c)
{
    c &= 0xffffff;
    return c | (u32)((D.aem && !c) ? 0 : D.ta0) << 24;
}

/* the palette for this primitive, from the CLUT buffer */
static void build_pal(u64 tex0)
{
    int psm = GS_BITS(tex0, 20, 6), cpsm = GS_BITS(tex0, 51, 4), csa = GS_BITS(tex0, 56, 5);
    int eight = psm == GS_PSMT8 || psm == GS_PSMT8H;
    int n = eight ? 256 : 16, i;
    int off = eight ? 0 : (cpsm == GS_PSMCT32 ? (csa & 15) : csa) * 16;
    for (i = 0; i < n; i++) {
        if (cpsm == GS_PSMCT32 || cpsm == GS_PSMCT24) {
            int j = (off + i) & 255;
            D.pal[i] = gs.clut[j] | (u32)gs.clut[256 + j] << 16;
        } else {
            D.pal[i] = exp16(gs.clut[(off + i) & 511]);
        }
    }
}

static inline u32 texel(const TexLevel *t, int u, int v)
{
    u32 w;
    switch (D.tpsm) {
    case GS_PSMCT32: return gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
    case GS_PSMZ32: return gs_mem.w[gs_a32(gs_tabz32, t->bp, t->bw, u, v)];
    case GS_PSMCT24: return exp24(gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)]);
    case GS_PSMZ24: return exp24(gs_mem.w[gs_a32(gs_tabz32, t->bp, t->bw, u, v)]);
    case GS_PSMCT16: return exp16(gs_mem.h[gs_a16(gs_tab16, t->bp, t->bw, u, v)]);
    case GS_PSMCT16S: return exp16(gs_mem.h[gs_a16(gs_tab16s, t->bp, t->bw, u, v)]);
    case GS_PSMZ16: return exp16(gs_mem.h[gs_a16(gs_tabz16, t->bp, t->bw, u, v)]);
    case GS_PSMZ16S: return exp16(gs_mem.h[gs_a16(gs_tabz16s, t->bp, t->bw, u, v)]);
    case GS_PSMT8: return D.pal[gs_mem.b[gs_a8(t->bp, t->bw, u, v)]];
    case GS_PSMT4: {
        u32 a = gs_a4(t->bp, t->bw, u, v);
        return D.pal[(gs_mem.b[a >> 1] >> ((a & 1) * 4)) & 15];
    }
    case GS_PSMT8H:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return D.pal[w >> 24];
    case GS_PSMT4HL:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return D.pal[(w >> 24) & 15];
    case GS_PSMT4HH:
        w = gs_mem.w[gs_a32(gs_tab32, t->bp, t->bw, u, v)];
        return D.pal[w >> 28];
    default: return 0;
    }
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

/* tu, tv: texel coordinates * 256 (texel i spans [i, i+1)) */
static u32 sample(s32 tu, s32 tv, int linear, int lvl)
{
    const TexLevel *t = &D.lv[lvl];
    int mnu = D.minu >> lvl, mxu = D.maxu >> lvl, mnv = D.minv >> lvl, mxv = D.maxv >> lvl;
    if (D.wms == 3) { mnu = D.minu; mxu = D.maxu >> lvl; }
    if (D.wmt == 3) { mnv = D.minv; mxv = D.maxv >> lvl; }
    tu >>= lvl; tv >>= lvl;
    if (!linear) {
        int u = wrap(fdiv256(tu), t->w, D.wms, mnu, mxu);
        int v = wrap(fdiv256(tv), t->h, D.wmt, mnv, mxv);
        return texel(t, u, v);
    } else {
        s32 uu = tu - 128, vv = tv - 128;
        int u0 = fdiv256(uu), v0 = fdiv256(vv);
        u32 fu = (u32)uu & 255, fv = (u32)vv & 255;
        int ua = wrap(u0, t->w, D.wms, mnu, mxu), ub = wrap(u0 + 1, t->w, D.wms, mnu, mxu);
        int va = wrap(v0, t->h, D.wmt, mnv, mxv), vb = wrap(v0 + 1, t->h, D.wmt, mnv, mxv);
        u32 c00 = texel(t, ua, va), c10 = texel(t, ub, va);
        u32 c01 = texel(t, ua, vb), c11 = texel(t, ub, vb);
        u32 out = 0;
        int sh;
        for (sh = 0; sh < 32; sh += 8) {
            u32 a = (c00 >> sh) & 255, b = (c10 >> sh) & 255;
            u32 c = (c01 >> sh) & 255, d = (c11 >> sh) & 255;
            u32 top = a * (256 - fu) + b * fu, bot = c * (256 - fu) + d * fu;
            out |= ((top * (256 - fv) + bot * fv) >> 16) << sh;
        }
        return out;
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

static void pixel(int x, int y, Frag *fr)
{
    int r = fr->r, g = fr->g, b = fr->b, a = fr->a;
    int fbw = 1, zbw = D.zwrite, rgbonly = 0;
    u32 fa = 0, za = 0, dst = 0;
    int dr = 0, dg = 0, db = 0, da = 0;

    gs.stats.pixels++;
    if (D.tme) {
        int linear, lvl = 0;
        u32 t;
        if (fr->lod > 0.0f) {
            linear = D.mmin == 1 || D.mmin >= 4;
            if (D.mmin >= 2 && D.mxl > 0) {
                lvl = (int)(fr->lod + 0.5f);
                if (lvl > D.mxl) lvl = D.mxl;
            }
        } else {
            linear = D.mmag;
        }
        t = sample(fr->tu, fr->tv, linear, lvl);
        {
            int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
            switch (D.tfx) {
            case 0: /* MODULATE */
                r = clamp255((tr * r) >> 7); g = clamp255((tg * g) >> 7);
                b = clamp255((tb * b) >> 7);
                if (D.tcc) a = clamp255((ta * a) >> 7);
                break;
            case 1: /* DECAL */
                r = tr; g = tg; b = tb;
                if (D.tcc) a = ta;
                break;
            case 2: /* HIGHLIGHT */
                r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a);
                b = clamp255(((tb * b) >> 7) + a);
                if (D.tcc) a = clamp255(ta + a);
                break;
            default: /* HIGHLIGHT2 */
                r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a);
                b = clamp255(((tb * b) >> 7) + a);
                if (D.tcc) a = ta;
                break;
            }
        }
    }
    if (D.fge) {
        int f = fr->f;
        r = (f * r + (255 - f) * D.fogr) >> 8;
        g = (f * g + (255 - f) * D.fogg) >> 8;
        b = (f * b + (255 - f) * D.fogb) >> 8;
    }
    /* alpha test */
    if (D.ate) {
        int pass;
        switch (D.atst) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = a < D.aref; break;
        case 3: pass = a <= D.aref; break;
        case 4: pass = a == D.aref; break;
        case 5: pass = a >= D.aref; break;
        case 6: pass = a > D.aref; break;
        default: pass = a != D.aref; break;
        }
        if (!pass) {
            switch (D.afail) {
            case 0: return;                       /* KEEP */
            case 1: zbw = 0; break;               /* FB_ONLY */
            case 2: fbw = 0; break;               /* ZB_ONLY */
            default: zbw = 0; rgbonly = 1; break; /* RGB_ONLY */
            }
        }
    }
    /* depth test */
    if (D.ztest || zbw) {
        u32 zd;
        za = D.z16 ? gs_a16(D.zt16, D.zbp, D.fbw, (u32)x, (u32)y)
                   : gs_a32(D.zt32, D.zbp, D.fbw, (u32)x, (u32)y);
        if (D.ztest) {
            zd = D.z16 ? gs_mem.h[za] : (gs_mem.w[za] & D.zmax);
            if (D.ztst == 0) return;
            if (D.ztst == 2 && !(fr->z >= zd)) return;
            if (D.ztst == 3 && !(fr->z > zd)) return;
        }
    }
    if (fbw) {
        fa = D.f16 ? gs_a16(D.ft16, D.fbp, D.fbw, (u32)x, (u32)y)
                   : gs_a32(D.ft32, D.fbp, D.fbw, (u32)x, (u32)y);
        if (D.f16) {
            dst = gs_mem.h[fa];
            dr = (dst & 0x1f) << 3; dg = ((dst >> 5) & 0x1f) << 3;
            db = ((dst >> 10) & 0x1f) << 3; da = (dst & 0x8000) ? 0x80 : 0;
        } else {
            dst = gs_mem.w[fa];
            dr = dst & 255; dg = (dst >> 8) & 255; db = (dst >> 16) & 255;
            da = D.fa24 ? 0x80 : (int)(dst >> 24);
        }
        /* destination alpha test */
        if (D.date && !D.fa24) {
            int bit = D.f16 ? (int)(dst >> 15) & 1 : (int)(dst >> 31);
            if (bit != D.datm) return;
        }
        if (D.abe && !(D.pabe && !(a & 0x80))) {
            int cs[3] = { r, g, b }, cd[3] = { dr, dg, db }, out[3];
            int c = D.bc == 0 ? a : D.bc == 1 ? da : D.fix;
            int i;
            for (i = 0; i < 3; i++) {
                int A = D.ba == 0 ? cs[i] : D.ba == 1 ? cd[i] : 0;
                int B = D.bb == 0 ? cs[i] : D.bb == 1 ? cd[i] : 0;
                int Dd = D.bd == 0 ? cs[i] : D.bd == 1 ? cd[i] : 0;
                out[i] = (((A - B) * c) >> 7) + Dd;
            }
            r = out[0]; g = out[1]; b = out[2];
        }
        if (D.dthe && D.f16) {
            int d = D.dm[y & 3][x & 3];
            r += d; g += d; b += d;
        }
        if (D.colclamp) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 255; g &= 255; b &= 255; }
        if (D.f16) {
            u32 v = (u32)(r >> 3) | (u32)(g >> 3) << 5 | (u32)(b >> 3) << 10 |
                    (u32)((a >> 7) & 1) << 15;
            u32 m = D.fbmsk16 | (rgbonly ? 0x8000u : 0);
            if (D.fba) v |= 0x8000;
            gs_mem.h[fa] = (u16)((v & ~m) | (dst & m));
        } else {
            u32 v = (u32)r | (u32)g << 8 | (u32)b << 16 | (u32)(a & 255) << 24;
            u32 m = D.fbmsk | ((rgbonly || D.fa24) ? 0xff000000u : 0);
            if (D.fba) v |= 0x80000000u;
            gs_mem.w[fa] = (v & ~m) | (dst & m);
        }
    }
    if (zbw) {
        u32 z = fr->z > D.zmax ? D.zmax : fr->z;
        if (D.z16) gs_mem.h[za] = (u16)z;
        else if (D.zmax != 0xffffffffu) gs_mem.w[za] = (gs_mem.w[za] & 0xff000000u) | z;
        else gs_mem.w[za] = z;
    }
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
        D.lv[0].bp = GS_BITS(t0, 0, 14);
        D.lv[0].bw = GS_BITS(t0, 14, 6);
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
            D.tpsm == GS_PSMT4HL || D.tpsm == GS_PSMT4HH)
            build_pal(t0);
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

/* u, v in texels (FST=1); s, t, q the STQ values (FST=0) */
static inline void texcoord(Frag *fr, double s, double t, double q, double u, double v)
{
    if (D.fst) {
        fr->tu = (s32)floor(u * 256.0);
        fr->tv = (s32)floor(v * 256.0);
        fr->lod = D.need_lod ? lod_of(1.0f) : 0.0f;
    } else {
        double iq = q != 0.0 ? 1.0 / q : 0.0;
        fr->tu = (s32)floor(s * iq * D.lv[0].w * 256.0);
        fr->tv = (s32)floor(t * iq * D.lv[0].h * 256.0);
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
    fr.r = v->r; fr.g = v->g; fr.b = v->b; fr.a = v->a; fr.f = v->f; fr.z = v->z;
    fr.lod = 0;
    if (D.tme) texcoord(&fr, v->s, v->t, v->q, v->u / 16.0, v->v / 16.0);
    pixel(x, y, &fr);
}

static void draw_sprite(const GSVertex *a, const GSVertex *b)
{
    s32 x0 = a->x - D.ofx, x1 = b->x - D.ofx, y0 = a->y - D.ofy, y1 = b->y - D.ofy;
    double s0 = a->s, s1 = b->s, t0 = a->t, t1 = b->t;
    double q0 = a->q, q1 = b->q;
    s32 u0 = a->u, u1 = b->u, v0 = a->v, v1 = b->v;
    s32 px0, px1, py0, py1, px, py;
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
    fr.r = b->r; fr.g = b->g; fr.b = b->b; fr.a = b->a; fr.f = b->f; fr.z = b->z;
    fr.lod = 0;
    (void)q0;
    for (py = py0; py <= py1; py++) {
        double fy = y1 > y0 ? (double)(py * 16 - y0) / (double)(y1 - y0) : 0.0;
        for (px = px0; px <= px1; px++) {
            if (D.tme) {
                double fx = x1 > x0 ? (double)(px * 16 - x0) / (double)(x1 - x0) : 0.0;
                if (D.fst) {
                    /* UV: exact integer interpolation in 1/16 texels, then *16 */
                    s64 du = (s64)(u1 - u0) * (px * 16 - x0), dv = (s64)(v1 - v0) * (py * 16 - y0);
                    s64 uu = (s64)u0 * 16 + (x1 > x0 ? du * 16 / (x1 - x0) : 0);
                    s64 vv = (s64)v0 * 16 + (y1 > y0 ? dv * 16 / (y1 - y0) : 0);
                    fr.tu = (s32)uu; fr.tv = (s32)vv;
                    fr.lod = D.need_lod ? lod_of(1.0f) : 0.0f;
                } else {
                    texcoord(&fr, s0 + (s1 - s0) * fx, t0 + (t1 - t0) * fy, q1, 0, 0);
                }
            }
            pixel(px, py, &fr);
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
        pixel(px, py, &fr);
    }
}

static void draw_tri(const GSVertex *v0, const GSVertex *v1, const GSVertex *v2)
{
    s64 x0 = v0->x - D.ofx, y0 = v0->y - D.ofy;
    s64 x1 = v1->x - D.ofx, y1 = v1->y - D.ofy;
    s64 x2 = v2->x - D.ofx, y2 = v2->y - D.ofy;
    s64 area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    const GSVertex *flat = v2;
    double A0[AN], A1[AN], A2[AN], gx[AN], gy[AN], row[AN], at[AN];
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
        for (px = sx; px <= ex_end; px++) {
            for (i = 0; i < AN; i++) at[i] = row[i];
            frag_from(&fr, at, flat);
            pixel(px, py, &fr);
            for (i = 0; i < AN; i++) row[i] += gx[i];
        }
    }
}

/* ---- the vertex queue ---- */

void gs_vertex_kick(const GSVertex *v, int draw)
{
    int prim = (int)(gs.prim & 7);
    static const int need[8] = { 1, 2, 2, 3, 3, 3, 2, 1 };
    if (prim == 7) return;
    gs.vq[gs.nv++] = *v;
    if (gs.nv < need[prim]) return;
    if (draw) {
        setup();
        gs.stats.prims++;
        switch (prim) {
        case GS_POINT: draw_point(&gs.vq[0]); break;
        case GS_LINE: case GS_LINESTRIP: draw_line(&gs.vq[0], &gs.vq[1]); break;
        case GS_TRIANGLE: case GS_TRISTRIP: case GS_TRIFAN:
            draw_tri(&gs.vq[0], &gs.vq[1], &gs.vq[2]); break;
        case GS_SPRITE: draw_sprite(&gs.vq[0], &gs.vq[1]); break;
        }
    }
    switch (prim) {
    case GS_LINESTRIP: gs.vq[0] = gs.vq[1]; gs.nv = 1; break;
    case GS_TRISTRIP: gs.vq[0] = gs.vq[1]; gs.vq[1] = gs.vq[2]; gs.nv = 2; break;
    case GS_TRIFAN: gs.vq[1] = gs.vq[2]; gs.nv = 2; break;
    default: gs.nv = 0; break;
    }
}
