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
 *    and readbacks are then safe) and ends at the present. Within a
 *    frame the draws go to the GPU in pieces ("kicks", every KICK_DRAWS
 *    draws or KICK_VERTS vertices, and before the present): the GPU
 *    draws the first part of a frame while the CPU builds the rest, so
 *    the wait at the next frame's begin is only the GPU's last piece.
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
#include "vu_hle.h"
#include "qcpy.h"

extern const u8 gs_pica_shbin[];
extern const u32 gs_pica_shbin_size;

/* the render targets' size and how the GS frame is scaled into them
 * (gs_pica_init's res_full): native, 512x256 with the 640x448 frame at
 * 0.5 x 240/448 -- the 320x240 picture area's own pixels; full, 512x512 at
 * 0.8 x 1 */
static int s_rt_w = 512, s_rt_h = 256, s_res_full;
static int s_wide;                      /* gs_pica_set_wide */
static int s_texmax;                   /* textures above this are downsampled */
static int s_mip = 1;                  /* mipmaps for the game's textures */
static int s_hle_test;                  /* gs_pica_set_hle_test */
static int s_hle_clip = 1;              /* hle_clip_tri: triangles leaving the target clipped */
static u32 s_hle_outside;               /* batches with such triangles */
static float s_hle_band = 1.0f;         /* the band's half-size, in target half-sizes */
#define MIP_MIN 32                     /* textures this size and up get them */
#define MIP_RESERVE (6u << 20)         /* linear memory kept free of them */
#define ARENA_BYTES (1536 * 1024)          /* one segment: under 65536 vertices */
#define NSEG 2                             /* segments a frame can use */
#define MAX_V (ARENA_BYTES / (int)sizeof(PV))
#define MAX_I (3 * MAX_V * NSEG)
#define MAX_TEX_FREE 256
#define KICK_DRAWS s_kick_every                      /* a kick after this many draws */
#define KICK_VERTS (512 * s_kick_every)                    /* or this many vertices */

#define DISPLAY_TRANSFER_FLAGS                                                    \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |                               \
     GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

typedef GSHwOutVertex PV;   /* x, y, z, w; r, g, b, a; f, pad; s, t */

typedef struct PDepth { void *buf; } PDepth;
typedef struct PTarget {
    int bars, shown;            /* a 4:3 backdrop in it (wide_2d); presented */
    int over, sky;              /* 3D batches drawn over that; it was widened */
    struct BotList *bot;        /* the panel's draws ("The bottom screen") */
    int bot_shown;
    u32 fbp;                           /* the GS key (diagnostics) */
    C3D_Tex tex;
    C3D_RenderTarget *rt;
    float sx, sy;
    PDepth *depth;
} PTarget;
/* levels: the mipmap levels made below level 0 (0: none). tex.maxLevel
 * (the PICA's LOD range) is set per draw: levels for a 3D draw, 0 (level
 * 0 only, as on the GS) for a 2D one (flush, gs_pica_mip_draw) */
typedef struct PTex { C3D_Tex tex; u8 levels; } PTex;

static DVLB_s *s_dvlb;
static shaderProgram_s s_prog;
static C3D_AttrInfo s_attr;

/* The VU1 render chains taken over (ps2recomp/vu/vu_hle.c; be_hle): their
 * own program (DVLE 1, gs_pica_hle.v.pica: the chain's transform, light
 * and fog), vertex format (VuHleVtx, as the VIF unpacked them) and arena;
 * the indices share s_idx. The uniforms are kept while they stay the same,
 * so consecutive batches of one object are one draw. */
#define HMAX_V 28672
/* Behind the arena, for as long as it is not full: the vertices of the
 * models gsvu.c keeps (VuHleMdl), each copied once and drawn from here
 * every frame. One buffer with the arena, so that 16-bit indices reach
 * both and a draw may mix them. Full, it is begun anew (s_pgen) at a frame
 * begin, when the GPU is done with it, but not more often than every
 * POOL_AGE frames: until then its models go through the arena. */
#define VTX16 65535
#define POOL_AGE 120u
#define HARENA_BYTES (VTX16 * sizeof(VuHleVtx))
static int s_pool = 1;                     /* gs_pica_set_pool */
static int s_pused, s_pflushed, s_pfull;   /* from HMAX_V on */
static u32 s_pgen = 1;                     /* 1..65535 */
static u32 s_pmodels, s_presets;
static u64 s_pat;                          /* the frame it was begun in */
#define HLE_NU 26                          /* vec4 uniforms, from "cm" on */
extern int (*gs_hw_hle_hook)(const VuHleBatch *b);   /* ps2rt/gsvu.c */
static shaderProgram_s s_hprog;
static shaderProgram_s s_mprog;         /* hletest=5: DVLE 2 */
static int s_mprog_ok;
static C3D_AttrInfo s_hattr;
static C3D_BufInfo s_hbuf;
static VuHleVtx *s_harena;
static int s_hused, s_hflushed;            /* vertices in the arena; out of the cache */
static int s_hle_on;                       /* the HLE program is bound */
static int s_hle_cull;                     /* the culling set: GPU_CULLMODE */
static int s_hle_uok;                      /* s_hle_u is what the uniforms hold */
static int s_hloc;                         /* location of "cm" */
static int s_hgen = -1;                    /* the bool "texgen" */
static int s_hle_gen;                      /* what it holds */
static float s_hle_u[HLE_NU][4];
static float s_hu[HLE_NU][4];              /* the uniforms of the batch (hle_params) */
static u64 s_hle_batches, s_hle_verts, s_hle_fallback, s_hle_unif;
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
static u64 s_gpu_draw_us, s_gpu_cpu_us, s_gpu_timed, s_kicks;
static u32 s_gpu_draw_max_us;
/* citro3d's GX command queue (the first member of its context: libctru
 * 2.x / citro3d 1.7; checked in gs_pica_init, kicks are off otherwise) */
extern char __C3D_Context[];
static gxCmdQueue_s *s_q;
static void (*s_q_done)(gxCmdQueue_s *);  /* citro3d's own callback */
/* the GPU's busy time: from the moment work is given to an idle queue
 * to the moment the queue has done everything (GSP's event thread) */
static u64 s_busy_t0, s_busy_ticks;     /* 64-bit atomics (LDREXD/STREXD) */
static u64 s_busy_seen;
/* what has been flushed out of the CPU's data cache since the frame
 * began: vertices in the current segment, indices; draws and vertices
 * since the last kick */
static int s_vflushed, s_iflushed;
static int s_kick_draws, s_kick_verts;
static int s_kick_every = 32;           /* gs_pica_set_kick */
static int s_shot_pending;
static char s_shot_path[96];
static u32 s_combiner_key[8];
static C3D_Tex s_fogramp;              /* 256x8 L8: texel x = x (F/255) */
static int s_combiner_ok;
static u64 s_mip_texs;                 /* textures made with mipmaps */
static u64 s_mip_short;                /* and without, linear memory short */
static u64 s_mip_draws[2];             /* draws with them: level 0 only, all levels */

void gs_pica_set_pool(int on) { s_pool = on; }
void gs_pica_set_wide(int on) { s_wide = on; }
void gs_pica_set_kick(int draws) { s_kick_every = draws < 1 ? 1 : draws; }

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
        s_free[i]->tex.maxLevel = s_free[i]->levels;
        C3D_TexDelete(&s_free[i]->tex);
        free(s_free[i]);
    }
    s_nfree = 0;
}

static void write_shot(void);

static void frame_begin(void)
{
    if (s_in_frame)
        return;
    int pc = gs_cat_enter(GS_CAT_GPUWAIT);
    gs_cat_where = "frame begin";
    u64 t0 = svcGetSystemTick();
    C3D_FrameBegin(0);
    s_wait_ticks += svcGetSystemTick() - t0;
    gs_cat_enter(GS_CAT_DRAW);
    if (s_q) {
        /* the GPU has done everything given to it so far: its busy time
         * since the last frame begin is the last frame's */
        u64 b = __atomic_load_n(&s_busy_ticks, __ATOMIC_ACQUIRE), d = b - s_busy_seen;
        s_busy_seen = b;
        if (d) {
            u32 us = (u32)(d * 1000000u / SYSCLOCK_ARM11);
            s_gpu_draw_us += us;
            s_gpu_timed++;
            if (us > s_gpu_draw_max_us)
                s_gpu_draw_max_us = us;
        }
    }
    s_in_frame = 1;
    s_used = s_iused = s_ifirst = 0;
    s_hused = s_hflushed = 0;
    if (!s_pused) {
        s_pused = s_pflushed = HMAX_V;
    } else if (s_pfull && s_frames - s_pat >= POOL_AGE) {
        s_pused = s_pflushed = HMAX_V;
        s_pgen = s_pgen == 0xffffu ? 1 : s_pgen + 1;
        s_pat = s_frames;
        s_pfull = 0;
        s_presets++;
    }
    s_hle_on = 0;
    s_hle_cull = GPU_CULL_NONE;
    s_vflushed = s_iflushed = 0;
    s_kick_draws = s_kick_verts = 0;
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
    gs_cat_leave(pc);
}

/* the GX queue's completion callback (GSP's event thread): the end of a
 * busy stretch */
static void q_done(gxCmdQueue_s *q)
{
    u64 t0 = __atomic_load_n(&s_busy_t0, __ATOMIC_ACQUIRE);
    if (t0) {
        __atomic_fetch_add(&s_busy_ticks, svcGetSystemTick() - t0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_busy_t0, 0, __ATOMIC_RELEASE);
    }
    if (s_q_done)
        s_q_done(q);
}

/* before the queue is run: a busy stretch starts unless one is on (the
 * queue holds what was added since the frame began, or is running) */
static void busy_mark(void)
{
    if (s_q && !__atomic_load_n(&s_busy_t0, __ATOMIC_ACQUIRE))
        __atomic_store_n(&s_busy_t0, svcGetSystemTick(), __ATOMIC_RELEASE);
}

/* n bytes at p out of the CPU's data cache, for the GPU: the kernel call
 * itself (svcFlushProcessDataCache, in the exheader's list), not a request
 * to GSP (GSPGPU_FlushDataCache: an IPC round trip to the GSP service,
 * whose thread runs on core 1 -- the GS thread's core with gscore=1 --
 * and then makes the same kernel call); GSP's if the kernel refuses */
static void dcache_flush(const void *p, u32 n)
{
    if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)p, n)))
        GSPGPU_FlushDataCache(p, n);
}

/* the vertices and indices written since the last time out of the CPU's
 * data cache (the GPU reads them from memory): the vertex arena's
 * current segment from s_vflushed, the indices from s_iflushed */
