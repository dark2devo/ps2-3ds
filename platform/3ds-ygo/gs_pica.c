/*
 * gs_pica.c -- the GS's hardware back end on the 3DS: citro3d draws on
 * the PICA200 for gs/gs_hw.c's triangles (gs/gs_hw.h), into off-screen
 * render targets that stand in for the GS frame buffers, composed onto
 * the top screen by textured quads. docs/ygo/gs.md, "The PICA200 back
 * end", has the design and what is approximated.
 *
 *  - Targets: one RGBA8 texture in VRAM per (FBP, FBW, PSM), 512x256 by
 *    default: the GS's 640x448 frame drawn at 0.5 x 240/448 (sx, sy), the
 *    pixels the 320x240 picture area shows; "res=full": 512x512 at 0.8 x 1.
 *    One D24S8 buffer of the same size per ZBP, attached to whichever
 *    target draws with it.
 *    Window y = GS y; the target is sampled as a texture with t = y / H.
 *  - Vertices: clip coordinates on the CPU (x, y from the window, z = -Z
 *    in [-1, 0], w = 1/Q), RGBA bytes, texcoords; indexed triangles batched
 *    per GSHwState into a linear-memory arena (vertices, then the u16
 *    indices), one C3D_DrawElements per batch. Strips and fans come
 *    whole from gs_hw.c (be_batch), each vertex written once, straight
 *    into the arena.
 *  - Colour: the combiner doubles the alpha it outputs (GS 0x80 -> 0xff),
 *    so the blender's SRC/DST_ALPHA and the alpha test see GS alpha/128.
 *    MODULATE is tex*vtx x2 (alpha x4 with TCC), DECAL tex, HIGHLIGHT a
 *    second stage tex*vtx*2 + a; fog one stage, c*f + fogcol*(1-f), with
 *    f per pixel from a ramp texture on unit 1 sampled at the vertices'
 *    F (texcoord1), so F changes need no new draw;
 *    Cs*(1+X) (A=Cs B=0/Cd D=Cs) a stage c + c*X before the blender.
 *  - Frames: a citro3d frame begins at the first draw after a present
 *    (waiting for the previous one: vertex arena, textures freed since
 *    and readbacks are then safe) and ends at the present.
 */
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs.h"
#include "gs_hw.h"
#include "gs_hw_pica.h"
#include "gs_pica.h"

extern const u8 gs_pica_shbin[];
extern const u32 gs_pica_shbin_size;

/* the render targets' size and how the GS frame is scaled into them
 * (gs_pica_init's res_full): native, 512x256 with the 640x448 frame at
 * 0.5 x 240/448 -- the 320x240 picture area's own pixels; full, 512x512 at
 * 0.8 x 1 */
static int s_rt_w = 512, s_rt_h = 256, s_res_full;
static int s_texmax;                   /* textures above this are downsampled */
#define ARENA_BYTES (1536 * 1024)          /* one segment: under 65536 vertices */
#define NSEG 2                             /* segments a frame can use */
#define MAX_V (ARENA_BYTES / (int)sizeof(PV))
#define MAX_I (3 * MAX_V * NSEG)
#define MAX_TEX_FREE 256

#define DISPLAY_TRANSFER_FLAGS                                                    \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |                               \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

typedef GSHwOutVertex PV;   /* x, y, z, w; r, g, b, a; f, pad; s, t */

typedef struct PDepth { void *buf; } PDepth;
typedef struct PTarget {
    u32 fbp;                           /* the GS key (diagnostics) */
    C3D_Tex tex;
    C3D_RenderTarget *rt;
    float sx, sy;
    PDepth *depth;
} PTarget;
typedef struct PTex { C3D_Tex tex; } PTex;

static DVLB_s *s_dvlb;
static shaderProgram_s s_prog;
static C3D_AttrInfo s_attr;
static C3D_BufInfo s_buf[NSEG];       /* one per arena segment */
static C3D_RenderTarget *s_top;
static PV *s_arena;                    /* NSEG segments of MAX_V vertices */
static PV *s_vbase;                    /* the segment in use */
static int s_seg;
static unsigned s_split_log;
static u16 *s_idx;                     /* the index arena, after the vertices */
static int s_used;                     /* vertices in the arena */
static int s_iused, s_ifirst;          /* indices; the batch's first */
static int s_in_frame;
static GSHwState s_cur;
static int s_cur_ok;
/* the state apply() last set up in citro3d (s_app_ok): only what changed
 * is set again */
static GSHwState s_app;
static int s_app_ok;
static PTarget *s_cur_t;
static PTex *s_free[MAX_TEX_FREE];
static int s_nfree;
static u64 s_wait_ticks, s_frames, s_draws, s_splits;
static u64 s_gpu_draw_us, s_gpu_cpu_us, s_gpu_timed;
static u32 s_gpu_draw_max_us;
static int s_shot_pending;
static char s_shot_path[96];
static u32 s_combiner_key[8];
static C3D_Tex s_fogramp;              /* 256x8 L8: texel x = x (F/255) */
static int s_combiner_ok;

/* ---- tiling ---- */

static u8 s_morton[64];

static void morton_init(void)
{
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            s_morton[y * 8 + x] = (u8)((x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 |
                                       (x & 4) << 2 | (y & 4) << 3);
}

/* offset (in pixels) of window pixel (x, y) in a w x h tiled buffer:
 * rows are stored bottom-up (memory row = h - 1 - y), 8x8 Morton tiles */
static inline u32 tile_off(int x, int y, int w, int h)
{
    int ym = h - 1 - y;
    return (u32)((((ym >> 3) * (w >> 3) + (x >> 3)) << 6) + s_morton[((ym & 7) << 3) | (x & 7)]);
}

/* 0xAABBGGRR (GS byte order) -> PICA RGBA8 word 0xRRGGBBAA */
static inline u32 to_pica(u32 v) { return __builtin_bswap32(v); }

/* ---- frames ---- */

static void free_deferred(void)
{
    for (int i = 0; i < s_nfree; i++) {
        C3D_TexDelete(&s_free[i]->tex);
        free(s_free[i]);
    }
    s_nfree = 0;
}

static void write_shot(void);

/* ---- the last RING_N pictures (diagnostic) ----
 * After each present, once the GPU is done (the next frame_begin), the
 * top screen's target is copied by the GPU's display transfer into a ring
 * slot in linear memory (RGB565, the screen's 240x400 layout: 188 KB);
 * gs_pica_mark writes the ring out as PPM files, so a tap on the bottom
 * screen right after something odd keeps the frames that showed it. */
#define RING_N 16
#define RING_PX (240 * 400)
#define RING_TRANSFER_FLAGS                                                       \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |                               \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
static int s_ring_on = 1;
static u16 *s_ring;                    /* RING_N slots */
static u32 s_ring_vs[RING_N];
static u64 s_ring_fr[RING_N];
static int s_ring_next, s_ring_count, s_ring_pending;
static u32 s_ring_pend_vs;
static u64 s_ring_pend_fr;

/* What each present's frame did, kept beside its picture (s_rec[k] goes
 * with ring slot k) and written to the log by a tap: the targets drawn to
 * (draw calls, triangles), uploads and downloads, the circuits composed
 * and the display registers, the triangles over 40% of their scissor
 * ("full-screen"), and the REC_BIG largest triangles over s_big_frac of
 * their scissor with their state, vertices and GS registers. A frame is
 * everything from one present to the next (several citro3d frames when
 * one was split). */
#define REC_TG 6
#define REC_BIG 8
typedef struct BigRec {
    float area;                        /* x2, target pixels */
    float pct;
    u32 order;                         /* the triangle's place in the frame */
    u8 clipped;
    GSHwState s;
    GSHwRegs r;
    PV v[3];
} BigRec;
typedef struct FrameRec {
    u64 fr0, fr1;                      /* citro3d frames (s_frames) */
    u32 vsync;                         /* the vsync the present showed */
    u32 big_n, full_n, uploads, downloads, splits;
    int ntg;
    struct { u32 fbp; u32 draws, tris; } tg[REC_TG];
    u32 other_draws;                   /* targets past REC_TG */
    int ncirc;
    struct { u32 fbp; int alpha; float x, y, w, h, dx, dy, dw, dh; } circ[2];
    u32 bg;
    GSHwDisplayRegs d;
    int nbig;
    BigRec big[REC_BIG];
} FrameRec;
static FrameRec s_rec_cur, s_rec_pend, s_rec[RING_N];
static u32 s_rec_order;
static float s_big_frac = 0.10f;
static u64 s_big_seen;                 /* big triangles since the last mark */

static void rec_draw(const PTarget *t, int tris)
{
    FrameRec *r = &s_rec_cur;
    u32 fbp = t ? t->fbp : 0xffffffffu;   /* none: the top screen */
    int i;
    for (i = 0; i < r->ntg && r->tg[i].fbp != fbp; i++)
        ;
    if (i == r->ntg) {
        if (i == REC_TG) {
            r->other_draws++;
            return;
        }
        r->ntg++;
        r->tg[i].fbp = fbp;
        r->tg[i].draws = r->tg[i].tris = 0;
    }
    r->tg[i].draws++;
    r->tg[i].tris += (u32)tris;
}

/* the picture of the last present into the ring; the GPU is idle or
 * finishing that frame (outside a citro3d frame) */
static void ring_capture(void)
{
    s_ring_pending = 0;
    if (!s_ring)
        return;
    int k = s_ring_next;
    C3D_SyncDisplayTransfer((u32 *)s_top->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400),
                            (u32 *)(s_ring + (size_t)k * RING_PX), GX_BUFFER_DIM(240, 400),
                            RING_TRANSFER_FLAGS);
    s_ring_vs[k] = s_ring_pend_vs;
    s_ring_fr[k] = s_ring_pend_fr;
    s_rec[k] = s_rec_pend;
    s_ring_next = (k + 1) % RING_N;
    if (s_ring_count < RING_N)
        s_ring_count++;
}

