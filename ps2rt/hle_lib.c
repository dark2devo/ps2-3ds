/*
 * Small functions of the game's library and of its GS register cache, in C
 * (ps2rt/hle_funcs.txt): memcpy, memmove, memset, strcmp, the 64-bit divisions, and the two
 * functions that write a GIF packet of cached GS registers. Each does per
 * item what the recompiled code does per item with every EE register it
 * passes through (perf.md).
 *
 * The loops' cycles are counted as the originals count them (loops()), so
 * the game's timing is the same. As in hle_float.c, the scratch registers
 * and the stack below sp are not left as the originals leave them.
 * PS2RT_HLE_CHECK=lib runs the original too and compares (not the packet
 * writers: those show in the GS data).
 */
#include "rt.h"
#include "rt_hook.h"
#include "hle.h"
#include "ee_ops.h"
#include "qcpy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void f_00241230(EECtx *ctx);
void f_00244560(EECtx *ctx);
void f_00244ed0(EECtx *ctx);

static int l_check = -1;
static unsigned long l_n, l_bad;

static int checking(void)
{
    if (EE_UNLIKELY(l_check < 0)) {
        const char *e = getenv("PS2RT_HLE_CHECK");
        l_check = e && strstr(e, "lib") != NULL;
    }
    return l_check;
}

static void counted(int bad, const char *name, const EECtx *c)
{
    l_n++;
    if (bad && l_bad++ < 20)
        fprintf(stderr, "hle %s: differs: a0 %016llx a1 %016llx a2 %016llx\n",
                name, (unsigned long long)c->r[4].d[0],
                (unsigned long long)c->r[5].d[0],
                (unsigned long long)c->r[6].d[0]);
    if ((l_n & 0xFFFF) == 0)
        fprintf(stderr, "hle lib: %lu checked, %lu differ\n", l_n, l_bad);
}

/* n back edges of the original's loops: an event due in one of them comes
 * at the same cycle */
static inline void loops(EECtx *ctx, uint32_t n)
{
    if (EE_LIKELY(rt_cycles + n * RT_LOOP_CYCLES < rt_next_event)) {
        rt_cycles += n * RT_LOOP_CYCLES;
        return;
    }
    while (n--)
        EE_LOOP_HOOK(ctx);
}

static inline int in_ram(uint32_t a, uint32_t n)
{
    return a < EE_RAM_SIZE && n <= EE_RAM_SIZE - a;
}

/* ---- memcpy, memset ------------------------------------------------------ */

/* the back edges of the originals' loops, by 32, 8 and 1 bytes; they start
 * with the bytes when not aligned or below `first`; last8: 1 when the loop
 * by 8 is left at its end, 0 when it is entered by its back edge */
static uint32_t copy_loops(uint32_t n, int aligned, uint32_t first,
                           uint32_t last8)
{
    uint32_t k = 0;
    if (aligned && n >= first) {
        uint32_t a = n / 32u, b = n % 32u / 8u;
        k = (a ? a - 1 : 0) + (b ? b - last8 : 0);
        n %= 8u;
    }
    return k + (n ? n - 1 : 0);
}

/* the callers count on words only ("words" in hle_funcs.txt: the upper
 * halves of a0-a2 may be anything), the originals on whole registers */
static void word_args(EECtx *ctx)
{
    for (int i = 4; i <= 6; i++)
        ctx->r[i].d[0] = (uint64_t)(int64_t)(int32_t)ctx->r[i].w[0];
}

/* memcpy(a0, a1, a2) */
void hle_0029ba08(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], s = ctx->r[5].w[0], n = ctx->r[6].w[0];
    if (!in_ram(d, n) || !in_ram(s, n) || d - s < n ||
        s - d < n) {                    /* (overlapping: as it copies) */
        word_args(ctx);
        orig_0029ba08(ctx);
        return;
    }
    uint8_t *dp = ctx->ram + d;
    const uint8_t *sp = ctx->ram + s;
    if (EE_UNLIKELY(checking())) {
        word_args(ctx);
        orig_0029ba08(ctx);
        counted(memcmp(dp, sp, n) != 0 || ctx->r[2].w[0] != d, "memcpy", ctx);
        return;
    }
    if (((d | s) & 3u) == 0)
        qcpy(dp, sp, n);
    else
        memcpy(dp, sp, n);
    ctx->r[2].d[0] = (uint64_t)(int64_t)(int32_t)d;
    loops(ctx, copy_loops(n, ((d | s) & 15u) == 0, 32u, 1u));
}

