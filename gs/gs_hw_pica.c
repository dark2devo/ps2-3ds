/* gs_hw_pica.c -- the CPU side of a PICA200 texture (gs_hw_pica.h). */
#include <stddef.h>
#include <stdlib.h>

#include "gs_hw_pica.h"

typedef uint32_t u32;

static unsigned char morton[64];
static int morton_ok;

static void morton_init(void)
{
    int x, y;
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
    return r / n | (g / n) << 8 | (b / n) << 16;
}

static void box(int w, int h, int cap, int *bx, int *by)
{
    *bx = 1; *by = 1;
    while (cap && w / *bx > cap && !((w / *bx) & 1)) *bx <<= 1;
    while (cap && h / *by > cap && !((h / *by) & 1)) *by <<= 1;
}

void gs_pica_tex_size(int w, int h, int cap, int *pw, int *ph)
{
    int bx, by;
    box(w, h, cap, &bx, &by);
    *pw = w / bx < 8 ? 8 : w / bx;
    *ph = h / by < 8 ? 8 : h / by;
}

int gs_pica_tex_fill(const uint32_t *rgba, int w, int h, int cap, uint32_t *d)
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
                u32 r = 0, g = 0, b = 0, al = 0, wr = 0, wg = 0, wb = 0, v;
                int i, j;
                for (j = 0; j < by; j++) {
                    const uint32_t *q = rgba + (size_t)(y * by + j) * w + (size_t)x * bx;
                    for (i = 0; i < bx; i++) {
                        u32 c = q[i], a = c >> 24;
                        r += c & 255; g += (c >> 8) & 255; b += (c >> 16) & 255; al += a;
                        wr += (c & 255) * a; wg += ((c >> 8) & 255) * a;
                        wb += ((c >> 16) & 255) * a;
                    }
                }
                /* colour weighted by alpha; the plain mean if all clear */
                v = al ? wr / al | (wg / al) << 8 | (wb / al) << 16
                       : (r >> sh) | (g >> sh) << 8 | (b >> sh) << 16;
                small[(size_t)y * dw + x] = v | (al >> sh) << 24;
            }
        rgba = small;
        w = dw;
        h = dh;
    }
    fx = pw / w; fy = ph / h;   /* small textures: each texel repeated */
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