static void frame_begin(void)
{
    if (s_in_frame)
        return;
    u64 t0 = svcGetSystemTick();
    if (s_ring_pending)
        ring_capture();
    C3D_FrameBegin(0);
    s_wait_ticks += svcGetSystemTick() - t0;
    s_in_frame = 1;
    s_used = s_iused = s_ifirst = 0;
    s_cur_ok = s_app_ok = 0;
    s_cur_t = NULL;
    s_combiner_ok = 0;
    free_deferred();
    if (s_shot_pending == 2)
        write_shot();
    C3D_BindProgram(&s_prog);
    C3D_SetAttrInfo(&s_attr);
    s_seg = 0;
    s_vbase = s_arena;
    C3D_SetBufInfo(&s_buf[0]);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthMap(true, -1.0f, 0.0f);
    C3D_TexBind(1, &s_fogramp);
}

static void flush(void)
{
    if (s_iused > s_ifirst) {
        C3D_DrawElements(GPU_TRIANGLES, s_iused - s_ifirst, C3D_UNSIGNED_SHORT, s_idx + s_ifirst);
        s_draws++;
        rec_draw(s_cur_t, (s_iused - s_ifirst) / 3);
        /* the next batch's indices 16-byte aligned */
        s_iused = s_ifirst = (s_iused + 7) & ~7;
    }
}

static void frame_end(void)
{
    if (!s_in_frame)
        return;
    flush();
    C3D_FrameEnd(0);
    s_in_frame = 0;
    s_frames++;
    /* citro3d times the frame before this one (ms, floats) */
    float dr = C3D_GetDrawingTime(), pr = C3D_GetProcessingTime();
    if (dr > 0.0f) {
        u32 us = (u32)(dr * 1000.0f);
        s_gpu_draw_us += us;
        s_gpu_cpu_us += (u64)(pr * 1000.0f);
        s_gpu_timed++;
        if (us > s_gpu_draw_max_us)
            s_gpu_draw_max_us = us;
    }
}

/* room for nv more vertices and ni indices, and for the next batch's
 * commands: when the arena or the GPU command buffer is nearly full the
 * frame is submitted and the next one waits for it. A screen with many
 * small batches and state changes (the Free Battle loading, ~1 400 draws
 * a field) fills C3D_Init's command buffer before the arena; a full one
 * is a libctru panic (svcBreak in GPUCMD_AddInternal) */
#define CMD_SLACK_WORDS 0x4000u     /* 64 KB */
static void need(int nv, int ni)
{
    int room_i = s_iused + ni + 8 <= MAX_I;
    int room_cmd = gpuCmdBufOffset + CMD_SLACK_WORDS <= gpuCmdBufSize;
    if (s_used + nv <= MAX_V && room_i && room_cmd)
        return;
    if (room_i && room_cmd && s_seg + 1 < NSEG) {
        /* the next arena segment, in the same frame: a vertex buffer
         * change is GPU state like any other (16-bit indices address one
         * segment) */
        flush();
        s_seg++;
        s_vbase = s_arena + s_seg * MAX_V;
        s_used = 0;
        C3D_SetBufInfo(&s_buf[s_seg]);
        return;
    }
    /* the frame so far is submitted and the next one waits for it; the
     * state is set again from scratch (frame_begin clears what apply()
     * remembers, and the callers apply after need) */
    s_splits++;
    s_rec_cur.splits++;
    if (s_split_log < 16) {
        s_split_log++;
        printf("gspica: frame split (%s full: %d vertices, %d indices, "
               "command buffer %lu of %lu words)\n",
               !room_cmd ? "command buffer" : !room_i ? "index arena" : "vertex arena",
               s_seg * MAX_V + s_used, s_iused, (unsigned long)gpuCmdBufOffset,
               (unsigned long)gpuCmdBufSize);
    }
    frame_end();
    frame_begin();
}

/* the n vertices just written at s_used drawn as they are, without
 * indices (the present's and the upload's quads: see be_present) */
static void draw_arrays(int n)
{
    flush();
    C3D_DrawArrays(GPU_TRIANGLES, s_used, n);
    s_draws++;
    rec_draw(s_cur_t, n / 3);
    s_used += n;
}

/* ---- the back end ---- */

static void *be_target_create(uint32_t fbp, uint32_t fbw, int psm)
{
    PTarget *t = calloc(1, sizeof *t);
    if (!t)
        return NULL;
    t->fbp = fbp;
    if (!C3D_TexInitVRAM(&t->tex, s_rt_w, s_rt_h, GPU_RGBA8)) {
        printf("gspica: no VRAM for a %dx%d target (FBP %#x)\n", s_rt_w, s_rt_h, (unsigned)fbp);
        free(t);
        return NULL;
    }
    t->rt = C3D_RenderTargetCreateFromTex(&t->tex, GPU_TEXFACE_2D, 0, -1);
    if (!t->rt) {
        C3D_TexDelete(&t->tex);
        free(t);
        return NULL;
    }
    int gw = (int)fbw * 64;
    if (s_res_full) {
        t->sx = gw > s_rt_w ? (float)s_rt_w / (float)gw : 1.0f;
        t->sy = 1.0f;
    } else {
        /* the picture area's 320x240 from the GS's 640x448 */
        t->sx = gw > 320 ? 320.0f / (float)gw : 1.0f;
        t->sy = 240.0f / 448.0f;
    }
    C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&t->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    frame_begin();
    C3D_RenderTargetClear(t->rt, C3D_CLEAR_COLOR, 0, 0);
    printf("gspica: target FBP %#x FBW %u PSM %#x -> %dx%d RGBA8 (scale %.2f x %.2f)\n",
           (unsigned)fbp, (unsigned)fbw, psm, s_rt_w, s_rt_h, t->sx, t->sy);
    (void)psm;
    return t;
}

static void *be_depth_create(uint32_t zbp, uint32_t fbw, int zpsm)
{
    PDepth *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->buf = vramAlloc(C3D_CalcDepthBufSize(s_rt_w, s_rt_h, GPU_RB_DEPTH24_STENCIL8));
    if (!d->buf) {
        printf("gspica: no VRAM for a depth buffer (ZBP %#x)\n", (unsigned)zbp);
        free(d);
        return NULL;
    }
    printf("gspica: depth ZBP %#x PSM %#x -> %dx%d D24S8\n", (unsigned)zbp, zpsm, s_rt_w, s_rt_h);
    (void)fbw;
    return d;
}

