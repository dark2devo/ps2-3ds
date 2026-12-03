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

/* Diagnostics (docs/ygo/3ds.md, "Tap dump"). Before gs_pica_init: ring
 * (keep the last 16 presented pictures, 3 MB of linear memory) and
 * bigtri_pct (log triangles over that % of their scissor area; 0 off).
 * gs_pica_set_vsync: the vsync the next present shows (names the ring's
 * pictures). gs_pica_mark: on a bottom-screen tap, as GS work: writes the
 * ring to sdmc:/ygocmc_mark<mark>_f<NN>_v<vsync>.ppm (320x240, oldest
 * first) and re-arms the big-triangle log. */
void gs_pica_set_diag(int ring, int bigtri_pct);
void gs_pica_set_vsync(uint32_t vsync);
void gs_pica_mark(unsigned mark);

/* the back end's callbacks, timed with gs_pica_set_prof(1): 0 targets,
 * 1 draw, 2 textures (create, free), 3 download, 4 upload, 5 present,
 * 6 batch (state, arena), 7 batch_done (indices, draw call) */
#define GSPICA_NCB 8
typedef struct GSPicaStats {
    uint64_t wait_ticks;   /* waiting for the GPU at frame begins */
    uint64_t frames, draws;
    uint64_t splits;       /* frames ended early: arena or command buffer full */
    uint64_t cb_ticks[GSPICA_NCB], cb_calls[GSPICA_NCB];
    /* citro3d's per-frame timers, in microseconds, summed over frames:
     * GPU drawing time (C3D_GetDrawingTime) and the CPU time between
     * C3D_FrameBegin and C3D_FrameEnd (C3D_GetProcessingTime) */
    uint64_t gpu_draw_us, gpu_cpu_us, gpu_timed;
    uint32_t gpu_draw_max_us;   /* the slowest frame since the last
                                   gs_pica_stats_reset_max() */
    /* triangles clipped to the target on the CPU, dropped (wholly
     * outside), left unclipped for want of arena room */
    uint64_t clip_tris, clip_dropped, clip_overflow;
} GSPicaStats;
void gs_pica_stats_reset_max(void);
void gs_pica_set_prof(int on);
void gs_pica_stats(GSPicaStats *s);
void gs_pica_exit(void);

#endif