static void flush_arena(void)
{
    if (s_used > s_vflushed) {
        dcache_flush(s_vbase + s_vflushed, (u32)(s_used - s_vflushed) * sizeof(PV));
        s_kick_verts += s_used - s_vflushed;
        s_vflushed = s_used;
    }
    if (s_hused > s_hflushed) {
        dcache_flush(s_harena + s_hflushed, (u32)(s_hused - s_hflushed) * sizeof(VuHleVtx));
        s_kick_verts += s_hused - s_hflushed;
        s_hflushed = s_hused;
    }
    if (s_pused > s_pflushed) {
        dcache_flush(s_harena + s_pflushed, (u32)(s_pused - s_pflushed) * sizeof(VuHleVtx));
        s_pflushed = s_pused;
    }
    if (s_iused > s_iflushed) {
        dcache_flush(s_idx + s_iflushed, (u32)(s_iused - s_iflushed) * sizeof(u16));
        s_iflushed = s_iused;
    }
}

/* the commands so far to the GPU, which starts on them at once (citro3d
 * would hold them until the frame's end). The arena is append-only
 * within a frame and C3D_FrameSplit starts a new command list after the
 * old one in the command buffer, so nothing the GPU reads is written
 * again before the next frame begin, which waits for the GPU. */
static void kick(void)
{
    gs_cat_where = "kick";
    flush_arena();
    busy_mark();
    C3D_FrameSplit(GX_CMDLIST_FLUSH);
    gxCmdQueueRun(s_q);
    s_kicks++;
    s_kick_draws = s_kick_verts = 0;
}

static void flush(void)
{
    if (s_iused > s_ifirst) {
        int pc = gs_cat_enter(GS_CAT_DRAW);
        gs_cat_where = "draw";
        /* a mipmapped texture: its smaller levels for a 3D draw only;
         * 2D drawing (menus, text, cards, pictures) samples level 0 as
         * before mipmaps */
        PTex *x = s_app_ok && s_app.tme ? s_app.tex : NULL;
        if (x && x->levels) {
            u8 lv = s_hle_on || gs_pica_mip_draw(&s_app, s_vbase, 0, s_idx + s_ifirst,
                                                 s_iused - s_ifirst)
                        ? x->levels : 0;
            if (x->tex.maxLevel != lv) {
                x->tex.maxLevel = lv;
                C3D_TexBind(0, &x->tex);   /* the unit's registers again */
            }
            s_mip_draws[lv != 0]++;
        }
        if (!(s_hle_on && s_hle_test == 1))
            C3D_DrawElements(GPU_TRIANGLES, s_iused - s_ifirst, C3D_UNSIGNED_SHORT, s_idx + s_ifirst);
        s_draws++;
        s_kick_draws++;
        /* the next batch's indices 16-byte aligned */
        s_iused = s_ifirst = (s_iused + 7) & ~7;
        /* a kick now and then, while the queue has room (32 entries a
         * frame: the kicks, target clears, the present's split, clear
         * and transfer) */
        if (s_q && (s_kick_draws >= KICK_DRAWS || s_kick_verts + s_used - s_vflushed >= KICK_VERTS) &&
            s_q->numEntries + 8 < s_q->maxEntries)
            kick();
        gs_cat_leave(pc);
    }
}

static void frame_end(void)
{
    if (!s_in_frame)
        return;
    flush();
    int pc = gs_cat_enter(GS_CAT_DRAW);
    /* the arena out of the data cache here and the command list by GX
     * (GX_CMDLIST_FLUSH): citro3d would flush all of linear memory
     * (textures are flushed when they are made) */
    flush_arena();
    busy_mark();
    C3D_FrameEnd(GX_CMDLIST_FLUSH);
    s_in_frame = 0;
    s_frames++;
    /* citro3d times the CPU side of the frame before this one (ms,
     * floats); its drawing time counts from the frame end only, so with
     * kicks the GPU's time comes from the queue (q_done, frame_begin) */
    float dr = C3D_GetDrawingTime(), pr = C3D_GetProcessingTime();
    s_gpu_cpu_us += (u64)(pr * 1000.0f);
    if (!s_q && dr > 0.0f) {
        u32 us = (u32)(dr * 1000.0f);
        s_gpu_draw_us += us;
        s_gpu_timed++;
        if (us > s_gpu_draw_max_us)
            s_gpu_draw_max_us = us;
    }
    gs_cat_leave(pc);
}

/* room for nv more vertices and ni indices, and for the next batch's
 * commands: when the arena or the GPU command buffer is nearly full the
 * frame is submitted and the next one waits for it. A screen with many
 * small batches and state changes (the Free Battle loading, ~1 400 draws
 * a field) fills C3D_Init's command buffer before the arena; a full one
 * is a libctru panic (svcBreak in GPUCMD_AddInternal) */
