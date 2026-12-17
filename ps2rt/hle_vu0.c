/*
 * VU0 macro-mode library routines of the game, in C (ps2rt/hle_funcs.txt).
 *
 * 001d9b90, sceVu0MulMatrix(m0 = a0, m1 = a1, m2 = a2): m0 = m2 x m1, by
 * itself ~8 % of the main thread in Area 1 (the 3DS profile, perf.md).
 */
#include "rt.h"
#include "hle.h"
#include "ee_ops.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The two that the scene walk calls the most, without the registers the
 * originals leave (VU0's, ACC, CLIP, r6..r10), which nothing in the game
 * reads: compiled code loads what its VU0 instructions use. The same float
 * operations in the same order, hence the same bits.
 *
 * On the 3DS with the VFP's short vectors (FPSCR's LEN 4: an operation on
 * s8 and up does four; with its last operand in s0..s7 that one is the
 * same for all): 45 and 60 instructions in place of ~400 and ~500.
 */
#if defined(__arm__) && !defined(__thumb__)
void vec_mul(float *to, const float *a, const float *b);
void vec_corners(float *to, const float *m, const float *lo,
                 const float *hi);
#define MUL_ROW \
        "\tvldmia r1!, {s0-s3}\n" \
        "\tvmul.f32 s8, s16, s0\n" \
        "\tvmla.f32 s8, s20, s1\n" \
        "\tvmla.f32 s8, s24, s2\n" \
        "\tvmla.f32 s8, s28, s3\n" \
        "\tvstmia r0!, {s8-s11}\n"
/* the two corners with this x and y */
#define CORNERS(X, Y, AT0, AT1) \
        "\tvmul.f32 s8, s16, " X "\n" \
        "\tvmla.f32 s8, s20, " Y "\n" \
        "\tvmov.f32 s12, s8\n" \
        "\tvmla.f32 s12, s24, s2\n" \
        "\tvmla.f32 s8, s24, s5\n" \
        "\tvadd.f32 s12, s12, s28\n" \
        "\tvadd.f32 s8, s8, s28\n" \
        "\tadd ip, r0, #16*" #AT0 "\n" \
        "\tvstmia ip, {s12-s15}\n" \
        "\tadd ip, r0, #16*" #AT1 "\n" \
        "\tvstmia ip, {s8-s11}\n"
__asm__(".text\n\t.align 2\n\t.arm\n\t.fpu vfpv2\n"
        "\t.type vec_mul, %function\n"
        "vec_mul:\n"
        "\tvpush {s16-s31}\n"
        "\tvmrs r3, fpscr\n"
        "\tvldmia r2, {s16-s31}\n"
        "\torr ip, r3, #0x30000\n"
        "\tvmsr fpscr, ip\n"
        MUL_ROW MUL_ROW MUL_ROW MUL_ROW
        "\tvmsr fpscr, r3\n"
        "\tvpop {s16-s31}\n"
        "\tbx lr\n"
        "\t.size vec_mul, .-vec_mul\n"
        "\t.type vec_corners, %function\n"
        "vec_corners:\n"
        "\tvpush {s16-s31}\n"
        "\tvldmia r1, {s16-s31}\n"
        "\tvldmia r2, {s0-s2}\n"
        "\tvldmia r3, {s3-s5}\n"
        "\tvmrs r3, fpscr\n"
        "\torr ip, r3, #0x30000\n"
        "\tvmsr fpscr, ip\n"
        CORNERS("s0", "s1", 0, 3)
        CORNERS("s3", "s1", 1, 5)
        CORNERS("s0", "s4", 2, 6)
        CORNERS("s3", "s4", 4, 7)
        "\tvmsr fpscr, r3\n"
        "\tvpop {s16-s31}\n"
        "\tbx lr\n"
        "\t.size vec_corners, .-vec_corners\n");
#else
static void vec_mul(float *to, const float *a, const float *b)
{
    float q[16];
    memcpy(q, b, 64);
    for (int i = 0; i < 4; i++) {
        float t[4];
        memcpy(t, a + 4 * i, 16);
        for (int l = 0; l < 4; l++)
            to[4 * i + l] = q[l] * t[0] + q[4 + l] * t[1] +
                            q[8 + l] * t[2] + q[12 + l] * t[3];
    }
}

/* x, y, z from hi where bit 0, 1, 2 of sel[k] */
static void vec_corners(float *to, const float *m, const float *lo,
                        const float *hi)
{
    static const uint8_t sel[8] = { 0, 1, 2, 4, 3, 5, 6, 7 };
    for (int k = 0; k < 8; k++)
        for (int l = 0; l < 4; l++)
            to[4 * k + l] = m[l] * (sel[k] & 1 ? hi : lo)[0] +
                            m[4 + l] * (sel[k] & 2 ? hi : lo)[1] +
                            m[8 + l] * (sel[k] & 4 ? hi : lo)[2] +
                            m[12 + l];
}
#endif

