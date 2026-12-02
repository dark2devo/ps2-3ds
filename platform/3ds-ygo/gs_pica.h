/* gs_pica.h -- the GS's PICA200 back end (gs_pica.c) for game3ds.c. */
#ifndef GS_PICA_H
#define GS_PICA_H

#include <stdint.h>

/* citro3d, the top-screen target, the shader; installs the back end in
 * gs/gs_hw.c. 0 on failure (the software GS stays). */
int gs_pica_init(void);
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
    uint64_t cb_ticks[GSPICA_NCB], cb_calls[GSPICA_NCB];
    /* citro3d's per-frame timers, in microseconds, summed over frames:
     * GPU drawing time (C3D_GetDrawingTime) and the CPU time between
     * C3D_FrameBegin and C3D_FrameEnd (C3D_GetProcessingTime) */
    uint64_t gpu_draw_us, gpu_cpu_us, gpu_timed;
    uint32_t gpu_draw_max_us;   /* the slowest frame since the last
                                   gs_pica_stats_reset_max() */
} GSPicaStats;
void gs_pica_stats_reset_max(void);
void gs_pica_set_prof(int on);
void gs_pica_stats(GSPicaStats *s);
void gs_pica_exit(void);

#endif