#define CMD_SLACK_WORDS 0x4000u     /* 64 KB */
static void hle_off(void);
static void need(int nv, int ni)
{
    hle_off();      /* room in the PV arena: for its program */
    int room_i = s_iused + ni + 8 <= MAX_I;
    int room_cmd = gpuCmdBufOffset + CMD_SLACK_WORDS <= gpuCmdBufSize;
    if (s_used + nv <= MAX_V && room_i && room_cmd)
        return;
    if (room_i && room_cmd && s_seg + 1 < NSEG) {
        /* the next arena segment, in the same frame: a vertex buffer
         * change is GPU state like any other (16-bit indices address one
         * segment); the rest of the old one flushed, as a kick would */
        flush();
        int pc = gs_cat_enter(GS_CAT_DRAW);
        gs_cat_where = "segment";
        flush_arena();
        gs_cat_leave(pc);
        s_seg++;
        s_vbase = s_arena + s_seg * MAX_V;
        s_used = s_vflushed = 0;
        C3D_SetBufInfo(&s_buf[s_seg]);
        return;
    }
    /* the frame so far is submitted and the next one waits for it; the
     * state is set again from scratch (frame_begin clears what apply()
     * remembers, and the callers apply after need) */
    s_splits++;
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

/* back faces of the VU1 chains' batches (VU_HLE_CULL); everything else
 * is drawn with GPU_CULL_NONE */
static void set_cull(int mode)
{
    if (s_hle_cull == mode)
        return;
    flush();
    C3D_CullFace((GPU_CULLMODE)mode);
    s_hle_cull = mode;
}

/* back to the program for the CPU's vertices (PV) */
static void hle_off(void)
{
    if (!s_hle_on)
        return;
    flush();
    C3D_BindProgram(&s_prog);
    C3D_SetAttrInfo(&s_attr);
    C3D_SetBufInfo(&s_buf[s_seg]);
    set_cull(GPU_CULL_NONE);
    s_hle_on = 0;
}

/* the n vertices just written at s_used drawn as they are, without
 * indices (the present's and the upload's quads: see be_present) */
static void draw_arrays(int n)
{
    hle_off();
    flush();
    int pc = gs_cat_enter(GS_CAT_DRAW);
    C3D_DrawArrays(GPU_TRIANGLES, s_used, n);
    gs_cat_leave(pc);
    s_draws++;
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
        /* the picture area's 320x240 (wide: 400x240) from the GS's 640x448 */
        float pw = s_wide ? 400.0f : 320.0f;
        t->sx = (float)gw > pw ? pw / (float)gw : 1.0f;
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
    gs_cat_where = "apply";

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
    } else if (!s->tme && (!o || o->tme)) {
        /* no texture unit 0 for untextured draws: it would fetch texels
         * for every pixel all the same */
        C3D_TexBind(0, NULL);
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

/* ---- The bottom screen ----
 * The highlighted piece's panel arrives as 2D draws beside the picture
 * (hle_view.c: from BOT_X on, the main box, and BOT_ADV further the
 * Advantage boxes, each from its own corner). They are kept with the target
 * they were meant for, and drawn on the bottom screen when that is
 * presented, over what gs_pica_bottom_set gave. Drawn only when something
 * changed or a panel is up. */
#define BOT_X   1024.0f
#define BOT_ADV 400.0f
#define BOT_E   96
#define BOT_V   1536
typedef struct BotList {
    int ne, nv;
    struct { GSHwState s; int first, n; } e[BOT_E];
    PV v[BOT_V];
} BotList;
static int s_bot;                       /* gs_pica_set_bottom, and room for it */
static C3D_RenderTarget *s_bot_rt;
static PTarget s_bot_t;                 /* it, as a draw's target */
static C3D_Tex s_bot_tex[2];
static GSPicaBottom s_bot_now;
static int s_bot_dirty, s_bot_up;       /* to draw again; a panel is shown */
static BotList *s_bot_l[4];

/* the first draw of a new picture in t */
static inline void bot_fresh(PTarget *t)
{
    if (t->bot_shown) {
        t->bot_shown = 0;
        if (t->bot)
            t->bot->ne = t->bot->nv = 0;
    }
}

/* a frame, room, the state applied and its vertex mapping */
static void prep(const GSHwState *s, int nv, int ni)
{
    gs_cat_where = "prep";
    frame_begin();
    hle_off();
    bot_fresh(s->target);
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

/* the ni indices at s_iused (vertices up to s_used written), clipped */
static void clip_commit(int ni)
{
    u16 *ix = s_idx + s_iused;
    if (ni <= CLIP_TMP) {
        int used = s_used;
        ni = gs_pica_clip(s_vbase, 0, &used, MAX_V, ix, ni, MAX_I - 8 - s_iused, s_clip_tmp,
                          &s_clip);
        s_used = used;
    }
    s_iused += ni;
}

/* ---- The whole top screen ----
 * With gs_pica_set_wide the GS's 640 pixels go to all 400 of the screen,
 * and the game's cameras see 1.25 times as wide (Ps2rtConfig.wide). What is
 * drawn in 2D, w = 1 and one depth (untextured 3D has w = 1 here too), would be stretched, so it is drawn at 0.8 of its width about
 * the middle: the 4:3 picture as before. Left as they are, to the screen's
 * sides: untextured areas of the whole width or height (fades, bars, and
 * the clears, which come in upright strips), whatever sets the depth without
 * a test (a panel's clear) and a picture of the last frame laid over the
 * new one. */
#define WIDE_2D 0.8f
static int is_copy(const void *tex);

/* A menu's backdrop, opaque tiles that fill the 4:3 picture: beside it the
 * target holds what was there before (such a screen clears the depth only),
 * so the present leaves the sides black. The tiles come one after another;
 * v[0..n) with these bounds is the next.
 *
 * A sky is drawn like that too (Select Area), and then the scene over it.
 * A scene has 250 batches and more, a menu with a model under 100: where
 * the last picture had BACKDROP_3D over its backdrop, this one's is drawn
 * to the whole width, and there are no bars. */
#define BACKDROP_3D 200
static int s_sky;

static void backdrop(PTarget *t, int n, float lo, float hi, float ylo, float yhi)
{
    static PTarget *of;
    static float area, x0, x1, y0, y1;
    if (!n || t != of) {
        of = t;
        area = 0.0f;
        x0 = y0 = 1e9f;
        x1 = y1 = -1e9f;
        if (!n)
            return;
    }
    const float full = 640.0f * 448.0f * s_kx * s_ky;
    area += (hi - lo) * (yhi - ylo);
    x0 = lo < x0 ? lo : x0;
    x1 = hi > x1 ? hi : x1;
    y0 = ylo < y0 ? ylo : y0;
    y1 = yhi > y1 ? yhi : y1;
    if (area > 0.98f * full && area < 1.02f * full &&
        x0 <= s_bx + 2.0f * s_kx && x1 >= s_bx + 638.0f * s_kx &&
        y0 <= s_by + 2.0f * s_ky && y1 >= s_by + 446.0f * s_ky)
        t->bars = 1, t->over = 0, t->sky = s_sky;
}

static void wide_2d(PV *v, int n)
{
    PTarget *t = s_cur.target;
    float lo = 1e9f, hi = -1e9f, ylo = 1e9f, yhi = -1e9f;
    if (t->shown)
        t->shown = t->bars = t->over = t->sky = 0;      /* a new picture */
    for (int i = 0; i < n; i++) {
        if (v[i].w != 1.0f || v[i].z != v[0].z) {
            backdrop(t, 0, 0, 0, 0, 0);
            return;
        }
        lo = v[i].x < lo ? v[i].x : lo;
        hi = v[i].x > hi ? v[i].x : hi;
        ylo = v[i].y < ylo ? v[i].y : ylo;
        yhi = v[i].y > yhi ? v[i].y : yhi;
    }
    int tile = s_cur.tme && (n == 4 || n == 6) && !is_copy(s_cur.tex);
    if (tile && s_cur.blend) {          /* faded in all the way */
        tile = s_cur.bop == GSHW_BOP_ADD && s_cur.bsrc == GSHW_BF_SRC_ALPHA &&
               s_cur.bdst == GSHW_BF_INV_SRC_ALPHA;
        for (int i = 0; i < n; i++)
            tile &= v[i].a >= 127;
    }
    const int had = t->bars;
    backdrop(t, tile ? n : 0, lo, hi, ylo, yhi);
    if (s_sky && tile && !had)
        return;
    if (s_cur.tme ? is_copy(s_cur.tex)
                  : (lo <= s_bx + 2.0f * s_kx && hi >= s_bx + 638.0f * s_kx) ||
                    (ylo <= s_by + 2.0f * s_ky && yhi >= s_by + 446.0f * s_ky) ||
                    (s_cur.depth && s_cur.zwrite && s_cur.ztest == GSHW_ALWAYS))
        return;
    const float c = (1.0f - WIDE_2D) * (s_bx + 320.0f * s_kx);
    for (int i = 0; i < n; i++)
        v[i].x = v[i].x * WIDE_2D + c;
}

/* the draw just written (n vertices at v; ix: ni indices from base, or
 * NULL) is the panel's: kept, not drawn; 0: it is not */
static int bot_take(const PV *v, int n, const u16 *ix, int ni, int base)
{
    const float lim = s_bx + 1000.0f * s_kx;
    /* only with the map up (a battle): elsewhere the game draws there
     * itself, off the screen (the button guide after Select Area) */
    if (s_bot_now.image != 1)
        return 0;
    for (int i = 0; i < n; i++)
        if (v[i].w != 1.0f || !(v[i].x >= lim))
            return 0;
    PTarget *t = s_cur.target;
    if (!n)
        return 0;
    if (!t->bot) {
        int k = 0;
        while (k < 4 && s_bot_l[k])
            k++;
        if (k == 4 || !(t->bot = calloc(1, sizeof *t->bot)))
            return 1;
        s_bot_l[k] = t->bot;
    }
    BotList *l = t->bot;
    const int m = ix ? ni : n;
    if (l->nv + m > BOT_V)
        return 1;
    GSHwState s = s_cur;
    s.target = &s_bot_t;
    s.depth = NULL;
    s.sc_x0 = s.sc_y0 = 0;
    s.sc_x1 = s.sc_y1 = 2047;
    s.serial = 0;
    if (!l->ne || memcmp(&l->e[l->ne - 1].s, &s, sizeof s)) {
        if (l->ne == BOT_E)
            return 1;
        l->e[l->ne].s = s;
        l->e[l->ne].first = l->nv;
        l->e[l->ne++].n = 0;
    }
    l->e[l->ne - 1].n += m;
    /* 312 x 192 of the box, and the two 184 x 40 ones (48 lines apart, and
     * often in one draw) side by side under it; 448 lines are 480 square
     * pixels high */
    int low = 0;
    for (int i = 0; i < m; i++) {
        PV *o = &l->v[l->nv++];
        if (i % 3 == 0) {               /* which of the two the triangle is of */
            low = 1;
            for (int k = i; k < i + 3 && k < m; k++)
                low &= (v[ix ? ix[k] - base : k].y - s_by) / s_ky > 44.0f;
        }
        *o = v[ix ? ix[i] - base : i];
        float x = (o->x - s_bx) / s_kx - BOT_X, y = (o->y - s_by) / s_ky;
        if (x > BOT_ADV - 8.0f) {
            x = (low ? 164.0f : 4.0f) + (x - BOT_ADV) * 0.83f;
            y = 194.0f + (low ? y - 48.0f : y) * 0.89f;
        } else {
            x = 18.0f + x * 0.91f;
            y = 3.0f + y * 0.975f;
        }
        o->x = 1.0f - y / 120.0f;       /* the screen is turned */
        o->y = 1.0f - x / 160.0f;
        o->z = -0.5f;
        o->w = 1.0f;
    }
    return 1;
}

static void be_batch_done(int nv, int ni)
{
    if (s_bot && bot_take(s_vbase + s_used, nv, s_idx + s_iused, ni, s_used))
        return;
    if (s_wide)
        wide_2d(s_vbase + s_used, nv);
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
    if (s_bot && bot_take(s_vbase + s_used, n, NULL, 0, 0))
        return;
    if (s_wide)
        wide_2d(s_vbase + s_used, n);
    s_used += n;
    for (int i = 0; i < n; i++)
        s_idx[s_iused + i] = (u16)(s_used - n + i);
    clip_commit(n);
}

/* ---- the VU1 chains taken over ---- */

static void hle_on(void)
{
    if (s_hle_on)
        return;
    flush();
    C3D_BindProgram(s_hle_test == 5 && s_mprog_ok ? &s_mprog : &s_hprog);
    C3D_SetAttrInfo(&s_hattr);
    C3D_SetBufInfo(&s_hbuf);
    if (s_hle_test == 6) {
        /* the fixed inputs: normal (0, 0, 1), mid grey, S T R 0 */
        C3D_FVec *f = C3D_FixedAttribGetWritePtr(1);
        f->x = 0.0f; f->y = 0.0f; f->z = 1.0f; f->w = 0.0f;
        f = C3D_FixedAttribGetWritePtr(2);
        f->x = f->y = f->z = f->w = 128.0f;
        f = C3D_FixedAttribGetWritePtr(3);
        f->x = f->y = f->z = 0.0f; f->w = 1.0f;
    }
    s_hle_on = 1;
    /* the other program's constants may sit in the same registers */
    s_hle_uok = 0;
}

/* room for nv vertices and ni indices in the HLE arena (as need) */
static void hle_need(int nv, int ni)
{
    int room_i = s_iused + ni + 8 <= MAX_I;
    int room_cmd = gpuCmdBufOffset + CMD_SLACK_WORDS <= gpuCmdBufSize;
    if (s_hused + nv <= HMAX_V && room_i && room_cmd)
        return;
    s_splits++;
    if (s_split_log < 16) {
        s_split_log++;
        printf("gspica: frame split (hle: %s full)\n",
               !room_cmd ? "command buffer" : !room_i ? "index arena" : "vertex arena");
    }
    frame_end();
    frame_begin();
}

static inline float fbits(uint32_t b)
{
    float f;
    memcpy(&f, &b, 4);
    return f;
}

/* PS2 floats the GPU cannot take (exponent 255: an IEEE Inf/NaN) */
static int hle_big(const uint32_t *w, int n)
{
    for (int i = 0; i < n; i++)
        if ((w[i] & 0x7f800000u) == 0x7f800000u)
            return 1;
    return 0;
}

/* the local lights of VU_HLE_LOCAL in the shader's uniforms: attenuation,
 * position, diffuse and ambient (the material's in them, 0..255) each */
static int s_lloc = -1, s_lbool[VU_HLE_MAXL];
static float s_lu[4 * VU_HLE_MAXL][4];
static int s_ln;                           /* how many lights s_lu has */

static void hle_locals(const VuHleBatch *b)
{
    const VuHlePar *p = b->par;
    s_ln = (b->kind & VU_HLE_LOCAL) ? (int)p->nloc : 0;
    for (int i = 0; i < s_ln; i++)
        for (int l = 0; l < 4; l++) {
            float f = l < 3 ? 255.0f : 0.0f;
            s_lu[4 * i][l] = l < 3 ? fbits(p->loc[i][0][l]) : 0.0f;
            s_lu[4 * i + 1][l] = l < 3 ? fbits(p->loc[i][1][l]) : 0.0f;
            s_lu[4 * i + 2][l] = l < 3 ? fbits(p->mate[2][l]) * f * fbits(p->loc[i][3][l]) : 0.0f;
            s_lu[4 * i + 3][l] = l < 3 ? fbits(p->mate[1][l]) * f * fbits(p->loc[i][2][l]) : 0.0f;
        }
    if (s_hle_test == 7 && s_lloc >= 0 && (b->kind & VU_HLE_LMAT) && !s_ln) {
        /* a test of the local lights where there are none: the infinite
         * lights 0 and 1 as local ones very far away, with half of the
         * ambient each, one's attenuation constant and the other's by the
         * distance: the picture must stay the same */
        const float far = 100000.0f;
        s_ln = 2;
        memset(s_lu, 0, sizeof s_lu);
        s_lu[0][0] = 1.0f;
        s_lu[4][1] = 1.0f / far;
        for (int i = 0; i < 2; i++) {
            float d[3], n = 0.0f;
            for (int l = 0; l < 3; l++) {
                d[l] = fbits(p->ldir[l][i]);
                n += d[l] * d[l];
            }
            n = n > 0.0f ? sqrtf(n) : 0.0f;
            for (int l = 0; l < 3; l++) {
                s_lu[4 * i + 1][l] = n > 0.0f ? d[l] / n * far : l ? 0.0f : far;
                s_lu[4 * i + 2][l] = n * fbits(p->lcol[i][l]);
                s_lu[4 * i + 3][l] = 0.5f * fbits(p->amb[l]);
                s_hu[7 + i][l] = 0.0f;
                s_hu[11][l] = 0.0f;
            }
        }
    }
}

/* the shader's uniforms for batch b drawn with state s, into u */
static int s_hle_2d;                        /* hle_compute's batch is 2D */

static void hle_compute(const VuHleBatch *b, const GSHwState *s, const GSHwHleInfo *h,
                        float u[HLE_NU][4])
{
    const PTarget *t = s->target;
    const unsigned k = b->kind;
    const VuHlePar *p = b->par;
    float C[4][4];
    float kx = 2.0f * t->sx / s_rt_w, ky = 2.0f * t->sy / s_rt_h;
    float bx = (0.5f * t->sx) * (2.0f / s_rt_w) - 1.0f;
    float by = (0.5f * t->sy) * (2.0f / s_rt_h) - 1.0f;
    float sx = fbits(p->vscale[0]), sy = fbits(p->vscale[1]), sz = fbits(p->vscale[2]);
    float ox = fbits(p->voff[0]), oy = fbits(p->voff[1]), oz = fbits(p->voff[2]);
    int gen = (k & VU_HLE_TEXGEN) != 0;
    /* C[j][l]: clip.l = sum_j C[j][l] * (p, 1).j; with MV, MP * (MV * p).xyz1 */
    for (int j = 0; j < 4; j++)
        for (int l = 0; l < 4; l++) {
            if (k & VU_HLE_MV) {
                float c = j == 3 ? fbits(p->mp[3][l]) : 0.0f;
                for (int i = 0; i < 3; i++)
                    c += fbits(p->mat[j][i]) * fbits(p->mp[i][l]);
                C[j][l] = c;
            } else {
                C[j][l] = fbits(p->mat[j][l]);
            }
        }
    /* GS window x = ox + sx * clip.x / clip.w - ofx, y alike, z = (oz + sz
     * * clip.z / clip.w) * zscale; the target's x = (x * kx + bx) * w,
     * z = -z * w, w = clip.w (as be_batch maps) */
    float Bx = kx * (ox - h->ofx) + bx, By = ky * (oy - h->ofy) + by;
    for (int j = 0; j < 4; j++) {
        float r0 = C[j][0], r1 = C[j][1], r2 = C[j][2], r3 = C[j][3];
        u[0][j] = kx * sx * r0 + Bx * r3;
        u[1][j] = ky * sy * r1 + By * r3;
        u[2][j] = -h->zscale * (sz * r2 + oz * r3);
        u[3][j] = r3;
    }
    s_hle_2d = C[0][3] == 0.0f && C[1][3] == 0.0f && C[2][3] == 0.0f && C[3][3] == 1.0f;
    if (s_wide && s_hle_2d)
        for (int j = 0; j < 4; j++)     /* 2D, as wide_2d does it */
            u[0][j] = u[0][j] * WIDE_2D + (1.0f - WIDE_2D) * (320.0f * kx + bx) * u[3][j];
    for (int l = 0; l < 4; l++) {
        int lit = (k & VU_HLE_LIGHT) != 0;
        for (int i = 0; i < 3; i++)
            u[4 + i][l] = lit ? fbits(p->ldir[i][l]) : 0.0f;
        for (int i = 0; i < 4; i++)
            u[7 + i][l] = lit ? fbits(p->lcol[i][l]) : 0.0f;
        u[11][l] = lit ? fbits(p->amb[l]) : 1.0f;
        u[12][l] = lit ? fbits(p->emis[l]) : 0.0f;
        u[13][l] = fbits(p->cscale[l]) * (1.0f / 255.0f);
        if (l == 3 && (k & VU_HLE_LMAT)) {
            /* the vertices' alpha is 1: LIGHT_INFINITE_4's is constant */
            float al = fbits(p->lcol[0][3]);
            u[13][3] *= al > 255.0f ? 255.0f : al;
        }
    }
    /* F = 0 without FOG_LINEAR (STQ.w as TRANS leaves it) */
    u[14][0] = s->fog && (k & VU_HLE_FOG) ? fbits(p->fog[0]) : 0.0f;
    u[14][1] = !s->fog ? 255.0f : (k & VU_HLE_FOG) ? fbits(p->fog[1]) : 0.0f;
    u[14][2] = 1.0f / 256.0f;
    u[14][3] = 0.5f / 256.0f;
    /* tm[2] (15, 16), em[3] (17..19), nm[3] (20..22), tg[3] (23..25) */
    memset(u[15], 0, sizeof(float) * 4 * (HLE_NU - 15));
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 4; i++)
            u[15 + j][i] = (k & VU_HLE_TEXMAT) ? fbits(p->tmat[i][j]) : (float)(i == j);
    if (gen)
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 4; i++) {
                u[17 + j][i] = fbits(p->mat[i][j]);
                u[20 + j][i] = i < 3 ? fbits(p->nmat[i][j]) : 0.0f;
                u[23 + j][i] = fbits(p->tgm[i][j]);
            }
}

/* ---- the chains' batches clipped to the target ----
 * The PICA clips against w and z only and takes x, y outside the target
 * modulo a wrap (the main path clips on the CPU, gs_pica_clip). A batch's
 * triangle with a vertex outside the target (cm's clip space: |x| > w or
 * |y| > w, s_hle_band times the target) is clipped here the same way, in
 * the vertices' own space: cm is affine in (p, 1), so a cut through the
 * inputs is the cut through the clip positions, and every input is
 * interpolated (position, normal, colour, S T R; lighting and texgen of
 * the new vertex then come from the interpolated normal, near enough).
 * Wholly outside one plane: dropped. */
#define HC_V 2048                       /* a batch's vertices this can take */
static u8 s_hcode[HC_V];
static const float (*s_hcu)[4];          /* hle_codes' uniforms */
static u32 s_hle_tclip, s_hle_tdrop;     /* triangles clipped, dropped */
static u32 s_hle_culled;                 /* batches with nothing inside */

static inline u32 fword(float f)
{
    u32 w;
    memcpy(&w, &f, 4);
    return w;
}

/* vertex v's clip position as the clipper takes it (w times the band) */
static inline void hle_pos(const VuHleVtx *v, const float u[][4], float k, float o[3])
{
    const float *X = u[0], *Y = u[1], *W = u[3];
    float px = fbits(v->p[0]), py = fbits(v->p[1]), pz = fbits(v->p[2]);
    o[0] = X[3] + X[0] * px + X[1] * py + X[2] * pz;
    o[1] = Y[3] + Y[0] * px + Y[1] * py + Y[2] * pz;
    o[2] = (W[3] + W[0] * px + W[1] * py + W[2] * pz) * k;
}

/* the outcodes of b's vertices, their OR. The bits are the signs of
 * w - x, w + x, w - y, w + y: no float compare, each of which stalls the
 * ARM11 for the flags. */
static unsigned hle_codes(const VuHleBatch *b, const float u[HLE_NU][4])
{
    const VuHleVtx *v = vu_hle_vtx(b);
    const float k = 1.0f / s_hle_band;
    unsigned any = 0;
    const int nv = b->nv;
    s_hcu = u;
    for (int i = 0; i < nv; i++) {
        float p[3];
        __builtin_prefetch(&v[i + 3]);
        hle_pos(&v[i], u, k, p);
        u32 c = fword(p[2] - p[0]) >> 31 | fword(p[2] + p[0]) >> 31 << 1 |
                fword(p[2] - p[1]) >> 31 << 2 | fword(p[2] + p[1]) >> 31 << 3;
        s_hcode[i] = (u8)c;
        any |= c;
    }
    return any;
}

/* a box (middle, half extent) against the target, as hle_codes' vertices:
 * -1 all of it beyond one side, 1 all inside, 0 neither; a little room for
 * the rounding */
static int hle_box(const float *b, const float u[HLE_NU][4])
{
    const float *X = u[0], *Y = u[1], *W = u[3];
    const float k = 1.0f / s_hle_band;
    const float w0 = W[0] * k, w1 = W[1] * k, w2 = W[2] * k, w3 = W[3] * k;
    u32 in = 0;
    for (int i = 0; i < 4; i++) {
        const float *A = i < 2 ? X : Y;
        const float s = i & 1 ? 1.0f : -1.0f;
        float g0 = w0 + s * A[0], g1 = w1 + s * A[1], g2 = w2 + s * A[2];
        float m = w3 + s * A[3] + g0 * b[0] + g1 * b[1] + g2 * b[2];
        float r = (fabsf(g0) * b[3] + fabsf(g1) * b[4] + fabsf(g2) * b[5]) * 1.001f;
        if (fword(m + r) >> 31)
            return -1;
        in |= fword(m - r);
    }
    return !(in >> 31);
}

/* a polygon vertex: clip x, y, w; its place in the arena, or -1 (new);
 * the inputs as floats, for one of the batch's (src) only made when an
 * edge at it is cut */
typedef struct HCV {
    float x, y, w;
    int ix;
    const VuHleVtx *src;
    float f[13];
} HCV;

static void hcv_from(HCV *o, const VuHleVtx *v, int ix)
{
    float q[3];
    hle_pos(v, s_hcu, 1.0f / s_hle_band, q);
    o->x = q[0]; o->y = q[1]; o->w = q[2];
    o->ix = ix;
    o->src = v;
}

static void hcv_load(HCV *o)
{
    const VuHleVtx *v = o->src;
    memcpy(&o->f[0], v->p, 12);
    memcpy(&o->f[3], v->n, 12);
    for (int k = 0; k < 4; k++)
        o->f[6 + k] = (float)v->c[k];
    memcpy(&o->f[10], v->st, 12);
    o->src = NULL;
}

static void hcv_store(VuHleVtx *o, const HCV *p)
{
    memcpy(o->p, &p->f[0], 12);
    memcpy(o->n, &p->f[3], 12);
    memcpy(o->st, &p->f[10], 12);
    /* between two colours 0..255 */
    for (int k = 0; k < 4; k++)
        o->c[k] = (u8)(int)(p->f[6 + k] + 0.5f);
}

/* triangle (a, b, c) of the batch (its vertex indices; the arena's from
 * base), crossing the target's edge, into ix, clipped; new vertices at
 * s_harena[*nv]; the indices written. The polygon is a list of pointers:
 * a plane makes at most two new vertices and moves none. */
static int hle_clip_tri(const VuHleVtx *v, int a, int b, int c, int base, int *nv, u16 *ix)
{
    HCV pool[3 + 8], *la[8], *lb[8], **in = la, **out = lb, **sw;
    unsigned all = s_hcode[a] | s_hcode[b] | s_hcode[c];
    int n = 3, np = 3;
    hcv_from(&pool[0], &v[a], base + a);
    hcv_from(&pool[1], &v[b], base + b);
    hcv_from(&pool[2], &v[c], base + c);
    la[0] = &pool[0]; la[1] = &pool[1]; la[2] = &pool[2];
    for (int k = 0; k < 4 && n >= 3; k++) {
        if (!(all >> k & 1))
            continue;
        float d[9];
        int m = 0;
        switch (k) {
        case 0: for (int j = 0; j < n; j++) d[j] = in[j]->w - in[j]->x; break;
        case 1: for (int j = 0; j < n; j++) d[j] = in[j]->w + in[j]->x; break;
        case 2: for (int j = 0; j < n; j++) d[j] = in[j]->w - in[j]->y; break;
        default: for (int j = 0; j < n; j++) d[j] = in[j]->w + in[j]->y; break;
        }
        d[n] = d[0];
        int ip = d[0] >= 0.0f;
        for (int j = 0; j < n; j++) {
            int iq = j + 1 < n ? d[j + 1] >= 0.0f : d[0] >= 0.0f;
            if (ip)
                out[m++] = in[j];
            if (ip != iq) {
                HCV *p = in[j], *q = in[j + 1 < n ? j + 1 : 0], *o = &pool[np++];
                float t = d[j] / (d[j] - d[j + 1]);
                if (p->src)
                    hcv_load(p);
                if (q->src)
                    hcv_load(q);
                o->x = p->x + t * (q->x - p->x);
                o->y = p->y + t * (q->y - p->y);
                o->w = p->w + t * (q->w - p->w);
                for (int f = 0; f < 13; f++)
                    o->f[f] = p->f[f] + t * (q->f[f] - p->f[f]);
                o->ix = -1;
                o->src = NULL;
                out[m++] = o;
            }
            ip = iq;
        }
        sw = in; in = out; out = sw;
        n = m;
    }
    if (n < 3) {
        s_hle_tdrop++;
        return 0;
    }
    for (int k = 0; k < n; k++)
        if (in[k]->ix < 0) {
            hcv_store(&s_harena[*nv], in[k]);
            in[k]->ix = (*nv)++;
        }
    int no = 0;
    for (int k = 1; k + 1 < n; k++) {
        ix[no++] = (u16)in[0]->ix;
        ix[no++] = (u16)in[k]->ix;
        ix[no++] = (u16)in[k + 1]->ix;
    }
    s_hle_tclip++;
    return no;
}

static u32 s_hu_serial;                 /* new with every change of s_hu (hle_params) */

static void hle_uniforms(const float u[HLE_NU][4], int gen)
{
    static u32 serial;      /* s_hu's when it was last put here */
    static float lput[4 * VU_HLE_MAXL][4];      /* the lights that are there */
    static int ln = -1;
    if (s_hle_uok && s_hle_gen == gen &&
        (serial == s_hu_serial ||
         (ln == s_ln && !memcmp(u, s_hle_u, sizeof s_hle_u) &&
          (!s_ln || !memcmp(lput, s_lu, sizeof lput[0] * 4u * (u32)s_ln))))) {
        serial = s_hu_serial;
        return;
    }
    serial = s_hu_serial;
    flush();
    for (int i = 0; i < HLE_NU; i++)
        *C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_hloc + i, 1) =
            FVec4_New(u[i][0], u[i][1], u[i][2], u[i][3]);
    C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_hgen, gen && s_hle_test != 2);
    for (int i = 0; i < 4 * s_ln; i++)
        *C3D_FVUnifWritePtr(GPU_VERTEX_SHADER, s_lloc + i, 1) =
            FVec4_New(s_lu[i][0], s_lu[i][1], s_lu[i][2], s_lu[i][3]);
    for (int i = 0; s_lloc >= 0 && i < (int)VU_HLE_MAXL; i++)
        C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_lbool[i], i < s_ln);
    memcpy(lput, s_lu, sizeof lput);
    ln = s_ln;
    memcpy(s_hle_u, u, sizeof s_hle_u);
    s_hle_gen = gen;
    s_hle_uok = 1;
    s_hle_unif++;
}

