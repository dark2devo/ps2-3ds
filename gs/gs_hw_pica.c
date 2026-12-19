/* gs_hw_pica.c -- the CPU side of a PICA200 texture (gs_hw_pica.h). */
#include <math.h>
#include <stddef.h>
#include <stdlib.h>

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
