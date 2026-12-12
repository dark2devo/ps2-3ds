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
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#if EE_FPU_CLAMP
    if (big) {
        orig_001d9b90(ctx);
        return;
    }
#else
    (void)big;                      /* no clamps: the same floats always */
#endif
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

/*
 * 00212ec0: a bounding box against the view volume (by itself ~2.3 % of
 * the main thread in Area 1). m = a0 (a 4x4 matrix, any alignment),
 * box min = a1, max = a2. The eight corners -- x, y, z each from min or
 * max, in the original's order -- go through m (VMULA/VMADDA/VMADDA/
 * VMADD) into vf20..vf27 and are clip-tested against their own w; the
 * result (v0):
 *   1  every corner inside;
 *   2  every corner outside the same plane;
 *   3  a corner beyond the near or far plane;
 * else x and y are scaled by I (vf10..vf17 .xy: the constant at 003f6878,
 * or the one at 003f6880 when the first is 1.0) and clip-tested again:
 *   5  (first constant not 1.0) inside with the first scale, else with
 *      the second:
 *   4  inside, 3 not.
 * The original's state on return is left as it leaves it: the registers
 * it writes (with the LQ/QFSRV values in r6..r10), vf1..vf6, vf10..vf17
 * .xy, vf20..vf27, ACC, CLIP (the same shifts), I, f0/f1, FCC and SA,
 * the floats computed in the same order. PS2RT_HLE_CHECK=212ec0 runs the
 * original too and compares.
 */
static inline uint32_t clip6(float x, float y, float z, float w)
{
    float lim = fabsf(w);
    return (uint32_t)(x > lim) | (uint32_t)(x < -lim) << 1 |
           (uint32_t)(y > lim) << 2 | (uint32_t)(y < -lim) << 3 |
           (uint32_t)(z > lim) << 4 | (uint32_t)(z < -lim) << 5;
}
#define CLIPSH(c, fl) ((((c) << 6) | (fl)) & 0xFFFFFFu)