/* the parameters the chain of kind k reads: none of exponent 255 */
static int hle_params_big(const VuHleBatch *b)
{
    const unsigned k = b->kind;
    const VuHlePar *p = b->par;
    return hle_big(&p->mat[0][0], 16) || hle_big(p->cscale, 4) ||
           hle_big(p->vscale, 4) || hle_big(p->voff, 4) ||
           ((k & VU_HLE_LIGHT) && (hle_big(&p->ldir[0][0], 12) || hle_big(&p->lcol[0][0], 16) ||
                                   hle_big(p->amb, 4) || hle_big(p->emis, 4))) ||
           ((k & VU_HLE_LOCAL) && (s_lloc < 0 || hle_big(&p->mate[0][0], 16) ||
                                   hle_big(&p->loc[0][0][0], 16 * (int)p->nloc))) ||
           ((k & VU_HLE_FOG) && hle_big(p->fog, 4)) ||
           ((k & VU_HLE_MV) && hle_big(&p->mp[0][0], 16)) ||
           ((k & VU_HLE_TEXGEN) && (hle_big(&p->nmat[0][0], 12) || hle_big(&p->tgm[0][0], 16))) ||
           ((k & VU_HLE_TEXMAT) && hle_big(&p->tmat[0][0], 16));
}

/* b's uniforms in s_hu; 0 if the GPU cannot take its parameters. Most
 * batches have the parameters of the one before (VuHlePar's serial): then
 * s_hu holds them already. */