static GPU_TESTFUNC test_func(int f)
{
    static const GPU_TESTFUNC m[8] = { GPU_NEVER, GPU_ALWAYS, GPU_LESS, GPU_LEQUAL,
                                       GPU_EQUAL, GPU_GEQUAL, GPU_GREATER, GPU_NOTEQUAL };
    return m[f & 7];
}

static GPU_BLENDFACTOR blend_factor(int f)
{
    static const GPU_BLENDFACTOR m[8] = { GPU_ZERO, GPU_ONE, GPU_SRC_ALPHA,
                                          GPU_ONE_MINUS_SRC_ALPHA, GPU_DST_ALPHA,
                                          GPU_ONE_MINUS_DST_ALPHA, GPU_CONSTANT_ALPHA,
                                          GPU_ONE_MINUS_CONSTANT_ALPHA };
    return m[f & 7];
}

static inline u32 dbl(u32 a) { return a * 2 > 255 ? 255 : a * 2; }

static void env_reset(int from)
{
    for (int i = from; i < 6; i++) {
        C3D_TexEnv *e = C3D_GetTexEnv(i);
        C3D_TexEnvInit(e);
    }
}

/* the combiner for s: texture function, fog, the Cs*(1+X) stage */
static void set_combiner(const GSHwState *s)
{
    u32 key[8] = { s->tme, s->tfx, s->tcc, s->fog, 0,
                   s->fog ? s->fogcol : 0, s->src_scale, s->src_scale ? s->bfix : 0 };
    if (s_combiner_ok && !memcmp(key, s_combiner_key, sizeof key))
        return;
    memcpy(s_combiner_key, key, sizeof key);
    s_combiner_ok = 1;
    int n = 0;
    C3D_TexEnv *e = C3D_GetTexEnv(n++);
    C3D_TexEnvInit(e);
    if (!s->tme) {
        C3D_TexEnvSrc(e, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
        C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
        C3D_TexEnvScale(e, C3D_Alpha, GPU_TEVSCALE_2);
    } else {
        C3D_TexEnvSrc(e, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
        switch (s->tfx) {
        case 0: /* MODULATE */
            C3D_TexEnvFunc(e, C3D_RGB, GPU_MODULATE);
            C3D_TexEnvScale(e, C3D_RGB, GPU_TEVSCALE_2);
            break;
        case 1: /* DECAL */
            C3D_TexEnvFunc(e, C3D_RGB, GPU_REPLACE);
            break;
        default: /* HIGHLIGHT(2): tex*vtx here, + a in the next stage */
            C3D_TexEnvFunc(e, C3D_RGB, GPU_MODULATE);
            break;
        }
        if (!s->tcc) {
            C3D_TexEnvSrc(e, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
            C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
            C3D_TexEnvScale(e, C3D_Alpha, GPU_TEVSCALE_2);
        } else if (s->tfx == 0) {
            C3D_TexEnvFunc(e, C3D_Alpha, GPU_MODULATE);
            C3D_TexEnvScale(e, C3D_Alpha, GPU_TEVSCALE_4);
        } else if (s->tfx == 2) {
            C3D_TexEnvFunc(e, C3D_Alpha, GPU_ADD);
            C3D_TexEnvScale(e, C3D_Alpha, GPU_TEVSCALE_2);
        } else {
            C3D_TexEnvFunc(e, C3D_Alpha, GPU_REPLACE);
            C3D_TexEnvScale(e, C3D_Alpha, GPU_TEVSCALE_2);
        }
        if (s->tfx >= 2) {
            e = C3D_GetTexEnv(n++);
            C3D_TexEnvInit(e);
            C3D_TexEnvSrc(e, C3D_RGB, GPU_PRIMARY_COLOR, GPU_CONSTANT, GPU_PREVIOUS);
            C3D_TexEnvOpRgb(e, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_SRC_COLOR,
                            GPU_TEVOP_RGB_SRC_COLOR);
            C3D_TexEnvFunc(e, C3D_RGB, GPU_MULTIPLY_ADD);
            C3D_TexEnvScale(e, C3D_RGB, GPU_TEVSCALE_2);
            C3D_TexEnvColor(e, 0x80808080);
        }
    }
    if (s->fog) {
        /* c*f + fogcol*(1-f), f = the ramp at the interpolated F */
        e = C3D_GetTexEnv(n++);
        C3D_TexEnvInit(e);
        C3D_TexEnvSrc(e, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_TEXTURE1);
        C3D_TexEnvFunc(e, C3D_RGB, GPU_INTERPOLATE);
        C3D_TexEnvColor(e, (s->fogcol & 0xffffffu) | 0xff000000u);
    }
    if (s->src_scale) {
        /* c + c*X with X = As (the doubled output alpha) or FIX */
        e = C3D_GetTexEnv(n++);
        C3D_TexEnvInit(e);
        if (s->src_scale == 2) {
            u32 a = dbl(s->bfix);
            C3D_TexEnvSrc(e, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_PREVIOUS);
            C3D_TexEnvColor(e, a << 24);
        } else {
            C3D_TexEnvSrc(e, C3D_RGB, GPU_PREVIOUS, GPU_PREVIOUS, GPU_PREVIOUS);
        }
        C3D_TexEnvOpRgb(e, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA,
                        GPU_TEVOP_RGB_SRC_COLOR);
        C3D_TexEnvFunc(e, C3D_RGB, GPU_MULTIPLY_ADD);
    }
    env_reset(n);
}

static void bind_target(PTarget *t, PDepth *d)
{
    if (s_cur_t == t && (!d || t->depth == d))
        return;
    flush();
    if (d && t->depth != d) {
        /* through C3D_FrameBufDepth: it also sets depthMask, the
         * framebuffer's depth read/write enables (GPUREG_DEPTHBUFFER_READ/
         * WRITE). Set by hand they stay 0 and every depth test passes
         * without a depth write: the 3D scenes drew in submission order
         * (the sky dome over the arena floor and the Select Area island) */
        C3D_FrameBufDepth(&t->rt->frameBuf, d->buf, GPU_RB_DEPTH24_STENCIL8);
        t->depth = d;
    }
    C3D_FrameDrawOn(t->rt);
    s_cur_t = t;
}

static void apply(const GSHwState *s)
{
    PTarget *t = s->target;
    const GSHwState *o = s_app_ok ? &s_app : NULL;
    bind_target(t, s->depth);

    /* scissor, in target pixels */
    if (!o || o->target != s->target || o->sc_x0 != s->sc_x0 || o->sc_y0 != s->sc_y0 ||
        o->sc_x1 != s->sc_x1 || o->sc_y1 != s->sc_y1) {
        int x0 = (int)(s->sc_x0 * t->sx), y0 = (int)(s->sc_y0 * t->sy);
        int x1 = (int)((s->sc_x1 + 1) * t->sx + 0.5f), y1 = (int)((s->sc_y1 + 1) * t->sy + 0.5f);
        if (x1 > s_rt_w) x1 = s_rt_w;
        if (y1 > s_rt_h) y1 = s_rt_h;
        if (x0 <= 0 && y0 <= 0 && x1 >= s_rt_w && y1 >= s_rt_h)
            C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        else
            C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)x0, (u32)y0, (u32)x1, (u32)y1);
    }

    if (!o || !o->depth != !s->depth || o->zwrite != s->zwrite || o->ztest != s->ztest ||
        o->color_mask != s->color_mask) {
        GPU_WRITEMASK wm = (GPU_WRITEMASK)(s->color_mask & 15);
        if (s->depth) {
            if (s->zwrite)
                wm = (GPU_WRITEMASK)(wm | GPU_WRITE_DEPTH);
            C3D_DepthTest(true, test_func(s->ztest), wm);
        } else {
            C3D_DepthTest(false, GPU_ALWAYS, wm);
        }
    }
    if (!o || o->atest != s->atest || o->aref != s->aref) {
        if (s->atest == GSHW_ALWAYS)
            C3D_AlphaTest(false, GPU_ALWAYS, 0);
        else
            C3D_AlphaTest(true, test_func(s->atest), (int)dbl(s->aref));
    }

    static const GPU_BLENDEQUATION eq[3] = { GPU_BLEND_ADD, GPU_BLEND_SUBTRACT,
                                             GPU_BLEND_REVERSE_SUBTRACT };
    if (!o || o->blend != s->blend || o->bop != s->bop || o->bsrc != s->bsrc ||
        o->bdst != s->bdst || o->bfix != s->bfix) {
        if (s->blend) {
            C3D_AlphaBlend(eq[s->bop % 3], GPU_BLEND_ADD, blend_factor(s->bsrc),
                           blend_factor(s->bdst), GPU_ONE, GPU_ZERO);
            u32 a = dbl(s->bfix);
            C3D_BlendingColor(a | a << 8 | a << 16 | a << 24);
        } else {
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        }
    }

    set_combiner(s);
    if (s->tme && !s->tex) {
        static unsigned nulls;
        if (nulls++ < 8)
            printf("gspica: textured state without a texture (TEX %ux%u)\n",
                   (unsigned)s->tex_w, (unsigned)s->tex_h);
    }
    if (s->tme && s->tex &&
        (!o || !o->tme || o->tex != s->tex || o->linear != s->linear ||
         o->clamp_s != s->clamp_s || o->clamp_t != s->clamp_t)) {
        PTex *x = s->tex;
        C3D_TexSetFilter(&x->tex, (s->linear & 1) ? GPU_LINEAR : GPU_NEAREST,
                         (s->linear & 2) ? GPU_LINEAR : GPU_NEAREST);
        C3D_TexSetWrap(&x->tex, s->clamp_s ? GPU_CLAMP_TO_EDGE : GPU_REPEAT,
                       s->clamp_t ? GPU_CLAMP_TO_EDGE : GPU_REPEAT);
        C3D_TexBind(0, &x->tex);
    }
    s_app = *s;
    s_app_ok = 1;
}

/* the vertex conversion for one state (s_pv_serial): the scale to clip
 * space and to texture coordinates, and the vertices converted, by
 * GSHwVertex id (a strip's vertex serves three triangles) */
typedef struct PVCache { u32 id; PV pv; } PVCache;
static PVCache s_pvc[4];
static unsigned s_pvc_next;
static u32 s_pv_serial;
static float s_kx, s_ky, s_bx, s_by, s_iu, s_iv;

/* a frame, room, the state applied and its vertex mapping */
static void prep(const GSHwState *s, int nv, int ni)
{
    frame_begin();
    need(nv, ni);
    if (!s_cur_ok || s->serial != s_cur.serial) {
        if (!s_cur_ok || memcmp(s, &s_cur, offsetof(GSHwState, serial))) {
            flush();
            apply(s);
        }
        s_cur = *s;
        s_cur_ok = 1;
    }
    if (s_pv_serial != s->serial) {
        PTarget *t = s->target;
        s_pv_serial = s->serial;
        for (int k = 0; k < 4; k++)
            s_pvc[k].id = 0;
        s_kx = 2.0f * t->sx / s_rt_w;
        s_ky = 2.0f * t->sy / s_rt_h;
        s_bx = (0.5f * t->sx) * (2.0f / s_rt_w) - 1.0f;
        s_by = (0.5f * t->sy) * (2.0f / s_rt_h) - 1.0f;
        s_iu = s->tme ? 1.0f / s->tex_w : 0.0f;
        s_iv = s->tme ? 1.0f / s->tex_h : 0.0f;
    }
}

/* strips and fans from gs_hw.c, written into the arena by it */
static PV *be_batch(const GSHwState *s, int nv, int ni, uint16_t **idx, uint32_t *base,
                    GSHwXform *xf)
{
    if (nv > MAX_V || ni + 8 > MAX_I)
        return NULL;
    /* and room for what clipping adds: 2 vertices and a triangle more for
     * each triangle (up to 4 and 4; past the room a triangle is drawn
     * unclipped and counted, "no room" in the log) */
    prep(s, nv + 2 * (ni / 3) + 16, 2 * ni + 16);
    *idx = s_idx + s_iused;
    *base = (uint32_t)s_used;
    xf->kx = s_kx; xf->bx = s_bx;
    xf->ky = s_ky; xf->by = s_by;
    xf->kz = -1.0f;
    xf->ku = s_iu; xf->kv = s_iv;
    return s_vbase + s_used;
}

/* ---- clipping to the target ----
 * The PICA clips against w and z only; a vertex far outside the target
 * (the GS's primitive space reaches +-2048 pixels around the frame, about
 * +-1000 target pixels) reaches the rasteriser's fixed point unclipped and
 * can come out wrapped: a large wrong triangle (seen on hardware: a white
 * one across the screen during the Select Area camera pan). Triangles with
 * a vertex outside the target are clipped to it on the CPU
 * (gs/gs_hw_pica.c, gs_pica_clip; docs/ygo/gs.md, "Clipping"). */
#define CLIP_TMP (3 * 4096 + 64)
static u16 s_clip_tmp[CLIP_TMP];
static GSPicaClipStats s_clip;

/* ---- big triangles (diagnostic) ----
 * Every triangle that goes to the GPU (after clipping) whose area is over
 * s_big_frac of its scissor rectangle, or not finite, is counted in the
 * frame's record (FrameRec), and the REC_BIG largest of each frame are
 * kept with their state, vertices and GS registers; a bottom-screen tap
 * writes the records of the ring's 16 frames (gs_pica_mark). Hardware
 * showed a large white triangle that the PC replay of the same stream
 * does not contain (docs/ygo/gs.md, "The white triangle"): this says
 * whether the CPU handed it to the GPU. */
static u32 s_pres_vsync;               /* the vsync of the last present */

static void big_rec(const PV *const p[3], float a2, float pct, int clipped)
{
    FrameRec *r = &s_rec_cur;
    BigRec *b;
    if (r->nbig < REC_BIG) {
        b = &r->big[r->nbig++];
    } else {
        /* full: the new one replaces the smallest, if it is larger */
        b = &r->big[0];
        for (int k = 1; k < REC_BIG; k++)
            if (r->big[k].area < b->area)
                b = &r->big[k];
        if (!(a2 > b->area) && a2 == a2)
            return;
    }
    b->area = a2 == a2 ? a2 : 1e30f;   /* a NaN is kept */
    b->pct = pct;
    b->order = s_rec_order;
    b->clipped = (u8)clipped;
    b->s = s_cur;
    gs_hw_regs(&b->r);
    for (int k = 0; k < 3; k++)
        b->v[k] = *p[k];
}

/* the triangles ix[0..ni) about to be drawn with s_cur; indices from
 * first_new on are vertices the clipper made */
static void big_scan(const u16 *ix, int ni, int first_new)
{
    const GSHwState *s = &s_cur;
    const PTarget *t = s->target;
    float hw = 0.5f * s_rt_w, hh = 0.5f * s_rt_h;
    float sc = (float)(s->sc_x1 - s->sc_x0 + 1) * t->sx * (float)(s->sc_y1 - s->sc_y0 + 1) * t->sy;
    float lim = 2.0f * s_big_frac * sc;   /* against twice the area */
    float full = 2.0f * 0.40f * sc;
    /* a first test without divisions: the screen area is hw*hh*|D|/|W|
     * with D the determinant of the rows (x, y, w) and W = w0*w1*w2; a
     * triangle clearly under the limit (1 % margin for the rounding) is
     * skipped, the rest are measured as before. NaNs and W = 0 go on. */
    float lim_d = lim * (1.0f / 1.01f) / (hw * hh);
    for (int i = 0; i + 2 < ni; i += 3, s_rec_order++) {
        const PV *p[3] = { &s_vbase[ix[i]], &s_vbase[ix[i + 1]], &s_vbase[ix[i + 2]] };
        float D = p[0]->x * (p[1]->y * p[2]->w - p[2]->y * p[1]->w) -
                  p[0]->y * (p[1]->x * p[2]->w - p[2]->x * p[1]->w) +
                  p[0]->w * (p[1]->x * p[2]->y - p[2]->x * p[1]->y);
        float W = p[0]->w * p[1]->w * p[2]->w;
        if (W != 0.0f && fabsf(D) <= lim_d * fabsf(W))
            continue;
        float X[3], Y[3];
        for (int k = 0; k < 3; k++) {
            float iw = 1.0f / p[k]->w;
            X[k] = (p[k]->x * iw + 1.0f) * hw;
            Y[k] = (p[k]->y * iw + 1.0f) * hh;
        }
        float a2 = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
        if (a2 < 0.0f)
            a2 = -a2;
        if (a2 <= lim)   /* (a NaN is recorded) */
            continue;
        s_big_seen++;
        s_rec_cur.big_n++;
        if (a2 > full)
            s_rec_cur.full_n++;
        big_rec(p, a2, 50.0f * a2 / sc,
                ix[i] >= first_new || ix[i + 1] >= first_new || ix[i + 2] >= first_new);
    }
}

/* the ni indices at s_iused (vertices up to s_used written): clipped,
 * then counted */
static void clip_commit(int ni)
{
    u16 *ix = s_idx + s_iused;
    int first_new = s_used;
    if (ni <= CLIP_TMP) {
        int used = s_used;
        ni = gs_pica_clip(s_vbase, 0, &used, MAX_V, ix, ni, MAX_I - 8 - s_iused, s_clip_tmp,
                          &s_clip);
        s_used = used;
    }
    if (s_big_frac > 0.0f)
        big_scan(ix, ni, first_new);
    s_iused += ni;
}

static void be_batch_done(int nv, int ni)
{
    s_used += nv;
    clip_commit(ni);
}

static void be_draw(const GSHwState *s, const GSHwVertex *v, int n)
{
    prep(s, n + 16, 3 * n + 16);   /* and room for clipping */
    float kx = s_kx, ky = s_ky, bx = s_bx, by = s_by, iu = s_iu, iv = s_iv;
    PV *o = s_vbase + s_used;
    for (int i = 0; i < n; i++, o++) {
        if (v[i].id) {
            int k;
            for (k = 0; k < 4 && s_pvc[k].id != v[i].id; k++)
                ;
            if (k < 4) {
                *o = s_pvc[k].pv;
                o->r = v[i].r; o->g = v[i].g; o->b = v[i].b; o->a = v[i].a;
                o->f = v[i].f;
                continue;
            }
        }
        float w = 1.0f / v[i].q;
        o->x = (v[i].x * kx + bx) * w;
        o->y = (v[i].y * ky + by) * w;
        o->z = -v[i].z * w;
        o->w = w;
        o->r = v[i].r; o->g = v[i].g; o->b = v[i].b; o->a = v[i].a;
        o->f = v[i].f;
        o->s = v[i].u * iu;
        o->t = v[i].v * iv;
        if (v[i].id) {
            s_pvc[s_pvc_next & 3].id = v[i].id;
            s_pvc[s_pvc_next & 3].pv = *o;
            s_pvc_next++;
        }
    }
    s_used += n;
    for (int i = 0; i < n; i++)
        s_idx[s_iused + i] = (u16)(s_used - n + i);
    clip_commit(n);
}

/* a w x h RGBA8 picture as a PICA texture; above cap (0: none) in either
 * direction it is box-filtered down by powers of two (alpha-weighted, so
 * transparent texels add no colour), and transparent texels take their
 * neighbours' colour: gs/gs_hw_pica.c, shared with the PC's gshw_replay
 * --pica. The front end's UVs are normalised (s = u / TW), so the smaller
 * texture is transparent. */
static void *tex_create(const uint32_t *rgba, int w, int h, int cap)
{
    int pw, ph;
    gs_pica_tex_size(w, h, cap, &pw, &ph);
    PTex *x = calloc(1, sizeof *x);
    if (!x)
        return NULL;
    if (!C3D_TexInit(&x->tex, (u16)pw, (u16)ph, GPU_RGBA8)) {
        static unsigned fails;
        if (fails++ < 8)
            printf("gspica: no %dx%d texture (linear %u KB free)\n", pw, ph,
                   (unsigned)(linearSpaceFree() >> 10));
        free(x);
        return NULL;
    }
    if (pw < w || ph < h) {
        static unsigned logged;
        if (logged++ < 4)
            printf("gspica: %dx%d texture stored as %dx%d (texmax %d)\n", w, h, pw, ph, cap);
    }
    if (!gs_pica_tex_fill(rgba, w, h, cap, x->tex.data)) {
        C3D_TexDelete(&x->tex);
        free(x);
        return NULL;
    }
    GSPGPU_FlushDataCache(x->tex.data, (u32)pw * ph * 4);
    return x;
}

static void *be_tex_create(const uint32_t *rgba, int w, int h)
{
    return tex_create(rgba, w, h, s_texmax);
}

static void be_tex_free(void *p)
{
    PTex *x = p;
    if (s_nfree == MAX_TEX_FREE) {
        /* rare: wait for the GPU so the list can be emptied */
        frame_end();
        frame_begin();
    }
    s_free[s_nfree++] = x;
}

/* read back w x h GS pixels: the GPU's work is finished first, then the
 * target is read straight out of VRAM (nearest, scaled back to GS size) */
static int be_download(void *p, int x, int y, int w, int h, uint32_t *rgba)
{
    PTarget *t = p;
    frame_end();
    frame_begin();
    s_rec_cur.downloads++;
    const u32 *src = t->tex.data;
    for (int j = 0; j < h; j++) {
        int ty = (int)((y + j) * t->sy);
        if (ty >= s_rt_h) ty = s_rt_h - 1;
        for (int i = 0; i < w; i++) {
            int tx = (int)((x + i) * t->sx);
            if (tx >= s_rt_w) tx = s_rt_w - 1;
            rgba[j * w + i] = to_pica(src[tile_off(tx, ty, s_rt_w, s_rt_h)]);
        }
    }
    return 1;
}

/* a quad in target window coordinates, with the current combiner */
static void quad_pv(PV *o, float x0, float y0, float x1, float y1, float s0, float t0,
                    float s1, float t1, float tw, float th)
{
    PV c[4];
    for (int k = 0; k < 4; k++) {
        float x = (k & 1) ? x1 : x0, y = (k & 2) ? y1 : y0;
        c[k].x = x / tw * 2.0f - 1.0f;
        c[k].y = y / th * 2.0f - 1.0f;
        c[k].z = -0.5f;
        c[k].w = 1.0f;
        c[k].r = c[k].g = c[k].b = c[k].a = 255;
        c[k].f = 255;
        c[k].s = (k & 1) ? s1 : s0;
        c[k].t = (k & 2) ? t1 : t0;
    }
    o[0] = c[0]; o[1] = c[1]; o[2] = c[2];
    o[3] = c[1]; o[4] = c[3]; o[5] = c[2];
}

static void replace_combiner(int alpha_from_tex)
{
    C3D_TexEnv *e = C3D_GetTexEnv(0);
    C3D_TexEnvInit(e);
    C3D_TexEnvSrc(e, C3D_Both, GPU_TEXTURE0, 0, 0);
    C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
    (void)alpha_from_tex;
    env_reset(1);
    s_combiner_ok = 0;
}

static void be_upload(void *p, int x, int y, int w, int h, const uint32_t *rgba)
{
    PTarget *t = p;
    int pw = 8, ph = 8;
    while (pw < w) pw <<= 1;
    while (ph < h) ph <<= 1;
    if (pw > 1024 || ph > 1024)
        return;
    uint32_t *buf = calloc((size_t)pw * ph, 4);
    if (!buf)
        return;
    for (int j = 0; j < h; j++)
        memcpy(buf + (size_t)j * pw, rgba + (size_t)j * w, (size_t)w * 4);
    s_rec_cur.uploads++;
    PTex *x2 = tex_create(buf, pw, ph, 0);   /* exact: target contents */
    free(buf);
    if (!x2)
        return;
    frame_begin();
    need(6, 6);
    flush();
    bind_target(t, NULL);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    replace_combiner(1);
    C3D_TexSetFilter(&x2->tex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexBind(0, &x2->tex);
    quad_pv(s_vbase + s_used, x * t->sx, y * t->sy, (x + w) * t->sx, (y + h) * t->sy, 0.0f, 0.0f,
            (float)w / pw, (float)h / ph, s_rt_w, s_rt_h);
    draw_arrays(6);
    s_cur_ok = s_app_ok = 0;
    be_tex_free(x2);
}

/* the picture area on the top screen: 4:3, pillarboxed */
#define PIC_X 40.0f
#define PIC_W 320.0f
#define PIC_H 240.0f

static void be_present(const GSHwCircuit *c, int n, uint32_t bg)
{
    frame_begin();
    need(6 * 2, 6 * 2);
    flush();
    /* The targets' draws go to the GPU as a command list of their own,
     * finished before the present's starts, and the circuits are drawn
     * without indices. Hardware run 8 caught the "white triangle": on
     * some frames the first circuit's quad (PMODE 0x8063: circuit 2
     * opaque, circuit 1 at ALP 0x80 over it, one line lower -- the game's
     * flicker filter) was drawn with the vertices of the frame's last
     * draw, the fade quad (its clip-space positions and texture
     * coordinates through the top screen's viewport: a triangle with an
     * edge at y = 90 of 240 sampling the target's corner texel), and
     * the rest of the picture was circuit 1 alone, at half brightness
     * (docs/ygo/gs.md, "The white triangle"). The GPU used the previous
     * draw's vertices for the first one after the framebuffer change;
     * a new command list and non-indexed quads take the present out of
     * reach of whatever carried them over (index fetch, post-vertex
     * cache, the pipeline still holding the last triangles). */
    C3D_FrameSplit(0);
    u32 clr = ((bg & 255) << 24) | (((bg >> 8) & 255) << 16) | (((bg >> 16) & 255) << 8) | 0xff;
    C3D_RenderTargetClear(s_top, C3D_CLEAR_ALL, clr, 0);
    C3D_FrameDrawOn(s_top);
    s_cur_t = NULL;
    s_cur_ok = s_app_ok = 0;
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    replace_combiner(1);
    for (int i = 0; i < n; i++) {
        PTarget *t = c[i].target;
        if (c[i].alpha == 255) {
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
        } else if (c[i].alpha < 0) {
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                           GPU_ONE, GPU_ZERO);
        } else {
            u32 a = (u32)c[i].alpha;
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_CONSTANT_ALPHA,
                           GPU_ONE_MINUS_CONSTANT_ALPHA, GPU_ONE, GPU_ZERO);
            C3D_BlendingColor(a | a << 8 | a << 16 | a << 24);
        }
        C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
        C3D_TexBind(0, &t->tex);
        /* screen rectangle (x right, y down on the 400x240 top screen) */
        float X0 = PIC_X + c[i].dx * PIC_W, X1 = X0 + c[i].dw * PIC_W;
        float Y0 = c[i].dy * PIC_H, Y1 = Y0 + c[i].dh * PIC_H;
        float s0 = c[i].x * t->sx / s_rt_w, s1 = (c[i].x + c[i].w) * t->sx / s_rt_w;
        float t0 = c[i].y * t->sy / s_rt_h, t1 = (c[i].y + c[i].h) * t->sy / s_rt_h;
        PV *o = s_vbase + s_used;
        PV q[4];
        for (int k = 0; k < 4; k++) {
            float X = (k & 1) ? X1 : X0, Y = (k & 2) ? Y1 : Y0;
            /* Mtx_OrthoTilt(0, 400, 240, 0): the screen is rotated */
            q[k].x = 1.0f - Y / 120.0f;
            q[k].y = 1.0f - X / 200.0f;
            q[k].z = -0.5f;
            q[k].w = 1.0f;
            q[k].r = q[k].g = q[k].b = q[k].a = 255;
            q[k].s = (k & 1) ? s1 : s0;
            q[k].t = (k & 2) ? t1 : t0;
        }
        o[0] = q[0]; o[1] = q[1]; o[2] = q[2];
        o[3] = q[1]; o[4] = q[3]; o[5] = q[2];
        draw_arrays(6);
    }
    FrameRec *r = &s_rec_cur;
    r->fr1 = s_frames;   /* this citro3d frame (frame_end counts it) */
    r->vsync = s_pres_vsync;
    r->ncirc = n < 2 ? n : 2;
    for (int i = 0; i < r->ncirc; i++) {
        const PTarget *t = c[i].target;
        r->circ[i].fbp = t->fbp;
        r->circ[i].alpha = c[i].alpha;
        r->circ[i].x = c[i].x; r->circ[i].y = c[i].y;
        r->circ[i].w = c[i].w; r->circ[i].h = c[i].h;
        r->circ[i].dx = c[i].dx; r->circ[i].dy = c[i].dy;
        r->circ[i].dw = c[i].dw; r->circ[i].dh = c[i].dh;
    }
    r->bg = bg;
    gs_hw_display_regs(&r->d);
    frame_end();
    if (s_shot_pending == 1)
        s_shot_pending = 2;   /* written once the GPU is done (frame_begin) */
    if (s_ring) {
        s_ring_pending = 1;   /* copied once the GPU is done (frame_begin) */
        s_ring_pend_vs = s_pres_vsync;
        s_ring_pend_fr = r->fr1;
        s_rec_pend = *r;
    }
    memset(r, 0, sizeof *r);
    r->fr0 = s_frames;
    s_rec_order = 0;
}

