/* gshw_replay.c -- replay a GS stream dump (gs/gs_dump.h) through the
 * hardware front end (gs_hw.c) with a mock back end, to time the front
 * end alone and to check that a change to it is exact.
 *
 *   gshw_replay DUMP [--fields N] [--repeat R] [--tags] [--no-batch] [--from N]
 *               [--budget KB] [--tex-content]
 *
 * --from N: per-field counts from field N on: triangles, batches, draw()
 * calls, and the GPU draws gs_pica.c would issue (consecutive equal
 * states share one) with the state fields that broke each.
 *
 * --pica TEXMAX: textures go through the 3DS back end's CPU conversion
 * (gs_hw_pica.c; TEXMAX as in ygocmc_config.txt: 256 at res=native, 0
 * none) and the hash covers its output, the texels the GPU would get.
 *
 * --learn MB: transfers learnt (gs_texlearn); --lazy: prepared transfers
 * copied only when read (gs_lazy_on).
 *
 * --tex-content: a texture is hashed as its contents wherever it is bound
 * (not at creation, not by handle), so texture caches that bind the same
 * pictures give the same hash however often they decode.
 *
 * --render DIR: the triangles also go through a software model of the 3DS
 * back end's GPU (pica_sim.h: gs_pica_clip, then rasterised with the
 * state as gs_pica.c sets it up) and each present is written as
 * DIR/pica_NNNNN.png (640x448) from field --render-from N on; fields
 * before --render-draw-from N are not rasterised (faster). --big FRAC
 * prints the triangles over FRAC (default 0.25) of the scissor area,
 * --render-stats per field the range of w and texture coordinates and
 * the GPU's work (triangles, pixels covered, past z, textured, blended,
 * texels a textured pixel).
 * --present-info: from --render-from N on, each present's circuits
 * (target, alpha, rectangles) and PMODE/DISPFB.
 * --check-batch: poisons each batch's vertices and reports indices to
 * vertices the front end did not write.
 *
 * The dump is decoded into memory first, so the timing (process CPU time,
 * the best of R replays) covers only gs_gif_transfer, the front end and
 * the mock: GIF parsing, registers, state builds, vertex conversion,
 * texture decoding, downloads and uploads, the per-field present.
 *
 * The mock back end hashes everything the front end hands it: the
 * triangles (each vertex as gs_pica.c would give it to the GPU), the state they are drawn with (the bytes before
 * GSHwState.serial, hashed again whenever they change), textures,
 * uploads and the presented circuits. Two front ends that give the same
 * hash give the back end the same work in the same order, whatever their
 * batching (--no-batch: the back end has no batch(), every triangle goes
 * through draw()). --tags prints the PACKED register lists of the stream's
 * GIFtags by count (what a fast path should cover).
 */
#define _POSIX_C_SOURCE 199309L
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../gs.h"
#include "../gs_hw.h"
#include "../gs_dump.h"
#include "../gs_hw_pica.h"
#include "../gs_internal.h"
#include <math.h>
#include "pica_sim.h"

typedef struct Rec { int type, path; size_t n, cap; gs_u128 *q; uint32_t reg; uint64_t v; } Rec;
static Rec *recs;
static int present_info;   /* --present-info: each present's circuits from --render-from on */
static size_t nrec, caprec;

static uint64_t h = 1469598103934665603ull;
static void hash(const void *p, size_t n)
{
    /* FNV-1a over 32-bit words (then the odd bytes): cheap next to the
     * front end it checks */
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 4; n -= 4, b += 4) {
        uint32_t w;
        memcpy(&w, b, 4);
        h ^= w;
        h *= 1099511628211ull;
    }
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
}

static size_t handles;
static void *handle(void) { return (void *)(size_t)(16 * ++handles); }
static unsigned char last_s[offsetof(GSHwState, serial)];
static int have_s;
static uint64_t ntris, nstates, ndraws;

static void *m_target(uint32_t fbp, uint32_t fbw, int psm) { hash(&fbp, 4); hash(&fbw, 4); hash(&psm, 4); return handle(); }
static void *m_depth(uint32_t zbp, uint32_t fbw, int psm) { hash(&zbp, 4); hash(&fbw, 4); hash(&psm, 4); return handle(); }
/* --tex-content: textures stand for their contents, not their handles,
 * so two texture caches that bind the same pictures hash the same */
static int tex_content;
static uint64_t *tex_sum;
static size_t tex_sum_n;
static uint64_t sum64(const uint32_t *p, size_t n)
{
    uint64_t x = 1469598103934665603ull;
    while (n--) { x ^= *p++; x *= 1099511628211ull; }
    return x;
}

/* --breaks: the GPU draws as gs_pica.c would issue them (consecutive
 * batches and draws with equal state bytes share one draw call) and, for
 * each new draw, which state fields changed */
enum { BR_FOG, BR_TEX, BR_TARGET, BR_BLEND, BR_TESTS, BR_SCISSOR, BR_TEXMODE, BR_APPROX,
       BR_UPLOAD, BR_PRESENT, BR_N };
static const char *const br_name[BR_N] = { "fog on/colour", "texture", "target/depth",
    "blend", "z/alpha test, mask", "scissor", "tex function/filter/size", "approx bits",
    "upload", "present" };