static struct {
    int ok, flat;                       /* flat: 2D (wide_2d) */
    float ofx, ofy, zscale, sx, sy, w, h;
    int fog, kind;
    uint32_t serial;
} s_hup;

static int hle_params(const VuHleBatch *b, const GSHwState *s, const GSHwHleInfo *h)
{
    const PTarget *t = s->target;
    if (s_hup.ok && s_hup.serial == b->par->serial && s_hup.kind == b->kind &&
        s_hup.ofx == h->ofx && s_hup.ofy == h->ofy &&
        s_hup.zscale == h->zscale && s_hup.sx == t->sx && s_hup.sy == t->sy &&
        s_hup.w == s_rt_w && s_hup.h == s_rt_h && s_hup.fog == (int)s->fog)
        return 1;
    s_hup.ok = 0;
    if (hle_params_big(b))
        return 0;
    hle_compute(b, s, h, s_hu);
    hle_locals(b);
    s_hu_serial++;
    s_hup.serial = b->par->serial;
    s_hup.kind = b->kind;
    s_hup.flat = s_hle_2d;
    s_hup.ofx = h->ofx; s_hup.ofy = h->ofy; s_hup.zscale = h->zscale;
    s_hup.sx = t->sx; s_hup.sy = t->sy;
    s_hup.w = s_rt_w; s_hup.h = s_rt_h;
    s_hup.fog = (int)s->fog;
    s_hup.ok = 1;
    return 1;
}

/* where the GPU has the kept model m (its vertices v, nv of them used), or
 * -1: copied there the first time */
static int pool_at(VuHleMdl *m, const VuHleVtx *v, int nv)
{
    if (!m || !s_pool || nv > (int)m->cnt)
        return -1;
    if (m->gpu >> 16 == s_pgen)
        return (int)(m->gpu & 0xffffu);
    if (s_pused + (int)m->cnt > VTX16) {
        s_pfull = 1;
        return -1;
    }
    int at = s_pused;
    qcpy(s_harena + at, v, (size_t)m->cnt * sizeof *v);
    s_pused += (int)m->cnt;
    m->gpu = s_pgen << 16 | (u32)at;
    s_pmodels++;
    return at;
}

/* a batch of a VU1 chain taken over, drawn here; 0: not (gsvu.c then
 * kicks the packets the chain would have made) */