/* m0 = m2 x m1 */
void rt_mul_matrix(EECtx *ctx, uint32_t d, uint32_t a, uint32_t b)
{
    if (EE_UNLIKELY(d >= EE_RAM_SIZE - 64u || a >= EE_RAM_SIZE - 64u ||
                    b >= EE_RAM_SIZE - 64u || ((d | a | b) & 3u))) {
        ctx->r[4].d[0] = d;
        ctx->r[5].d[0] = a;
        ctx->r[6].d[0] = b;
        orig_001d9b90(ctx);
        return;
    }
    vec_mul((float *)(void *)(ctx->ram + d),
            (const float *)(const void *)(ctx->ram + a),
            (const float *)(const void *)(ctx->ram + b));
}

void hle_001d9b90(EECtx *ctx)
{
    rt_mul_matrix(ctx, ctx->r[4].w[0], ctx->r[5].w[0], ctx->r[6].w[0]);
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
    if (rt_view_strips && ret != 2u && rt_view_hides((const float (*)[4])cv))
        ret = 2;                /* (hle_view.c) */
    ctx->vi[EE_VI_CLIP].u = c;
    ctx->r[2].d[0] = ret;
    ctx->r[4].d[0] = (uint64_t)(int64_t)(int32_t)r4;
    ctx->r[5].d[0] = (uint64_t)(int64_t)(int32_t)r5;
    ctx->r[6].d[0] = (uint64_t)(int64_t)(int32_t)r6;
    if (w7)
        ctx->r[7].d[0] = (uint64_t)(int64_t)(int32_t)r7;
}

/* the same answer, for the scene walk (hle_scene.c). A corner is outside
 * where |x| > |w|: compared as integers, the sign shifted out. */
static int scaled_out(const float cv[8][4], float by)
{
    for (int k = 0; k < 8; k++) {
        float w = fabsf(cv[k][3]);
        if (fabsf(cv[k][0] * by) > w || fabsf(cv[k][1] * by) > w)
            return 1;
    }
    return 0;
}

static uint32_t box_answer(EECtx *ctx, uint32_t m, uint32_t lo, uint32_t hi,
                           float cv[8][4])
{
    vec_corners(cv[0], (const float *)(const void *)(ctx->ram + m),
                (const float *)(const void *)(ctx->ram + lo),
                (const float *)(const void *)(ctx->ram + hi));
    uint32_t any = 0, all = ~0u;
    const uint32_t *p = (const uint32_t *)(const void *)cv;
    for (int k = 0; k < 8; k++, p += 4) {
        uint32_t w = p[3] << 1, c = 0;
        if (p[0] << 1 > w)
            c |= 1u << (p[0] >> 31);
        if (p[1] << 1 > w)
            c |= 4u << (p[1] >> 31);
        if (p[2] << 1 > w)
            c |= 16u << (p[2] >> 31);
        any |= c;
        all &= c;
    }
    if (!any)
        return 1;
    if (all)
        return 2;
    if (any & 0x30u)
        return 3;
    float k1 = ee_f(ee_rd32(ctx, 0x003f6878u));
    if (k1 != 1.0f && !scaled_out((const float (*)[4])cv, k1))
        return 5;
    return scaled_out((const float (*)[4])cv,
                      ee_f(ee_rd32(ctx, 0x003f6880u))) ? 3 : 4;
}

uint32_t rt_box_view(EECtx *ctx, uint32_t m, uint32_t lo, uint32_t hi)
{
    float cv[8][4] __attribute__((aligned(8)));
    uint32_t r;
#ifdef PATH_CHECK
    static unsigned long n, bad;
    int strips = rt_view_strips;
    rt_view_strips = 0;
    ctx->r[4].d[0] = m;
    ctx->r[5].d[0] = lo;
    ctx->r[6].d[0] = hi;
    bbox_212ec0(ctx);
    rt_view_strips = strips;
    bad += box_answer(ctx, m, lo, hi, cv) != ctx->r[2].w[0] ||
           memcmp(cv, &ctx->vf[20], sizeof cv);
    if (++n % 20000 == 0)
        printf("boxes: %lu, %lu bad\n", n, bad);
#endif
    r = box_answer(ctx, m, lo, hi, cv);
    if (rt_view_strips && r != 2 && rt_view_hides((const float (*)[4])cv))
        r = 2;                          /* (hle_view.c) */
    return r;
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
                        n, (unsigned)a.r[2].w[0], (unsigned)b.r[2].w[0]);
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

