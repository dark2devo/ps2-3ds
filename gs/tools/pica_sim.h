/* pica_sim.h -- a small software model of what platform/3ds-ygo/gs_pica.c
 * makes the PICA200 draw, for gshw_replay --render: the clip-space
 * triangles it submits (after gs_pica_clip), rasterised with the state
 * as gs_pica.c sets it up (scissor, combiner, fog, alpha test, depth
 * test against a D24 buffer, blending, write masks), into one RGBA8
 * target per GS frame buffer, composed per present like be_present.
 * An approximation for geometry and colour (nearest texels, the PICA's
 * fill rule and precision not modelled), to see on the PC what the 3DS
 * shows without the hardware. Included by gshw_replay.c only. */

#include "png_write.h"

#define PS_W 512
#define PS_H 512

typedef struct PsTarget {
    const void *key;
    uint8_t *rgba;              /* PS_W x PS_H, alpha stored doubled */
} PsTarget;
typedef struct PsDepth { const void *key; float *z; } PsDepth;
typedef struct PsTex { int w, h; uint32_t *rgba; } PsTex;

static PsTarget ps_t[16];
static int ps_nt;
static PsDepth ps_d[8];
static int ps_nd;
static PsTex *ps_tex;           /* by handle / 16 */
static size_t ps_ntex;
static float ps_sx = 0.8f, ps_sy = 1.0f;   /* the mock's 0.8 x 1.0 */
static uint8_t ps_out[640 * 448 * 4];
static unsigned ps_big_log;     /* big triangles printed in this field */
static uint64_t ps_big_n, ps_skipped_w;
static int ps_field;
static int ps_prim;                 /* the GS PRIM of the triangles being drawn */
static float ps_big_frac = 0.25f;   /* --big: what counts as a big triangle */
static int ps_draw_from;            /* fields before this are not rasterised */
/* per field: the extremes of what reaches the GPU (--render-stats) */
static int ps_stats;
static int ps_tint;                 /* --render-mip: this draw samples mipmaps (tinted red) */
static float ps_wmin, ps_wmax, ps_wratio, ps_stmax;
/* and the GPU's work: triangles, those under a pixel, pixels inside them
 * (scissored), past the depth test, textured, blended; textured
 * triangles' area in pixels and in texels (the minification) */
static uint64_t ps_w_tri, ps_w_tiny, ps_w_cov, ps_w_z, ps_w_tex, ps_w_blend;
static double ps_w_tpx, ps_w_ttx;
static void ps_stats_field(void)
{
    if (ps_stats && ps_field >= ps_draw_from && ps_wmax > 0.0f) {
        printf("render field %d: w %g..%g, max w ratio in a triangle %g, max |s|,|t| %g\n",
               ps_field, ps_wmin, ps_wmax, ps_wratio, ps_stmax);
        printf("render field %d: work %llu triangles (%llu under a pixel), pixels %llu "
               "covered %llu past z %llu textured %llu blended; textured area %.0f px "
               "%.0f texels (%.2f texels a pixel)\n", ps_field,
               (unsigned long long)ps_w_tri, (unsigned long long)ps_w_tiny,
               (unsigned long long)ps_w_cov, (unsigned long long)ps_w_z,
               (unsigned long long)ps_w_tex, (unsigned long long)ps_w_blend, ps_w_tpx,
               ps_w_ttx, ps_w_tpx > 0 ? ps_w_ttx / ps_w_tpx : 0.0);
    }
    ps_wmin = 1e30f; ps_wmax = 0.0f; ps_wratio = 0.0f; ps_stmax = 0.0f;
    ps_w_tri = ps_w_tiny = ps_w_cov = ps_w_z = ps_w_tex = ps_w_blend = 0;
    ps_w_tpx = ps_w_ttx = 0.0;
}

static PsTarget *ps_target(const void *key)
{
    int i;
    for (i = 0; i < ps_nt; i++)
        if (ps_t[i].key == key) return &ps_t[i];
    if (ps_nt == 16) return NULL;
    ps_t[ps_nt].key = key;
    ps_t[ps_nt].rgba = (uint8_t *)calloc((size_t)PS_W * PS_H, 4);
    return &ps_t[ps_nt++];
}