/* ---- the bottom-screen tap: the ring to the SD card, the big-triangle
 * log re-armed ---- */

void gs_pica_set_vsync(uint32_t vsync)
{
    s_pres_vsync = vsync;
}

void gs_pica_set_diag(int ring, int bigtri_pct)
{
    s_ring_on = ring;
    s_big_frac = bigtri_pct > 0 ? bigtri_pct / 100.0f : 0.0f;
}

/* The tap's pictures go to the SD card from a thread of their own: one
 * file, sdmc:/ygocmc_mark<N>.ppm, the 16 pictures stacked (320 x 240*16,
 * oldest on top), written with a few large writes. On the user's console
 * every SD write request costs ~60-110 ms whatever its size, and the
 * first version wrote 16 files through stdio's buffer, a request per
 * ~1 KB: ~3 600 requests, 222 s with the game stopped (hwlogs/run8). */
#define MARK_CHUNK (1024 * 1024)
static Thread s_mark_thread;
static volatile int s_mark_busy;
static u8 *s_mark_buf;
static int s_mark_linear;              /* s_mark_buf from linearAlloc */
static size_t s_mark_len;
static char s_mark_path[48];

static void mark_writer(void *arg)
{
    (void)arg;
    u64 t0 = svcGetSystemTick();
    FILE *f = fopen(s_mark_path, "wb");
    size_t done = 0;
    unsigned writes = 0;
    if (f) {
        setvbuf(f, NULL, _IONBF, 0);   /* each fwrite one FS write */
        while (done < s_mark_len) {
            size_t n = s_mark_len - done < MARK_CHUNK ? s_mark_len - done : MARK_CHUNK;
            if (fwrite(s_mark_buf + done, 1, n, f) != n)
                break;
            done += n;
            writes++;
        }
        fclose(f);
    }
    printf("gspica: %s: %s, %lu KB in %u writes, %.0f ms (in the background)\n", s_mark_path,
           f && done == s_mark_len ? "written" : "write FAILED", (unsigned long)(done >> 10),
           writes, (double)(svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000.0));
    if (s_mark_linear)
        linearFree(s_mark_buf);
    else
        free(s_mark_buf);
    s_mark_buf = NULL;
    __atomic_store_n(&s_mark_busy, 0, __ATOMIC_RELEASE);
}