/* 001d9a20, sceVu0UnitMatrix(m = a0): the identity; v1 = 1.0f's bits */
static void hle_cmp(EECtx *ctx, void (*orig)(EECtx *), void (*fast)(EECtx *),
                    uint32_t addr, uint32_t len, const char *name);
static int hle_want(const char *name);
static void unit_1d9a20(EECtx *ctx);
void hle_001d9a20(EECtx *ctx)
{
    static int chk = -1;
    if (EE_UNLIKELY(chk < 0))
        chk = hle_want("1d9a20");
    if (EE_UNLIKELY(chk)) {
        hle_cmp(ctx, orig_001d9a20, unit_1d9a20, ctx->r[4].w[0], 64, "001d9a20");
        return;
    }
    unit_1d9a20(ctx);
}
/* (words: the compiler copies them with LDM and STM, without a call) */
typedef struct { uint32_t w[16]; } Mat;

static void unit_1d9a20(EECtx *ctx)
{
    uint32_t a = ctx->r[4].w[0];
    if (a >= EE_RAM_SIZE - 64u || (a & 3u)) {
        orig_001d9a20(ctx);
        return;
    }
    static const Mat id = { {
        0x3f800000u, 0, 0, 0, 0, 0x3f800000u, 0, 0,
        0, 0, 0x3f800000u, 0, 0, 0, 0, 0x3f800000u } };
    *(Mat *)(void *)(ctx->ram + a) = id;
    ctx->r[3].d[0] = 0x3f800000u;
}

/* 001d9f90: a matrix copied (its FPR and registers are scratch) */
void hle_001d9f90(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], a = ctx->r[5].w[0];
    if (d >= EE_RAM_SIZE - 64u || a >= EE_RAM_SIZE - 64u || ((d | a) & 3u)) {
        orig_001d9f90(ctx);
        return;
    }
    *(Mat *)(void *)(ctx->ram + d) = *(const Mat *)(const void *)(ctx->ram + a);
}

/* 001dbe00: unit quaternion (x, y, z, w) at a0 to a rotation matrix at
 * a1, the original's float operations in its order, its FPRs f0..f12
 * and v1 left as it leaves them */
static void quat_1dbe00(EECtx *ctx);
void hle_001dbe00(EECtx *ctx)
{
    static int chk = -1;
    if (EE_UNLIKELY(chk < 0))
        chk = hle_want("1dbe00");
    if (EE_UNLIKELY(chk)) {
        hle_cmp(ctx, orig_001dbe00, quat_1dbe00, ctx->r[5].w[0], 64, "001dbe00");
        return;
    }
    quat_1dbe00(ctx);
}
static void quat_1dbe00(EECtx *ctx)
{
    uint32_t q = ctx->r[4].w[0], o = ctx->r[5].w[0];
    if (q >= EE_RAM_SIZE - 16u || o >= EE_RAM_SIZE - 64u || ((q | o) & 3u)) {
        orig_001dbe00(ctx);
        return;
    }
    float f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, in[4];
    memcpy(in, ctx->ram + q, 16);
    f4 = in[0]; f3 = in[1]; f1 = in[2]; f5 = in[3];
    f0 = 2.0f;
    f6 = f0 * f4;
    f12 = f0 * f3;
    f0 = f0 * f1;
    f11 = f6 * f5;
    f8 = f6 * f4;
    f10 = f12 * f5;
    f9 = f0 * f5;
    f7 = f12 * f4;
    f6 = f0 * f4;
    f1 = f0 * f1;
    f4 = f12 * f3;
    f5 = f0 * f3;
    f0 = f4 + f1;
    f2 = 1.0f;
    f1 = f8 + f1;
    f0 = f2 - f0;
    float m[16];
    m[0] = f0;
    f0 = f8 + f4;
    f1 = f2 - f1;
    f0 = f2 - f0;
    f2 = f7 - f9;
    m[1] = f2;
    f4 = f6 + f10;
    f3 = f7 + f9;
    m[2] = f4;
    m[4] = f3;
    m[5] = f1;
    f3 = f5 - f11;
    f2 = f6 - f10;
    m[6] = f3;
    f1 = f5 + f11;
    m[8] = f2;
    m[9] = f1;
    m[10] = f0;
    m[3] = m[7] = m[11] = m[12] = m[13] = m[14] = 0.0f;
    m[15] = 1.0f;
    memcpy(ctx->ram + o, m, 64);
    ctx->f[0].f = f0; ctx->f[1].f = f1; ctx->f[2].f = f2; ctx->f[3].f = f3;
    ctx->f[4].f = f4; ctx->f[5].f = f5; ctx->f[6].f = f6; ctx->f[7].f = f7;
    ctx->f[8].f = f8; ctx->f[9].f = f9; ctx->f[10].f = f10;
    ctx->f[11].f = f11; ctx->f[12].f = f12;
    ctx->r[3].d[0] = 0x3f800000u;
}