/* strcmp(a0, a1): the original's paths -- 16 bytes at a time when both are
 * 16-aligned, 8 when 8-aligned, else bytes; a block that differs is gone
 * through by bytes, an equal one with a 0 in the first string ends it --
 * so the back edges, and with them the cycles, are the original's. The
 * difference of the first unequal bytes, unsigned. Its scans have an end
 * here (the string's end or the RAM's): the original's are unbounded. */
static int strcmp_run(const uint8_t *ram, uint32_t a, uint32_t b, uint32_t *edges)
{
    uint32_t k = 0, first = 1;
    const uint32_t blk = ((a | b) & 7u) ? 0u : ((a | b) & 15u) ? 8u : 16u;
    if (blk) {
        for (;;) {
            if (!in_ram(a, blk) || !in_ram(b, blk))
                return 256;             /* (the original reads on) */
            if (memcmp(ram + a, ram + b, blk))
                break;
            k += !first;                /* (the back edge is the next compare's) */
            first = 0;
            if (memchr(ram + a, 0, blk)) {
                *edges = k;
                return 0;
            }
            a += blk;
            b += blk;
        }
    }
    for (;;) {
        if (!in_ram(a, 1u) || !in_ram(b, 1u))
            return 256;
        const uint8_t x = ram[a], y = ram[b];
        if (!x || x != y) {
            *edges = k + (x != 0);      /* (the test of x comes first) */
            return (int)x - (int)y;
        }
        a++;
        b++;
        k++;
    }
}

void hle_0029ec1c(EECtx *ctx)
{
    uint32_t edges = 0;
    const int r = strcmp_run(ctx->ram, ctx->r[4].w[0], ctx->r[5].w[0], &edges);
    if (r == 256) {
        orig_0029ec1c(ctx);
        return;
    }
    if (EE_UNLIKELY(checking())) {
        orig_0029ec1c(ctx);
        counted(ctx->r[2].w[0] != (uint32_t)r, "strcmp", ctx);
        return;
    }
    ctx->r[2].d[0] = (uint64_t)(int64_t)r;
    loops(ctx, edges);
}

/* memmove(a0, a1, a2): backward by bytes when the source lies below the
 * destination and runs into it, else forward as memcpy (by 32 bytes when
 * both are 16-aligned and there are 32 or more, then by 8, then bytes):
 * either way what memmove() leaves. It compares whole registers: words
 * that are not sign-extended go to the original. */
void hle_0029bab8(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], s = ctx->r[5].w[0], n = ctx->r[6].w[0];
    int sext = 1;
    for (int i = 4; i <= 6; i++)
        sext &= ctx->r[i].d[0] == (uint64_t)(int64_t)(int32_t)ctx->r[i].w[0];
    if (!sext || !in_ram(d, n) || !in_ram(s, n)) {
        orig_0029bab8(ctx);
        return;
    }
    int back = s < d && d < s + n;
    if (EE_UNLIKELY(checking())) {
        static uint8_t *want;           /* (the check only: not in the 3DS's memory) */
        const uint32_t cap = EE_RAM_SIZE / 64u;
        if (!want)
            want = (uint8_t *)malloc(cap);
        int big = !want || n > cap, bad = 0;
        if (!big)
            memmove(want, ctx->ram + s, n);
        orig_0029bab8(ctx);
        if (!big)
            bad = memcmp(want, ctx->ram + d, n) != 0;
        counted(bad || ctx->r[2].w[0] != d, "memmove", ctx);
        return;
    }
    memmove(ctx->ram + d, ctx->ram + s, n);
    ctx->r[2].d[0] = ctx->r[4].d[0];
    loops(ctx, copy_loops(n, !back && ((d | s) & 15u) == 0, 32u, 1u));
}