static PsDepth *ps_depth(const void *key)
{
    int i;
    if (!key) return NULL;
    for (i = 0; i < ps_nd; i++)
        if (ps_d[i].key == key) return &ps_d[i];
    if (ps_nd == 8) return NULL;
    ps_d[ps_nd].key = key;
    ps_d[ps_nd].z = (float *)calloc((size_t)PS_W * PS_H, sizeof(float));
    return &ps_d[ps_nd++];
}

static void ps_tex_new(const void *h, const uint32_t *rgba, int w, int hh)
{
    size_t k = (size_t)h / 16;
    if (k >= ps_ntex) {
        size_t n = k * 2 + 1024;
        ps_tex = (PsTex *)realloc(ps_tex, n * sizeof *ps_tex);
        if (!ps_tex) exit(1);
        memset(ps_tex + ps_ntex, 0, (n - ps_ntex) * sizeof *ps_tex);
        ps_ntex = n;
    }
    ps_tex[k].w = w;
    ps_tex[k].h = hh;
    ps_tex[k].rgba = (uint32_t *)malloc((size_t)w * hh * 4);
    if (!ps_tex[k].rgba) exit(1);
    memcpy(ps_tex[k].rgba, rgba, (size_t)w * hh * 4);
}

static void ps_tex_free(const void *h)
{
    size_t k = (size_t)h / 16;
    if (k < ps_ntex) { free(ps_tex[k].rgba); ps_tex[k].rgba = NULL; }
}

static int ps_test(int f, float a, float b)
{
    switch (f & 7) {
    case GSHW_NEVER: return 0;
    case GSHW_ALWAYS: return 1;
    case GSHW_LESS: return a < b;
    case GSHW_LEQUAL: return a <= b;
    case GSHW_EQUAL: return a == b;
    case GSHW_GEQUAL: return a >= b;
    case GSHW_GREATER: return a > b;
    default: return a != b;
    }
}

static int ps_dbl(int a) { return a * 2 > 255 ? 255 : a * 2; }
static int ps_clamp(float v) { return v < 0.0f ? 0 : v > 255.0f ? 255 : (int)(v + 0.5f); }

static float ps_factor(int f, const float *src, const float *dst, float cst)
{
    switch (f & 7) {
    case GSHW_BF_ZERO: return 0.0f;
    case GSHW_BF_ONE: return 1.0f;
    case GSHW_BF_SRC_ALPHA: return src[3] / 255.0f;
    case GSHW_BF_INV_SRC_ALPHA: return 1.0f - src[3] / 255.0f;
    case GSHW_BF_DST_ALPHA: return dst[3] / 255.0f;
    case GSHW_BF_INV_DST_ALPHA: return 1.0f - dst[3] / 255.0f;
    case GSHW_BF_CONST_ALPHA: return cst;
    default: return 1.0f - cst;
    }
}