static int be_hle(const VuHleBatch *b)
{
    const uint32_t *tg = vu_hle_tags(b);
    /* the tag bits that count: PRE, PRIM, FLG, NREG; REGS 0..2 (the
     * templates' other bits are whatever was in VU memory) */
    uint32_t w1 = tg[1] & 0xffffc000u, w2 = tg[2] & 0xfffu, prim = (w1 >> 15) & 0x7ffu;
    int nv = b->nv, ni = 0;
    GSHwHleInfo h;
    if (!s_harena)
        goto no;
    for (uint32_t t = 0; t < b->ns; t++) {
        int nl = (int)(tg[4 * t] & 0x7fffu);
        if ((tg[4 * t + 1] & 0xffffc000u) != w1 || (tg[4 * t + 2] & 0xfffu) != w2)
            goto no;
        if (nl >= 3)
            ni += 3 * (nl - 2);
    }
    /* PRE, PACKED, 3 registers ST RGBAQ XYZF2, triangle strips */
    if (!((w1 >> 14) & 1u) || ((w1 >> 26) & 3u) || (w1 >> 28) != 3u ||
        w2 != 0x412u || (prim & 7u) != GS_TRISTRIP)
        goto no;
    if (nv > HMAX_V || ni + 8 > MAX_I)
        goto no;
    if (!gs_hw_hle_begin(prim, &h))
        goto no;
    const GSHwState *s = h.s;
    if (!hle_params(b, s, &h))
        goto no;
    if (s_bot && s_bot_now.image == 1 && s_hup.flat && nv) {
        /* the bottom screen's panel: as packets (bot_take) */
        const PTarget *t = s->target;
        const float kx = 2.0f * t->sx / s_rt_w, bx = (0.5f * t->sx) * (2.0f / s_rt_w) - 1.0f;
        const uint32_t *p = b->vx[0].p;
        if (s_hu[0][0] * fbits(p[0]) + s_hu[0][1] * fbits(p[1]) + s_hu[0][2] * fbits(p[2]) +
                s_hu[0][3] >= bx + (s_wide ? 864.0f : 1000.0f) * kx)
            goto no;
    }
    bot_fresh(s->target);
    if (s_wide && !s_hup.flat)
        ((PTarget *)s->target)->over++;
    /* triangles leaving the target: clipped (hle_clip_tri), room for
     * the vertices and triangles it may add (8 and 6 a triangle) */
    int nx = 0, dropped = 0, cut = 0;
    /* the vertices the triangles left use: lo..hi, nu of them */
    int lo = nv, hi = 0, nu = nv;
    if (s_hle_clip) {
        if (nv > HC_V)
            goto no;
        const int in = b->mdl ? hle_box(b->mdl->box, s_hu) : 0;
        if (in < 0) {
            s_hle_outside++;
            s_hle_tdrop += (u32)ni / 3u;
            s_hle_culled++;
            s_hle_batches++;
            s_hle_verts += (u64)nv;
            return 1;
        }
        if (!in && hle_codes(b, s_hu)) {
            const uint8_t *c = s_hcode;
            int a = 0;
            for (uint32_t t = 0; t < b->ns; t++) {
                int nl = (int)(tg[4 * t] & 0x7fffu);
                for (int i = a; i + 2 < a + nl; i++) {
                    if (c[i] & c[i + 1] & c[i + 2]) {
                        dropped++;
                        continue;
                    }
                    nx += (c[i] | c[i + 1] | c[i + 2]) != 0;
                    lo = i < lo ? i : lo;
                    hi = i + 3;
                }
                a += nl;
            }
            cut = nx | dropped;
            if (cut)
                s_hle_outside++;
            if (dropped * 3 == ni) {
                /* nothing of it in the target */
                s_hle_tdrop += (u32)dropped;
                s_hle_culled++;
                s_hle_batches++;
                s_hle_verts += (u64)nv;
                return 1;
            }
            if (cut) {
                nu = hi - lo;
                if (s_hle_test == 4 || nu + 8 * nx > HMAX_V || ni + 18 * nx + 8 > MAX_I)
                    goto no;
            }
        }
    }
    int pc = gs_cat_enter(GS_CAT_DRAW);
    gs_cat_where = "hle";
    frame_begin();
    if (!cut) {
        lo = 0;
        nu = nv;
    }
    /* a kept model's vertices are with the GPU already; asked again after
     * hle_need, whose new frame may have emptied the pool */
    hle_need((pool_at(b->mdl, b->vx, nv) >= 0 ? 0 : nu) + 8 * nx, ni + 18 * nx);
    const int pl = pool_at(b->mdl, b->vx, nv);
    if (pl < 0 && s_hused + nu + 8 * nx > HMAX_V)
        hle_need(nu + 8 * nx, ni + 18 * nx);
    if (!s_cur_ok || s->serial != s_cur.serial) {
        if (!s_cur_ok || memcmp(s, &s_cur, offsetof(GSHwState, serial))) {
            flush();
            apply(s);
        }
        s_cur = *s;
        s_cur_ok = 1;
    }
    hle_on();
    hle_uniforms(s_hu, (b->kind & VU_HLE_TEXGEN) != 0);
    /* the chain draws a strip's triangle i where (-1)^i times its area in
     * clip x/w, y/w is not negative: the odd ones' vertices are swapped
     * below (sw), and the GPU drops the clockwise ones -- as it sees them
     * after the viewport's scale, which may mirror */
    const int sw = (b->kind & VU_HLE_CULL) != 0;
    /* (CULL_FRONTFACE, VU_HLE_CULLF: the other face) */
    const uint32_t mir = (b->par->vscale[0] ^ b->par->vscale[1]) >> 31 ^ ((b->kind & VU_HLE_CULLF) != 0);
    set_cull(!sw ? GPU_CULL_NONE : mir ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW);
    /* ~27 MB a second in Area 1: qcpy, not newlib's memcpy (0.38 ticks a
     * byte against ~0.85; both word aligned) */
    if (pl < 0)
        qcpy(s_harena + s_hused, vu_hle_vtx(b) + lo, (size_t)nu * sizeof(VuHleVtx));
    else
        s_kick_verts += nu;
    if (!cut) {
        u16 *ix = s_idx + s_iused;
        int a = pl < 0 ? s_hused : pl;
        for (uint32_t t = 0; t < b->ns; t++) {
            int nl = (int)(tg[4 * t] & 0x7fffu);
            for (int i = 0; i + 2 < nl; i++) {
                int o = i & sw;
                ix[0] = (u16)(a + i);
                ix[1] = (u16)(a + i + 1 + o);
                ix[2] = (u16)(a + i + 2 - o);
                ix += 3;
            }
            a += nl;
        }
        if (pl < 0)
            s_hused += nv;
        s_iused += ni;
    } else {
        const VuHleVtx *v = vu_hle_vtx(b);
        u16 *ix = s_idx + s_iused;
        const uint8_t *c = s_hcode;
        int base = pl < 0 ? s_hused - lo : pl, nn = pl < 0 ? s_hused + nu : s_hused, a = 0, w = 0;
        for (uint32_t t = 0; t < b->ns; t++) {
            int nl = (int)(tg[4 * t] & 0x7fffu);
            for (int i = a; i + 2 < a + nl; i++) {
                int o = (i - a) & sw;
                if (c[i] & c[i + 1] & c[i + 2])
                    continue;
                if (c[i] | c[i + 1] | c[i + 2]) {
                    w += hle_clip_tri(v, i, i + 1 + o, i + 2 - o, base, &nn, ix + w);
                } else {
                    ix[w] = (u16)(base + i);
                    ix[w + 1] = (u16)(base + i + 1 + o);
                    ix[w + 2] = (u16)(base + i + 2 - o);
                    w += 3;
                }
            }
            a += nl;
        }
        s_hle_tdrop += (u32)dropped;
        s_hused = nn;
        s_iused += w;
        ni = w;
    }
    s_hle_batches++;
    s_hle_verts += (u64)nv;
    gs_hw_hle_done((uint32_t)(ni / 3));
    gs_cat_leave(pc);
    return 1;
no:
    s_hle_fallback++;
    return 0;
}

/* the mipmap levels of an RGBA8 texture from its level 0: each texel the
 * mean of the four below it (rounded, per byte), in the tiled layout */
static void mip_fill(C3D_Tex *t)
{
    int w = t->width, h = t->height;
    const u32 *src = C3D_Tex2DGetImagePtr(t, 0, NULL);
    for (int lv = 1; lv <= t->maxLevel; lv++) {
        u32 *dst = C3D_Tex2DGetImagePtr(t, lv, NULL);
        int w2 = w >> 1, h2 = h >> 1;
        gs_pica_mip_fill(src, w, h, dst);
        src = dst;
        w = w2;
        h = h2;
    }
}

/* a w x h RGBA8 picture as a PICA texture; above cap (0: none) in either
 * direction it is box-filtered down by powers of two (alpha-weighted, so
 * transparent texels add no colour), and transparent texels take their
 * neighbours' colour: gs/gs_hw_pica.c, shared with the PC's gshw_replay
 * --pica. The front end's UVs are normalised (s = u / TW), so the smaller
 * texture is transparent. With mip (and s_mip, both sides at least
 * MIP_MIN, linear memory to spare) it gets mipmap levels down to 8x8:
 * at 320x240 the 3D scenes' textures are minified a lot (Select Area on
 * the PC replay: ~19 texels a pixel over the textured area), and
 * without mipmaps every pixel's texels come from a different part of the
 * texture in FCRAM (run 10: the GPU took 43-65 ms a frame there).
 * With ix the picture is pal[ix[]], of n colours. */
static void *tex_create(const uint32_t *rgba, const uint8_t *ix, const uint32_t *pal, int n,
                        int w, int h, int cap, int mip)
{
    int pw, ph;
    gs_pica_tex_size(w, h, cap, &pw, &ph);
    PTex *x = calloc(1, sizeof *x);
    if (!x)
        return NULL;
    mip = mip && s_mip && pw >= MIP_MIN && ph >= MIP_MIN;
    if (mip && linearSpaceFree() <= MIP_RESERVE + (u32)pw * ph * 6) {
        mip = 0;
        s_mip_short++;
    }
    if (mip && C3D_TexInitMipmap(&x->tex, (u16)pw, (u16)ph, GPU_RGBA8)) {
        s_mip_texs++;
    } else if (!C3D_TexInit(&x->tex, (u16)pw, (u16)ph, GPU_RGBA8)) {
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
    if (!(ix ? gs_pica_tex_fill_pal(ix, pal, n, w, h, cap, x->tex.data)
             : gs_pica_tex_fill(rgba, w, h, cap, x->tex.data))) {
        C3D_TexDelete(&x->tex);
        free(x);
        return NULL;
    }
    u32 size = (u32)pw * ph * 4;
    if (x->tex.maxLevel > 0) {
        gs_cat_where = "mipmaps";
        mip_fill(&x->tex);
        C3D_Tex2DGetImagePtr(&x->tex, -1, &size);
        /* the nearest level (no blend between two levels), no LOD bias;
         * level 0 only until a 3D draw uses it (flush) */
        C3D_TexSetFilterMipmap(&x->tex, GPU_NEAREST);
        x->levels = (u8)x->tex.maxLevel;
        x->tex.maxLevel = 0;
    }
    dcache_flush(x->tex.data, size);
    return x;
}

/* the linear memory a w x h texture takes here (gs_hw's budget):
 * capped at texmax, with mipmap levels (a third more) when it may get
 * them */
static uint32_t be_tex_bytes(int w, int h)
{
    int pw, ph;
    gs_pica_tex_size(w, h, s_texmax, &pw, &ph);
    uint32_t b = (uint32_t)pw * (uint32_t)ph * 4u;
    if (s_mip && pw >= MIP_MIN && ph >= MIP_MIN)
        b += b / 3u;
    return b;
}

static void *be_tex_create(const uint32_t *rgba, int w, int h)
{
    return tex_create(rgba, NULL, NULL, 0, w, h, s_texmax, 1);
}

static void *be_tex_create_pal(const uint8_t *ix, const uint32_t *pal, int n, int w, int h)
{
    return tex_create(NULL, ix, pal, n, w, h, s_texmax, 1);
}

static void be_tex_free(void *p)
{
    PTex *x = p;
    for (int k = 0; k < 4 && s_bot_l[k]; k++)
        for (int i = 0; i < s_bot_l[k]->ne; i++)
            if (s_bot_l[k]->e[i].s.tex == p)
                s_bot_l[k]->e[i].n = 0;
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
    PTex *x2 = tex_create(buf, NULL, NULL, 0, pw, ph, 0, 0);   /* exact: target contents */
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

/* a target's top left w x h GS pixels as a texture of that size, for the
 * scenes that draw a picture over the next one: the GPU draws the target
 * into a texture of its own (it cannot read the target it draws to). The
 * texture is about the target's scale, so the front end's UVs (over the
 * w x h texels) hold; its alpha is the GS's, half the target's. */
typedef struct PCopy { PTex x; C3D_RenderTarget *rt; int pw, ph; } PCopy;
#define MAX_COPY 2
static PCopy *s_copy[MAX_COPY];

static int is_copy(const void *tex)
{
    for (int i = 0; i < MAX_COPY && s_copy[i]; i++)
        if (tex == (const void *)&s_copy[i]->x)
            return 1;
    return 0;
}

static void *be_target_tex(void *p, int w, int h)
{
    PTarget *t = p;
    int pw = t->sx <= 0.75f ? w / 2 : w, ph = t->sy <= 0.75f ? h / 2 : h, i;
    if (pw < 8) pw = 8;
    if (ph < 8) ph = 8;
    if (pw > 1024 || ph > 1024)
        return NULL;
    for (i = 0; i < MAX_COPY && s_copy[i]; i++)
        if (s_copy[i]->pw == pw && s_copy[i]->ph == ph)
            break;
    if (i == MAX_COPY)
        return NULL;
    PCopy *c = s_copy[i];
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!c)
            return NULL;
        if (!C3D_TexInitVRAM(&c->x.tex, (u16)pw, (u16)ph, GPU_RGBA8)) {
            free(c);
            return NULL;
        }
        c->rt = C3D_RenderTargetCreateFromTex(&c->x.tex, GPU_TEXFACE_2D, 0, -1);
        if (!c->rt) {
            C3D_TexDelete(&c->x.tex);
            free(c);
            return NULL;
        }
        c->pw = pw;
        c->ph = ph;
        s_copy[i] = c;
        printf("gspica: a %dx%d copy for drawing targets (VRAM %lu KB free)\n", pw, ph,
               (unsigned long)(vramSpaceFree() >> 10));
    }
    frame_begin();
    hle_off();
    need(6, 6);
    flush();
    C3D_FrameDrawOn(c->rt);
    s_cur_t = NULL;
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    replace_combiner(1);
    C3D_TexEnv *e = C3D_GetTexEnv(0);
    C3D_TexEnvSrc(e, C3D_Alpha, GPU_TEXTURE0, GPU_CONSTANT, 0);
    C3D_TexEnvFunc(e, C3D_Alpha, GPU_MODULATE);
    C3D_TexEnvColor(e, 0x80ffffffu);
    C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexBind(0, &t->tex);
    quad_pv(s_vbase + s_used, 0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 0.0f,
            (float)w * t->sx / (float)s_rt_w, (float)h * t->sy / (float)s_rt_h,
            (float)pw, (float)ph);
    draw_arrays(6);
    s_cur_ok = s_app_ok = 0;
    return &c->x;
}