static uint64_t br[BR_N], gpu_draws, draw_calls[8], batch_calls, batch_tris1;
static GSHwState gpu_s;
static int gpu_ok;
#define DIFF(f) (memcmp(&a->f, &b->f, sizeof a->f) != 0)
static void gpu_state(const GSHwState *b)
{
    const GSHwState *a = &gpu_s;
    if (gpu_ok && !memcmp(a, b, offsetof(GSHwState, serial))) return;
    gpu_draws++;
    if (gpu_ok) {
        if (DIFF(fog) || DIFF(fogcol)) br[BR_FOG]++;
        if (DIFF(tex)) br[BR_TEX]++;
        if (DIFF(target) || DIFF(depth)) br[BR_TARGET]++;
        if (DIFF(blend) || DIFF(bop) || DIFF(bsrc) || DIFF(bdst) || DIFF(bfix) || DIFF(src_scale))
            br[BR_BLEND]++;
        if (DIFF(ztest) || DIFF(zwrite) || DIFF(atest) || DIFF(aref) || DIFF(color_mask))
            br[BR_TESTS]++;
        if (DIFF(sc_x0) || DIFF(sc_y0) || DIFF(sc_x1) || DIFF(sc_y1)) br[BR_SCISSOR]++;
        if (DIFF(tme) || DIFF(tfx) || DIFF(tcc) || DIFF(linear) || DIFF(clamp_s) ||
            DIFF(clamp_t) || DIFF(tex_w) || DIFF(tex_h))
            br[BR_TEXMODE]++;
        if (DIFF(approx)) br[BR_APPROX]++;
    }
    memcpy(&gpu_s, b, offsetof(GSHwState, serial));
    gpu_ok = 1;
}
static void gpu_break(int why) { if (gpu_ok) br[why]++; gpu_ok = 0; }

static void m_state(const GSHwState *s)
{
    GSHwState c = *s;
    gpu_state(s);
    if (tex_content) {
        size_t k = (size_t)c.tex / 16;
        uint64_t v = c.tex && k < tex_sum_n ? tex_sum[k] : 0;
        memcpy(&c.tex, &v, sizeof c.tex < sizeof v ? sizeof c.tex : sizeof v);
    }
    if (!have_s || memcmp(last_s, &c, sizeof last_s)) {
        memcpy(last_s, &c, sizeof last_s);
        have_s = 1;
        nstates++;
        hash(last_s, sizeof last_s);
    }
}
/* the vertex as platform/3ds-ygo/gs_pica.c hands it to the GPU (clip
 * coordinates times w), for a target scaled by 0.8 x 1.0 into 512x512 */
typedef struct PV { float x, y, z, w; uint8_t r, g, b, a, f, pad[3]; float s, t; } PV;
static const float kx = 2.0f * 0.8f / 512, ky = 2.0f * 1.0f / 512,
                   bx = (0.5f * 0.8f) * (2.0f / 512) - 1.0f, by = (0.5f * 1.0f) * (2.0f / 512) - 1.0f;
/* --scan N: triangles as the GPU gets them with a vertex more than
 * --scan-lim PX (GS pixels, default 1024) outside the 640x448 frame, or
 * w not positive or not finite: counted, the first N printed with the
 * field. --clip: the triangles go through the 3DS back end's clipping to
 * the target (gs_pica_clip) first, as gs_pica.c does. */
static int scan, cur_field, do_clip;
static int render_mip;           /* --render-mip: draws gs_pica_mip_draw takes as 3D tinted red */
static const char *render_dir;   /* --render DIR */
static int render_from;
static float scan_lim = 1024.0f;
static uint64_t scan_n;
static GSPicaClipStats clip_st;
static void scan_tri(const GSHwState *s, const PV *p)
{
    int k, bad = 0;
    for (k = 0; k < 3; k++) {
        float w = p[k].w, X = (p[k].x / w - bx) / kx, Y = (p[k].y / w - by) / ky;
        if (!(w > 0.0f) || !(w < 1e18f) || !(X >= -scan_lim && X <= 640 + scan_lim) ||
            !(Y >= -scan_lim && Y <= 448 + scan_lim))
            bad = 1;
    }
    if (!bad) return;
    if (scan_n++ < (uint64_t)scan) {
        printf("field %d: tme %d tfx %d tcc %d blend %d atest %d/%02x ztest %d sc %d,%d-%d,%d:",
               cur_field, s->tme, s->tfx, s->tcc, s->blend, s->atest, s->aref, s->ztest,
               s->sc_x0, s->sc_y0, s->sc_x1, s->sc_y1);
        for (k = 0; k < 3; k++)
            printf(" (%.1f %.1f z%.4f w%g rgba %02x%02x%02x%02x)", (p[k].x / p[k].w - bx) / kx,
                   (p[k].y / p[k].w - by) / ky, -p[k].z / p[k].w, p[k].w, p[k].r, p[k].g,
                   p[k].b, p[k].a);
        printf("\n");
    }
}
/* --mip-stats N: every N fields, the triangles and their area (GS pixels)
 * by the draw's features: textured, FST (UV), z test or write, w the same
 * at every vertex, sprite, texture 32x32 or more; and what
 * gs_pica_mip_draw (the 3DS back end's choice) makes of them */
