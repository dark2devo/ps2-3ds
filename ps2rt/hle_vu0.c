/*
 * VU0 macro-mode library routines of the game, in C (ps2rt/hle_funcs.txt).
 *
 * 001d9b90, sceVu0MulMatrix(m0 = a0, m1 = a1, m2 = a2): m0 = m2 x m1, by
 * itself ~8 % of the main thread in Area 1 (the 3DS profile, perf.md):
 * 16 VMULA/VMADDA/VMADD, 112 float operations, each recompiled with the
 * EE's clamp of an infinity or NaN result (a float moved to an integer
 * register and tested). When all 32 inputs are below 2^62 in magnitude no
 * product or sum of four can overflow, so the clamps cannot change a
 * result: the same operations in the same order without them, and the
 * same bits. Otherwise the recompiled original.
 *
 * ~40 % of the calls have a matrix not 16-byte aligned: the original then
 * loads with LQ/QFSRV and stores word by word through r6/r7 (SW, PROT3W,
 * PCPYUD), and leaves SA, r6 and r7 as that path does; done here
 * with the same register helpers on the same values.
 */
#include "rt.h"
#include "hle.h"
#include "ee_ops.h"

/* 16 words at p (4-byte aligned) */
static inline void ld16(uint32_t *d, const uint8_t *p)
{
    const uint32_t *s = (const uint32_t *)(const void *)p;
    for (int i = 0; i < 16; i++)
        d[i] = s[i];
}

void hle_001d9b90(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], a = ctx->r[5].w[0], b = ctx->r[6].w[0];
    if (d >= EE_RAM_SIZE - 96u || a >= EE_RAM_SIZE - 96u ||
        b >= EE_RAM_SIZE - 96u || ((d | a | b) & 3u)) {
        orig_001d9b90(ctx);
        return;
    }
    ee_vf m1[4], m2[4], out[4], acc;
    ld16(m1[0].u, ctx->ram + a);
    ld16(m2[0].u, ctx->ram + b);
    uint32_t big = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t x = m1[i >> 2].u[i & 3] << 1, y = m2[i >> 2].u[i & 3] << 1;
        big = x > big ? x : big;
        big = y > big ? y : big;
    }
    if (big >= 0xBD000000u) {           /* exponent of 2^62, shifted */
        orig_001d9b90(ctx);
        return;
    }
#define ROW(i)                                                              \
    {                                                                       \
        const float t0 = m1[i].f[0], t1 = m1[i].f[1], t2 = m1[i].f[2],      \
                    t3 = m1[i].f[3];                                        \
        for (int l = 0; l < 4; l++) {                                       \
            float s = m2[0].f[l] * t0;                                      \
            s = s + m2[1].f[l] * t1;                                        \
            s = s + m2[2].f[l] * t2;                                        \
            acc.f[l] = s;                                                   \
            out[i].f[l] = s + m2[3].f[l] * t3;                              \
        }                                                                   \
    }
    ROW(0) ROW(1) ROW(2) ROW(3)
#undef ROW
    for (int i = 0; i < 4; i++) {
        ctx->vf[1 + i] = m1[i];
        ctx->vf[5 + i] = m2[i];
        ctx->vf[9 + i] = out[i];
    }
    ctx->vacc = acc;                /* the last row's three terms */
    ctx->r[3].d[0] = ctx->r[6].d[0];
    if (!((d | a | b) & 15u)) {
        uint32_t *o = (uint32_t *)(void *)(ctx->ram + d);
        for (int i = 0; i < 16; i++)
            o[i] = out[i >> 2].u[i & 3];
        return;
    }
    /* the unaligned path's registers after its loads */
    ctx->sa = b & 15u;
    ee_rd128(ctx, b + 0x40u, &ctx->r[6]);
    ctx->r[7].d[0] = (uint64_t)m2[3].u[1] << 32 | m2[3].u[0];
    ctx->r[7].d[1] = (uint64_t)m2[3].u[3] << 32 | m2[3].u[2];
    if (!(d & 15u)) {
        uint32_t *o = (uint32_t *)(void *)(ctx->ram + d);
        for (int i = 0; i < 16; i++)
            o[i] = out[i >> 2].u[i & 3];
        ctx->r[6].d[0] = 0;
        return;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t o = d + 16u * (uint32_t)i;
        memcpy(&ctx->r[6], &out[i], 16);
        ee_wr32(ctx, o, (uint32_t)ctx->r[6].d[0]);
        ee_prot3w(&ctx->r[7], ctx->r[0], ctx->r[6]);
        ee_wr32(ctx, o + 4u, (uint32_t)ctx->r[7].d[0]);
        ee_pcpyud(&ctx->r[6], ctx->r[6], ctx->r[6]);
        ee_wr32(ctx, o + 8u, (uint32_t)ctx->r[6].d[0]);
        ee_prot3w(&ctx->r[6], ctx->r[0], ctx->r[6]);
        ee_wr32(ctx, o + 12u, (uint32_t)ctx->r[6].d[0]);
    }
}