static void rec_print_big(unsigned mark, int pic, const BigRec *b)
{
    const GSHwState *s = &b->s;
    const GSHwRegs *r = &b->r;
    const PTarget *t = s->target;
    printf("gspica: mark %u f%02d: big #%lu %.0f%%%s FBP %#lx PRIM %03llx attr %03llx ctxt %d; "
           "tme %d tfx %d tcc %d tex %ux%u linear %d clamp %d%d; blend %d op %d %d/%d fix %02x "
           "src_scale %d; atest %d/%02x z %s %d/%d; fog %d %06lx; mask %x; sc %d,%d-%d,%d; "
           "approx %lx\n",
           mark, pic, (unsigned long)b->order, b->pct, b->clipped ? " (clipped)" : "",
           (unsigned long)(t ? t->fbp : 0), (unsigned long long)(r->prim & 0x7ff),
           (unsigned long long)(r->attr & 0x7ff), r->ctxt, s->tme, s->tfx, s->tcc,
           (unsigned)s->tex_w, (unsigned)s->tex_h, s->linear, s->clamp_s, s->clamp_t, s->blend,
           s->bop, s->bsrc, s->bdst, s->bfix, s->src_scale, s->atest, s->aref,
           s->depth ? "on" : "off", s->ztest, s->zwrite, s->fog, (unsigned long)s->fogcol,
           s->color_mask, s->sc_x0, s->sc_y0, s->sc_x1, s->sc_y1, (unsigned long)s->approx);
    for (int k = 0; k < 3; k++) {
        const PV *p = &b->v[k];
        printf("    v%d px %.1f %.1f, x %g y %g z %g w %g, rgba %02x%02x%02x%02x f %02x, st %g %g\n",
               k, (p->x / p->w + 1.0f) * 0.5f * s_rt_w, (p->y / p->w + 1.0f) * 0.5f * s_rt_h,
               p->x, p->y, p->z, p->w, p->r, p->g, p->b, p->a, p->f, p->s, p->t);
    }
    printf("    TEX0 %016llx CLAMP %016llx TEX1 %016llx TEST %016llx ALPHA %016llx FRAME %016llx "
           "ZBUF %016llx XYOFFSET %016llx SCISSOR %016llx FOGCOL %06llx TEXA %016llx\n",
           (unsigned long long)r->tex0, (unsigned long long)r->clamp,
           (unsigned long long)r->tex1, (unsigned long long)r->test,
           (unsigned long long)r->alpha, (unsigned long long)r->frame,
           (unsigned long long)r->zbuf, (unsigned long long)r->xyoffset,
           (unsigned long long)r->scissor, (unsigned long long)r->fogcol,
           (unsigned long long)r->texa);
}

