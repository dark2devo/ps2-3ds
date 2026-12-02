/*
 * ps2recomp/vu/vu_float.h -- the VU float model and the pipeline helpers,
 * inline, for the generated modules and vu_runtime.c.
 *
 * Model (docs/ygo/vu-microcode.md, "Float model"; the reference is
 * tools/vuemu.py, which does the same with exact integers):
 *   exponent 0 = zero (sign kept), exponent 255 = an ordinary number;
 *   add/sub/mul/div/sqrt = the exact result rounded toward zero to 24 bits;
 *   |r| >= 2^129 -> +-0x7fffffff (O), 0 < |r| < 2^-126 -> +-0 (U).
 *
 * The arithmetic runs in double precision, which holds every operand
 * (exponent 255 included) and every product exactly; sums are exact when
 * the exponents differ by at most 28 and are short-cut otherwise; one
 * double division/square root never lands on the wrong side of a 24-bit
 * boundary, so truncating the double gives the exact RZ result. No FPU
 * mode is touched; no compiler flag is needed beyond C99 (FP contraction
 * cannot change an exact product).
 */
#ifndef PS2RECOMP_VU_FLOAT_H
#define PS2RECOMP_VU_FLOAT_H

#include <math.h>
#include <string.h>
#include "vu_state.h"

#ifndef VU_INLINE
#  define VU_INLINE static inline
#endif

/* lane flags */
#define VU_FZ 1u
#define VU_FS 2u
#define VU_FU 4u
#define VU_FO 8u
#define VU_MAXF 0x7fffffffu
#define VU_ONE  0x3f800000u

VU_INLINE double vu_f2d(uint32_t b)       /* b: exponent != 0 */
{
    uint64_t d = ((uint64_t)(b & 0x80000000u) << 32) |
                 ((uint64_t)(((b >> 23) & 0xffu) + 896u) << 52) |
                 ((uint64_t)(b & 0x7fffffu) << 29);
    double r;
    memcpy(&r, &d, 8);
    return r;
}

VU_INLINE uint32_t vu_d2f(double x, unsigned *fl)
{
    uint64_t d;
    uint32_t s;
    int e;
    memcpy(&d, &x, 8);
    s = (uint32_t)(d >> 32) & 0x80000000u;
    e = (int)((d >> 52) & 0x7ffu);
    if (e == 0) {
        *fl = VU_FZ | (s ? VU_FS : 0u);
        return s;
    }
    e -= 896;
    if (e > 255) {
        *fl = VU_FO | (s ? VU_FS : 0u);
        return s | VU_MAXF;
    }
    if (e < 1) {
        *fl = VU_FU | VU_FZ | (s ? VU_FS : 0u);
        return s;
    }
    *fl = s ? VU_FS : 0u;
    return s | ((uint32_t)e << 23) | (uint32_t)((d >> 29) & 0x7fffffu);
}

VU_INLINE uint32_t vu_fadd(uint32_t a, uint32_t b, unsigned *fl)
{
    uint32_t ea = (a >> 23) & 0xffu, eb = (b >> 23) & 0xffu;
    int d;
    if (ea == 0 || eb == 0) {
        uint32_t r;
        if (ea == 0 && eb == 0) {
            r = a & b & 0x80000000u;
            *fl = VU_FZ | (r ? VU_FS : 0u);
            return r;
        }
        r = ea ? a : b;
        *fl = (r >> 31) ? VU_FS : 0u;
        return r;
    }
    d = (int)ea - (int)eb;
    if (d > 28 || d < -28) {
        uint32_t big = d > 0 ? a : b, small = d > 0 ? b : a;
        if (((big ^ small) & 0x80000000u) == 0) {
            *fl = (big >> 31) ? VU_FS : 0u;
            return big;
        }
        big -= 1u;                      /* the next magnitude down */
        if ((big & 0x7f800000u) == 0) {
            big &= 0x80000000u;
            *fl = VU_FU | VU_FZ | (big ? VU_FS : 0u);
            return big;
        }
        *fl = (big >> 31) ? VU_FS : 0u;
        return big;
    }
    return vu_d2f(vu_f2d(a) + vu_f2d(b), fl);
}