/* one triangle of clip-space vertices with state s */
static void ps_tri(const GSHwState *s, const GSHwOutVertex *v0, const GSHwOutVertex *v1,
                   const GSHwOutVertex *v2)
{
    const GSHwOutVertex *v[3] = { v0, v1, v2 };
    PsTarget *t = ps_target(s->target);
    PsDepth *d = ps_depth(s->depth);
    const PsTex *tx = NULL;
    float X[3], Y[3], Z[3], iw[3], area;
    int k, x0, y0, x1, y1, px, py, sx0, sy0, sx1, sy1;
    if (!t || ps_field < ps_draw_from) return;
    for (k = 0; k < 3; k++)
        if (!(v[k]->w > 0.0f)) { ps_skipped_w++; return; }
    if (ps_stats) {
        float lo = fminf(v0->w, fminf(v1->w, v2->w)), hi = fmaxf(v0->w, fmaxf(v1->w, v2->w));
        if (lo < ps_wmin) ps_wmin = lo;
        if (hi > ps_wmax) ps_wmax = hi;
        if (hi / lo > ps_wratio) ps_wratio = hi / lo;
        if (s->tme)
            for (k = 0; k < 3; k++) {
                if (fabsf(v[k]->s) > ps_stmax) ps_stmax = fabsf(v[k]->s);
                if (fabsf(v[k]->t) > ps_stmax) ps_stmax = fabsf(v[k]->t);
            }
    }
    for (k = 0; k < 3; k++) {
        iw[k] = 1.0f / v[k]->w;
        X[k] = (v[k]->x * iw[k] + 1.0f) * 0.5f * PS_W;
        Y[k] = (v[k]->y * iw[k] + 1.0f) * 0.5f * PS_H;
        Z[k] = -v[k]->z * iw[k];
    }
    area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0.0f || area != area) return;
    if (fabsf(area) * 0.5f > ps_big_frac * (s->sc_x1 - s->sc_x0 + 1) * ps_sx *
                                 (s->sc_y1 - s->sc_y0 + 1) * ps_sy) {
        ps_big_n++;
        if (ps_big_log < 8) {
            ps_big_log++;
            printf("render field %d: big triangle (%.0f%% of the scissor) prim %d tme %d tfx %d tcc %d "
                   "blend %d %d/%d/%d fix %02x atest %d/%02x z %d/%d fog %d mask %x sc %d,%d-%d,%d:",
                   ps_field, 50.0f * fabsf(area) / ((s->sc_x1 - s->sc_x0 + 1) * ps_sx *
                                                   (s->sc_y1 - s->sc_y0 + 1) * ps_sy),
                   ps_prim, s->tme, s->tfx, s->tcc, s->blend, s->bop, s->bsrc, s->bdst, s->bfix,
                   s->atest, s->aref, s->ztest, s->zwrite, s->fog, s->color_mask, s->sc_x0,
                   s->sc_y0, s->sc_x1, s->sc_y1);
            for (k = 0; k < 3; k++)
                printf(" (%.1f %.1f z%.4f w%g rgba %02x%02x%02x%02x f%02x)", X[k] / ps_sx,
                       Y[k] / ps_sy, Z[k], v[k]->w, v[k]->r, v[k]->g, v[k]->b, v[k]->a, v[k]->f);
            printf("\n");
        }
    }
    if (s->tme && s->tex && (size_t)s->tex / 16 < ps_ntex && ps_tex[(size_t)s->tex / 16].rgba)
        tx = &ps_tex[(size_t)s->tex / 16];
    ps_w_tri++;
    if (fabsf(area) < 2.0f)
        ps_w_tiny++;
    if (tx) {
        float ta = (v1->s - v0->s) * (v2->t - v0->t) - (v2->s - v0->s) * (v1->t - v0->t);
        ps_w_tpx += fabsf(area) * 0.5;
        ps_w_ttx += fabsf(ta) * 0.5 * tx->w * tx->h;
    }
    /* the scissor as apply() sets it */
    sx0 = (int)(s->sc_x0 * ps_sx); sy0 = (int)(s->sc_y0 * ps_sy);
    sx1 = (int)((s->sc_x1 + 1) * ps_sx + 0.5f); sy1 = (int)((s->sc_y1 + 1) * ps_sy + 0.5f);
    if (sx1 > PS_W) sx1 = PS_W;
    if (sy1 > PS_H) sy1 = PS_H;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    x0 = (int)floorf(fminf(X[0], fminf(X[1], X[2])));
    x1 = (int)ceilf(fmaxf(X[0], fmaxf(X[1], X[2])));
    y0 = (int)floorf(fminf(Y[0], fminf(Y[1], Y[2])));
    y1 = (int)ceilf(fmaxf(Y[0], fmaxf(Y[1], Y[2])));
    if (x0 < sx0) x0 = sx0;
    if (y0 < sy0) y0 = sy0;
    if (x1 > sx1) x1 = sx1;
    if (y1 > sy1) y1 = sy1;
    for (py = y0; py < y1; py++)
        for (px = x0; px < x1; px++) {
            float cx = px + 0.5f, cy = py + 0.5f, l[3], pw[3], sum, c[4], a, z, src[4], dst[4];
            float ts = 0, tt = 0, f = 0, vc[4] = { 0, 0, 0, 0 };
            uint8_t *o = t->rgba + ((size_t)py * PS_W + px) * 4;
            l[0] = ((X[1] - cx) * (Y[2] - cy) - (X[2] - cx) * (Y[1] - cy)) / area;
            l[1] = ((X[2] - cx) * (Y[0] - cy) - (X[0] - cx) * (Y[2] - cy)) / area;
            l[2] = 1.0f - l[0] - l[1];
            if (l[0] < 0.0f || l[1] < 0.0f || l[2] < 0.0f) continue;
            ps_w_cov++;
            z = l[0] * Z[0] + l[1] * Z[1] + l[2] * Z[2];
            if (d && s->ztest != GSHW_ALWAYS && !ps_test(s->ztest, z, d->z[py * PS_W + px]))
                continue;
            ps_w_z++;
            ps_w_tex += s->tme != 0;
            ps_w_blend += s->blend != 0;
            for (k = 0; k < 3; k++) pw[k] = l[k] * iw[k];
            sum = pw[0] + pw[1] + pw[2];
            for (k = 0; k < 3; k++) {
                float q = pw[k] / sum;
                vc[0] += q * v[k]->r; vc[1] += q * v[k]->g; vc[2] += q * v[k]->b;
                vc[3] += q * v[k]->a; f += q * v[k]->f; ts += q * v[k]->s; tt += q * v[k]->t;
            }
            if (!s->tme) {
                c[0] = vc[0]; c[1] = vc[1]; c[2] = vc[2]; c[3] = fminf(255.0f, vc[3] * 2);
            } else {
                float tc[4] = { 255, 255, 255, 255 };
                if (tx) {
                    int u = (int)floorf(ts * tx->w), w2 = (int)floorf(tt * tx->h);
                    uint32_t p;
                    if (s->clamp_s) u = u < 0 ? 0 : u >= tx->w ? tx->w - 1 : u;
                    else u &= tx->w - 1;
                    if (s->clamp_t) w2 = w2 < 0 ? 0 : w2 >= tx->h ? tx->h - 1 : w2;
                    else w2 &= tx->h - 1;
                    p = tx->rgba[(size_t)w2 * tx->w + u];
                    tc[0] = p & 255; tc[1] = p >> 8 & 255; tc[2] = p >> 16 & 255; tc[3] = p >> 24;
                }
                for (k = 0; k < 3; k++)
                    c[k] = s->tfx == 1 ? tc[k] : s->tfx == 0 ? fminf(255, tc[k] * vc[k] / 255 * 2)
                                                             : tc[k] * vc[k] / 255;
                if (!s->tcc) c[3] = fminf(255, vc[3] * 2);
                else if (s->tfx == 0) c[3] = fminf(255, tc[3] * vc[3] / 255 * 4);
                else if (s->tfx == 2) c[3] = fminf(255, (tc[3] + vc[3]) * 2);
                else c[3] = fminf(255, tc[3] * 2);
                if (s->tfx >= 2)
                    for (k = 0; k < 3; k++) c[k] = fminf(255, (vc[3] * 128 / 255 + c[k]) * 2);
            }
            if (s->fog) {
                float ff = f / 255.0f;
                uint32_t fc = s->fogcol;
                c[0] = c[0] * ff + (fc & 255) * (1 - ff);
                c[1] = c[1] * ff + (fc >> 8 & 255) * (1 - ff);
                c[2] = c[2] * ff + (fc >> 16 & 255) * (1 - ff);
            }
            if (s->src_scale) {
                float x = s->src_scale == 2 ? ps_dbl(s->bfix) / 255.0f : c[3] / 255.0f;
                for (k = 0; k < 3; k++) c[k] = fminf(255, c[k] + c[k] * x);
            }
            if (ps_tint && s->tme) {
                c[0] = 128.0f + c[0] * 0.5f;
                c[1] *= 0.5f;
                c[2] *= 0.5f;
            }
            a = c[3];
            if (s->atest != GSHW_ALWAYS && !ps_test(s->atest, (float)ps_clamp(a),
                                                  (float)ps_dbl(s->aref)))
                continue;
            if (d && s->zwrite) d->z[py * PS_W + px] = z;
            for (k = 0; k < 4; k++) { src[k] = c[k]; dst[k] = o[k]; }
            if (s->blend) {
                float cst = ps_dbl(s->bfix) / 255.0f;
                float fs = ps_factor(s->bsrc, src, dst, cst), fd = ps_factor(s->bdst, src, dst, cst);
                for (k = 0; k < 3; k++) {
                    float r = s->bop == GSHW_BOP_ADD ? src[k] * fs + dst[k] * fd
                            : s->bop == GSHW_BOP_SUB ? src[k] * fs - dst[k] * fd
                                                     : dst[k] * fd - src[k] * fs;
                    c[k] = r;
                }
            }
            for (k = 0; k < 4; k++)
                if (s->color_mask >> k & 1) o[k] = (uint8_t)ps_clamp(c[k]);
        }
}