static void rec_print(unsigned mark, int pic, const FrameRec *r)
{
    char tg[REC_TG * 48 + 32], *o = tg;
    tg[0] = 0;
    for (int i = 0; i < r->ntg; i++) {
        if (r->tg[i].fbp == 0xffffffffu)
            o += sprintf(o, "%sscreen", i ? ", " : "");
        else
            o += sprintf(o, "%s%#lx", i ? ", " : "", (unsigned long)r->tg[i].fbp);
        o += sprintf(o, " %lu/%lu", (unsigned long)r->tg[i].draws, (unsigned long)r->tg[i].tris);
    }
    if (r->other_draws)
        sprintf(o, ", others %lu draws", (unsigned long)r->other_draws);
    printf("gspica: mark %u f%02d: vsync %lu, GPU frames %llu-%llu (splits %lu); draws/triangles by "
           "target FBP: %s; uploads %lu downloads %lu; big %lu, full-screen %lu\n",
           mark, pic, (unsigned long)r->vsync, (unsigned long long)r->fr0,
           (unsigned long long)r->fr1, (unsigned long)r->splits, tg, (unsigned long)r->uploads,
           (unsigned long)r->downloads, (unsigned long)r->big_n, (unsigned long)r->full_n);
    printf("gspica: mark %u f%02d: present %d circuit(s), bg %06lx; PMODE %llx SMODE2 %llx "
           "DISPFB1 %llx DISPLAY1 %llx DISPFB2 %llx DISPLAY2 %llx\n",
           mark, pic, r->ncirc, (unsigned long)r->bg, (unsigned long long)r->d.pmode,
           (unsigned long long)r->d.smode2, (unsigned long long)r->d.dispfb[0],
           (unsigned long long)r->d.display[0], (unsigned long long)r->d.dispfb[1],
           (unsigned long long)r->d.display[1]);
    for (int i = 0; i < r->ncirc; i++)
        printf("    circuit %d: FBP %#lx alpha %d, src %.0f,%.0f %.0fx%.0f -> %.3f,%.3f %.3fx%.3f\n",
               i, (unsigned long)r->circ[i].fbp, r->circ[i].alpha, r->circ[i].x, r->circ[i].y,
               r->circ[i].w, r->circ[i].h, r->circ[i].dx, r->circ[i].dy, r->circ[i].dw,
               r->circ[i].dh);
    /* in drawing order */
    int idx[REC_BIG], n = r->nbig;
    for (int i = 0; i < n; i++)
        idx[i] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && r->big[idx[j]].order < r->big[idx[j - 1]].order; j--) {
            int x = idx[j];
            idx[j] = idx[j - 1];
            idx[j - 1] = x;
        }
    for (int i = 0; i < n; i++)
        rec_print_big(mark, pic, &r->big[idx[i]]);
}

