/* gs_hw_pica.c -- the CPU side of a PICA200 texture (gs_hw_pica.h). */
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "gs_hw_pica.h"
#include "gs.h"

typedef uint32_t u32;

static unsigned char morton[64];
static int morton_ok;

/* n / d without a division (the ARM11 has none): n * ceil(2^30 / d) >> 30
 * is exact for n <= 255 * d, d <= 1020 (the error is n / 2^30 < 1 / d) */
static u32 recip[1021];
static u32 qdiv(u32 n, u32 d) { return (u32)((uint64_t)n * recip[d] >> 30); }

static void morton_init(void)
{
    int x, y;
    for (x = 1; x <= 1020; x++)
        recip[x] = ((1u << 30) + (u32)x - 1) / (u32)x;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            morton[y * 8 + x] = (unsigned char)((x & 1) | (y & 1) << 1 | (x & 2) << 1 |
                                                (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3);
    morton_ok = 1;
}

/* offset (in pixels) of window pixel (x, y) in a w x h tiled buffer:
 * rows are stored bottom-up (memory row = h - 1 - y), 8x8 Morton tiles */
static u32 tile_off(int x, int y, int w, int h)
{
    int ym = h - 1 - y;
    return (u32)((((ym >> 3) * (w >> 3) + (x >> 3)) << 6) + morton[((ym & 7) << 3) | (x & 7)]);
}

/* 0xAABBGGRR (GS byte order) -> PICA RGBA8 word 0xRRGGBBAA */
static u32 to_pica(u32 v)
{
    return v >> 24 | (v >> 8 & 0xff00u) | (v << 8 & 0xff0000u) | v << 24;
}

/* RGB for a fully transparent texel (alpha 0) at (x, y): the average of
 * its non-transparent neighbours (8-neighbourhood), or its own RGB when it
 * has none. The PICA filters straight (not premultiplied) colour, and
 * since res=native most sprites are drawn at half size, so bilinear
 * samples fall between texels: an opaque edge texel was mixed with the
 * transparent texel's own RGB, often the CLUT's colour-key blue, which
 * the GS blend (Cs-Cd)*As+Cd then showed as a fringe. Alpha is unchanged,
 * so the alpha test and the blend weights are the same. */
static u32 edge_rgb(const uint32_t *p, int w, int h, int x, int y)
{
    u32 r = 0, g = 0, b = 0, n = 0;
    int i, j;
    if (x > 0 && y > 0 && x + 1 < w && y + 1 < h) {
        /* inside, all neighbours clear (the common case): as it is */
        const uint32_t *c = p + (size_t)y * w + x;
        if (!((c[-w - 1] | c[-w] | c[-w + 1] | c[-1] | c[1] | c[w - 1] |
               c[w] | c[w + 1]) >> 24))
            return *c;
        {
            /* (red and blue summed in one word: 8 * 255 < 65536) */
            u32 q[8], rb = 0;
            q[0] = c[-w - 1]; q[1] = c[-w]; q[2] = c[-w + 1]; q[3] = c[-1];
            q[4] = c[1]; q[5] = c[w - 1]; q[6] = c[w]; q[7] = c[w + 1];
            for (i = 0; i < 8; i++)
                if (q[i] >> 24) {
                    rb += q[i] & 0x00ff00ffu;
                    g += q[i] >> 8 & 255;
                    n++;
                }
            return qdiv(rb & 0xffffu, n) | qdiv(g, n) << 8 | qdiv(rb >> 16, n) << 16;
        }
    }
    for (j = y > 0 ? -1 : 0; j <= (y + 1 < h ? 1 : 0); j++) {
        const uint32_t *row = p + (size_t)(y + j) * w;
        for (i = x > 0 ? -1 : 0; i <= (x + 1 < w ? 1 : 0); i++) {
            u32 v = row[x + i];
            if (!(v >> 24))
                continue;
            r += v & 255; g += (v >> 8) & 255; b += (v >> 16) & 255; n++;
        }
    }
    if (!n)
        return p[(size_t)y * w + x];
    return qdiv(r, n) | qdiv(g, n) << 8 | qdiv(b, n) << 16;
}

/* halved at most once: the 3DS's picture has half the GS's pixels each
 * way, so a 1024 texel wide texture of text (Select Monster's names) at
 * 256 was two texels to a pixel short */
static void box(int w, int h, int cap, int *bx, int *by)
{
    *bx = cap && w > cap && !(w & 1) ? 2 : 1;
    *by = cap && h > cap && !(h & 1) ? 2 : 1;
}

void gs_pica_tex_size(int w, int h, int cap, int *pw, int *ph)
{
    int bx, by;
    box(w, h, cap, &bx, &by);
    *pw = w / bx < 8 ? 8 : w / bx;
    *ph = h / by < 8 ? 8 : h / by;
}

static int tex_fill_(const uint32_t *rgba, int w, int h, int cap, uint32_t *d)
{
    int bx, by, dw, dh, pw, ph, fx, fy, x, y;
    static uint32_t *small;             /* the box-filtered picture */
    static size_t small_n;
    if (!morton_ok) morton_init();
    box(w, h, cap, &bx, &by);
    dw = w / bx; dh = h / by;
    pw = dw < 8 ? 8 : dw; ph = dh < 8 ? 8 : dh;
    if ((bx > 1 || by > 1) && small_n < (size_t)dw * dh) {
        free(small);
        small_n = (size_t)dw * dh;
        small = (uint32_t *)malloc(small_n * 4);
        if (!small) {
            small_n = 0;
            return 0;
        }
    }
    if (bx > 1 || by > 1) {
        int sh = 0;
        while ((1 << sh) < bx * by) sh++;
        for (y = 0; y < dh; y++)
            for (x = 0; x < dw; x++) {
                const uint32_t *q = rgba + (size_t)(y * by) * w + (size_t)x * bx;
                u32 c[4], wr = 0, wg = 0, wb = 0, al = 0;
                int i, n = 0;
                c[n++] = q[0];
                if (bx > 1) c[n++] = q[1];
                if (by > 1) {
                    c[n++] = q[w];
                    if (bx > 1) c[n++] = q[w + 1];
                }
                /* colour weighted by alpha; the plain mean if all clear,
                 * which the weighted one also is at one alpha */
                for (i = 1; i < n && !((c[i] ^ c[0]) >> 24); i++)
                    ;
                if (i == n) {
                    u32 m = 0x00ff00ffu, lo = 0, hi = 0;
                    for (i = 0; i < n; i++) {
                        lo += c[i] & m;
                        hi += c[i] >> 8 & m;
                    }
                    small[(size_t)y * dw + x] = (lo >> sh & m) | (hi >> sh & m) << 8;
                    continue;
                }
                for (i = 0; i < n; i++) {
                    u32 p = c[i] >> 24;
                    al += p;
                    wr += (c[i] & 255) * p;
                    wg += (c[i] >> 8 & 255) * p;
                    wb += (c[i] >> 16 & 255) * p;
                }
                small[(size_t)y * dw + x] = qdiv(wr, al) | qdiv(wg, al) << 8 | qdiv(wb, al) << 16 |
                                            (al >> sh) << 24;
            }
        rgba = small;
        w = dw;
        h = dh;
    }
    fx = pw / w; fy = ph / h;   /* small textures: each texel repeated */
    if (fx == 1 && fy == 1 && !((w | h) & 7)) {
        /* by tiles: the same texels in the buffer's order */
        static const unsigned char mx[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
        for (y = h - 1; y >= 0; y--) {
            int ym = h - 1 - y;
            const uint32_t *row = rgba + (size_t)y * w;
            uint32_t *o = d + ((size_t)(ym >> 3) * (w >> 3) << 6) + mx[ym & 7] * 2;
            for (x = 0; x < w; x += 8, o += 64) {
                int i;
                for (i = 0; i < 8; i++) {
                    u32 v = row[x + i];
                    if (!(v >> 24))
                        v = edge_rgb(rgba, w, h, x + i, y);
                    o[mx[i]] = to_pica(v);
                }
            }
        }
        return 1;
    }
    for (y = 0; y < ph; y++) {
        const uint32_t *row = rgba + (size_t)(y / fy) * w;
        for (x = 0; x < pw; x++) {
            u32 v = row[x / fx];
            if (!(v >> 24))
                v = edge_rgb(rgba, w, h, x / fx, y / fy);
            d[tile_off(x, y, pw, ph)] = to_pica(v);
        }
    }
    return 1;
}

/* ---- from palette indices ---- */

/* edge_rgb of the texel at (x, y), whose colour is clear */
static u32 edge_ix(const uint8_t *ix, const uint32_t *pal, int w, int h, int x, int y)
{
    const uint8_t *c = ix + (size_t)y * w + x;
    u32 rb = 0, g = 0, n = 0;
    int i, j;
    if (x > 0 && y > 0 && x + 1 < w && y + 1 < h) {
        u32 q[8];
        q[0] = pal[c[-w - 1]]; q[1] = pal[c[-w]]; q[2] = pal[c[-w + 1]]; q[3] = pal[c[-1]];
        q[4] = pal[c[1]]; q[5] = pal[c[w - 1]]; q[6] = pal[c[w]]; q[7] = pal[c[w + 1]];
        if (!((q[0] | q[1] | q[2] | q[3] | q[4] | q[5] | q[6] | q[7]) >> 24))
            return pal[*c];
        for (i = 0; i < 8; i++)
            if (q[i] >> 24) {
                rb += q[i] & 0x00ff00ffu;
                g += q[i] >> 8 & 255;
                n++;
            }
        return qdiv(rb & 0xffffu, n) | qdiv(g, n) << 8 | qdiv(rb >> 16, n) << 16;
    }
    for (j = y > 0 ? -1 : 0; j <= (y + 1 < h ? 1 : 0); j++)
        for (i = x > 0 ? -1 : 0; i <= (x + 1 < w ? 1 : 0); i++) {
            int k = c[j * w + i];
            if (!(pal[k] >> 24))
                continue;
            rb += pal[k] & 0x00ff00ffu;
            g += pal[k] >> 8 & 255;
            n++;
        }
    if (!n)
        return pal[*c];
    return qdiv(rb & 0xffffu, n) | qdiv(g, n) << 8 | qdiv(rb >> 16, n) << 16;
}

/* whether the tile whose bottom left texel is (x, y) is clear, and the
 * texels around it: each is then its own colour */
static int tile_clear(const uint8_t *ix, const uint8_t *clr, int w, int h, int x, int y)
{
    int x0 = x ? x - 1 : 0, x1 = x + 8 < w ? x + 9 : w, i;
    int y0 = y > 7 ? y - 8 : 0, y1 = y + 1 < h ? y + 1 : y;
    for (; y0 <= y1; y0++) {
        const uint8_t *r = ix + (size_t)y0 * w;
        for (i = x0; i < x1; i++)
            if (!clr[r[i]])
                return 0;
    }
    return 1;
}

/* a colour split in two words of 16-bit fields, to add up four of them */
typedef struct Split { u32 lo, hi; } Split;

/* the mean of n colours as tex_fill_'s halving has it */
static inline u32 mean(const u32 *c, int n, int sh)
{
    u32 wr = 0, wg = 0, wb = 0, al = 0;
    int i;
    for (i = 1; i < n && !((c[i] ^ c[0]) >> 24); i++)
        ;
    if (i == n) {
        u32 m = 0x00ff00ffu, lo = 0, hi = 0;
        for (i = 0; i < n; i++) {
            lo += c[i] & m;
            hi += c[i] >> 8 & m;
        }
        return (lo >> sh & m) | (hi >> sh & m) << 8;
    }
    for (i = 0; i < n; i++) {
        u32 p = c[i] >> 24;
        al += p;
        wr += (c[i] & 255) * p;
        wg += (c[i] >> 8 & 255) * p;
        wb += (c[i] >> 16 & 255) * p;
    }
    return qdiv(wr, al) | qdiv(wg, al) << 8 | qdiv(wb, al) << 16 | (al >> sh) << 24;
}

/* the mean of the bx x by texels at a, as the PICA has it; onea: every
 * colour of the palette has the same alpha */
static inline u32 halved(const uint8_t *a, const u32 *pp, const Split *sp, const uint32_t *pal,
                         int onea, int w, int bx, int by)
{
    const uint8_t *b = by > 1 ? a + w : a;
    int p = a[0], q = a[bx - 1], r = b[0], s = b[bx - 1], k = 0;
    u32 c[4];
    if (p == q && p == r && p == s)
        return pp[p];
    if (onea) {
        /* two colours counted twice are their mean too */
        const u32 m = 0x00ff00ffu;
        return ((sp[p].lo + sp[q].lo + sp[r].lo + sp[s].lo) >> 2 & m) |
               ((sp[p].hi + sp[q].hi + sp[r].hi + sp[s].hi) >> 2 & m) << 8;
    }
    c[k++] = pal[p];
    if (bx > 1) c[k++] = pal[q];
    if (by > 1) {
        c[k++] = pal[r];
        if (bx > 1) c[k++] = pal[s];
    }
    return to_pica(mean(c, k, k >> 1));
}

/* a tile's words go in 2x2 squares: their x and row (up from the bottom) */
static const uint8_t sqx[16] = { 0, 2, 0, 2, 4, 6, 4, 6, 0, 2, 0, 2, 4, 6, 4, 6 };
static const uint8_t sqy[16] = { 0, 0, 2, 2, 0, 0, 2, 2, 4, 4, 6, 6, 4, 4, 6, 6 };

/* edge_rgb with the texels as the PICA has them (alpha lowest); v is the
 * one at (x, y), clear */
static u32 edge_pp(const u32 *p, int w, int h, int x, int y, u32 v)
{
    const u32 *c = p + (size_t)y * w + x;
    u32 rb = 0, g = 0, n = 0, q[8];
    int i, j;
    if (x > 0 && y > 0 && x + 1 < w && y + 1 < h) {
        q[0] = c[-w - 1]; q[1] = c[-w]; q[2] = c[-w + 1]; q[3] = c[-1];
        q[4] = c[1]; q[5] = c[w - 1]; q[6] = c[w]; q[7] = c[w + 1];
    } else {
        memset(q, 0, sizeof q);
        for (j = -1; j <= 1; j++)
            for (i = -1; i <= 1; i++)
                if ((i || j) && x + i >= 0 && x + i < w && y + j >= 0 && y + j < h)
                    q[n++] = c[j * w + i];
        n = 0;
    }
    if (!((q[0] | q[1] | q[2] | q[3] | q[4] | q[5] | q[6] | q[7]) & 255u))
        return v;
    for (i = 0; i < 8; i++)
        if (q[i] & 255u) {
            rb += q[i] >> 8 & 0x00ff00ffu;
            g += q[i] >> 16 & 255u;
            n++;
        }
    return qdiv(rb >> 16, n) << 24 | qdiv(g, n) << 16 | qdiv(rb & 0xffffu, n) << 8;
}

/* a picture to be halved whose colours are either clear or of one alpha A
 * (at least 4): the text and the cards' pictures, most of the texels the
 * game has made. pic: dw x dh words of room */
#define HC_MAX 512
static void fill_half_clear(const uint8_t *ix, const uint32_t *pal, const u32 *pp, int n,
                            int w, int bx, int by, int dw, int dh, u32 A, u32 *pic, uint32_t *d)
{
    static Split sp[256];               /* 0 for the clear ones; hi: 1 << 28 besides */
    static uint8_t op[(HC_MAX / 8 + 2) * (HC_MAX / 8 + 2)], cl[sizeof op];   /* by tiles, a border */
    const u32 m = 0x00ff00ffu;
    const int tw = (dw >> 3) + 2;
    int x, y, i;
    for (i = 0; i < n; i++) {
        int c = !(pal[i] >> 24);
        sp[i].lo = c ? 0 : pp[i] & m;
        sp[i].hi = c ? 0 : (pp[i] >> 8 & m) | 1u << 28;
    }
    memset(op, 0, (size_t)tw * ((dh >> 3) + 2));
    memset(cl, 0, (size_t)tw * ((dh >> 3) + 2));
    for (y = 0; y < dh; y++) {
        const uint8_t *a = ix + (size_t)(y * by) * w, *b = by > 1 ? a + w : a;
        u32 *o = pic + (size_t)y * dw;
        int t = ((y >> 3) + 1) * tw + 1;
        for (x = 0; x < dw; x += 8, t++) {
            u32 any = 0, none = 0;
            for (i = 0; i < 8; ) {
                int p, q, r, s;
                u32 lo, hi, k, v;
                if (bx == 2 && !(i & 1)) {
                    /* two texels of one index */
                    u32 e, f;
                    memcpy(&e, a, 4);
                    memcpy(&f, b, 4);
                    if (e == f && e == (e >> 8 | e << 24)) {
                        v = pp[e & 255u];
                        o[0] = o[1] = v;
                        any |= v;
                        none |= (v & 255u) - 1;
                        o += 2; a += 4; b += 4; i += 2;
                        continue;
                    }
                }
                p = a[0]; q = a[bx - 1]; r = b[0]; s = b[bx - 1];
                lo = sp[p].lo + sp[q].lo + sp[r].lo + sp[s].lo;
                hi = sp[p].hi + sp[q].hi + sp[r].hi + sp[s].hi;
                k = hi >> 28;
                hi &= 0x0fffffffu;
                if (k == 4) {
                    v = (lo >> 2 & m) | (hi >> 2 & m) << 8;
                } else if (k) {
                    /* their mean, and k of 4 alphas A */
                    u32 R = hi >> 16, B = hi & 0xffffu, G = lo >> 16;
                    if (k == 2) { R >>= 1; G >>= 1; B >>= 1; }
                    else if (k == 3) { R = qdiv(R, 3); G = qdiv(G, 3); B = qdiv(B, 3); }
                    v = R << 24 | G << 16 | B << 8 | (k * A) >> 2;
                } else if (p == q && p == r && p == s) {
                    v = pp[p];
                } else {
                    v = (((pp[p] & m) + (pp[q] & m) + (pp[r] & m) + (pp[s] & m)) >> 2 & m) |
                        (((pp[p] >> 8 & m) + (pp[q] >> 8 & m) + (pp[r] >> 8 & m) + (pp[s] >> 8 & m)) >> 2 & m) << 8;
                }
                *o++ = v;
                any |= v;
                none |= (v & 255u) - 1;
                a += bx; b += bx; i++;
            }
            op[t] |= (any & 255u) != 0;
            cl[t] |= (uint8_t)(none >> 31);
        }
    }
    for (y = dh - 1; y >= 0; y -= 8)
        for (x = 0; x < dw; x += 8, d += 64) {
            const uint8_t *t = op + ((y >> 3) + 1) * tw + (x >> 3) + 1;
            int edges = cl[t - op] && (t[-tw - 1] | t[-tw] | t[-tw + 1] | t[-1] | t[0] | t[1] |
                                       t[tw - 1] | t[tw] | t[tw + 1]);
            uint32_t *o = d;
            for (i = 0; i < 16; i++, o += 4) {
                const u32 *a = pic + (size_t)(y - sqy[i]) * dw + x + sqx[i], *b = a - dw;
                u32 p = a[0], q = a[1], r = b[0], s = b[1];
                if (edges) {
                    int X = x + sqx[i], Y = y - sqy[i];
                    if (!(p & 255u)) p = edge_pp(pic, dw, dh, X, Y, p);
                    if (!(q & 255u)) q = edge_pp(pic, dw, dh, X + 1, Y, q);
                    if (!(r & 255u)) r = edge_pp(pic, dw, dh, X, Y - 1, r);
                    if (!(s & 255u)) s = edge_pp(pic, dw, dh, X + 1, Y - 1, s);
                }
                o[0] = p; o[1] = q; o[2] = r; o[3] = s;
            }
        }
}

static int fill_pal_(const uint8_t *ix, const uint32_t *pal, int n, int w, int h, int cap,
                     uint32_t *d)
{
    static u32 pp[256];                 /* the colours as the PICA has them */
    static Split sp[256];
    static uint8_t clr[256];
    int bx, by, dw, dh, x, y, i, clear = 0, onea = 1, two = 1;
    u32 A = 0;
    if (!morton_ok) morton_init();
    box(w, h, cap, &bx, &by);
    dw = w / bx; dh = h / by;
    for (i = 0; i < n; i++) {
        pp[i] = to_pica(pal[i]);
        clr[i] = !(pal[i] >> 24);
        clear |= clr[i];
        onea &= !((pal[i] ^ pal[0]) >> 24);
        if (pal[i] >> 24) {
            if (!A) A = pal[i] >> 24;
            two &= A == pal[i] >> 24;
        }
    }
    if (dw < 8 || dh < 8 || ((dw | dh) & 7) || (clear && (bx > 1 || by > 1))) {
        /* by way of the picture, halved already */
        static uint32_t *pic;
        static size_t pic_n;
        size_t k, m = (size_t)dw * dh;
        if (pic_n < m) {
            free(pic);
            pic = (uint32_t *)malloc(m * 4);
            pic_n = pic ? m : 0;
            if (!pic)
                return 0;
        }
        if ((bx > 1 || by > 1) && two && A >= 4 && dw >= 8 && dh >= 8 && !((dw | dh) & 7) &&
                dw <= HC_MAX && dh <= HC_MAX) {
            fill_half_clear(ix, pal, pp, n, w, bx, by, dw, dh, A, pic, d);
            return 1;
        }
        if (bx == 1 && by == 1)
            for (k = 0; k < m; k++)
                pic[k] = pal[ix[k]];
        else
            for (y = 0; y < dh; y++) {
                const uint8_t *q = ix + (size_t)(y * by) * w;
                uint32_t *o = pic + (size_t)y * dw;
                for (x = 0; x < dw; x++, q += bx) {
                    u32 c[4];
                    int a = q[0], m1 = q[bx - 1], m2 = by > 1 ? q[w] : a, m3 = by > 1 ? q[w + bx - 1] : m1;
                    if (a == m1 && a == m2 && a == m3) {
                        o[x] = pal[a];      /* (the mean of equal colours) */
                        continue;
                    }
                    c[0] = pal[a];
                    i = 1;
                    if (bx > 1) c[i++] = pal[m1];
                    if (by > 1) {
                        c[i++] = pal[m2];
                        if (bx > 1) c[i++] = pal[m3];
                    }
                    o[x] = mean(c, i, i >> 1);
                }
            }
        return tex_fill_(pic, dw, dh, 0, d);
    }
    if (bx > 1 || by > 1)
        for (i = 0; i < n; i++) {
            sp[i].lo = pp[i] & 0x00ff00ffu;
            sp[i].hi = pp[i] >> 8 & 0x00ff00ffu;
        }
    for (y = dh - 1; y >= 0; y -= 8)
        for (x = 0; x < dw; x += 8, d += 64) {
            uint32_t *o = d;
            if (bx == 1 && by == 1) {
                int edges = clear && !tile_clear(ix, clr, w, h, x, y);
                for (i = 0; i < 16; i++, o += 4) {
                    const uint8_t *a = ix + (size_t)(y - sqy[i]) * w + x + sqx[i], *b = a - w;
                    int p = a[0], q = a[1], r = b[0], s = b[1];
                    o[0] = pp[p]; o[1] = pp[q]; o[2] = pp[r]; o[3] = pp[s];
                    if (edges && (clr[p] | clr[q] | clr[r] | clr[s])) {
                        int X = x + sqx[i], Y = y - sqy[i];
                        if (clr[p]) o[0] = to_pica(edge_ix(ix, pal, w, h, X, Y));
                        if (clr[q]) o[1] = to_pica(edge_ix(ix, pal, w, h, X + 1, Y));
                        if (clr[r]) o[2] = to_pica(edge_ix(ix, pal, w, h, X, Y - 1));
                        if (clr[s]) o[3] = to_pica(edge_ix(ix, pal, w, h, X + 1, Y - 1));
                    }
                }
                continue;
            }
            for (i = 0; i < 16; i++, o += 4) {
                const uint8_t *a = ix + (size_t)((y - sqy[i]) * by) * w + (size_t)(x + sqx[i]) * bx;
                const uint8_t *b = a - (size_t)by * w;
                o[0] = halved(a, pp, sp, pal, onea, w, bx, by);
                o[1] = halved(a + bx, pp, sp, pal, onea, w, bx, by);
                o[2] = halved(b, pp, sp, pal, onea, w, bx, by);
                o[3] = halved(b + bx, pp, sp, pal, onea, w, bx, by);
            }
        }
    return 1;
}

/* In the tiled order a texel's four below it are four words in a row, and
 * the four 8x8 tiles under one tile give its quarters in turn. */
void gs_pica_mip_fill(const uint32_t *src, int w, int h, uint32_t *dst)
{
    int tw = w >> 3, x, y, q, i;
    for (y = 0; y < h >> 4; y++)
        for (x = 0; x < w >> 4; x++)
            for (q = 0; q < 4; q++) {
                const uint32_t *s = src + ((size_t)((2 * y + (q >> 1)) * tw + 2 * x + (q & 1)) << 6);
                for (i = 0; i < 16; i++, s += 4) {
                    u32 a = s[0], b = s[1], c = s[2], d = s[3], m = 0x00ff00ffu;
                    u32 lo, hi;
                    if (a == b && c == d && a == c) {
                        *dst++ = a;
                        continue;
                    }
                    lo = (a & m) + (b & m) + (c & m) + (d & m) + 0x00020002u;
                    hi = (a >> 8 & m) + (b >> 8 & m) + (c >> 8 & m) + (d >> 8 & m) + 0x00020002u;
                    *dst++ = (lo >> 2 & m) | (hi >> 2 & m) << 8;
                }
            }
}

/* ---- clipping to the target (gs_hw_pica.h) ---- */

/* outcode: bit per plane x <= w, -x <= w, y <= w, -y <= w broken */
static unsigned outcode(const GSHwOutVertex *p)
{
    return (p->x > p->w) | (-p->x > p->w) << 1 | (p->y > p->w) << 2 | (-p->y > p->w) << 3;
}

/* outcode() != 0, cheaper: |x| > w is x > w or -x > w (NaN in either:
 * both false) */
static int outside(const GSHwOutVertex *p)
{
    return (fabsf(p->x) > p->w) | (fabsf(p->y) > p->w);
}

static float plane_d(const GSHwOutVertex *p, int k)
{
    switch (k) {
    case 0: return p->w - p->x;
    case 1: return p->w + p->x;
    case 2: return p->w - p->y;
    default: return p->w + p->y;
    }
}

static uint8_t lerp8(uint8_t a, uint8_t b, float t)
{
    float r = (float)a + t * ((float)b - (float)a) + 0.5f;
    return (uint8_t)(r < 0.0f ? 0.0f : r > 255.0f ? 255.0f : r);
}

static void lerp_v(GSHwOutVertex *o, const GSHwOutVertex *a, const GSHwOutVertex *b, float t)
{
    *o = *a;
    o->x = a->x + t * (b->x - a->x);
    o->y = a->y + t * (b->y - a->y);
    o->z = a->z + t * (b->z - a->z);
    o->w = a->w + t * (b->w - a->w);
    o->s = a->s + t * (b->s - a->s);
    o->t = a->t + t * (b->t - a->t);
    o->r = lerp8(a->r, b->r, t);
    o->g = lerp8(a->g, b->g, t);
    o->b = lerp8(a->b, b->b, t);
    o->a = lerp8(a->a, b->a, t);
    o->f = lerp8(a->f, b->f, t);
}

static int clip_(GSHwOutVertex *v, uint32_t base, int *nv, int max_v, uint16_t *idx, int ni,
                 int max_i, uint16_t *tmp, GSPicaClipStats *st)
{
    int i, no, first = -1;
    for (i = 0; i + 2 < ni; i += 3)
        if (outside(&v[idx[i] - base]) | outside(&v[idx[i + 1] - base]) |
            outside(&v[idx[i + 2] - base])) {
            first = i;
            break;
        }
    if (first < 0)
        return ni;
    for (i = first; i < ni; i++)
        tmp[i] = idx[i];
    no = first;
    for (i = first; i + 2 < ni; i += 3) {
        /* the polygon: vertices (a copy) and their index, -1 when new */
        GSHwOutVertex pa[8], pb[8], *in = pa, *out = pb, *sw;
        int ia[8], ib[8], *iin = ia, *iout = ib, *isw;
        unsigned oc[3], all_or, all_and;
        int n = 3, k, j, m, need_v = 0, ntri;
        /* the vertices are copied only for a triangle that is clipped
         * (v is only appended to, so they stay where they are) */
        if (!(outside(&v[tmp[i] - base]) | outside(&v[tmp[i + 1] - base]) |
              outside(&v[tmp[i + 2] - base]))) {
            if (no + 3 > max_i) goto keep;
            for (k = 0; k < 3; k++) idx[no++] = tmp[i + k];
            continue;
        }
        for (k = 0; k < 3; k++) {
            ia[k] = tmp[i + k];
            pa[k] = v[tmp[i + k] - base];
            oc[k] = outcode(&pa[k]);
        }
        all_or = oc[0] | oc[1] | oc[2];
        all_and = oc[0] & oc[1] & oc[2];
        if (all_and) {   /* wholly outside one plane: nothing to draw */
            st->dropped++;
            continue;
        }
        for (k = 0; k < 4 && n >= 3; k++) {
            if (!(all_or >> k & 1)) continue;
            m = 0;
            for (j = 0; j < n; j++) {
                const GSHwOutVertex *a = &in[j], *b = &in[(j + 1) % n];
                float da = plane_d(a, k), db = plane_d(b, k);
                if (da >= 0.0f) { out[m] = *a; iout[m++] = iin[j]; }
                if ((da >= 0.0f) != (db >= 0.0f)) {
                    lerp_v(&out[m], a, b, da / (da - db));
                    iout[m++] = -1;
                }
            }
            sw = in; in = out; out = sw;
            isw = iin; iin = iout; iout = isw;
            n = m;
        }
        if (n < 3) {
            st->dropped++;
            continue;
        }
        for (k = 0; k < n; k++)
            if (iin[k] < 0) need_v++;
        ntri = n - 2;
        if (*nv + need_v > max_v || no + 3 * ntri > max_i ||
            base + (uint32_t)(*nv + need_v) > 65536u)
            goto keep;
        for (k = 0; k < n; k++)
            if (iin[k] < 0) {
                v[*nv] = in[k];
                iin[k] = (int)(base + (uint32_t)(*nv)++);
            }
        for (k = 1; k + 1 < n; k++) {
            idx[no++] = (uint16_t)iin[0];
            idx[no++] = (uint16_t)iin[k];
            idx[no++] = (uint16_t)iin[k + 1];
        }
        st->clipped++;
        st->added_tris += (uint32_t)(ntri - 1);
        continue;
    keep:
        st->overflow++;
        if (no + 3 <= max_i)
            for (k = 0; k < 3; k++) idx[no++] = tmp[i + k];
    }
    return no;
}

/* timed as TEX and CLIP (gs_cat_enter: nothing without a clock) */
int gs_pica_tex_fill(const uint32_t *rgba, int w, int h, int cap, uint32_t *d)
{
    int pc = gs_cat_enter(GS_CAT_TEX);
    int r = tex_fill_(rgba, w, h, cap, d);
    gs_cat_leave(pc);
    return r;
}

int gs_pica_tex_fill_pal(const uint8_t *ix, const uint32_t *pal, int n, int w, int h, int cap,
                         uint32_t *d)
{
    int pc = gs_cat_enter(GS_CAT_TEX);
    int r = fill_pal_(ix, pal, n, w, h, cap, d);
    gs_cat_leave(pc);
    return r;
}

int gs_pica_clip(GSHwOutVertex *v, uint32_t base, int *nv, int max_v, uint16_t *idx, int ni,
                 int max_i, uint16_t *tmp, GSPicaClipStats *st)
{
    int pc = gs_cat_enter(GS_CAT_CLIP);
    int r = clip_(v, base, nv, max_v, idx, ni, max_i, tmp, st);
    gs_cat_leave(pc);
    return r;
}

int gs_pica_mip_draw(const GSHwState *s, const GSHwOutVertex *v, uint32_t base,
                     const uint16_t *idx, int ni)
{
    int i;
    float w0;
    if (!s->tme || ni <= 0)
        return 0;
    w0 = v[idx[0] - base].w;
    for (i = 1; i < ni; i++)
        if (v[idx[i] - base].w != w0)
            return 1;
    return 0;
}