VU_INLINE uint32_t vu_fsub(uint32_t a, uint32_t b, unsigned *fl)
{
    return vu_fadd(a, b ^ 0x80000000u, fl);
}

VU_INLINE uint32_t vu_fmul(uint32_t a, uint32_t b, unsigned *fl)
{
    if ((a & 0x7f800000u) == 0 || (b & 0x7f800000u) == 0) {
        uint32_t s = (a ^ b) & 0x80000000u;
        *fl = VU_FZ | (s ? VU_FS : 0u);
        return s;
    }
    return vu_d2f(vu_f2d(a) * vu_f2d(b), fl);
}

VU_INLINE uint32_t vu_fmadd(uint32_t acc, uint32_t a, uint32_t b,
                            unsigned *fl)
{
    unsigned f;
    return vu_fadd(acc, vu_fmul(a, b, &f), fl);
}

VU_INLINE uint32_t vu_fmsub(uint32_t acc, uint32_t a, uint32_t b,
                            unsigned *fl)
{
    unsigned f;
    return vu_fsub(acc, vu_fmul(a, b, &f), fl);
}

/* MAX/MINI: sign-magnitude order on the raw bits, -0 below +0 */
VU_INLINE int32_t vu_key(uint32_t b)
{
    return (b >> 31) ? -(int32_t)(b & 0x7fffffffu) - 1 : (int32_t)b;
}
VU_INLINE uint32_t vu_fmax(uint32_t a, uint32_t b)
{
    return vu_key(a) >= vu_key(b) ? a : b;
}
VU_INLINE uint32_t vu_fmin(uint32_t a, uint32_t b)
{
    return vu_key(a) <= vu_key(b) ? a : b;
}

VU_INLINE uint32_t vu_ftoi(uint32_t b, int n)
{
    int e = (int)((b >> 23) & 0xffu), sh;
    uint32_t m, mag;
    if (e == 0)
        return 0;
    m = (b & 0x7fffffu) | 0x800000u;
    sh = e - 150 + n;
    if (sh >= 8)
        mag = 0xffffffffu;
    else if (sh >= 0)
        mag = m << sh;
    else if (sh > -32)
        mag = m >> -sh;
    else
        mag = 0;
    if (b >> 31)
        return mag >= 0x80000000u ? 0x80000000u : 0u - mag;
    return mag > 0x7fffffffu ? 0x7fffffffu : mag;
}

VU_INLINE int vu_bitlen(uint32_t m)
{
#if defined(__GNUC__)
    return m ? 32 - __builtin_clz(m) : 0;
#else
    int n = 0;
    while (m) { n++; m >>= 1; }
    return n;
#endif
}

VU_INLINE uint32_t vu_itof(uint32_t b, int n)
{
    uint32_t s = b & 0x80000000u, m, mant;
    int L, er;
    if (b == 0)
        return 0;
    m = s ? 0u - b : b;
    L = vu_bitlen(m);
    er = L - 1 - n + 127;
    mant = L >= 24 ? m >> (L - 24) : m << (24 - L);
    return s | ((uint32_t)er << 23) | (mant & 0x7fffffu);
}

VU_INLINE uint32_t vu_clipbits(uint32_t x, uint32_t y, uint32_t z,
                               uint32_t w)
{
    uint32_t wm = (w & 0x7f800000u) ? (w & 0x7fffffffu) : 0u, out = 0;
    uint32_t v[3];
    int k;
    v[0] = x; v[1] = y; v[2] = z;
    for (k = 0; k < 3; k++) {
        uint32_t m = (v[k] & 0x7f800000u) ? (v[k] & 0x7fffffffu) : 0u;
        if (m > wm)
            out |= 1u << (2 * k + (int)(v[k] >> 31));
    }
    return out;
}