void gs_pica_mark(unsigned mark)
{
    if (s_ring_pending && !s_in_frame)
        ring_capture();   /* the last present's picture too */
    printf("gspica: mark %u: %llu big triangles since the last mark; %d pictures and their "
           "frames' records\n", mark, (unsigned long long)s_big_seen, s_ring ? s_ring_count : 0);
    s_big_seen = 0;
    if (!s_ring || !s_ring_count)
        return;
    if (__atomic_load_n(&s_mark_busy, __ATOMIC_ACQUIRE)) {
        printf("gspica: mark %u: the last mark's file is still being written; not written\n",
               mark);
        return;
    }
    if (s_mark_thread) {
        threadJoin(s_mark_thread, U64_MAX);
        threadFree(s_mark_thread);
        s_mark_thread = NULL;
    }
    u64 t0 = svcGetSystemTick();
    int n = s_ring_count;
    for (int i = 0; i < n; i++)
        rec_print(mark, i, &s_rec[(s_ring_next - n + i + RING_N) % RING_N]);
    char hdr[32];
    int hl = snprintf(hdr, sizeof hdr, "P6\n320 %d\n255\n", 240 * n);
    size_t len = (size_t)hl + (size_t)n * 320 * 240 * 3;
    u8 *buf = malloc(len);
    s_mark_linear = 0;
    if (!buf && (buf = linearAlloc(len)) != NULL)
        s_mark_linear = 1;
    if (!buf) {
        printf("gspica: mark %u: no memory for the pictures (%lu KB)\n", mark,
               (unsigned long)(len >> 10));
        s_ring_count = 0;
        return;
    }
    memcpy(buf, hdr, (size_t)hl);
    GSPGPU_InvalidateDataCache(s_ring, RING_N * RING_PX * 2);
    u8 *o = buf + hl;
    for (int i = 0; i < n; i++) {
        const u16 *src = s_ring + (size_t)((s_ring_next - n + i + RING_N) % RING_N) * RING_PX;
        for (int y = 0; y < 240; y++)
            for (int x = 0; x < 320; x++, o += 3) {
                /* screen column 40 + x, top to bottom = 239 - y */
                u16 v = src[(40 + x) * 240 + 239 - y];
                u8 r = (u8)(v >> 11), g = (u8)(v >> 5 & 63), b = (u8)(v & 31);
                o[0] = (u8)(r << 3 | r >> 2);
                o[1] = (u8)(g << 2 | g >> 4);
                o[2] = (u8)(b << 3 | b >> 2);
            }
    }
    snprintf(s_mark_path, sizeof s_mark_path, "sdmc:/ygocmc_mark%u.ppm", mark);
    printf("gspica: mark %u: pictures f00-f%02d (vsync %lu-%lu, 320x240 each, stacked) prepared "
           "in %.0f ms; writing %s\n",
           mark, n - 1, (unsigned long)s_ring_vs[(s_ring_next - n + RING_N) % RING_N],
           (unsigned long)s_ring_vs[(s_ring_next - 1 + RING_N) % RING_N],
           (double)(svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000.0), s_mark_path);
    s_ring_count = 0;   /* the next mark writes only newer pictures */
    s_mark_buf = buf;
    s_mark_len = len;
    s_mark_busy = 1;
    /* on core 0 like the log's writer, just above the caller: it waits on
     * the SD card, not on the CPU */
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_mark_thread = threadCreate(mark_writer, NULL, 16 * 1024, prio > 0x18 ? prio - 1 : prio, 0,
                                 false);
    if (!s_mark_thread)
        mark_writer(NULL);   /* no thread: written here */
}

/* ---- screenshots: the top screen's target, read out of VRAM ---- */

static void write_shot(void)
{
    s_shot_pending = 0;
    FILE *f = fopen(s_shot_path, "wb");
    if (!f)
        return;
    const u32 *fb = s_top->frameBuf.colorBuf;
    static u8 row[400 * 3];
    fprintf(f, "P6\n400 240\n255\n");
    for (int sy = 0; sy < 240; sy++) {
        for (int sx = 0; sx < 400; sx++) {
            /* window x = 239 - sy, window y = 399 - sx (OrthoTilt) */
            u32 v = fb[tile_off(239 - sy, 399 - sx, 240, 400)];
            row[sx * 3] = (u8)(v >> 24);
            row[sx * 3 + 1] = (u8)(v >> 16);
            row[sx * 3 + 2] = (u8)(v >> 8);
        }
        fwrite(row, 1, sizeof row, f);
    }
    fclose(f);
    printf("shot: %s\n", s_shot_path);
}