static int mip_every, mip_fst, mip_sprite;
#define MIPK 64
static double mip_tris[MIPK], mip_area[MIPK], mip3d_area, mip_tex_area;
static void mip_note(const GSHwState *s, const PV *v, uint32_t base, const uint16_t *idx, int ni)
{
    int i, wconst = 1, zon = s->depth && (s->ztest != GSHW_ALWAYS || s->zwrite);
    double area = 0.0;
    float w0 = ni ? v[idx[0] - base].w : 1.0f;
    for (i = 0; i < ni; i++)
        if (v[idx[i] - base].w != w0) wconst = 0;
    for (i = 0; i + 2 < ni; i += 3) {
        const PV *a = &v[idx[i] - base], *b = &v[idx[i + 1] - base], *c = &v[idx[i + 2] - base];
        double ax = (a->x / a->w - bx) / kx, ay = (a->y / a->w - by) / ky;
        double bxx = (b->x / b->w - bx) / kx, byy = (b->y / b->w - by) / ky;
        double cx = (c->x / c->w - bx) / kx, cy = (c->y / c->w - by) / ky;
        area += fabs((bxx - ax) * (cy - ay) - (cx - ax) * (byy - ay)) * 0.5;
    }
    int big = s->tme && s->tex_w >= 32 && s->tex_h >= 32;
    int k = s->tme | mip_fst << 1 | zon << 2 | wconst << 3 | mip_sprite << 4 | big << 5;
    mip_tris[k] += ni / 3;
    mip_area[k] += area;
    if (s->tme) {
        mip_tex_area += area;
        if (gs_pica_mip_draw(s, (const GSHwOutVertex *)v, base, idx, ni)) mip3d_area += area;
    }
}
static void mip_field(int f)
{
    int k;
    if (!mip_every || f % mip_every) return;
    printf("mip fields %d-%d: textured area %.0f px a field, %.1f %% of it drawn as 3D "
           "(mipmaps); by features (tex fst z wconst sprite big: triangles, area a field):\n",
           f - mip_every + 1, f, mip_tex_area / mip_every,
           mip_tex_area ? 100.0 * mip3d_area / mip_tex_area : 0.0);
    for (k = 0; k < MIPK; k++)
        if (mip_tris[k])
            printf("  %d %d %d %d %d %d: %8.0f %10.0f\n", k & 1, k >> 1 & 1, k >> 2 & 1,
                   k >> 3 & 1, k >> 4 & 1, k >> 5 & 1, mip_tris[k] / mip_every,
                   mip_area[k] / mip_every);
    memset(mip_tris, 0, sizeof mip_tris);
    memset(mip_area, 0, sizeof mip_area);
    mip3d_area = mip_tex_area = 0.0;
}
/* the draw's FST and sprite-ness, from the PRIM in effect */
static void mip_prim(void)
{
    uint64_t attr = (gs.prmodecont & 1) ? gs.prim : gs.prmode;
    mip_fst = (int)(attr >> 8) & 1;
    mip_sprite = (gs.prim & 7) == 6;
}

/* the triangles idx[0..ni) of v (index k: v[k - base]): clipped with
 * --clip, then hashed (and scanned) vertex by vertex */