/* ---- the bottom screen drawn ---- */

static void bot_tri(const GSHwState *s, const PV *v, int n)
{
    s_cur_ok = 0;
    prep(s, n, n);
    memcpy(s_vbase + s_used, v, (size_t)n * sizeof *v);
    for (int i = 0; i < n; i++)
        s_idx[s_iused + i] = (u16)(s_used + i);
    s_used += n;
    s_iused += n;
    flush();
}

static PV bot_pv(float x, float y, uint32_t rgba)
{
    PV o;
    memset(&o, 0, sizeof o);
    o.x = 1.0f - y / 120.0f;
    o.y = 1.0f - x / 160.0f;
    o.z = -0.5f;
    o.w = 1.0f;
    o.r = (u8)rgba; o.g = (u8)(rgba >> 8); o.b = (u8)(rgba >> 16); o.a = (u8)(rgba >> 24);
    o.f = 255;
    return o;
}

static int bot_quad(PV *o, float x0, float y0, float x1, float y1, uint32_t c)
{
    o[0] = o[3] = bot_pv(x0, y0, c);
    o[1] = bot_pv(x1, y0, c);
    o[2] = o[4] = bot_pv(x1, y1, c);
    o[5] = bot_pv(x0, y1, c);
    return 6;
}

static int bot_shape(PV *o, const GSPicaShape *s)
{
    static const float cs[9][2] = { { 1, 0 }, { .7071f, .7071f }, { 0, 1 }, { -.7071f, .7071f },
        { -1, 0 }, { -.7071f, -.7071f }, { 0, -1 }, { .7071f, -.7071f }, { 1, 0 } };
    const float x0 = s->x - s->rx, x1 = s->x + s->rx, y0 = s->y - s->ry, y1 = s->y + s->ry;
    int n = 0;
    switch (s->kind) {
    case GSPICA_DISC:
    case GSPICA_DIAMOND:
        for (int i = 0, d = s->kind == GSPICA_DISC ? 1 : 2; i < 8; i += d) {
            o[n++] = bot_pv(s->x, s->y, s->rgba);
            o[n++] = bot_pv(s->x + cs[i][0] * s->rx, s->y + cs[i][1] * s->ry, s->rgba);
            o[n++] = bot_pv(s->x + cs[i + d][0] * s->rx, s->y + cs[i + d][1] * s->ry, s->rgba);
        }
        return n;
    case GSPICA_FRAME:
        n += bot_quad(o + n, x0, y0, x1, y0 + 2.0f, s->rgba);
        n += bot_quad(o + n, x0, y1 - 2.0f, x1, y1, s->rgba);
        n += bot_quad(o + n, x0, y0, x0 + 2.0f, y1, s->rgba);
        return n + bot_quad(o + n, x1 - 2.0f, y0, x1, y1, s->rgba);
    }
    return bot_quad(o, x0, y0, x1, y1, s->rgba);
}

static volatile int s_bot_panel;

static void bot_draw(PTarget *from)
{
    static PV v[(GSPICA_SHAPES + 1) * 24];
    const BotList *l = from ? from->bot : NULL;
    const int up = l && l->ne && !s_bot_now.hide;
    s_bot_panel = l && l->ne;
    if (from)
        from->bot_shown = 1;
    if (!up && !s_bot_up && !s_bot_dirty)
        return;
    s_bot_up = up;
    s_bot_dirty = 0;
    const u32 serial = s_pv_serial;
    /* the picture */
    frame_begin();
    need(6, 6);
    flush();
    bind_target(&s_bot_t, NULL);
    s_cur_ok = s_app_ok = 0;
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
    replace_combiner(1);
    C3D_TexBind(0, &s_bot_tex[s_bot_now.image & 1]);
    PV *o = s_vbase + s_used;
    bot_quad(o, 0.0f, 0.0f, 320.0f, 240.0f, 0xffffffffu);
    o[1].s = o[2].s = o[4].s = 320.0f / 512.0f;
    o[2].t = o[4].t = o[5].t = 240.0f / 256.0f;
    draw_arrays(6);
    /* the shapes, in order, one draw; under a panel the map is dimmed */
    GSHwState s;
    memset(&s, 0, sizeof s);
    s.target = &s_bot_t;
    s.color_mask = 15;
    s.ztest = s.atest = GSHW_ALWAYS;
    s.blend = 1;
    s.bop = GSHW_BOP_ADD;
    s.bsrc = GSHW_BF_SRC_ALPHA;
    s.bdst = GSHW_BF_INV_SRC_ALPHA;
    s.sc_x1 = s.sc_y1 = 2047;
    int n = 0;
    for (int i = 0; i < s_bot_now.n; i++)
        n += bot_shape(v + n, &s_bot_now.s[i]);
    if (up)
        n += bot_quad(v + n, 0.0f, 0.0f, 320.0f, 240.0f, 0x60000000u);
    if (n)
        bot_tri(&s, v, n);
    for (int i = 0; up && i < l->ne; i++)
        if (l->e[i].n)
            bot_tri(&l->e[i].s, l->v + l->e[i].first, l->e[i].n);
    s_cur_ok = s_app_ok = 0;
    s_pv_serial = serial - 1u;          /* prep's mapping is this target's */
}

void gs_pica_set_bottom(int on) { s_bot = on; }
int  gs_pica_has_bottom(void) { return s_bot; }
int  gs_pica_bottom_panel(void) { return s_bot_panel; }

void gs_pica_bottom_image(int k, const uint16_t *px)
{
    if (!s_bot)
        return;
    /* the GPU may still be reading the old one */
    frame_begin();
    frame_end();
    frame_begin();
    u16 *d = s_bot_tex[k & 1].data;
    for (int y = 0; y < 240; y++)
        for (int x = 0; x < 320; x++)
            d[tile_off(x, y, 512, 256)] = px[y * 320 + x];
    C3D_TexFlush(&s_bot_tex[k & 1]);
    s_bot_dirty = 1;
}

void gs_pica_bottom_set(const GSPicaBottom *b)
{
    s_bot_now = *b;
    s_bot_dirty = 1;
}

static void bot_init(void)
{
    if (!s_bot)
        return;
    s_bot = 0;
    s_bot_rt = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, -1);
    if (!s_bot_rt || !C3D_TexInit(&s_bot_tex[0], 512, 256, GPU_RGB565) ||
        !C3D_TexInit(&s_bot_tex[1], 512, 256, GPU_RGB565)) {
        printf("gspica: no memory for the bottom screen\n");
        return;
    }
    for (int k = 0; k < 2; k++) {
        memset(s_bot_tex[k].data, 0, s_bot_tex[k].size);
        C3D_TexFlush(&s_bot_tex[k]);
        C3D_TexSetFilter(&s_bot_tex[k], GPU_NEAREST, GPU_NEAREST);
    }
    /* the console's format and its one buffer stay */
    C3D_RenderTargetSetOutput(s_bot_rt, GFX_BOTTOM, GFX_LEFT,
        (DISPLAY_TRANSFER_FLAGS & ~GX_TRANSFER_OUT_FORMAT(7)) |
        GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565));
    s_bot_t.rt = s_bot_rt;
    s_bot_t.sx = s_bot_t.sy = 1.0f;
    s_bot = s_bot_dirty = 1;
}

/* the picture area on the top screen: 4:3, pillarboxed, or all of it */
#define PIC_X (s_wide ? 0.0f : 40.0f)
#define PIC_W (s_wide ? 400.0f : 320.0f)
#define PIC_H 240.0f

static void be_present(const GSHwCircuit *c, int n, uint32_t bg)
{
    frame_begin();
    if (s_bot)
        bot_draw(n ? c[0].target : NULL);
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
    if (s_q) {
        kick();
    } else {
        flush_arena();
        C3D_FrameSplit(GX_CMDLIST_FLUSH);
    }
    u32 clr = ((bg & 255) << 24) | (((bg >> 8) & 255) << 16) | (((bg >> 16) & 255) << 8) | 0xff;
    C3D_RenderTargetClear(s_top, C3D_CLEAR_ALL, clr, 0);
    C3D_FrameDrawOn(s_top);
    s_cur_t = NULL;
    s_cur_ok = s_app_ok = 0;
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    replace_combiner(1);
    if (s_wide && n) {
        const PTarget *t = c[0].target;
        const int sky = t->bars && t->over >= BACKDROP_3D;
        static int said = -1, logged;
        if (t->bars && !t->sky)         /* (the screen is turned) */
            C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 40, 240, 360);
        if (said != t->bars + sky && logged < 200) {
            logged++;
            said = t->bars + sky;
            printf("gspica: picture %llu: %s (%d batches over it)\n", (unsigned long long)s_frames,
                   sky ? "a sky, widened" : t->bars ? "a 4:3 backdrop" : "no backdrop", t->over);
        }
        s_sky = sky;
    }
    for (int i = 0; i < n; i++) {
        PTarget *t = c[i].target;
        t->shown = 1;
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
    frame_end();
    if (s_shot_pending == 1)
        s_shot_pending = 2;   /* written once the GPU is done (frame_begin) */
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
    size_t l = strlen(s_shot_path);
    if (!s_bot || l < 4 || l + 2 > sizeof s_shot_path)
        return;
    memcpy(s_shot_path + l - 4, "b.ppm", 6);
    f = fopen(s_shot_path, "wb");
    if (!f)
        return;
    fb = s_bot_rt->frameBuf.colorBuf;
    fprintf(f, "P6\n320 240\n255\n");
    for (int sy = 0; sy < 240; sy++) {
        for (int sx = 0; sx < 320; sx++) {
            u32 v = fb[tile_off(239 - sy, 319 - sx, 240, 320)];
            row[sx * 3] = (u8)(v >> 24);
            row[sx * 3 + 1] = (u8)(v >> 16);
            row[sx * 3 + 2] = (u8)(v >> 8);
        }
        fwrite(row, 1, 320 * 3, f);
    }
    fclose(f);
}