void gs_pica_shot(const char *path)
{
    snprintf(s_shot_path, sizeof s_shot_path, "%s", path);
    s_shot_pending = 1;
}

static const GSHwBackend s_be = {
    be_target_create, be_depth_create, be_draw, be_tex_create, be_tex_free,
    be_download, be_upload, be_present, be_batch, be_batch_done,
};

/* prof=1: the back end's time by callback (GSPicaStats.cb_ticks/cb_calls);
 * the rest of the GS stage's time is the front end (gs/, gs_hw.c) */
static int s_prof;
static u64 s_cb_ticks[GSPICA_NCB], s_cb_calls[GSPICA_NCB];
#define PROF_BEGIN(k) u64 t0_ = s_prof ? svcGetSystemTick() : 0
#define PROF_END(k) do { if (s_prof) { s_cb_ticks[k] += svcGetSystemTick() - t0_; \
                                        s_cb_calls[k]++; } } while (0)

static void *pf_target_create(uint32_t fbp, uint32_t fbw, int psm)
{ PROF_BEGIN(0); void *r = be_target_create(fbp, fbw, psm); PROF_END(0); return r; }
static void *pf_depth_create(uint32_t zbp, uint32_t fbw, int psm)
{ PROF_BEGIN(0); void *r = be_depth_create(zbp, fbw, psm); PROF_END(0); return r; }
static void pf_draw(const GSHwState *st, const GSHwVertex *v, int n)
{ PROF_BEGIN(1); be_draw(st, v, n); PROF_END(1); }
static void *pf_tex_create(const uint32_t *rgba, int w, int h)
{ PROF_BEGIN(2); void *r = be_tex_create(rgba, w, h); PROF_END(2); return r; }
static void pf_tex_free(void *t)
{ PROF_BEGIN(2); be_tex_free(t); PROF_END(2); }
static int pf_download(void *t, int x, int y, int w, int h, uint32_t *rgba)
{ PROF_BEGIN(3); int r = be_download(t, x, y, w, h, rgba); PROF_END(3); return r; }
static void pf_upload(void *t, int x, int y, int w, int h, const uint32_t *rgba)
{ PROF_BEGIN(4); be_upload(t, x, y, w, h, rgba); PROF_END(4); }
static void pf_present(const GSHwCircuit *c, int n, uint32_t bg)
{ PROF_BEGIN(5); be_present(c, n, bg); PROF_END(5); }
static GSHwOutVertex *pf_batch(const GSHwState *st, int nv, int ni, uint16_t **idx,
                               uint32_t *base, GSHwXform *xf)
{ PROF_BEGIN(6); GSHwOutVertex *r = be_batch(st, nv, ni, idx, base, xf); PROF_END(6); return r; }
static void pf_batch_done(int nv, int ni)
{ PROF_BEGIN(7); be_batch_done(nv, ni); PROF_END(7); }

static const GSHwBackend s_be_prof = {
    pf_target_create, pf_depth_create, pf_draw, pf_tex_create, pf_tex_free,
    pf_download, pf_upload, pf_present, pf_batch, pf_batch_done,
};

void gs_pica_set_prof(int on)
{
    s_prof = on;
    gs_hw_set_backend(on ? &s_be_prof : &s_be);
}

static void hw_log(const char *line)
{
    printf("%s\n", line);
}

int gs_pica_init(int res_full, int texmax)
{
    morton_init();
    s_res_full = res_full;
    s_rt_w = 512;
    s_rt_h = res_full ? 512 : 256;
    s_texmax = texmax;
    /* lines and points at least one target pixel wide */
    gs_hw_set_min_size(res_full ? 1.0f : 2.0f);
    if (!C3D_Init(0x100000)) {
        printf("gspica: C3D_Init failed\n");
        return 0;
    }
    s_top = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, -1);
    if (!s_top) {
        printf("gspica: no top-screen target\n");
        return 0;
    }
    C3D_RenderTargetSetOutput(s_top, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    s_dvlb = DVLB_ParseFile((u32 *)gs_pica_shbin, gs_pica_shbin_size);
    shaderProgramInit(&s_prog);
    shaderProgramSetVsh(&s_prog, &s_dvlb->DVLE[0]);
    AttrInfo_Init(&s_attr);
    AttrInfo_AddLoader(&s_attr, 0, GPU_FLOAT, 4);
    AttrInfo_AddLoader(&s_attr, 1, GPU_UNSIGNED_BYTE, 4);
    AttrInfo_AddLoader(&s_attr, 2, GPU_FLOAT, 2);
    AttrInfo_AddLoader(&s_attr, 3, GPU_UNSIGNED_BYTE, 4);   /* F (and padding) */
    s_arena = linearAlloc(NSEG * ARENA_BYTES + MAX_I * sizeof(u16));
    if (!s_arena) {
        printf("gspica: no linear memory for the vertex arena\n");
        return 0;
    }
    s_idx = (u16 *)((u8 *)s_arena + NSEG * ARENA_BYTES);
    if (s_ring_on) {
        s_ring = linearAlloc(RING_N * RING_PX * 2);
        printf("gspica: picture ring: %s (%d x %d KB; a bottom-screen tap writes it to "
               "sdmc:/ygocmc_mark*.ppm), big-triangle records over %.0f%% of the scissor\n",
               s_ring ? "on" : "no linear memory", RING_N, RING_PX * 2 >> 10,
               s_big_frac * 100.0f);
    }
    s_vbase = s_arena;
    for (int i = 0; i < NSEG; i++) {
        BufInfo_Init(&s_buf[i]);
        BufInfo_Add(&s_buf[i], s_arena + i * MAX_V, sizeof(PV), 4, 0x2310);
    }
    /* the fog ramp: texel x holds x, sampled at (F + 0.5) / 256 */
    if (!C3D_TexInit(&s_fogramp, 256, 8, GPU_L8)) {
        printf("gspica: no memory for the fog ramp\n");
        return 0;
    }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 256; x++)
            ((u8 *)s_fogramp.data)[tile_off(x, y, 256, 8)] = (u8)x;
    C3D_TexFlush(&s_fogramp);
    C3D_TexSetFilter(&s_fogramp, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(&s_fogramp, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    gs_hw_set_log(hw_log);
    /* the Free Battle loading screen streams ~20 MB (decoded) of textures
     * through VRAM each frame: 24 MB keeps them all (gs_hw.c finds them
     * again by content) */
    gs_hw_set_tex_budget(24u << 20);
    gs_hw_set_backend(&s_be);
    printf("gspica: GS on the GPU (res %s: targets %dx%d, texmax %d, arena %d KB, "
           "texture budget 24 MB), linear %u KB free, VRAM %u KB free\n",
           res_full ? "full" : "native", s_rt_w, s_rt_h, texmax, (NSEG * ARENA_BYTES) >> 10,
           (unsigned)(linearSpaceFree() >> 10), (unsigned)(vramSpaceFree() >> 10));
    return 1;
}

void gs_pica_present(void)
{
    gs_hw_present();
}

void gs_pica_stats(GSPicaStats *s)
{
    s->wait_ticks = s_wait_ticks;
    s->frames = s_frames;
    s->draws = s_draws;
    s->splits = s_splits;
    s->gpu_draw_us = s_gpu_draw_us;
    s->gpu_cpu_us = s_gpu_cpu_us;
    s->gpu_timed = s_gpu_timed;
    s->gpu_draw_max_us = s_gpu_draw_max_us;
    s->clip_tris = s_clip.clipped;
    s->clip_dropped = s_clip.dropped;
    s->clip_overflow = s_clip.overflow;
    memcpy(s->cb_ticks, s_cb_ticks, sizeof s_cb_ticks);
    memcpy(s->cb_calls, s_cb_calls, sizeof s_cb_calls);
}

void gs_pica_stats_reset_max(void)
{
    s_gpu_draw_max_us = 0;
}

void gs_pica_exit(void)
{
    gs_hw_flush();
    frame_end();
    gs_hw_set_backend(NULL);
    C3D_Fini();
}