static uint16_t clip_tmp[3 * 65536];
static void out_tris(const GSHwState *s, PV *v, uint32_t base, int nv, int max_v, uint16_t *idx,
                     int ni, int max_i)
{
    int i;
    if (do_clip)
        ni = gs_pica_clip((GSHwOutVertex *)v, base, &nv, max_v, idx, ni, max_i, clip_tmp,
                          &clip_st);
    ps_prim = (int)(gs.prim & 0x7ff);
    if (mip_every)
        mip_note(s, v, base, idx, ni);
    if (render_dir) {
        if (render_mip)
            ps_tint = gs_pica_mip_draw(s, (const GSHwOutVertex *)v, base, idx, ni);
        ps_tris(s, (const GSHwOutVertex *)v, base, idx, ni);
    }
    for (i = 0; i < ni; i++) {
        PV o = v[idx[i] - base];
        memset(o.pad, 0, sizeof o.pad);
        hash(&o, sizeof o);
    }
    if (scan)
        for (i = 0; i + 2 < ni; i += 3) {
            PV t[3];
            t[0] = v[idx[i] - base]; t[1] = v[idx[i + 1] - base]; t[2] = v[idx[i + 2] - base];
            scan_tri(s, t);
        }
    ntris += (uint64_t)(ni / 3);
}
static void m_vert(const GSHwState *s, const GSHwVertex *v, PV *o)
{
    float iu = s->tme ? 1.0f / s->tex_w : 0.0f, iv = s->tme ? 1.0f / s->tex_h : 0.0f;
    float w = 1.0f / v->q;
    o->x = (v->x * kx + bx) * w;
    o->y = (v->y * ky + by) * w;
    o->z = -v->z * w;
    o->w = w;
    o->r = v->r; o->g = v->g; o->b = v->b; o->a = v->a; o->f = v->f;
    memset(o->pad, 0, sizeof o->pad);
    o->s = v->u * iu;
    o->t = v->v * iv;
}
static void m_draw(const GSHwState *s, const GSHwVertex *v, int n)
{
    PV o[64];
    uint16_t ix[64];
    int i;
    int pc = gs_cat_enter(GS_CAT_VERTEX);   /* as gs_pica.c's draw() */
    if (mip_every) mip_prim();
    m_state(s);
    ndraws++;
    draw_calls[n / 3 < 7 ? n / 3 : 7]++;
    for (i = 0; i < n; i++) {
        m_vert(s, &v[i], &o[i]);
        ix[i] = (uint16_t)i;
    }
    gs_cat_enter(GS_CAT_OTHER);   /* the mock's hashing */
    out_tris(s, o, 0, n, 64, ix, n, 64);
    gs_cat_leave(pc);
}
static int pica_cap = -1;
static uint32_t *pica_buf;
static size_t pica_n;
static void *m_tex(const uint32_t *rgba, int w, int h_)
{
    void *t;
    const uint32_t *src = rgba;
    int sw = w, sh = h_;
    if (pica_cap >= 0) {
        int pw, ph;
        gs_pica_tex_size(w, h_, pica_cap, &pw, &ph);
        if (pica_n < (size_t)pw * (size_t)ph) {
            pica_n = (size_t)pw * (size_t)ph;
            pica_buf = (uint32_t *)realloc(pica_buf, pica_n * 4);
            if (!pica_buf) exit(1);
        }
        if (!gs_pica_tex_fill(rgba, w, h_, pica_cap, pica_buf)) exit(1);
        rgba = pica_buf;
        w = pw;
        h_ = ph;
    }
    int pc = gs_cat_enter(GS_CAT_OTHER);   /* the mock's hashing */
    if (!tex_content) {
        hash(rgba, (size_t)w * (size_t)h_ * 4);
        t = handle();
        if (render_dir) ps_tex_new(t, src, sw, sh);
        gs_cat_leave(pc);
        return t;
    }
    t = handle();
    if (render_dir) ps_tex_new(t, src, sw, sh);
    if (handles >= tex_sum_n) {
        tex_sum_n = handles * 2 + 1024;
        tex_sum = (uint64_t *)realloc(tex_sum, tex_sum_n * sizeof *tex_sum);
        if (!tex_sum) exit(1);
    }
    tex_sum[handles] = sum64(rgba, (size_t)w * (size_t)h_) ^ (uint64_t)w << 48 ^ (uint64_t)h_ << 32;
    gs_cat_leave(pc);
    return t;
}
static void m_free(void *t)
{
    if (!tex_content) hash(&t, sizeof t);
    if (render_dir) ps_tex_free(t);
}
static int m_down(void *t, int x, int y, int w, int h_, uint32_t *rgba)
{
    (void)t; (void)x; (void)y;
    memset(rgba, 0, (size_t)w * (size_t)h_ * 4);
    return 1;
}
static void m_up(void *t, int x, int y, int w, int h_, const uint32_t *rgba)
{
    gpu_break(BR_UPLOAD);
    if (render_dir) ps_upload(t, x, y, w, h_, rgba);
    hash(&t, sizeof t); hash(&x, 4); hash(&y, 4);
    hash(rgba, (size_t)w * (size_t)h_ * 4);
}
static void m_present(const GSHwCircuit *c, int n, uint32_t bg)
{
    int i;
    gpu_break(BR_PRESENT);
    if (render_dir) ps_present(c, n, bg, render_dir, ps_field >= render_from);
    if (present_info && ps_field >= render_from) {
        GSHwDisplayRegs d;
        gs_hw_display_regs(&d);
        printf("present field %d: PMODE %llx DISPFB1 %llx DISPFB2 %llx bg %06x, %d circuit(s)",
               ps_field, (unsigned long long)d.pmode, (unsigned long long)d.dispfb[0],
               (unsigned long long)d.dispfb[1], (unsigned)bg, n);
        for (i = 0; i < n; i++)
            printf(" [target %zu alpha %d src %.0f,%.0f %.0fx%.0f dst %.2f,%.2f %.2fx%.2f]",
                   (size_t)c[i].target / 16, c[i].alpha, c[i].x, c[i].y, c[i].w, c[i].h, c[i].dx,
                   c[i].dy, c[i].dw, c[i].dh);
        printf("\n");
    }
    for (i = 0; i < n; i++)   /* field by field: the struct has padding */
        hash(&c[i], offsetof(GSHwCircuit, alpha) + sizeof c[i].alpha);
    hash(&bg, 4);
}

