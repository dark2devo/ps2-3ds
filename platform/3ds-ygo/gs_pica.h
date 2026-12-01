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

typedef struct GSPicaStats {
    uint64_t wait_ticks;   /* waiting for the GPU at frame begins */
    uint64_t frames, draws;
} GSPicaStats;
void gs_pica_stats(GSPicaStats *s);
void gs_pica_exit(void);

#endif