/* memset(a0, a1, a2) */
void hle_0029bbbc(EECtx *ctx)
{
    uint32_t d = ctx->r[4].w[0], n = ctx->r[6].w[0];
    if (!in_ram(d, n)) {
        word_args(ctx);
        orig_0029bbbc(ctx);
        return;
    }
    if (EE_UNLIKELY(checking())) {
        uint8_t v = ctx->r[5].b[0];
        int bad = 0;
        word_args(ctx);
        orig_0029bbbc(ctx);
        for (uint32_t i = 0; i < n; i++)
            bad |= ctx->ram[d + i] != v;
        counted(bad || ctx->r[2].w[0] != d, "memset", ctx);
        return;
    }
    memset(ctx->ram + d, ctx->r[5].b[0], n);
    ctx->r[2].d[0] = (uint64_t)(int64_t)(int32_t)d;
    loops(ctx, copy_loops(n, (d & 15u) == 0, 8u, 0u));
}

/* ---- 64-bit division ------------------------------------------------------ */

static void div_cmp(EECtx *ctx, void (*orig)(EECtx *), uint64_t v,
                    const char *name)
{
    static EECtx b;
    b = *ctx;
    orig(ctx);
    counted(ctx->r[2].d[0] != v || ctx->r[29].d[0] != b.r[29].d[0] ||
            ctx->r[16].d[0] != b.r[16].d[0], name, &b);
}