/* the batched path: the same vertices, hashed triangle by triangle */
static GSHwOutVertex bv[65536];
static uint16_t bi[3 * 65536];
static const GSHwState *bs;
static int check_batch;
static uint64_t check_bad;
static GSHwOutVertex *m_batch(const GSHwState *s, int nv, int ni, uint16_t **idx, uint32_t *base,
                              GSHwXform *xf)
{
    if (nv > 65536 - 7 || ni > 3 * 65536) return NULL;
    bs = s;
    if (mip_every) mip_prim();
    if (check_batch) {   /* poisoned: a vertex the front end does not write shows */
        int k;
        for (k = 0; k < nv; k++) bv[k].x = bv[k].w = NAN;
    }
    *idx = bi;
    *base = 7;    /* any base: the indices are taken relative to it */
    xf->kx = kx; xf->bx = bx; xf->ky = ky; xf->by = by; xf->kz = -1.0f;
    xf->ku = s->tme ? 1.0f / s->tex_w : 0.0f;
    xf->kv = s->tme ? 1.0f / s->tex_h : 0.0f;
    return bv;
}
static void m_batch_done(int nv, int ni)
{
    if (!ni) return;
    int pc = gs_cat_enter(GS_CAT_OTHER);   /* the mock (clipping: CLIP) */
    m_state(bs);
    ndraws++;
    batch_calls++;
    if (ni == 3) batch_tris1++;
    if (check_batch) {
        int k;
        for (k = 0; k < ni; k++) {
            int j = (int)bi[k] - 7;
            if (j < 0 || j >= nv || !(bv[j].w == bv[j].w) || !(bv[j].x == bv[j].x)) {
                if (check_bad++ < 16)
                    printf("field %d: batch index %d of %d refers to vertex %d of %d (%s)\n",
                           cur_field, k, ni, j, nv, j < 0 || j >= nv ? "out of range"
                                                                     : "not written");
            }
        }
    }
    out_tris(bs, (PV *)bv, 7, nv, 65536 - 7, bi, ni, 3 * 65536);
    gs_cat_leave(pc);
}

static GSHwBackend mock = { m_target, m_depth, m_draw, m_tex, m_free, m_down, m_up, m_present,
                            m_batch, m_batch_done };

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static uint64_t clock_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int from_field = -1;
static GSHwStats from_st;
static double from_t;
static uint64_t from_qw, from_trx;
static double now(void);
static void reset_counts(void)
{
    from_t = now();
    from_qw = gs_get_stats()->qwords;
    from_trx = gs_get_stats()->transfers_bytes;
    from_st = *gs_hw_stats();
    if (gs_prof_clock) {   /* --cats: from here on */
        gs_cat_switch(GS_CAT_OTHER);
        memset(gs_cat_ticks, 0, sizeof gs_cat_ticks);
        gs_cat_switches = 0;
    }
    ntris = nstates = ndraws = 0;
    memset(br, 0, sizeof br);
    memset(draw_calls, 0, sizeof draw_calls);
    gpu_draws = batch_calls = batch_tris1 = 0;
}

static int want_cats;   /* --cats: the time by part (gs_cat_*, gs.h) */
static void mip_field(int f);

/* one record into the GS; *f counts the fields */
static void exec_rec(const Rec *r, int *f)
{
    switch (r->type) {
    case GSDUMP_PRIV: gs_write_priv(r->reg, r->v); break;
    case GSDUMP_REG: gs_write_reg((int)r->reg, r->v); break;
    case GSDUMP_GIF: gs_gif_transfer(r->path ? r->path : 3, r->q, r->n); break;
    case GSDUMP_VRAM: memcpy(gs_vram(), r->q, GS_VRAM_SIZE); break;
    case GSDUMP_VSYNC:
        gs_hw_present();
        gs_vsync();
        ++*f;
        cur_field = *f;
        ps_stats_field();
        mip_field(*f);
        ps_field = *f + 1;
        ps_big_log = 0;
        if (*f == from_field) reset_counts();
        break;
    }
}

/* the next record of the dump into o (its buffer reused), consecutive GIF
 * records of one path as one transfer (the PC runner dumps an XGKICK
 * packet a qword per record; on the 3DS gs_gif_kick takes it whole).
 * *held: a record read past the one returned, kept for the next call.
 * 1: a record; 0: the end. */
static gsdump_rec held_r;
static uint8_t *held_buf;
static size_t held_cap;
static int held;
static int read_rec(FILE *fp, Rec *o)
{
    size_t k;
    int have = 0;
    for (;;) {
        if (!held) {
            if (gsdump_read(fp, &held_r, &held_buf, &held_cap) != 1) return have;
            held = 1;
        }
        const gsdump_rec *r = &held_r;
        const uint8_t *buf = held_buf;
        if (have) {
            /* only a GIF record of the same path joins the one in o */
            if (o->type != GSDUMP_GIF || r->type != GSDUMP_GIF || r->path != o->path) return 1;
        } else {
            o->type = r->type;
            o->path = r->path;
            o->n = 0;
        }
        held = 0;
        switch (r->type) {
        case GSDUMP_PRIV: case GSDUMP_REG:
            if (r->len < 16) continue;
            o->reg = gsdump_get32(buf);
            o->v = gsdump_get64(buf + 8);
            return 1;
        case GSDUMP_GIF: {
            size_t n = r->len / 16;
            if (o->n + n + 1 > o->cap) {
                o->cap = (o->n + n + 1) * 2;
                o->q = (gs_u128 *)realloc(o->q, o->cap * sizeof *o->q);
                if (!o->q) exit(1);
            }
            for (k = 0; k < n; k++) {
                o->q[o->n + k].lo = gsdump_get64(buf + k * 16);
                o->q[o->n + k].hi = gsdump_get64(buf + k * 16 + 8);
            }
            o->n += n;
            have = 1;
            continue;
        }
        case GSDUMP_VRAM:
            if (r->len != GS_VRAM_SIZE) continue;
            if (o->cap * sizeof *o->q < GS_VRAM_SIZE) {
                o->cap = GS_VRAM_SIZE / sizeof *o->q;
                o->q = (gs_u128 *)realloc(o->q, GS_VRAM_SIZE);
                if (!o->q) exit(1);
            }
            memcpy(o->q, buf, GS_VRAM_SIZE);
            return 1;
        case GSDUMP_VSYNC: return 1;
        default: continue;
        }
    }
}

