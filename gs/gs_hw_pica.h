/* gs_hw_pica.h -- the CPU side of a PICA200 texture: an RGBA8 picture
 * from gs_hw.c's tex_create made into the texels the 3DS back end
 * (platform/3ds-ygo/gs_pica.c) hands the GPU. Portable C99, so the PC
 * tools (gs/tools/gshw_replay --pica) run and check the same code. */
#ifndef GS_HW_PICA_H
#define GS_HW_PICA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The stored size of a w x h picture (powers of two) with the size cap
 * (0: none): above cap in either direction it is box-filtered down by
 * powers of two; below 8 each texel is repeated up to 8. */
void gs_pica_tex_size(int w, int h, int cap, int *pw, int *ph);

/* Fills dst (pw x ph words from gs_pica_tex_size, the PICA's 8x8 Morton
 * tiles, rows bottom-up, RGBA8 as 0xRRGGBBAA) from rgba (w x h,
 * 0xAABBGGRR, GS alpha): box-filtered down to the cap, alpha-weighted
 * (transparent texels add no colour); fully transparent texels take the
 * average colour of their non-transparent 8-neighbours (alpha kept).
 * Returns 0 when out of memory (dst untouched). */
int gs_pica_tex_fill(const uint32_t *rgba, int w, int h, int cap, uint32_t *dst);

#ifdef __cplusplus
}
#endif
#endif