/* DIV/SQRT/RSQRT: Q bits; *st = the status I (0x10) / D (0x20) bits */
VU_INLINE uint32_t vu_fdiv_raw(uint32_t a, uint32_t b)
{
    unsigned f;
    return vu_d2f(vu_f2d(a) / vu_f2d(b), &f);
}
VU_INLINE uint32_t vu_fsqrt_raw(uint32_t b)
{
    unsigned f;
    return vu_d2f(sqrt(vu_f2d(b & 0x7fffffffu)), &f);
}
VU_INLINE uint32_t vu_div(uint32_t a, uint32_t b, uint32_t *st)
{
    uint32_t s = (a ^ b) & 0x80000000u;
    if ((b & 0x7f800000u) == 0) {
        *st = (a & 0x7f800000u) == 0 ? 0x10u : 0x20u;
        return s | VU_MAXF;
    }
    *st = 0;
    if ((a & 0x7f800000u) == 0)
        return s;
    return vu_fdiv_raw(a, b);
}
VU_INLINE uint32_t vu_sqrt(uint32_t b, uint32_t *st)
{
    if ((b & 0x7f800000u) == 0) {
        *st = 0;
        return 0;
    }
    *st = (b >> 31) ? 0x10u : 0u;
    return vu_fsqrt_raw(b);
}
VU_INLINE uint32_t vu_rsqrt(uint32_t a, uint32_t b, uint32_t *st)
{
    if ((b & 0x7f800000u) == 0) {
        *st = (a & 0x7f800000u) == 0 ? 0x10u : 0x20u;
        return (a & 0x80000000u) | VU_MAXF;
    }
    *st = (b >> 31) ? 0x10u : 0u;
    if ((a & 0x7f800000u) == 0)
        return a & 0x80000000u;
    return vu_fdiv_raw(a, vu_fsqrt_raw(b));
}

/* MAC bits of one lane (k: 0 = x .. 3 = w) */
#define VU_MACL(k, fl) ((((fl) & 1u) << (3 - (k))) | \
                        ((((fl) >> 1) & 1u) << (7 - (k))) | \
                        ((((fl) >> 2) & 1u) << (11 - (k))) | \
                        ((((fl) >> 3) & 1u) << (15 - (k))))

/* ---- pipeline: results in flight, committed when their cycle comes ---- */

#define VU_DUE(t, r) ((int32_t)((uint32_t)(t) - (uint32_t)(r)) >= 0)

VU_INLINE void vu_syncfl(VUState *vu, uint32_t t)
{
    while (vu->fl_n && VU_DUE(t, vu->fl_ready[0])) {
        uint32_t mac = vu->fl_mac[0], z;
        uint32_t k;
        z = ((mac & 0x000fu) ? 1u : 0u) | ((mac & 0x00f0u) ? 2u : 0u) |
            ((mac & 0x0f00u) ? 4u : 0u) | ((mac & 0xf000u) ? 8u : 0u);
        vu->mac = mac;
        vu->status = (vu->status & ~0xfu) | z | (z << 6);
        for (k = 1; k < vu->fl_n; k++) {
            vu->fl_ready[k - 1] = vu->fl_ready[k];
            vu->fl_mac[k - 1] = vu->fl_mac[k];
        }
        vu->fl_n--;
    }
}

VU_INLINE void vu_synccl(VUState *vu, uint32_t t)
{
    while (vu->cl_n && VU_DUE(t, vu->cl_ready[0])) {
        uint32_t k;
        vu->clip = ((vu->clip << 6) | vu->cl_bits[0]) & 0xffffffu;
        for (k = 1; k < vu->cl_n; k++) {
            vu->cl_ready[k - 1] = vu->cl_ready[k];
            vu->cl_bits[k - 1] = vu->cl_bits[k];
        }
        vu->cl_n--;
    }
}

VU_INLINE void vu_syncq(VUState *vu, uint32_t t)
{
    if (vu->q_busy && VU_DUE(t, vu->q_ready)) {
        vu->q = vu->q_next;
        vu->status = (vu->status & ~0x30u) | vu->q_flags | (vu->q_flags << 6);
        vu->q_busy = 0;
    }
}

VU_INLINE void vu_syncp(VUState *vu, uint32_t t)
{
    if (vu->p_busy && VU_DUE(t, vu->p_ready)) {
        vu->p = vu->p_next;
        vu->p_busy = 0;
    }
}

VU_INLINE void vu_sync(VUState *vu, uint32_t t)
{
    vu_syncfl(vu, t);
    vu_synccl(vu, t);
    vu_syncq(vu, t);
    vu_syncp(vu, t);
}

VU_INLINE void vu_flpush(VUState *vu, uint32_t t, uint32_t mac)
{
    vu_syncfl(vu, t);
    vu->fl_ready[vu->fl_n] = t + 4u;
    vu->fl_mac[vu->fl_n] = mac;
    vu->fl_n++;
}

