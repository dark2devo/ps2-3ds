/* gs_hw_pica.h -- the CPU side of a PICA200 texture: an RGBA8 picture
 * from gs_hw.c's tex_create made into the texels the 3DS back end
 * (platform/3ds-ygo/gs_pica.c) hands the GPU. Portable C99, so the PC
 * tools (gs/tools/gshw_replay --pica) run and check the same code. */
#ifndef GS_HW_PICA_H
#define GS_HW_PICA_H

#include <stdint.h>

#include "gs_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The stored size of a w x h picture (powers of two) with the size cap
 * (0: none): above cap in either direction it is box-filtered to half,
 * once (1024 stays 512 with cap 256); below 8 each texel is repeated up to 8. */
void gs_pica_tex_size(int w, int h, int cap, int *pw, int *ph);

/* Fills dst (pw x ph words from gs_pica_tex_size, the PICA's 8x8 Morton
 * tiles, rows bottom-up, RGBA8 as 0xRRGGBBAA) from rgba (w x h,
 * 0xAABBGGRR, GS alpha): box-filtered down to the cap, alpha-weighted
 * (transparent texels add no colour); fully transparent texels take the
 * average colour of their non-transparent 8-neighbours (alpha kept).
 * Returns 0 when out of memory (dst untouched). */
int gs_pica_tex_fill(const uint32_t *rgba, int w, int h, int cap, uint32_t *dst);

/* gs_pica_tex_fill of the picture pal[ix[]] (a T8 or T4 texture's indices
 * and its n = 256 or 16 colours): the same words, without the picture. */
int gs_pica_tex_fill_pal(const uint8_t *ix, const uint32_t *pal, int n, int w, int h, int cap,
                         uint32_t *dst);

/* The next mipmap level of a tiled w x h RGBA8 picture (both multiples of
 * 16): each texel the mean of its four, rounded, per byte. */
void gs_pica_mip_fill(const uint32_t *src, int w, int h, uint32_t *dst);

/* Clipping to the render target. The PICA clips only against w and z:
 * x/y are taken to the rasteriser's fixed point as they come, and a
 * vertex far outside the target (the GS's 4096x4096 primitive space, at
 * the target's scale) can come out wrapped -- a large wrong triangle
 * (docs/ygo/gs.md, "Clipping"). So the triangles idx[0..ni) (index k is
 * vertex v[k - base], clip coordinates as the GPU gets them) with a vertex
 * outside |x| <= w, |y| <= w are clipped to that box on the CPU: new
 * vertices (every attribute interpolated in clip space, so the PICA's
 * perspective-correct interpolation sees the same values along the cut)
 * are appended at v[*nv .. max_v), and the indices are rewritten in their
 * order (draw order is kept) into idx, up to max_i; triangles wholly
 * outside are dropped. tmp holds ni indices. A triangle that does not fit
 * is left as it was (counted in st->overflow). Returns the new index
 * count. */
typedef struct GSPicaClipStats {
    uint32_t clipped, dropped, added_tris, overflow;
} GSPicaClipStats;
int gs_pica_clip(GSHwOutVertex *v, uint32_t base, int *nv, int max_v, uint16_t *idx, int ni,
                 int max_i, uint16_t *tmp, GSPicaClipStats *st);

/* Whether a textured draw may sample a mipmapped texture's smaller levels
 * (1) or must sample level 0 only, as the GS does (0). The triangles
 * idx[0..ni) of v (index k is v[k - base], as the GPU gets them) are a
 * 3D draw when their w (1/Q) is not the same at every vertex: a
 * perspective projection. Screen-space drawing -- the menus, text,
 * cards, sprites, the 2D pictures, UV (FST=1) or a constant Q -- has
 * one w, and would only lose sharpness with mipmaps. */
int gs_pica_mip_draw(const GSHwState *s, const GSHwOutVertex *v, uint32_t base,
                     const uint16_t *idx, int ni);

#ifdef __cplusplus
}
#endif
#endif