static FILE *stream_fp;   /* --stream: the dump read as it is replayed */
static int replay(int fields)
{
    size_t i;
    int f = 0;
    gs_init();
    gs_hw_set_backend(&mock);   /* drops the last replay's textures */
    gs_hw_set_clock(clock_ns);
    if (want_cats) {
        memset(gs_cat_ticks, 0, sizeof gs_cat_ticks);
        gs_cat_switches = 0;
        gs_set_prof_clock(clock_ns);
    }
    h = 1469598103934665603ull;
    handles = 0;
    have_s = 0;
    reset_counts();
    memset(&clip_st, 0, sizeof clip_st);
    scan_n = 0;
    gpu_ok = 0;
    ps_field = 1;
    if (stream_fp) {
        Rec r;
        memset(&r, 0, sizeof r);
        while (f < fields && read_rec(stream_fp, &r))
            exec_rec(&r, &f);
        free(r.q);
        return f;
    }
    for (i = 0; i < nrec && f < fields; i++)
        exec_rec(&recs[i], &f);
    return f;
}

/* ---- --tags: PACKED register lists by count ---- */

typedef struct Tag { uint64_t regs; int nreg, prim; uint64_t tags, loops; } Tag;
static Tag tags[256];
static int ntags;

static void tag_seen(uint64_t regs, int nreg, int prim, uint32_t nloop)
{
    int i;
    for (i = 0; i < ntags; i++)
        if (tags[i].regs == regs && tags[i].nreg == nreg && tags[i].prim == prim) break;
    if (i == ntags) {
        if (ntags == 256) return;
        ntags++;
        tags[i].regs = regs; tags[i].nreg = nreg; tags[i].prim = prim;
    }
    tags[i].tags++;
    tags[i].loops += nloop;
}