void gs_pica_shot(const char *path)
{
    snprintf(s_shot_path, sizeof s_shot_path, "%s", path);
    s_shot_pending = 1;
}


/* prof=2: the back end's time by callback (GSPicaStats.cb_ticks/cb_calls);
 * with a GS profiling clock (prof>=1) each callback is also timed by part
 * (gs_cat_enter, gs/gs.h): targets and the batch's state STATE, draw()
 * VERTEX, textures TEX, readbacks and uploads RB, the present PRESENT */
static int s_prof;
static u64 s_cb_ticks[GSPICA_NCB], s_cb_calls[GSPICA_NCB];
#define PROF_BEGIN(k, cat) int pc_ = gs_cat_enter(cat); u64 t0_ = s_prof ? svcGetSystemTick() : 0
#define PROF_END(k) do { if (s_prof) { s_cb_ticks[k] += svcGetSystemTick() - t0_; \
                                        s_cb_calls[k]++; } gs_cat_leave(pc_); } while (0)

static void *pf_target_create(uint32_t fbp, uint32_t fbw, int psm)
{ PROF_BEGIN(0, GS_CAT_STATE); gs_cat_where = "target create"; void *r = be_target_create(fbp, fbw, psm); PROF_END(0); return r; }
static void *pf_depth_create(uint32_t zbp, uint32_t fbw, int psm)
{ PROF_BEGIN(0, GS_CAT_STATE); gs_cat_where = "depth create"; void *r = be_depth_create(zbp, fbw, psm); PROF_END(0); return r; }
static void pf_draw(const GSHwState *st, const GSHwVertex *v, int n)
{ PROF_BEGIN(1, GS_CAT_VERTEX); be_draw(st, v, n); PROF_END(1); }
static void *pf_tex_create(const uint32_t *rgba, int w, int h)
{ PROF_BEGIN(2, GS_CAT_TEX); void *r = be_tex_create(rgba, w, h); PROF_END(2); return r; }
static void *pf_tex_create_pal(const uint8_t *ix, const uint32_t *pal, int n, int w, int h)
{ PROF_BEGIN(2, GS_CAT_TEX); void *r = be_tex_create_pal(ix, pal, n, w, h); PROF_END(2); return r; }
static void pf_tex_free(void *t)
{ PROF_BEGIN(2, GS_CAT_TEX); be_tex_free(t); PROF_END(2); }
static int pf_download(void *t, int x, int y, int w, int h, uint32_t *rgba)
{ PROF_BEGIN(3, GS_CAT_RB); int r = be_download(t, x, y, w, h, rgba); PROF_END(3); return r; }
static void pf_upload(void *t, int x, int y, int w, int h, const uint32_t *rgba)
{ PROF_BEGIN(4, GS_CAT_RB); be_upload(t, x, y, w, h, rgba); PROF_END(4); }
static void pf_present(const GSHwCircuit *c, int n, uint32_t bg)
{ PROF_BEGIN(5, GS_CAT_PRESENT); be_present(c, n, bg); PROF_END(5); }
static GSHwOutVertex *pf_batch(const GSHwState *st, int nv, int ni, uint16_t **idx,
                               uint32_t *base, GSHwXform *xf)
{ PROF_BEGIN(6, GS_CAT_STATE); GSHwOutVertex *r = be_batch(st, nv, ni, idx, base, xf); PROF_END(6); return r; }
static void pf_batch_done(int nv, int ni)
{ PROF_BEGIN(7, GS_CAT_OTHER); be_batch_done(nv, ni); PROF_END(7); }

static void *pf_target_tex(void *t, int w, int h)
{ PROF_BEGIN(2, GS_CAT_TEX); void *r = be_target_tex(t, w, h); PROF_END(2); return r; }

static const GSHwBackend s_be = {
    pf_target_create, pf_depth_create, pf_draw, pf_tex_create, pf_tex_free,
    pf_download, pf_upload, pf_present, pf_batch, pf_batch_done,
    pf_target_tex, pf_tex_create_pal,
};

void gs_pica_set_prof(int on)
{
    s_prof = on;
}

static void hw_log(const char *line)
{
    printf("%s\n", line);
}

void gs_pica_set_hle_band(int b)
{
    s_hle_band = b > 0 ? (float)b : 1.0f;
}

void gs_pica_set_hle_test(int t)
{
    s_hle_test = t;
    s_hle_clip = t != 3;
}

void gs_pica_set_mip(int on)
{
    s_mip = on;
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
    bot_init();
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
    s_vbase = s_arena;
    /* the VU1 chains' program, vertex format and arena (be_hle) */
    if (s_dvlb->numDVLE >= 2) {
        shaderProgramInit(&s_hprog);
        shaderProgramSetVsh(&s_hprog, &s_dvlb->DVLE[1]);
        s_hloc = shaderInstanceGetUniformLocation(s_hprog.vertexShader, "cm");
        if (s_dvlb->numDVLE >= 3) {
            shaderProgramInit(&s_mprog);
            shaderProgramSetVsh(&s_mprog, &s_dvlb->DVLE[2]);
            s_mprog_ok = shaderInstanceGetUniformLocation(s_mprog.vertexShader, "cm") ==
                         shaderInstanceGetUniformLocation(s_hprog.vertexShader, "cm");
        }
        AttrInfo_Init(&s_hattr);
        AttrInfo_AddLoader(&s_hattr, 0, GPU_FLOAT, 3);           /* position */
        if (s_hle_test == 6) {
            /* hletest=6: the position alone from the arena, the rest
             * fixed (hle_test_fixed) */
            AttrInfo_AddFixed(&s_hattr, 1);
            AttrInfo_AddFixed(&s_hattr, 2);
            AttrInfo_AddFixed(&s_hattr, 3);
        } else {
            AttrInfo_AddLoader(&s_hattr, 1, GPU_FLOAT, 3);           /* normal */
            AttrInfo_AddLoader(&s_hattr, 2, GPU_UNSIGNED_BYTE, 4);   /* colour */
            AttrInfo_AddLoader(&s_hattr, 3, GPU_FLOAT, 3);           /* S, T, R */
        }
        s_hgen = shaderInstanceGetUniformLocation(s_hprog.vertexShader, "texgen");
        s_lloc = shaderInstanceGetUniformLocation(s_hprog.vertexShader, "loc");
        for (int i = 0; i < (int)VU_HLE_MAXL; i++) {
            char nm[8];
            snprintf(nm, sizeof nm, "loc%d", i);
            s_lbool[i] = shaderInstanceGetUniformLocation(s_hprog.vertexShader, nm);
            if (s_lbool[i] < 0)
                s_lloc = -1;        /* such batches as packets */
        }
        /* hle_uniforms writes the vectors in a row from "cm" */
        if (shaderInstanceGetUniformLocation(s_hprog.vertexShader, "tg") != s_hloc + HLE_NU - 3)
            s_hloc = -1;
        s_harena = s_hloc >= 0 && s_hgen >= 0 ? (VuHleVtx *)linearAlloc(HARENA_BYTES) : NULL;
        if (s_harena) {
            BufInfo_Init(&s_hbuf);
            if (s_hle_test == 6)
                /* the position, then 28 bytes of padding (0xf: 16, 0xe: 12) */
                BufInfo_Add(&s_hbuf, s_harena, sizeof(VuHleVtx), 3, 0xef0);
            else
                BufInfo_Add(&s_hbuf, s_harena, sizeof(VuHleVtx), 4, 0x3210);
            gs_hw_hle_hook = be_hle;
        }
    }
    if (!s_harena)
        printf("gspica: no HLE program or arena: VU1 chains as packets\n");
    /* the vertex and index buffers are addressed as 28-bit offsets from
     * 0x18000000 (BufInfo_Init's base): above 0x27ffffff they wrap */
    printf("gspica: buffers at physical %08lx (arena) %08lx (indices) %08lx (HLE arena)\n",
           (unsigned long)osConvertVirtToPhys(s_arena), (unsigned long)osConvertVirtToPhys(s_idx),
           s_harena ? (unsigned long)osConvertVirtToPhys(s_harena) : 0ul);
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
    /* the GX queue for the kicks: citro3d's context starts with it, and
     * C3D_Init ran it with its completion callback set */
    s_q = (gxCmdQueue_s *)(void *)__C3D_Context;
    if (s_q->entries && s_q->maxEntries >= 16 && s_q->maxEntries <= 1024 && s_q->callback) {
        s_q_done = s_q->callback;
        s_q->callback = q_done;
    } else {
        printf("gspica: citro3d's GX queue not found; frames go to the GPU whole\n");
        s_q = NULL;
    }
    gs_hw_set_log(hw_log);
    /* the Free Battle loading screen streams ~20 MB (decoded) of textures
     * through VRAM each frame: 26 MB keeps them all (gs_hw.c finds them
     * again by content). Not more: at 26 MB (run 31) the linear memory
     * left fell under MIP_RESERVE and most textures came without mipmaps,
     * grainy, and the GPU's time a frame went 16 -> 41 ms */
    /* the budget in the linear memory the textures take (be_tex_bytes;
     * it counted the GS's RGBA8 size before, up to 4x the stored size at
     * texmax 256: the card selection re-created ~60 textures a frame,
     * run 19); tex_create failing drops more */
    gs_hw_set_tex_budget(20u << 20);
    gs_hw_tex_bytes = be_tex_bytes;
    gs_hw_set_backend(&s_be);
    printf("gspica: GS on the GPU (res %s: targets %dx%d, texmax %d, mipmaps %s, arena %d KB, "
           "texture budget 20 MB), linear %u KB free, VRAM %u KB free\n",
           res_full ? "full" : "native", s_rt_w, s_rt_h, texmax, s_mip ? "on" : "off", (NSEG * ARENA_BYTES) >> 10,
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
    s->kicks = s_kicks;
    s->mip_texs = s_mip_texs;
    s->mip_short = s_mip_short;
    s->mip_draws_2d = s_mip_draws[0];
    s->mip_draws_3d = s_mip_draws[1];
    s->gpu_draw_us = s_gpu_draw_us;
    s->gpu_cpu_us = s_gpu_cpu_us;
    s->gpu_timed = s_gpu_timed;
    s->gpu_draw_max_us = s_gpu_draw_max_us;
    s->clip_tris = s_clip.clipped;
    s->clip_dropped = s_clip.dropped;
    s->clip_overflow = s_clip.overflow;
    s->hle_batches = s_hle_batches;
    s->hle_verts = s_hle_verts;
    s->hle_fallback = s_hle_fallback;
    s->hle_outside = s_hle_outside;
    s->hle_culled = s_hle_culled;
    s->hle_tclip = s_hle_tclip;
    s->hle_tdrop = s_hle_tdrop;
    s->hle_unif = s_hle_unif;
    s->pool_models = s_pmodels;
    s->pool_verts = (uint32_t)(s_pused > HMAX_V ? s_pused - HMAX_V : 0);
    s->pool_resets = s_presets;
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
