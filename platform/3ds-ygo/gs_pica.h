/* gs_pica.h -- the GS's PICA200 back end (gs_pica.c) for game3ds.c. */
#ifndef GS_PICA_H
#define GS_PICA_H

#include <stdint.h>

/* citro3d, the top-screen target, the shader; installs the back end in
 * gs/gs_hw.c. res_full: 512x512 render targets (the GS frame at 0.8 x 1)
 * instead of 512x256 (0.5 x 240/448, the picture area's own pixels);
 * texmax: textures larger than this (0: no limit) are box-filtered down.
 * 0 on failure (the software GS stays). */
int gs_pica_init(int res_full, int texmax);
/* composes the displayed picture onto the top screen (no CPU readback) */
void gs_pica_present(void);
/* writes the next presented picture to path (PPM, 400x240) */
void gs_pica_shot(const char *path);

/* the back end's callbacks, timed with gs_pica_set_prof(1): 0 targets,
 * 1 draw, 2 textures (create, free), 3 download, 4 upload, 5 present,
 * 6 batch (state, arena), 7 batch_done (indices, draw call) */
#define GSPICA_NCB 8
typedef struct GSPicaStats {
    uint64_t wait_ticks;   /* waiting for the GPU at frame begins */
    uint64_t frames, draws;
    uint64_t splits;       /* frames ended early: arena or command buffer full */
    uint64_t kicks;        /* pieces of frames given to the GPU before their end */
    uint64_t mip_texs;     /* textures made with mipmap levels */
    uint64_t mip_short;    /* made without, linear memory short */
    uint64_t mip_draws_2d, mip_draws_3d;  /* draws with one: level 0 only (2D), all levels (3D) */
    uint64_t cb_ticks[GSPICA_NCB], cb_calls[GSPICA_NCB];
    /* per-frame timers, in microseconds, summed over frames: the GPU's
     * busy time (its GX queue not empty; citro3d's C3D_GetDrawingTime if
     * the queue was not found) and the CPU time between C3D_FrameBegin
     * and C3D_FrameEnd (C3D_GetProcessingTime) */
    uint64_t gpu_draw_us, gpu_cpu_us, gpu_timed;
    uint32_t gpu_draw_max_us;   /* the slowest frame since the last
                                   gs_pica_stats_reset_max() */
    /* triangles clipped to the target on the CPU, dropped (wholly
     * outside), left unclipped for want of arena room */
    uint64_t clip_tris, clip_dropped, clip_overflow;
    /* VU1 chain batches drawn by the HLE program, their vertices, those
     * handed back (drawn as packets), uniform uploads */
    uint64_t hle_batches, hle_verts, hle_fallback, hle_unif;
    uint32_t pool_models, pool_verts, pool_resets;   /* kept models' vertices (be_hle) */
    uint64_t hle_outside;          /* batches leaving the target */
    uint64_t hle_culled;           /* of which nothing was inside */
    uint64_t hle_tclip, hle_tdrop; /* their triangles clipped, dropped */
} GSPicaStats;
void gs_pica_stats_reset_max(void);
/* mipmaps for the game's textures of 32x32 and up (default on; before
 * gs_pica_init) */
void gs_pica_set_mip(int on);
void gs_pica_set_pool(int on);      /* kept models drawn from the GPU's copy */
void gs_pica_set_wide(int on);      /* the whole top screen, before any target */
/* the bottom screen (bottom3ds.c): before gs_pica_init; what it shows, on
 * the GS thread: picture k (0, 1; 320x240 RGB565) and shapes over it, x
 * and y their middle, rx and ry their half sizes, rgba as the GS's (0x80
 * alpha = opaque) */
#define GSPICA_SHAPES 72
enum { GSPICA_DISC, GSPICA_DIAMOND, GSPICA_FRAME, GSPICA_RECT };
typedef struct GSPicaShape { int kind; float x, y, rx, ry; uint32_t rgba; } GSPicaShape;
typedef struct GSPicaBottom { int image, n; GSPicaShape s[GSPICA_SHAPES]; } GSPicaBottom;

/* how many times a sky (Select Area's) has come up: no battle is on then */
unsigned gs_pica_skies(void);
void gs_pica_set_bottom(int on);
int  gs_pica_has_bottom(void);      /* after gs_pica_init: there was room */
void gs_pica_bottom_image(int k, const uint16_t *px);
void gs_pica_bottom_set(const GSPicaBottom *b);
void gs_pica_set_kick(int draws);   /* a piece of the frame to the GPU every N draws */
/* hardware tests of the VU HLE path: 1 its draws left out, 2 texgen off,
 * 3 no clipping to the target, 4 batches leaving the target as packets */
void gs_pica_set_hle_test(int t);
/* hle_inside's band: n times the render target around its centre */
void gs_pica_set_hle_band(int b);
void gs_pica_set_prof(int on);
void gs_pica_stats(GSPicaStats *s);
void gs_pica_exit(void);

#endif