static int cmp_tag(const void *a, const void *b)
{
    uint64_t x = ((const Tag *)a)->loops, y = ((const Tag *)b)->loops;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void tag_stats(void)
{
    /* per path: qwords left in the current tag's data */
    uint64_t left[4] = { 0 }, prim[4] = { 0 };
    size_t i, k;
    int t;
    for (i = 0; i < nrec; i++) {
        const Rec *r = &recs[i];
        int p = r->path & 3;
        if (r->type == GSDUMP_REG && r->reg == GS_PRIM) prim[1] = prim[2] = prim[3] = r->v;
        if (r->type != GSDUMP_GIF) continue;
        for (k = 0; k < r->n; k++) {
            uint64_t lo = r->q[k].lo, hi = r->q[k].hi;
            uint32_t nloop;
            int flg, nreg;
            if (left[p]) { left[p]--; continue; }
            nloop = (uint32_t)(lo & 0x7fff);
            flg = (int)(lo >> 58) & 3;
            nreg = (int)(lo >> 60) & 15;
            if (!nreg) nreg = 16;
            if ((lo >> 46) & 1) prim[p] = (lo >> 47) & 0x7ff;
            if (flg == 0) {
                left[p] = (uint64_t)nloop * (uint64_t)nreg;
                tag_seen(hi & (nreg == 16 ? ~0ull : (1ull << (4 * nreg)) - 1), nreg,
                         (lo >> 46) & 1 ? (int)prim[p] : -1, nloop);
            } else if (flg == 1) {
                left[p] = ((uint64_t)nloop * (uint64_t)nreg + 1) / 2;
            } else {
                left[p] = nloop;
            }
        }
    }
    qsort(tags, (size_t)ntags, sizeof *tags, cmp_tag);
    printf("PACKED tags: regs (first in the low digit), nreg, PRIM (-1: no PRE), tags, loops\n");
    for (t = 0; t < ntags && t < 24; t++)
        printf("  %0*llx %2d %4d %10llu %10llu\n", tags[t].nreg, (unsigned long long)tags[t].regs,
               tags[t].nreg, tags[t].prim, (unsigned long long)tags[t].tags,
               (unsigned long long)tags[t].loops);
}

int main(int argc, char **argv)
{
    const char *in = NULL;
    int fields = 1 << 30, repeat = 3, want_tags = 0, i, f = 0;
    FILE *fp;
    gsdump_rec r;
    uint8_t *buf = NULL;
    size_t cap = 0;
    double best = 1e30, best_win = 1e30;
    int nvs = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fields") && i + 1 < argc) fields = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tags")) want_tags = 1;
        else if (!strcmp(argv[i], "--tex-content")) tex_content = 1;
        else if (!strcmp(argv[i], "--pica") && i + 1 < argc) pica_cap = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--learn") && i + 1 < argc)
            gs_texlearn((size_t)atoi(argv[++i]) << 20);
        else if (!strcmp(argv[i], "--lazy")) gs_lazy_on = 1;
        else if (!strcmp(argv[i], "--from") && i + 1 < argc) from_field = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--budget") && i + 1 < argc)
            gs_hw_set_tex_budget((uint32_t)atoi(argv[++i]) << 10);   /* the 3DS: 6144 */
        else if (!strcmp(argv[i], "--scan") && i + 1 < argc) scan = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scan-lim") && i + 1 < argc) scan_lim = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--clip")) do_clip = 1;
        else if (!strcmp(argv[i], "--render") && i + 1 < argc) render_dir = argv[++i], do_clip = 1;
        else if (!strcmp(argv[i], "--render-from") && i + 1 < argc) render_from = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--render-draw-from") && i + 1 < argc) ps_draw_from = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--render-stats")) ps_stats = 1;
        else if (!strcmp(argv[i], "--render-mip")) render_mip = 1;
        else if (!strcmp(argv[i], "--check-batch")) check_batch = 1;
        else if (!strcmp(argv[i], "--present-info")) present_info = 1;
        else if (!strcmp(argv[i], "--big") && i + 1 < argc) ps_big_frac = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--cats")) want_cats = 1;
        else if (!strcmp(argv[i], "--stream")) stream_fp = stdin;   /* opened below */
        else if (!strcmp(argv[i], "--mip-stats") && i + 1 < argc) mip_every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-batch")) mock.batch = NULL, mock.batch_done = NULL;
        else if (!in) in = argv[i];
        else in = NULL, i = argc;
    }
    if (!in) {
        fprintf(stderr, "usage: gshw_replay DUMP [--fields N] [--repeat R] [--tags] [--no-batch] [--budget KB] [--tex-content] [--pica TEXMAX] [--from N] [--clip] [--scan N] [--scan-lim PX] [--check-batch] [--render DIR [--render-from N] [--render-draw-from N] [--big FRAC] [--render-stats] [--render-mip] [--present-info]] [--stream] [--mip-stats N]\n");
        return 2;
    }
    fp = fopen(in, "rb");
    if (!fp || gsdump_check_header(fp)) { fprintf(stderr, "%s: not a GS dump\n", in); return 1; }
    if (stream_fp) {
        /* --stream: read while replaying (once): a dump larger than memory */
        stream_fp = fp;
        repeat = 1;
        if (want_tags) fprintf(stderr, "--tags: not with --stream\n");
        want_tags = 0;
    }
    while (!stream_fp && gsdump_read(fp, &r, &buf, &cap) == 1) {
        Rec *o;
        /* nothing past the fields replayed is loaded */
        if (r.type == GSDUMP_VSYNC && ++nvs > fields) break;
        size_t k;
        if (nrec == caprec) {
            caprec = caprec ? caprec * 2 : 4096;
            recs = (Rec *)realloc(recs, caprec * sizeof *recs);
            if (!recs) return 1;
        }
        o = &recs[nrec];
        memset(o, 0, sizeof *o);
        o->type = r.type;
        o->path = r.path;
        switch (r.type) {
        case GSDUMP_PRIV: case GSDUMP_REG:
            if (r.len < 16) continue;
            o->reg = gsdump_get32(buf);
            o->v = gsdump_get64(buf + 8);
            break;
        case GSDUMP_GIF:
            /* consecutive records of one path as one transfer (the PC
             * runner dumps an XGKICK packet a qword per record; on the
             * 3DS gs_gif_kick takes it whole) */
            if (nrec && recs[nrec - 1].type == GSDUMP_GIF && recs[nrec - 1].path == r.path) {
                Rec *pr = &recs[nrec - 1];
                size_t n = r.len / 16;
                if (pr->n + n > pr->cap) {
                    pr->cap = (pr->n + n) * 2;
                    pr->q = (gs_u128 *)realloc(pr->q, pr->cap * sizeof *pr->q);
                    if (!pr->q) return 1;
                }
                for (k = 0; k < n; k++) {
                    pr->q[pr->n + k].lo = gsdump_get64(buf + k * 16);
                    pr->q[pr->n + k].hi = gsdump_get64(buf + k * 16 + 8);
                }
                pr->n += n;
                continue;
            }
            o->n = o->cap = r.len / 16;
            o->q = (gs_u128 *)malloc(o->n * sizeof *o->q + 1);
            if (!o->q) return 1;
            for (k = 0; k < o->n; k++) {
                o->q[k].lo = gsdump_get64(buf + k * 16);
                o->q[k].hi = gsdump_get64(buf + k * 16 + 8);
            }
            break;
        case GSDUMP_VRAM:
            if (r.len != GS_VRAM_SIZE) continue;
            o->q = (gs_u128 *)malloc(GS_VRAM_SIZE);
            if (!o->q) return 1;
            memcpy(o->q, buf, GS_VRAM_SIZE);
            break;
        case GSDUMP_VSYNC: break;
        default: continue;
        }
        nrec++;
    }
    if (!stream_fp) fclose(fp);
    free(buf);
    if (want_tags) tag_stats();
    if (scan || render_dir) repeat = 1;
    for (i = 0; i < repeat; i++) {
        double t = now(), d;
        f = replay(fields);
        d = now() - t;
        if (d < best) best = d;
        if (from_field >= 0 && f > from_field && (now() - from_t) * 1000.0 / (f - from_field) < best_win)
            best_win = (now() - from_t) * 1000.0 / (f - from_field);
    }
    if (gs_tp_stats.hits + gs_tp_stats.misses)
        printf("prepared %llu (%llu in place), not %llu; learnt %llu, %llu KB now; "
               "blocks noted %llu, copied after all %llu\n",
               (unsigned long long)gs_tp_stats.hits, (unsigned long long)gs_tp_stats.skips,
               (unsigned long long)gs_tp_stats.misses, (unsigned long long)gs_tp_stats.learnt,
               (unsigned long long)gs_tp_stats.learnt_bytes >> 10,
               (unsigned long long)gs_tp_stats.lazy_blocks,
               (unsigned long long)gs_tp_stats.lazy_puts);
    {
        const GSHwStats *s = gs_hw_stats();
        printf("%d field(s), %llu prims, %llu triangles in %llu draw calls, %llu states, "
               "%llu state builds; best of %d: %.3f s, %.4f ms/field; hash %016llx\n",
               f, (unsigned long long)s->prims, (unsigned long long)ntris,
               (unsigned long long)ndraws, (unsigned long long)nstates,
               (unsigned long long)s->state_builds, repeat, best,
               f ? best * 1000.0 / f : 0.0, (unsigned long long)h);
        printf("textures (last replay): %llu hits, %llu misses, %llu evictions, %llu MB decoded\n",
               (unsigned long long)(s->tex_hits ), (unsigned long long)(s->tex_misses ),
               (unsigned long long)(s->tex_evictions ),
               (unsigned long long)(s->tex_bytes >> 20));
        if (want_cats) {
            static const char *const nm[GS_CAT_N] = { "other/mock", "gif", "upload",
                "vertex", "clip", "state", "tex", "draw", "gpuwait", "present", "readback" };
            int k;
            gs_cat_switch(GS_CAT_OTHER);   /* closes the open part */
            double nf = from_field >= 0 && f > from_field ? f - from_field : f;
            printf("parts (last replay, from field %d, ms a field; %.0f switches a field):",
                   from_field >= 0 ? from_field : 0, nf ? (double)gs_cat_switches / nf : 0.0);
            for (k = 0; k < GS_CAT_N; k++)
                if (gs_cat_ticks[k])
                    printf(" %s %.4f", nm[k], nf ? gs_cat_ticks[k] * 1e-6 / nf : 0.0);
            printf("\n");
        }
        if (do_clip)
            printf("clip (last replay): %u triangles clipped (%u added), %u dropped, %u left "
                   "unclipped (no room)\n", clip_st.clipped, clip_st.added_tris, clip_st.dropped,
                   clip_st.overflow);
        if (check_batch)
            printf("check-batch: %llu indices to vertices the batch did not write\n",
                   (unsigned long long)check_bad);
        if (render_dir)
            printf("render: %llu big triangles (over --big of the scissor), %llu with w <= 0 "
                   "skipped\n", (unsigned long long)ps_big_n, (unsigned long long)ps_skipped_w);
        if (scan)
            printf("scan: %llu triangles with a vertex over %g pixels outside the frame\n",
                   (unsigned long long)scan_n, scan_lim);
        if (from_field >= 0 && f > from_field) {
            double nf = f - from_field;
            int k;
            printf("fields %d-%d, per field: %.1f triangles, %.1f batches (%.1f of one "
                   "triangle), draw() calls %.1f x3 %.1f x6 %.1f other; %.1f GPU draws, "
                   "breaks:\n", from_field, f, ntris / nf, batch_calls / nf, batch_tris1 / nf,
                   draw_calls[1] / nf, draw_calls[2] / nf,
                   (ndraws - batch_calls - draw_calls[1] - draw_calls[2]) / nf, gpu_draws / nf);
            for (k = 0; k < BR_N; k++)
                printf("  %-26s %9.1f\n", br_name[k], br[k] / nf);
            {
                static const char *const tt[GSHW_TT_N] = { "lookup", "hash", "compare", "raw",
                                                            "convert", "create", "copy" };
                const GSHwStats *a = &from_st;
#define PF(x) ((double)(s->x - a->x) / nf)
                printf("  textures per field: %.1f lookups, hits %.1f place (%.2f by blocks) %.2f "
                       "content; misses %.2f new %.2f stale %.2f palette; %.2f hashes (%.0f bytes "
                       "read), %.2f compares (%.0f bytes, %.2f failed); %.0f texels converted, %.0f raw "
                       "texels\n",
                       PF(tex_lookups), PF(tex_hit_place), PF(tex_hit_block), PF(tex_hit_content),
                       PF(tex_miss_new),
                       PF(tex_miss_stale), PF(tex_miss_pal), PF(tex_hashes), PF(tex_hash_bytes),
                       PF(tex_compares), PF(tex_compare_bytes), PF(tex_compare_fails), PF(tex_texels),
                       PF(tex_raw_texels));
                printf("  texture time per field (ms):");
                for (k = 0; k < GSHW_TT_N; k++)
                    printf(" %s %.4f", tt[k], PF(tex_ticks[k]) / 1e6);
                printf("\n");
#undef PF
            }
            printf("  GIF qwords %.0f, host->local bytes %.0f, best of %d %.4f ms/field\n",
                   (double)(gs_get_stats()->qwords - from_qw) / nf,
                   (double)(gs_get_stats()->transfers_bytes - from_trx) / nf,
                   repeat, best_win);
        }
    }
    return 0;
}