VU_INLINE void vu_clpush(VUState *vu, uint32_t t, uint32_t bits)
{
    vu_synccl(vu, t);
    vu->cl_ready[vu->cl_n] = t + 4u;
    vu->cl_bits[vu->cl_n] = bits;
    vu->cl_n++;
}

/* stall until Q (or P) is free; returns the (possibly later) cycle */
VU_INLINE uint32_t vu_waitq(VUState *vu, uint32_t t)
{
    if (vu->q_busy && !VU_DUE(t, vu->q_ready))
        t = vu->q_ready;
    vu_syncq(vu, t);
    return t;
}
VU_INLINE uint32_t vu_waitp(VUState *vu, uint32_t t)
{
    if (vu->p_busy && !VU_DUE(t, vu->p_ready))
        t = vu->p_ready;
    vu_syncp(vu, t);
    return t;
}

VU_INLINE void vu_setq(VUState *vu, uint32_t t, int lat, uint32_t v,
                       uint32_t st)
{
    vu->q_next = v;
    vu->q_flags = st;
    vu->q_ready = t + (uint32_t)lat;
    vu->q_busy = 1;
}

uint32_t vu_efu(int op, const uint32_t *v, int f);   /* vu_runtime.c */
enum { VU_EFU_ELENG, VU_EFU_ERLENG, VU_EFU_ERCPR, VU_EFU_EEXP,
       VU_EFU_ESADD, VU_EFU_ERSADD, VU_EFU_ESUM, VU_EFU_ESQRT,
       VU_EFU_ERSQRT };

VU_INLINE void vu_setp(VUState *vu, uint32_t t, int lat, uint32_t v)
{
    vu->p_next = v;
    vu->p_ready = t + (uint32_t)lat;
    vu->p_busy = 1;
}

/* ---- fast mode (vurecomp.py --fast): host float32 ------------------------
 *
 * The host's single-precision unit, run in round-toward-zero (the PC
 * runner and the 3DS set it for the EE FPU), computes the model's add, mul,
 * div and sqrt for operands and results of exponent 1..254: the exact
 * result rounded toward zero to 24 bits. What is left to fix up is the
 * PS2's lack of Inf/NaN/denormals: a result of exponent 255 (an exponent-255
 * operand -- a PS2 number, a host Inf or NaN -- or an overflow) is recomputed
 * by the exact model, a result of exponent 0 becomes a signed zero.
 * Differences from the exact mode: denormal operands (the PS2 reads them as
 * zero; the host as tiny numbers, unless it flushes them as the 3DS does),
 * and products of 2^128 or more without an exponent-255 operand (the host
 * stops at FLT_MAX). No MAC/status flags: the recompiler uses the exact
 * functions where a flag read can see the result.
 */