static void ps_tris(const GSHwState *s, const GSHwOutVertex *v, uint32_t base, const uint16_t *idx,
                    int ni)
{
    int i;
    for (i = 0; i + 2 < ni; i += 3)
        ps_tri(s, &v[idx[i] - base], &v[idx[i + 1] - base], &v[idx[i + 2] - base]);
}

static void ps_upload(const void *key, int x, int y, int w, int h, const uint32_t *rgba)
{
    PsTarget *t = ps_target(key);
    int i, j;
    if (!t) return;
    for (j = 0; j < (int)(h * ps_sy); j++)
        for (i = 0; i < (int)(w * ps_sx); i++) {
            int tx = (int)(x * ps_sx) + i, ty = (int)(y * ps_sy) + j;
            uint32_t p = rgba[(size_t)(int)(j / ps_sy) * w + (int)(i / ps_sx)];
            if (tx < 0 || ty < 0 || tx >= PS_W || ty >= PS_H) continue;
            memcpy(t->rgba + ((size_t)ty * PS_W + tx) * 4, &p, 4);
        }
}

/* the circuits onto a 640x448 picture, as be_present does on the top
 * screen's picture area */
static void ps_present(const GSHwCircuit *c, int n, uint32_t bg, const char *dir, int write)
{
    int X, Y, i;
    char path[1024];
    for (Y = 0; Y < 448; Y++)
        for (X = 0; X < 640; X++) {
            float col[3] = { (float)(bg & 255), (float)(bg >> 8 & 255), (float)(bg >> 16 & 255) };
            float u = (X + 0.5f) / 640.0f, w = (Y + 0.5f) / 448.0f;
            uint8_t *o = ps_out + ((size_t)Y * 640 + X) * 4;
            for (i = 0; i < n; i++) {
                PsTarget *t = ps_target(c[i].target);
                float gx, gy, al;
                int tx, ty, k;
                const uint8_t *p;
                if (!t || u < c[i].dx || u >= c[i].dx + c[i].dw || w < c[i].dy ||
                    w >= c[i].dy + c[i].dh)
                    continue;
                gx = c[i].x + (u - c[i].dx) / c[i].dw * c[i].w;
                gy = c[i].y + (w - c[i].dy) / c[i].dh * c[i].h;
                tx = (int)(gx * ps_sx); ty = (int)(gy * ps_sy);
                if (tx < 0 || ty < 0 || tx >= PS_W || ty >= PS_H) continue;
                p = t->rgba + ((size_t)ty * PS_W + tx) * 4;
                al = c[i].alpha == 255 ? 1.0f : c[i].alpha < 0 ? p[3] / 255.0f
                                                                : c[i].alpha / 255.0f;
                for (k = 0; k < 3; k++) col[k] = p[k] * al + col[k] * (1 - al);
            }
            o[0] = (uint8_t)ps_clamp(col[0]); o[1] = (uint8_t)ps_clamp(col[1]);
            o[2] = (uint8_t)ps_clamp(col[2]); o[3] = 255;
        }
    if (write) {
        snprintf(path, sizeof path, "%s/pica_%05d.png", dir, ps_field);
        png_write_rgba(path, ps_out, 640, 448);
    }
}