#define DIV64(ADDR, T, OP, BAD)                                              \
void hle_##ADDR(EECtx *ctx)                                                  \
{                                                                            \
    T a = (T)ctx->r[4].d[0], b = (T)ctx->r[5].d[0];                          \
    if (BAD) {                                                               \
        orig_##ADDR(ctx);                                                    \
        return;                                                              \
    }                                                                        \
    uint64_t v = (uint64_t)(a OP b);                                         \
    if (EE_UNLIKELY(checking()))                                             \
        div_cmp(ctx, orig_##ADDR, v, #ADDR);                                 \
    else                                                                     \
        ctx->r[2].d[0] = v;                                                  \
}
DIV64(002a46a8, int64_t, /, b == 0 || b == -1)          /* __divdi3 */
DIV64(002a4d40, int64_t, %, b == 0 || b == -1)          /* __moddi3 */
DIV64(002a53d0, uint64_t, /, b == 0)                    /* __udivdi3 */
DIV64(002a5950, uint64_t, %, b == 0)                    /* __umoddi3 */

/* ---- the game's cached GS registers as GIF packets ------------------------ */

#define GR_VALUES   0x0047c420u     /* -> a doubleword per register */
#define GR_DIRTY    0x0047c4e8u     /* a bit per register */
#define GR_ADDR     0x0047c4f0u     /* a byte per register: its A+D address */
#define GR_PACKET   0x0047a5a4u     /* -> the packet buffer: +48 the next
                                     * quadword, +40 its limit */
#define GR_PACKET2  0x0047a5a8u

/* the buffer reached its limit: sent (which = the buffer's number) */
static void gr_flush(EECtx *ctx, uint32_t which)
{
    ctx->r[4].d[0] = which;
    if (ee_rd32(ctx, 0x0047a4d0u))
        f_00244560(ctx);
    else
        f_00244ed0(ctx);
}

/* 0024d6b0: the registers marked dirty, 16 to a packet */
void hle_0024d6b0(EECtx *ctx)
{
    uint8_t *ram = ctx->ram;
    uint32_t p = ee_rd32(ctx, ee_rd32(ctx, GR_PACKET) + 48u);
    if (ee_rd32(ctx, 0x0047a9d0u))
        return;
    /* bit 31 of a word is the sign to PLZCW, which counts past it */
    if (!in_ram(p, 4096u) || (p & 15u) || (ee_rd32(ctx, GR_VALUES) & 7u) ||
        !in_ram(ee_rd32(ctx, GR_VALUES), 512u) ||
        ((ee_rd32(ctx, GR_DIRTY) | ee_rd32(ctx, GR_DIRTY + 4u)) >> 31)) {
        orig_0024d6b0(ctx);
        return;
    }
    ctx->r[4].d[0] = EE_S32(ee_rd32(ctx, 0x0047c4e0u));
    f_00241230(ctx);
    ee_wr16(ctx, 0x0047c558u, (uint16_t)ctx->r[2].d[0]);
    for (int more = 1; more; ) {
        p = ee_rd32(ctx, ee_rd32(ctx, GR_PACKET) + 48u) & ~15u;
        uint32_t tbl = ee_rd32(ctx, GR_VALUES), n = 0;
        uint32_t lo = ee_rd32(ctx, GR_DIRTY), hi = ee_rd32(ctx, GR_DIRTY + 4u);
        uint32_t o = p + 48u;
        while (n < 16u) {
            /* the highest bit set, the low word's first */
            uint32_t i;
            if (lo) {
                i = 31u - (uint32_t)__builtin_clz(lo);
                lo ^= 1u << i;
            } else if (hi) {
                i = 31u - (uint32_t)__builtin_clz(hi);
                hi ^= 1u << i;
                i += 32u;
            } else {
                more = 0;
                break;
            }
            uint32_t *d = (uint32_t *)(void *)(ram + o);
            const uint32_t *v = (const uint32_t *)(const void *)(ram + tbl) + i * 2u;
            d[0] = v[0];
            d[1] = v[1];
            d[2] = ram[GR_ADDR + i];
            d[3] = 0;
            o += 16u;
            n++;
        }
        ee_wr32(ctx, GR_DIRTY, lo);
        ee_wr32(ctx, GR_DIRTY + 4u, hi);
        loops(ctx, n + (uint32_t)!more);
        if (n) {
            ee_wr16(ctx, 0x003f90f0u, (uint16_t)(n + 3u));
            ee_wr8(ctx, 0x0047c54eu, (uint8_t)(n + 1u));
            ram[0x003f90e7u] = (uint8_t)((ram[0x003f90e7u] & 15u) | n << 4);
            uint32_t b = ee_rd32(ctx, GR_PACKET);
            qcpy(ram + p, ram + 0x003f90f0u, 16);
            qcpy(ram + p + 16, ram + 0x0047c540u, 16);
            qcpy(ram + p + 32, ram + 0x003f90e0u, 16);
            qcpy(ram + o, ram + 0x0047c550u, 16);
            ee_wr32(ctx, b + 48u, o + 16u);
            if (o + 16u >= ee_rd32(ctx, b + 40u))
                gr_flush(ctx, 1);
        }
        loops(ctx, (uint32_t)more);
    }
}

/* 0024db90: the a0 registers listed at a1; a2: send a full buffer */
void hle_0024db90(EECtx *ctx)
{
    int32_t left = ctx->r[4].sw[0];
    uint32_t list = ctx->r[5].w[0], send = ctx->r[6].w[0];
    while (left > 0) {
        loops(ctx, 1);
        uint32_t n = left < 16 ? (uint32_t)left : 16u;
        uint32_t b = ee_rd32(ctx, GR_PACKET2), p = ee_rd32(ctx, b + 48u);
        uint32_t tbl = ee_rd32(ctx, GR_VALUES), o = p + 32u;
        uint64_t regs = 0;
        ee_wr16(ctx, 0x003f9180u, (uint16_t)(n + 1u));
        for (uint32_t k = 0; k < 16u; k += 4)
            ee_wr32(ctx, p + k, ee_rd32(ctx, 0x003f9180u + k));
        ee_wr64(ctx, p + 16u,
                (ee_rd64(ctx, 0x003f9190u) & 0x0fffffffffffffffull) |
                (uint64_t)(n & 15u) << 60);
        for (uint32_t i = 0; i < n; i++, o += 16u) {
            uint32_t r = ee_rd32(ctx, list + i * 4u);
            ee_wr64(ctx, o, ee_rd64(ctx, tbl + r * 8u));
            ee_wr64(ctx, o + 8u, ee_rd8(ctx, GR_ADDR + r));
            regs |= 14ull << (i * 4u);
        }
        loops(ctx, n);
        /* (16 registers: a shift of 64, which DSLLV takes as 0) */
        ee_wr64(ctx, p + 24u, regs | ~0ull << (n * 4u & 63u));
        ee_wr32(ctx, b + 48u, o);
        if (send && o >= ee_rd32(ctx, b + 40u))
            gr_flush(ctx, 2);
        left -= (int32_t)n;
        list += n * 4u;
    }
}
