/*
 * hle.h -- the native replacements of recompiled functions (hle_funcs.txt)
 * and the recompiled originals they may call.
 */
#ifndef PS2RT_HLE_H
#define PS2RT_HLE_H
#include "ee_ctx.h"

void hle_002854a8(EECtx *ctx);
void hle_00284dd8(EECtx *ctx);
void hle_00285be8(EECtx *ctx);
void hle_00285db8(EECtx *ctx);
void hle_00285fa8(EECtx *ctx);
void hle_0028b008(EECtx *ctx);
void hle_0028afd0(EECtx *ctx);
void hle_00286e00(EECtx *ctx);
void hle_00287088(EECtx *ctx);
void hle_00287440(EECtx *ctx);
void hle_002876a0(EECtx *ctx);
void hle_00287208(EECtx *ctx);
void hle_00287960(EECtx *ctx);
void hle_0028c860(EECtx *ctx);
void hle_002b6c80(EECtx *ctx);
void hle_0028bb18(EECtx *ctx);
void hle_003bb040(EECtx *ctx);
void hle_001d9b90(EECtx *ctx);
void orig_001d9b90(EECtx *ctx);
/* those for C (hle_vu0.c): d = b x a; a box's answer (00212ec0) */
void rt_mul_matrix(EECtx *ctx, uint32_t d, uint32_t a, uint32_t b);
uint32_t rt_box_view(EECtx *ctx, uint32_t m, uint32_t lo, uint32_t hi);
void hle_00212ec0(EECtx *ctx);
void orig_00212ec0(EECtx *ctx);
void hle_001d9a20(EECtx *ctx);
void orig_001d9a20(EECtx *ctx);
void hle_001d9f90(EECtx *ctx);
void orig_001d9f90(EECtx *ctx);
void hle_001dbe00(EECtx *ctx);
void orig_001dbe00(EECtx *ctx);
void hle_001db8c0(EECtx *ctx);
void orig_001db8c0(EECtx *ctx);
void hle_002a5f60(EECtx *ctx);
void orig_002a5f60(EECtx *ctx);
void hle_002a6300(EECtx *ctx);
void orig_002a6300(EECtx *ctx);
void hle_002a64e8(EECtx *ctx);
void orig_002a64e8(EECtx *ctx);
void hle_0029ba08(EECtx *ctx);
void orig_0029ba08(EECtx *ctx);
void hle_0029bbbc(EECtx *ctx);
void orig_0029bbbc(EECtx *ctx);
void hle_0029ec1c(EECtx *ctx);
void orig_0029ec1c(EECtx *ctx);
void hle_0029bab8(EECtx *ctx);
void orig_0029bab8(EECtx *ctx);
void hle_002a46a8(EECtx *ctx);
void orig_002a46a8(EECtx *ctx);
void hle_002a4d40(EECtx *ctx);
void orig_002a4d40(EECtx *ctx);
void hle_002a53d0(EECtx *ctx);
void orig_002a53d0(EECtx *ctx);
void hle_002a5950(EECtx *ctx);
void orig_002a5950(EECtx *ctx);
void hle_0024d6b0(EECtx *ctx);
void orig_0024d6b0(EECtx *ctx);
void hle_0024db90(EECtx *ctx);
void orig_0024db90(EECtx *ctx);
/* hle_draw.c */
void hle_001ba820(EECtx *ctx);
void hle_002002c0(EECtx *ctx);
void hle_002515f0(EECtx *ctx);
void hle_0025f2c0(EECtx *ctx);
void hle_0025c070(EECtx *ctx);
void orig_0025c070(EECtx *ctx);
void hle_0025c270(EECtx *ctx);
void orig_0025c270(EECtx *ctx);
void hle_00240a10(EECtx *ctx);
void orig_00240a10(EECtx *ctx);
void orig_002515f0(EECtx *ctx);
void hle_002b3060(EECtx *ctx);
void orig_002b3060(EECtx *ctx);
void hle_0031c6e0(EECtx *ctx);
void orig_0031c6e0(EECtx *ctx);
void hle_00352c20(EECtx *ctx);
void orig_00352c20(EECtx *ctx);
void hle_00353810(EECtx *ctx);
void orig_00353810(EECtx *ctx);
void hle_002c81e0(EECtx *ctx);
void orig_002c81e0(EECtx *ctx);
/* hle_anim.c */
void hle_0023c4b0(EECtx *ctx);
void hle_0023c820(EECtx *ctx);
void hle_0023cbf0(EECtx *ctx);
void hle_0023d600(EECtx *ctx);
void orig_0023c820(EECtx *ctx);
void orig_0023cbf0(EECtx *ctx);
void orig_0023d600(EECtx *ctx);
void hle_0022d8e0(EECtx *ctx);
void orig_0022d8e0(EECtx *ctx);
/* hle_skin.c */
void hle_0023f780(EECtx *ctx);
void hle_0023fc10(EECtx *ctx);
void orig_0023f780(EECtx *ctx);
void orig_0023fc10(EECtx *ctx);
/* hooks.c */
void hle_0028b9a0(EECtx *ctx);
void hle_0028b9e8(EECtx *ctx);
/* hle_scene.c */
void hle_0013a8e0(EECtx *ctx);
void hle_00200c80(EECtx *ctx);
void hle_00200e80(EECtx *ctx);
void hle_00201120(EECtx *ctx);
void hle_002014d0(EECtx *ctx);
void hle_00201a90(EECtx *ctx);
void hle_00201b60(EECtx *ctx);
void hle_00201ef0(EECtx *ctx);
void hle_00209de0(EECtx *ctx);
void hle_0020a800(EECtx *ctx);
void hle_0020aa80(EECtx *ctx);
void hle_0020b4d0(EECtx *ctx);
void hle_00213700(EECtx *ctx);
void hle_0022ea60(EECtx *ctx);
void hle_0022ed40(EECtx *ctx);
void hle_002281e0(EECtx *ctx);
void orig_00201120(EECtx *ctx);
void orig_002014d0(EECtx *ctx);
void orig_002b6c80(EECtx *ctx);
/* hle_view.c: while views with strips are drawn */
extern int rt_view_strips;
int rt_view_hides(const float cv[8][4]);
void hle_002a9e20(EECtx *ctx);
void orig_002a9e20(EECtx *ctx);

#endif