/* 001db8c0: n = a3 vectors at a1 through the matrix at a0 into a2,
 * out = m0*v.x + m1*v.y + m2*v.z + m3*v.w (VMULA/VMADDA/VMADDA/VMADD),
 * one after another as the original (in place works the same). The
 * aligned case (matrix and both arrays 16-byte aligned, all in RAM);
 * else the original. Its registers and VU0 state left as it leaves
 * them. */
static void xform_1db8c0(EECtx *ctx)
{
    uint32_t a = ctx->r[4].w[0], src = ctx->r[5].w[0], dst = ctx->r[6].w[0];
    uint32_t n = ctx->r[7].w[0];
    ctx->r[10].d[0] = ctx->r[6].d[0];
    ctx->r[9].d[0] = ctx->r[7].d[0];
    memcpy(&ctx->vf[1], ctx->ram + a, 64);
    float m[16];
    memcpy(m, ctx->ram + a, 64);
    uint32_t i;
    for (i = 0; i < n; i++) {
        float v[4], acc[4], o[4];
        memcpy(v, ctx->ram + src + i * 16u, 16);
        for (int l = 0; l < 4; l++) {
            float s = m[l] * v[0];
            s = s + m[4 + l] * v[1];
            s = s + m[8 + l] * v[2];
            acc[l] = s;
            o[l] = s + m[12 + l] * v[3];
        }
        memcpy(ctx->ram + dst + i * 16u, o, 16);
        if (i + 1 == n) {
            memcpy(ctx->vf[17].f, v, 16);
            memcpy(ctx->vf[9].f, o, 16);
            memcpy(ctx->vacc.f, acc, 16);
        }
    }
    ctx->r[8].d[0] = 0;
    ctx->r[3].d[0] = 0;
    ctx->r[6].d[0] = (uint64_t)(int64_t)(int32_t)n;
    ctx->r[4].d[0] = (uint64_t)(int64_t)(int32_t)(n << 4);
}

/* PS2RT_HLE_CHECK=<name>: the original and the C on the same state, the
 * context and the len bytes written at addr compared; the original's
 * result kept */
static void hle_cmp(EECtx *ctx, void (*orig)(EECtx *), void (*fast)(EECtx *),
                    uint32_t addr, uint32_t len, const char *name)
{
    static EECtx a, b;
    static unsigned long n, bad;
    static uint8_t m0[65536], m1[65536];
    if (len > sizeof m0 || addr >= EE_RAM_SIZE || len > EE_RAM_SIZE - addr) {
        orig(ctx);
        return;
    }
    memcpy(m0, ctx->ram + addr, len);
    a = *ctx;
    orig(&a);
    memcpy(m1, ctx->ram + addr, len);
    memcpy(ctx->ram + addr, m0, len);
    b = *ctx;
    fast(&b);
    n++;
    int dc = memcmp(&a, &b, sizeof a) != 0, dm = memcmp(m1, ctx->ram + addr, len) != 0;
    if ((dc || dm) && bad++ < 20) {
        size_t i = 0;
        const uint8_t *pa = (const uint8_t *)&a, *pb = (const uint8_t *)&b;
        while (dc && i < sizeof a && pa[i] == pb[i])
            i++;
        fprintf(stderr, "hle %s: differs (call %lu): context %d (byte %zu), memory %d\n",
                name, n, dc, i, dm);
    }
    if ((n & 0xFFFF) == 0)
        fprintf(stderr, "hle %s: %lu checked, %lu differ\n", name, n, bad);
    memcpy(ctx->ram + addr, m1, len);
    *ctx = a;
}

static int hle_want(const char *name)
{
    const char *e = getenv("PS2RT_HLE_CHECK");
    return e && strstr(e, name) != NULL;
}

void hle_001db8c0(EECtx *ctx)
{
    static int chk = -1;
    uint32_t a = ctx->r[4].w[0], src = ctx->r[5].w[0], dst = ctx->r[6].w[0];
    uint32_t n = ctx->r[7].w[0];
    if (((a | src | dst) & 15u) || a >= EE_RAM_SIZE - 64u || n > 0x100000u ||
        src >= EE_RAM_SIZE || dst >= EE_RAM_SIZE ||
        n * 16u > EE_RAM_SIZE - src || n * 16u > EE_RAM_SIZE - dst) {
        orig_001db8c0(ctx);
        return;
    }
    if (EE_UNLIKELY(chk < 0))
        chk = hle_want("1db8c0");
    if (EE_UNLIKELY(chk)) {
        hle_cmp(ctx, orig_001db8c0, xform_1db8c0, dst, n * 16u, "001db8c0");
        return;
    }
    xform_1db8c0(ctx);
}
