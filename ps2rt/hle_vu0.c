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
 * The fast path loads the matrices straight into vf1..vf8 (where the
 * original leaves them), checks the range on the words as they pass, and
 * computes from locals (the VFP's 32 single registers), unrolled: ~400
 * ARM instructions a call, from ~800.
 *
 * ~40 % of the calls have a matrix not 16-byte aligned: the original then
 * loads with LQ/QFSRV and stores word by word through r6/r7 (SW, PROT3W,
 * PCPYUD), and leaves SA, r6 and r7 as that path does; done here
 * with the same register helpers on the same values.
 */
#include "rt.h"
#include "hle.h"
#include "ee_ops.h"

/* 1 when a float's magnitude is 2^62 or more (or it is an infinity or a
 * NaN): its bits shifted out of the sign, against 2^62's */
#define BIG(w) ((uint32_t)((w) << 1) >= 0xBD000000u)

void hle_001d9b90(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], a = ctx->r[5].w[0], b = ctx->r[6].w[0];
    if (d >= EE_RAM_SIZE - 96u || a >= EE_RAM_SIZE - 96u ||
        b >= EE_RAM_SIZE - 96u || ((d | a | b) & 3u)) {
        orig_001d9b90(ctx);
        return;
    }
    /* m1 = vf1..vf4, m2 = vf5..vf8 as the original loads them (the range
     * check reads them there; on the way out they hold the same) */
    ee_vf *m1 = &ctx->vf[1], *m2 = &ctx->vf[5], *out = &ctx->vf[9];
    const uint32_t *sa = (const uint32_t *)(const void *)(ctx->ram + a);
    const uint32_t *sb = (const uint32_t *)(const void *)(ctx->ram + b);
    uint32_t big = 0;
#pragma GCC unroll 16
    for (int i = 0; i < 16; i++) {
        uint32_t x = sa[i], y = sb[i];
        m1[i >> 2].u[i & 3] = x;
        m2[i >> 2].u[i & 3] = y;
        big |= BIG(x) | BIG(y);
    }
    if (big) {
        orig_001d9b90(ctx);
        return;
    }
    /* out[i] = m2[0]*m1[i].x + m2[1]*m1[i].y + m2[2]*m1[i].z + m2[3]*m1[i].w
     * in VMULA/VMADDA/VMADDA/VMADD's order; ACC keeps the last row's
     * first three terms */
    float q[16], o[16], c[4];
    memcpy(q, m2, 64);
#pragma GCC unroll 4
    for (int i = 0; i < 4; i++) {
        float t0, t1, t2, t3;
        memcpy(&t0, &sa[4 * i], 4);
        memcpy(&t1, &sa[4 * i + 1], 4);
        memcpy(&t2, &sa[4 * i + 2], 4);
        memcpy(&t3, &sa[4 * i + 3], 4);
#pragma GCC unroll 4
        for (int l = 0; l < 4; l++) {
            float s = q[l] * t0;
            s = s + q[4 + l] * t1;
            s = s + q[8 + l] * t2;
            c[l] = s;
            o[4 * i + l] = s + q[12 + l] * t3;
        }
    }
    memcpy(out, o, 64);
    memcpy(ctx->vacc.f, c, 16);
    ctx->r[3].d[0] = ctx->r[6].d[0];
    if (!((d | a | b) & 15u)) {
        memcpy(ctx->ram + d, o, 64);
        return;
    }
    /* the unaligned path's registers after its loads */
    ctx->sa = b & 15u;
    ee_rd128(ctx, b + 0x40u, &ctx->r[6]);
    ctx->r[7].d[0] = (uint64_t)m2[3].u[1] << 32 | m2[3].u[0];
    ctx->r[7].d[1] = (uint64_t)m2[3].u[3] << 32 | m2[3].u[2];
    if (!(d & 15u)) {
        memcpy(ctx->ram + d, o, 64);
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
