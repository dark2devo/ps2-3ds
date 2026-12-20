/*
 * hle_skin.c -- the skinning of the attack scene's monsters, in C and, on
 * the 3DS, in VFP short vectors (ps2rt/hle_funcs.txt). Run 36: 0023f780 was
 * 17-20 % of the main thread there and 0023fc10 4-5 % (perf.md).
 *
 * The arguments: a0 vertices, a2 (0023f780) or a1 (0023fc10) the output,
 * x y z each; 0023f780's a1 is the bones per vertex. In the globals:
 * 00474390 the positions (x y z each), 004743a0 the weights, 004743a8 the
 * bone numbers, 00474398 the 4x4 matrices, 004743b0 the bones stored per
 * vertex. The same float operations in the same order as the originals,
 * hence the same bits, but for two things nothing sees: a bone of weight 0
 * adds nothing, and the registers (r, VU0's) the originals leave, which no
 * compiled caller reads, stay as they were.
 */
#include "rt.h"
#include "hle.h"
#include "hle_mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const float *w;         /* weights */
    const uint8_t *j;       /* bone numbers */
    const float *m;         /* matrices */
    u32 k, stride;          /* bones used, and stored, per vertex */
} Skin;

#if defined(__arm__) && !defined(__thumb__)
void skin_many(float *out, const float *p, u32 n, const Skin *s);
void skin_one(float *out, const float *p, u32 n, const Skin *s);
/* FPSCR's LEN 3: an operation on s8 and up does x, y and z; its last
 * operand in s0..s7 is the same for all. A bone's matrix is s16-s31, the
 * sum s8-s10, a bone's part s12-s14. */
__asm__(".text\n\t.align 2\n\t.arm\n\t.fpu vfpv2\n"
        "\t.type skin_many, %function\n"
        "skin_many:\n"
        "\tpush {r4-r11, lr}\n"
        "\tvpush {s16-s31}\n"
        "\tldm r3, {r4-r8}\n"
        "\tvmrs lr, fpscr\n"
        "\torr r3, lr, #0x20000\n"
        "\tvmsr fpscr, r3\n"
        "\tmov ip, #0\n"
        "1:\tvldmia r1!, {s0-s2}\n"
        "\tvmov s8, ip\n"
        "\tvmov s9, ip\n"
        "\tvmov s10, ip\n"
        "\tmov r9, #0\n"
        "2:\tldr r10, [r4, r9, lsl #2]\n"
        "\tldrb r11, [r5, r9]\n"
        "\tadd r9, r9, #1\n"
        "\tlsls r3, r10, #1\n"
        "\tbeq 3f\n"
        "\tadd r11, r6, r11, lsl #6\n"
        "\tvldmia r11, {s16-s31}\n"
        "\tvmov s3, r10\n"
        "\tvmul.f32 s12, s16, s0\n"
        "\tvmla.f32 s12, s20, s1\n"
        "\tvmla.f32 s12, s24, s2\n"
        "\tvadd.f32 s12, s12, s28\n"
        "\tvmla.f32 s8, s12, s3\n"
        "3:\tcmp r9, r7\n"
        "\tblo 2b\n"
        "\tadd r4, r4, r8, lsl #2\n"
        "\tadd r5, r5, r8\n"
        "\tsubs r2, r2, #1\n"
        "\tvstmia r0!, {s8-s10}\n"
        "\tbne 1b\n"
        "\tvmsr fpscr, lr\n"
        "\tvpop {s16-s31}\n"
        "\tpop {r4-r11, pc}\n"
        "\t.size skin_many, .-skin_many\n"
        "\t.type skin_one, %function\n"
        "skin_one:\n"
        "\tpush {r4-r8, lr}\n"
        "\tvpush {s16-s31}\n"
        "\tldm r3, {r4-r8}\n"
        "\tvmrs lr, fpscr\n"
        "\torr r3, lr, #0x20000\n"
        "\tvmsr fpscr, r3\n"
        "1:\tldrb r3, [r5], r8\n"
        "\tvldmia r1!, {s0-s2}\n"
        "\tadd r3, r6, r3, lsl #6\n"
        "\tvldmia r3, {s16-s31}\n"
        "\tsubs r2, r2, #1\n"
        "\tvmla.f32 s28, s16, s0\n"
        "\tvmla.f32 s28, s20, s1\n"
        "\tvmla.f32 s28, s24, s2\n"
        "\tvstmia r0!, {s28-s30}\n"
        "\tbne 1b\n"
        "\tvmsr fpscr, lr\n"
        "\tvpop {s16-s31}\n"
        "\tpop {r4-r8, pc}\n"
        "\t.size skin_one, .-skin_one\n");