static void bbox_212ec0(EECtx *ctx)
{
    uint32_t a0 = ctx->r[4].w[0], a1 = ctx->r[5].w[0];
    uint32_t k1 = ee_rd32(ctx, 0x003f6878u), v1;
    ctx->f[0].u = 0x3f800000u;
    EE_SETFCC(ctx, 1.0f == ee_f(k1));
    if (ctx->fcr31 & EE_FCC) {
        k1 = ee_rd32(ctx, 0x003f6880u);
        v1 = 0;
    } else {
        v1 = 1;
    }
    ctx->f[1].u = k1;
    ctx->r[3].d[0] = v1;
    ctx->r[11].d[0] = ctx->r[6].d[0];
    uint32_t a2 = ctx->r[11].w[0];
    /* the loads as the original makes them */
    ctx->sa = a0 & 15u;
    ee_rd128(ctx, a0, &R(6));
    ee_rd128(ctx, a0 + 0x10u, &R(7));
    ee_rd128(ctx, a0 + 0x20u, &R(8));
    ee_rd128(ctx, a0 + 0x30u, &R(9));
    ee_rd128(ctx, a0 + 0x40u, &R(10));
    ee_qfsrv(&R(6), R(7), R(6), ctx->sa);
    ee_qfsrv(&R(7), R(8), R(7), ctx->sa);
    ee_qfsrv(&R(8), R(9), R(8), ctx->sa);
    ee_qfsrv(&R(9), R(10), R(9), ctx->sa);
    memcpy(&ctx->vf[1], &R(6), 64);     /* vf1..vf4 = r6..r9 */
    ee_rd128(ctx, a1, &R(6));
    ee_rd128(ctx, a1 + 0x10u, &R(7));
    ctx->sa = a1 & 15u;
    ee_qfsrv(&R(6), R(7), R(6), ctx->sa);
    ee_rd128(ctx, a2, &R(7));
    ee_rd128(ctx, a2 + 0x10u, &R(8));
    memcpy(&ctx->vf[5], &R(6), 16);
    ctx->sa = a2 & 15u;
    ee_qfsrv(&R(7), R(8), R(7), ctx->sa);
    memcpy(&ctx->vf[6], &R(7), 16);

    float m[16], lo[4], hi[4];
    memcpy(m, &ctx->vf[1], 64);
    memcpy(lo, &ctx->vf[5], 16);
    memcpy(hi, &ctx->vf[6], 16);
    /* corner k: x, y, z from max where bit 0, 1, 2 of sel[k] */
    static const uint8_t sel[8] = { 0, 1, 2, 4, 3, 5, 6, 7 };
    float cv[8][4], acc[4] = { 0 };
    uint32_t c = ctx->vi[EE_VI_CLIP].u, r5 = ~0u, r4, r6;
    uint32_t c3 = 0;
#pragma GCC unroll 8
    for (int k = 0; k < 8; k++) {
        float x = (sel[k] & 1) ? hi[0] : lo[0];
        float y = (sel[k] & 2) ? hi[1] : lo[1];
        float z = (sel[k] & 4) ? hi[2] : lo[2];
#pragma GCC unroll 4
        for (int l = 0; l < 4; l++) {
            float s = m[l] * x;
            s = s + m[4 + l] * y;
            s = s + m[8 + l] * z;
            acc[l] = s;
            cv[k][l] = s + m[12 + l] * 1.0f;
        }
        c = CLIPSH(c, clip6(cv[k][0], cv[k][1], cv[k][2], cv[k][3]));
        r5 &= c;
        if (k == 3)
            c3 = c;
    }
    memcpy(&ctx->vf[20], cv, sizeof cv);
    memcpy(ctx->vacc.f, acc, 16);
    r6 = c;
    r4 = c3 | c;
    ctx->r[1].d[0] = 0x3f0000u;
    ctx->vi[EE_VI_I].u = k1;
    float I = ee_f(k1);
    for (int k = 0; k < 5; k++) {
        ctx->vf[10 + k].f[0] = cv[k][0] * I;
        ctx->vf[10 + k].f[1] = cv[k][1] * I;
    }
    uint32_t ret, r7 = 0;
    int w7 = 0;
    if (!(r4 & 0xFFFFFFu)) {
        ret = 1;
    } else if (r5 & 0x3Fu) {
        ret = 2;
    } else if (r4 & 0xC30C30u) {
        ret = 3;
    } else {
        int tail = 1;
        if (v1) {
            uint32_t k0 = ee_rd32(ctx, 0x003f6880u);
            ctx->f[0].u = k0;
            for (int k = 0; k < 4; k++)
                c = CLIPSH(c, clip6(ctx->vf[10 + k].f[0], ctx->vf[10 + k].f[1],
                                    ctx->vf[10 + k].f[2], cv[k][3]));
            for (int k = 5; k < 8; k++) {
                ctx->vf[10 + k].f[0] = cv[k][0] * I;
                ctx->vf[10 + k].f[1] = cv[k][1] * I;
            }
            ctx->vi[EE_VI_I].u = k0;
            I = ee_f(k0);
            r7 = c;
            for (int k = 4; k < 8; k++)
                c = CLIPSH(c, clip6(ctx->vf[10 + k].f[0], ctx->vf[10 + k].f[1],
                                    ctx->vf[10 + k].f[2], cv[k][3]));
            for (int k = 0; k < 5; k++) {
                ctx->vf[10 + k].f[0] = cv[k][0] * I;
                ctx->vf[10 + k].f[1] = cv[k][1] * I;
            }
            r6 = c;
            r4 = r7 | r6;
            if (!(r4 & 0x3CF3CFu)) {
                ret = 5;
                w7 = 1;
                tail = 0;
            }
        }
        if (tail) {
            for (int k = 0; k < 4; k++)
                c = CLIPSH(c, clip6(ctx->vf[10 + k].f[0], ctx->vf[10 + k].f[1],
                                    ctx->vf[10 + k].f[2], cv[k][3]));
            for (int k = 5; k < 8; k++) {
                ctx->vf[10 + k].f[0] = cv[k][0] * I;
                ctx->vf[10 + k].f[1] = cv[k][1] * I;
            }
            r7 = c;
            for (int k = 4; k < 8; k++)
                c = CLIPSH(c, clip6(ctx->vf[10 + k].f[0], ctx->vf[10 + k].f[1],
                                    ctx->vf[10 + k].f[2], cv[k][3]));
            r6 = c;
            r4 = r7 | r6;
            ret = (r4 & 0x3CF3CFu) ? 3u : 4u;
            w7 = 1;
        }
    }
    ctx->vi[EE_VI_CLIP].u = c;
    ctx->r[2].d[0] = ret;
    ctx->r[4].d[0] = (uint64_t)(int64_t)(int32_t)r4;
    ctx->r[5].d[0] = (uint64_t)(int64_t)(int32_t)r5;
    ctx->r[6].d[0] = (uint64_t)(int64_t)(int32_t)r6;
    if (w7)
        ctx->r[7].d[0] = (uint64_t)(int64_t)(int32_t)r7;
}

static int hle_check_212 = -1;
void hle_00212ec0(EECtx *ctx)
{
    if (EE_UNLIKELY(hle_check_212 < 0)) {
        const char *e = getenv("PS2RT_HLE_CHECK");
        hle_check_212 = e && strstr(e, "212ec0") != NULL;
    }
    if (EE_UNLIKELY(hle_check_212)) {
        static EECtx a, b;
        static unsigned long n, bad;
        a = *ctx;
        orig_00212ec0(&a);
        b = *ctx;
        bbox_212ec0(&b);
        n++;
        if (memcmp(&a, &b, sizeof a)) {
            if (bad++ < 20) {
                fprintf(stderr, "hle 00212ec0: differs (call %lu, v0 %u/%u)\n",
                        n, a.r[2].w[0], b.r[2].w[0]);
                const uint8_t *pa = (const uint8_t *)&a, *pb = (const uint8_t *)&b;
                for (size_t i = 0; i < sizeof a; i++)
                    if (pa[i] != pb[i]) {
                        fprintf(stderr, "  first at byte %zu (r %zu..)\n", i,
                                i / 16);
                        break;
                    }
            }
        }
        if ((n & 0xFFFF) == 0)
            fprintf(stderr, "hle 00212ec0: %lu checked, %lu differ\n", n, bad);
        *ctx = a;
        return;
    }
    bbox_212ec0(ctx);
}
