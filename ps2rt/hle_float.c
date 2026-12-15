/*
 * The C library's conversions between floats and integers, in C
 * (ps2rt/hle_funcs.txt). The EE has no doubles: GCC's library does
 * __floatdisf with six calls of its software floating point (each number
 * unpacked into a struct in memory, worked on with integers, packed
 * again), and the game calls it twice for every animation key it
 * interpolates: 15 % of the main thread in the duel (perf.md).
 *
 * Only the result and the registers a callee must keep are as the
 * originals leave them; the scratch registers (which a caller cannot
 * count on) and the stack below sp are not.
 * PS2RT_HLE_CHECK=float runs both and compares those.
 */
#include "rt.h"
#include "hle.h"
#include "ee_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int f_check = -1;

/* both on the same registers; the original's result kept */
static void float_cmp(EECtx *ctx, void (*orig)(EECtx *), void (*fast)(EECtx *),
                      int res_f0, const char *name)
{
    static EECtx a, b;
    static unsigned long n, bad;
    b = *ctx;
    fast(&b);
    a = *ctx;
    orig(&a);
    int d = res_f0 ? a.f[0].u != b.f[0].u : a.r[2].d[0] != b.r[2].d[0];
    for (int i = 16; i < 32; i++) {
        if ((i < 24 || i > 27) && memcmp(&a.r[i], &b.r[i], sizeof a.r[i]) != 0)
            d |= 2;
        if (i >= 20 && a.f[i].u != b.f[i].u)
            d |= 4;
    }
    n++;
    if (d && bad++ < 20)
        fprintf(stderr, "hle %s: differs (%d): a0 %016llx f12 %08x: f0 %08x %08x v0 %016llx %016llx\n",
                name, d, (unsigned long long)ctx->r[4].d[0], ctx->f[12].u, a.f[0].u, b.f[0].u,
                (unsigned long long)a.r[2].d[0], (unsigned long long)b.r[2].d[0]);
    if ((n & 0xFFFF) == 0)
        fprintf(stderr, "hle float: %lu checked, %lu differ\n", n, bad);
    *ctx = a;
}

static int checking(void)
{
    if (EE_UNLIKELY(f_check < 0)) {
        const char *e = getenv("PS2RT_HLE_CHECK");
        f_check = e && strstr(e, "float") != NULL;
    }
    return f_check;
}

/* __floatdisf: the 64-bit integer a0 as a float in f0. The original adds
 * the halves as doubles, with the bits that do not fit kept as a sticky
 * bit, and rounds once, to nearest, ties to even, with integers: the same
 * here (a C conversion would round as the FPU is set, toward zero). */
static void floatdisf(EECtx *ctx)
{
    int64_t v = (int64_t)ctx->r[4].d[0];
    uint32_t sign = v < 0 ? 0x80000000u : 0;
    uint64_t m = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    uint32_t hi = (uint32_t)(m >> 32), lo = (uint32_t)m, w;
    int e;                                      /* m = 1.xxx * 2^e */
    if (hi) {
        int z = __builtin_clz(hi);
        e = 63 - z;
        w = z ? hi << z | lo >> (32 - z) : hi;  /* its top 32 bits */
        w |= (uint32_t)(lo << z) != 0;          /* the rest: sticky */
    } else if (lo) {
        int z = __builtin_clz(lo);
        e = 31 - z;
        w = lo << z;
    } else {
        ctx->f[0].u = 0;
        return;
    }
    /* 24 bits kept of w, 8 rounded; a carry goes into the exponent */
    uint32_t r = (w >> 8) + ((w & 0xffu) > 0x80u - (w >> 8 & 1u));
    ctx->f[0].u = sign | (((uint32_t)(e + 126) << 23) + r);
}

void hle_002a5f60(EECtx *ctx)
{
    if (EE_UNLIKELY(checking()))
        float_cmp(ctx, orig_002a5f60, floatdisf, 1, "002a5f60");
    else
        floatdisf(ctx);
}

/* __fixsfdi: f12 toward zero as a 64-bit integer in v0 */
static void fixsfdi(EECtx *ctx)
{
    ctx->r[2].d[0] = (uint64_t)(int64_t)ctx->f[12].f;
}

void hle_002a6300(EECtx *ctx)
{
    if ((ctx->f[12].u & 0x7fffffffu) >= 0x5e000000u)    /* 2^61 and up */
        orig_002a6300(ctx);
    else if (EE_UNLIKELY(checking()))
        float_cmp(ctx, orig_002a6300, fixsfdi, 0, "002a6300");
    else
        fixsfdi(ctx);
}

/* __fixunssfsi: f12 toward zero as an unsigned word in v0 */
static void fixunssfsi(EECtx *ctx)
{
    ctx->r[2].d[0] = (uint64_t)(int64_t)(int32_t)ctx->f[12].f;
}

void hle_002a64e8(EECtx *ctx)
{
    if (ctx->f[12].u >= 0x4f000000u)                    /* negative, or 2^31 and up */
        orig_002a64e8(ctx);
    else if (EE_UNLIKELY(checking()))
        float_cmp(ctx, orig_002a64e8, fixunssfsi, 0, "002a64e8");
    else
        fixunssfsi(ctx);
}