#else
static void skin_many(float *out, const float *p, u32 n, const Skin *s)
{
    const float *w = s->w;
    const uint8_t *j = s->j;
    for (; n--; p += 3, out += 3, w += s->stride, j += s->stride) {
        float sum[3] = { 0, 0, 0 }, v[3] = { p[0], p[1], p[2] };
        for (u32 b = 0; b < s->k; b++) {
            const float *m = s->m + 16u * j[b];
            if (w[b] == 0.0f)
                continue;
            for (int l = 0; l < 3; l++) {
                float a = m[l] * v[0];
                a = a + m[4 + l] * v[1];
                a = a + m[8 + l] * v[2];
                a = a + m[12 + l];
                sum[l] = sum[l] + a * w[b];
            }
        }
        memcpy(out, sum, 12);
    }
}

static void skin_one(float *out, const float *p, u32 n, const Skin *s)
{
    const uint8_t *j = s->j;
    for (; n--; p += 3, out += 3, j += s->stride) {
        const float *m = s->m + 16u * *j;
        float v[3] = { p[0], p[1], p[2] };
        for (int l = 0; l < 3; l++) {
            float a = m[12 + l] + m[l] * v[0];
            a = a + m[4 + l] * v[1];
            out[l] = a + m[8 + l] * v[2];
        }
    }
}
#endif

static int in_ram(u32 at, u32 n, u32 size)
{
    return !(at & 3u) && at < EE_RAM_SIZE && n <= (EE_RAM_SIZE - at) / size;
}

/* 0: not one for the fast code */
static int skin(EECtx *ctx, u32 n, u32 k, u32 out, int one)
{
    RAM;
    u32 p = RD(0x474390u), m = RD(0x474398u), w = RD(0x4743a0u);
    u32 j = RD(0x4743a8u), stride = RD(0x4743b0u);
    Skin s;
    if ((int32_t)n <= 0)
        return 1;
    if (k - 1u > 15u || stride - 1u > 255u || n > 0x10000u ||
        !in_ram(p, n, 12) || !in_ram(out, n, 12) || !in_ram(m, 256, 64) ||
        j >= EE_RAM_SIZE || n * stride + k > EE_RAM_SIZE - j)
        return 0;
    if (!one && !in_ram(w, n * stride + k, 4))
        return 0;
    /* in place, or apart: not onto vertices still to be read */
    if (out > p && out < p + n * 12u)
        return 0;
    s.w = one ? NULL : (const float *)(const void *)(ram + w);
    s.j = ram + j;
    s.m = (const float *)(const void *)(ram + m);
    s.k = k;
    s.stride = stride;
    if (one)
        skin_one((float *)(void *)(ram + out), (const float *)(const void *)(ram + p), n, &s);
    else
        skin_many((float *)(void *)(ram + out), (const float *)(const void *)(ram + p), n, &s);
    turns(ctx, one ? n : n * (k + 1u));
    return 1;
}

/* PS2RT_HLE_CHECK=skin: against the original's output */
static int checked(EECtx *ctx, void (*orig)(EECtx *), u32 n, u32 k, u32 out, int one)
{
    static int want = -1;
    static uint8_t was[65536], is[65536];
    static unsigned long calls, bad, left;
    if (EE_UNLIKELY(want < 0)) {
        const char *e = getenv("PS2RT_HLE_CHECK");
        want = e && strstr(e, "skin") != NULL;
    }
    if (EE_LIKELY(!want))
        return 0;
    if ((int32_t)n <= 0 || n > sizeof was / 12u || out >= EE_RAM_SIZE - sizeof was)
        return 0;
    static EECtx t;
    uint64_t cyc = rt_cycles;
    memcpy(was, ctx->ram + out, n * 12u);
    t = *ctx;
    int took = skin(&t, n, k, out, one);
    memcpy(is, ctx->ram + out, n * 12u);
    memcpy(ctx->ram + out, was, n * 12u);
    rt_cycles = cyc;
    orig(ctx);
    calls++;
    left += !took;
    if (took && memcmp(is, ctx->ram + out, n * 12u) && bad++ < 10)
        fprintf(stderr, "hle skin: differs (call %lu, %u vertices, %u bones)\n",
                calls, (unsigned)n, (unsigned)k);
    if (calls % 4096 == 0)
        fprintf(stderr, "hle skin: %lu checked, %lu differ, %lu left to the original\n",
                calls, bad, left);
    return 1;
}

void hle_0023f780(EECtx *ctx)
{
    u32 n = ctx->r[4].w[0], k = ctx->r[5].w[0], out = ctx->r[6].w[0];
    if (checked(ctx, orig_0023f780, n, k, out, 0))
        return;
    if (!skin(ctx, n, k, out, 0))
        orig_0023f780(ctx);
}

void hle_0023fc10(EECtx *ctx)
{
    u32 n = ctx->r[4].w[0], out = ctx->r[5].w[0];
    if (checked(ctx, orig_0023fc10, n, 1, out, 1))
        return;
    if (!skin(ctx, n, 1, out, 1))
        orig_0023fc10(ctx);
}