VU_INLINE float vu_bf(uint32_t b)
{
    float f;
    memcpy(&f, &b, 4);
    return f;
}
VU_INLINE uint32_t vu_fb(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

#if defined(__GNUC__)
#  define VU_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define VU_UNLIKELY(x) (x)
#endif

#if defined(__GNUC__)
#  define VU_XINLINE static inline __attribute__((always_inline))
#else
#  define VU_XINLINE static inline
#endif

/* the exact model, out of line (vu_runtime.c): the rare fall-backs */
uint32_t vu_xslow_add(uint32_t a, uint32_t b);
uint32_t vu_xslow_mul(uint32_t a, uint32_t b);
uint32_t vu_xslow_madd(uint32_t acc, uint32_t a, uint32_t b);

#define VU_XINF(r) (((r) & 0x7f800000u) == 0x7f800000u)

/* exponent 0 -> signed zero. The 3DS runs every thread that runs VU code
 * with the VFP in flush-to-zero mode (platform/3ds-ygo/game3ds.c,
 * set_fpscr): a result of exponent 0 is a signed zero already, so the
 * test would never change it. */
VU_XINLINE uint32_t vu_xz(uint32_t r)
{
#if defined(__3DS__)
    return r;
#else
    return (r & 0x7f800000u) ? r : (r & 0x80000000u);
#endif
}

VU_XINLINE uint32_t vu_xadd(uint32_t a, uint32_t b)
{
    uint32_t r = vu_fb(vu_bf(a) + vu_bf(b));
    if (VU_UNLIKELY(VU_XINF(r)))
        return vu_xslow_add(a, b);
    return vu_xz(r);
}
VU_XINLINE uint32_t vu_xsub(uint32_t a, uint32_t b)
{
    return vu_xadd(a, b ^ 0x80000000u);
}
VU_XINLINE uint32_t vu_xmul(uint32_t a, uint32_t b)
{
    uint32_t r = vu_fb(vu_bf(a) * vu_bf(b));
    if (VU_UNLIKELY(VU_XINF(r)))
        return vu_xslow_mul(a, b);
    return vu_xz(r);
}
/* acc + a*b, the product rounded first (no fused multiply-add: the
 * builds use -ffp-contract=off); an exponent-255 product or operand makes
 * the sum Inf/NaN too, so one test covers both. A product below 2^-126
 * is not flushed before the sum (it only matters when acc is 0 or
 * cancels, and then the sum is flushed). */
VU_XINLINE uint32_t vu_xmadd(uint32_t acc, uint32_t a, uint32_t b)
{
    float p = vu_bf(a) * vu_bf(b);
    uint32_t r = vu_fb(vu_bf(acc) + p);
    if (VU_UNLIKELY(VU_XINF(r)))
        return vu_xslow_madd(acc, a, b);
    return vu_xz(r);
}
VU_XINLINE uint32_t vu_xmsub(uint32_t acc, uint32_t a, uint32_t b)
{
    return vu_xmadd(acc, a ^ 0x80000000u, b);
}

/* FTOIn: below 2^31 after the scaling (exponent < 158 - n), the host's
 * conversion truncates like the VU (an exponent-0 operand gives 0); the
 * rest saturates, by the exact function. ITOFn: the host's conversion in
 * round toward zero, then an exact power-of-two scaling. */
VU_XINLINE uint32_t vu_xftoi(uint32_t b, int n)
{
    if (VU_UNLIKELY(((b >> 23) & 0xffu) >= (uint32_t)(158 - n)))
        return vu_ftoi(b, n);
    return (uint32_t)(int32_t)(vu_bf(b) * (float)(1 << n));
}
VU_XINLINE uint32_t vu_xitof(uint32_t b, int n)
{
    return vu_fb((float)(int32_t)b * (1.0f / (float)(1 << n)));
}

/* exponent 1..254 */
#define VU_XNORMAL(b) ((uint32_t)(((b) >> 23 & 0xffu) - 1u) < 254u)

VU_XINLINE uint32_t vu_xdiv(uint32_t a, uint32_t b, uint32_t *st)
{
    uint32_t r;
    if (VU_UNLIKELY(!VU_XNORMAL(a) || !VU_XNORMAL(b)))
        return vu_div(a, b, st);
    r = vu_fb(vu_bf(a) / vu_bf(b));
    if (VU_UNLIKELY(VU_XINF(r)))
        return vu_div(a, b, st);
    *st = 0;
    return vu_xz(r);
}
VU_XINLINE uint32_t vu_xsqrt(uint32_t b, uint32_t *st)
{
    if (VU_UNLIKELY(!VU_XNORMAL(b)))
        return vu_sqrt(b, st);
    *st = (b >> 31) ? 0x10u : 0u;
    return vu_fb(sqrtf(vu_bf(b & 0x7fffffffu)));
}
VU_XINLINE uint32_t vu_xrsqrt(uint32_t a, uint32_t b, uint32_t *st)
{
    uint32_t r;
    if (VU_UNLIKELY(!VU_XNORMAL(a) || !VU_XNORMAL(b)))
        return vu_rsqrt(a, b, st);
    r = vu_fb(vu_bf(a) / sqrtf(vu_bf(b & 0x7fffffffu)));
    if (VU_UNLIKELY(VU_XINF(r)))
        return vu_rsqrt(a, b, st);
    *st = (b >> 31) ? 0x10u : 0u;
    return vu_xz(r);
}

/* data memory: word index of lane x of qword a */
#define VU_QW(vu, a) (((((uint32_t)(a)) << 4) & (vu)->data_mask) >> 2)

#endif /* PS2RECOMP_VU_FLOAT_H */
