/*
 * ee_ops.h -- inline helpers the generated C is written in terms of.
 *
 * Memory: main RAM (addresses below 32 MB) is accessed directly through
 * ctx->ram; everything else (mirrors, scratchpad, hardware registers) goes to
 * the runtime's ee_mem_*_slow(). Guest and host are both little endian.
 *
 * Floats: the EE FPU and VU have no infinities, NaNs or denormals and round
 * toward zero. The helpers here compute in host IEEE single precision and
 * then, with EE_FPU_CLAMP (default 0: not exact, by choice -- the check
 * costs a VFP-to-core transfer per result, and no result overflowed in the
 * Free Battle bench run), replace an infinity or NaN result by
 * +/-FLT_MAX with its sign; division (div.s, vdiv, rsqrt) by zero or by a
 * denormal gives +/-FLT_MAX by the XOR of the signs; square roots take the
 * root of the magnitude. Rounding is the host's mode: a runtime that wants
 * the EE's truncation sets round-toward-zero (ARM FPSCR.RMode = 3, host
 * fesetround(FE_TOWARDZERO)); FPSCR.FZ gives the EE's flush of denormals.
 * See docs/ygo/recomp.md.
 */
#ifndef EE_OPS_H
#define EE_OPS_H

#include <string.h>
#include <math.h>
#include "ee_ctx.h"
#include "ee_prof.h"

#if defined(__GNUC__)
#define EE_LIKELY(x)   __builtin_expect(!!(x), 1)
#define EE_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define EE_INLINE      static inline __attribute__((always_inline))
#else
#define EE_LIKELY(x)   (x)
#define EE_UNLIKELY(x) (x)
#define EE_INLINE      static inline
#endif

#ifndef EE_FPU_CLAMP
#define EE_FPU_CLAMP 0
#endif

/* Hook at every backward branch (a loop's back edge): a runtime that needs
 * to preempt busy-wait loops (vsync flags polled in RAM) defines it. */
#ifndef EE_LOOP_HOOK
#define EE_LOOP_HOOK(ctx) ((void)0)
#endif

/* Hook at every function entry (after the declarations): for call tracing
 * and probes in a debugging runtime. */
#ifndef EE_FUNC_ENTRY
#define EE_FUNC_ENTRY(ctx, addr) ((void)0)
#endif
/* before a call through a pointer: its pc, for messages */
#ifndef EE_CALL_PC
#define EE_CALL_PC(ctx, addr) ((ctx)->pc = (addr))
#endif

#define R(n) (ctx->r[n])

/* ---- memory -------------------------------------------------------- */

#define EE_LOAD(T, N)                                                   \
EE_INLINE T ee_rd##N(EECtx *c, uint32_t a) {                            \
    T v;                                                                \
    if (EE_LIKELY(a < EE_RAM_SIZE)) { memcpy(&v, c->ram + a, sizeof v); \
        return v; }                                                     \
    return (T)ee_mem_read_slow(c, a, (int)sizeof v);                    \
}
#define EE_STORE(T, N)                                                  \
EE_INLINE void ee_wr##N(EECtx *c, uint32_t a, T v) {                    \
    if (EE_LIKELY(a < EE_RAM_SIZE)) { memcpy(c->ram + a, &v, sizeof v); \
        return; }                                                       \
    ee_mem_write_slow(c, a, (uint64_t)v, (int)sizeof v);                \
}
EE_LOAD(uint8_t, 8)
EE_LOAD(uint16_t, 16)
EE_LOAD(uint32_t, 32)
EE_LOAD(uint64_t, 64)
EE_STORE(uint8_t, 8)
EE_STORE(uint16_t, 16)
EE_STORE(uint32_t, 32)
EE_STORE(uint64_t, 64)

EE_INLINE void ee_rd128(EECtx *c, uint32_t a, ee_u128 *out) {
    a &= ~15u;
    if (EE_LIKELY(a < EE_RAM_SIZE)) { memcpy(out, c->ram + a, 16); return; }
    ee_mem_read128_slow(c, a, out);
}
EE_INLINE void ee_wr128(EECtx *c, uint32_t a, const ee_u128 *v) {
    a &= ~15u;
    if (EE_LIKELY(a < EE_RAM_SIZE)) { memcpy(c->ram + a, v, 16); return; }
    ee_mem_write128_slow(c, a, v);
}

/*
 * The accesses as memform.py writes them in the generated functions: `ram`
 * is the function's own copy of ctx->ram (a store to guest memory may alias
 * ctx->ram itself as far as the compiler knows, so it read it again for
 * every access), b the base register and o the offset.
 *   _s  b is sp, which is always in RAM: no test
 *   _o  the base is tested, not the sum: one test does for the accesses
 *       through a base that follow each other. A sum outside RAM from a base
 *       inside it would take an object across RAM's end: the host's
 *       allocation has EE_RAM_PAD bytes on each side of it (boot.c).
 */
#define EE_MEMFORM(T, N)                                                \
EE_INLINE T ee_rd##N##_s(const uint8_t *ram, uint32_t a) {              \
    T v;                                                                \
    memcpy(&v, ram + a, sizeof v);                                      \
    return v;                                                           \
}                                                                       \
EE_INLINE void ee_wr##N##_s(uint8_t *ram, uint32_t a, T v) {            \
    memcpy(ram + a, &v, sizeof v);                                      \
}                                                                       \
EE_INLINE T ee_rd##N##_o(EECtx *c, const uint8_t *ram, uint32_t b,      \
                         int32_t o) {                                   \
    T v;                                                                \
    if (EE_LIKELY(b < EE_RAM_SIZE)) {                                   \
        memcpy(&v, ram + b + o, sizeof v);                              \
        return v;                                                       \
    }                                                                   \
    return (T)ee_mem_read_slow(c, b + (uint32_t)o, (int)sizeof v);      \
}                                                                       \
EE_INLINE void ee_wr##N##_o(EECtx *c, uint8_t *ram, uint32_t b,         \
                            int32_t o, T v) {                           \
    if (EE_LIKELY(b < EE_RAM_SIZE)) {                                   \
        memcpy(ram + b + o, &v, sizeof v);                              \
        return;                                                         \
    }                                                                   \
    ee_mem_write_slow(c, b + (uint32_t)o, (uint64_t)v, (int)sizeof v);  \
}
EE_MEMFORM(uint8_t, 8)
EE_MEMFORM(uint16_t, 16)
EE_MEMFORM(uint32_t, 32)
EE_MEMFORM(uint64_t, 64)

/* SQ / LQ of a register whose low half the function keeps in a local
 * (regcache.py): the same bytes as ee_wr128 / ee_rd128 */
EE_INLINE void ee_wr128_lh(EECtx *c, uint32_t a, uint64_t lo, uint64_t hi) {
    a &= ~15u;
    if (EE_LIKELY(a < EE_RAM_SIZE)) {
        memcpy(c->ram + a, &lo, 8);
        memcpy(c->ram + a + 8, &hi, 8);
        return;
    }
    ee_u128 v;
    v.d[0] = lo;
    v.d[1] = hi;
    ee_mem_write128_slow(c, a, &v);
}
EE_INLINE uint64_t ee_rd128_lh(EECtx *c, uint32_t a, uint64_t *hi) {
    a &= ~15u;
    uint64_t lo;
    if (EE_LIKELY(a < EE_RAM_SIZE)) {
        memcpy(&lo, c->ram + a, 8);
        memcpy(hi, c->ram + a + 8, 8);
        return lo;
    }
    ee_u128 v;
    ee_mem_read128_slow(c, a, &v);
    *hi = v.d[1];
    return v.d[0];
}

/* Unaligned pairs, little endian. lwl sign-extends; lwr sign-extends only a
 * whole word (shift 0) and otherwise keeps bits 63..32, as the R5900 does. */
EE_INLINE uint64_t ee_lwl(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 3u) * 8u;
    uint32_t m = ee_rd32(c, a & ~3u);
    uint32_t v = ((uint32_t)rt & (0x00FFFFFFu >> sh)) | (m << (24u - sh));
    return (uint64_t)(int64_t)(int32_t)v;
}
EE_INLINE uint64_t ee_lwr(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 3u) * 8u;
    uint32_t m = ee_rd32(c, a & ~3u);
    if (sh == 0) return (uint64_t)(int64_t)(int32_t)m;
    return (rt & 0xFFFFFFFF00000000ull) |
           (((uint32_t)rt & ~(0xFFFFFFFFu >> sh)) | (m >> sh));
}
EE_INLINE uint64_t ee_ldl(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 7u) * 8u;
    uint64_t m = ee_rd64(c, a & ~7u);
    return (rt & (0x00FFFFFFFFFFFFFFull >> sh)) | (m << (56u - sh));
}
EE_INLINE uint64_t ee_ldr(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 7u) * 8u;
    uint64_t m = ee_rd64(c, a & ~7u);
    return (rt & ~(0xFFFFFFFFFFFFFFFFull >> sh)) | (m >> sh);
}
EE_INLINE void ee_swl(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 3u) * 8u;
    uint32_t m = ee_rd32(c, a & ~3u);
    ee_wr32(c, a & ~3u, (m & (0xFFFFFF00u << sh)) | ((uint32_t)rt >> (24u - sh)));
}
EE_INLINE void ee_swr(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 3u) * 8u;
    uint32_t m = ee_rd32(c, a & ~3u);
    ee_wr32(c, a & ~3u, (m & (0x00FFFFFFu >> (24u - sh))) | ((uint32_t)rt << sh));
}
EE_INLINE void ee_sdl(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 7u) * 8u;
    uint64_t m = ee_rd64(c, a & ~7u);
    ee_wr64(c, a & ~7u, (m & (0xFFFFFFFFFFFFFF00ull << sh)) | (rt >> (56u - sh)));
}
EE_INLINE void ee_sdr(EECtx *c, uint32_t a, uint64_t rt) {
    unsigned sh = (a & 7u) * 8u;
    uint64_t m = ee_rd64(c, a & ~7u);
    ee_wr64(c, a & ~7u, (m & (0x00FFFFFFFFFFFFFFull >> (56u - sh))) | (rt << sh));
}

/* ---- integer -------------------------------------------------------- */

#define EE_S32(x) ((uint64_t)(int64_t)(int32_t)(uint32_t)(x))

/* div/divu on pipeline `p` (0: HI/LO, 1: HI1/LO1). The EE's results for a
 * zero divisor: LO = -1 (or 1 for a negative dividend; 0xFFFFFFFF for divu),
 * HI = the dividend. INT_MIN / -1 gives INT_MIN, remainder 0. */
EE_INLINE void ee_div(EECtx *c, int p, int32_t a, int32_t b) {
    int32_t q, r;
    if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
    else if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
    else { q = a / b; r = a % b; }
    c->lo.d[p] = EE_S32(q);
    c->hi.d[p] = EE_S32(r);
}
EE_INLINE void ee_divu(EECtx *c, int p, uint32_t a, uint32_t b) {
    uint32_t q, r;
    if (b == 0) { q = 0xFFFFFFFFu; r = a; }
    else { q = a / b; r = a % b; }
    c->lo.d[p] = EE_S32(q);
    c->hi.d[p] = EE_S32(r);
}
EE_INLINE uint64_t ee_mult(EECtx *c, int p, int32_t a, int32_t b) {
    int64_t v = (int64_t)a * b;
    c->lo.d[p] = EE_S32(v);
    c->hi.d[p] = EE_S32((uint64_t)v >> 32);
    return c->lo.d[p];
}
EE_INLINE uint64_t ee_multu(EECtx *c, int p, uint32_t a, uint32_t b) {
    uint64_t v = (uint64_t)a * b;
    c->lo.d[p] = EE_S32(v);
    c->hi.d[p] = EE_S32(v >> 32);
    return c->lo.d[p];
}
/* madd/maddu: HI:LO's low words as one 64-bit accumulator */
EE_INLINE uint64_t ee_madd(EECtx *c, int p, int32_t a, int32_t b) {
    uint64_t acc = ((uint64_t)c->hi.w[2 * p] << 32) | c->lo.w[2 * p];
    acc += (uint64_t)((int64_t)a * b);
    c->lo.d[p] = EE_S32(acc);
    c->hi.d[p] = EE_S32(acc >> 32);
    return c->lo.d[p];
}
EE_INLINE uint64_t ee_maddu(EECtx *c, int p, uint32_t a, uint32_t b) {
    uint64_t acc = ((uint64_t)c->hi.w[2 * p] << 32) | c->lo.w[2 * p];
    acc += (uint64_t)a * b;
    c->lo.d[p] = EE_S32(acc);
    c->hi.d[p] = EE_S32(acc >> 32);
    return c->lo.d[p];
}

/* ---- COP1 / VU float ------------------------------------------------ */

EE_INLINE float ee_f(uint32_t u) { ee_f32 x; x.u = u; return x.f; }
EE_INLINE uint32_t ee_u(float f) { ee_f32 x; x.f = f; return x.u; }

EE_INLINE float ee_fclamp(float v) {
#if EE_FPU_CLAMP
    ee_f32 x; x.f = v;
    if (EE_UNLIKELY((x.u & 0x7F800000u) == 0x7F800000u))
        x.u = (x.u & 0x80000000u) | 0x7F7FFFFFu;
    return x.f;
#else
    return v;
#endif
}
EE_INLINE float ee_fadd(float a, float b) { return ee_fclamp(a + b); }
EE_INLINE float ee_fsub(float a, float b) { return ee_fclamp(a - b); }
EE_INLINE float ee_fmul(float a, float b) { return ee_fclamp(a * b); }
EE_INLINE float ee_fdiv(float a, float b) {
    ee_f32 x, y, r; x.f = a; y.f = b;
    if (EE_UNLIKELY((y.u & 0x7F800000u) == 0)) {
        r.u = ((x.u ^ y.u) & 0x80000000u) | 0x7F7FFFFFu;
        return r.f;
    }
    return ee_fclamp(a / b);
}
EE_INLINE float ee_fsqrt(float a) { return sqrtf(fabsf(a)); }
EE_INLINE float ee_frsqrt(float a, float b) {
    ee_f32 x, y, r; x.f = a; y.f = b;
    if (EE_UNLIKELY((y.u & 0x7F800000u) == 0)) {
        r.u = ((x.u ^ y.u) & 0x80000000u) | 0x7F7FFFFFu;
        return r.f;
    }
    return ee_fclamp(a / sqrtf(fabsf(b)));
}
/* cvt.w.s / vftoi: truncate, saturating by sign (|v| >= 2^31 or an
 * infinity/NaN pattern, which the EE reads as a huge number) */
EE_INLINE int32_t ee_cvtws(float v) {
    ee_f32 x; x.f = v;
    if ((x.u & 0x7F800000u) >= 0x4F000000u)
        return (x.u & 0x80000000u) ? INT32_MIN : INT32_MAX;
    return (int32_t)v;
}
EE_INLINE float ee_fmax(float a, float b) { return a < b ? b : a; }
EE_INLINE float ee_fmin(float a, float b) { return b < a ? b : a; }

#define EE_FCC (1u << 23)
#define EE_SETFCC(ctx, cond) \
    ((ctx)->fcr31 = (cond) ? ((ctx)->fcr31 | EE_FCC) : ((ctx)->fcr31 & ~EE_FCC))

static const ee_vf ee_vf0 = {{0.0f, 0.0f, 0.0f, 1.0f}};

/* vclipw.xyz: six flags +x -x +y -y +z -z against |w|, shifted in above
 * the three older sets (vi18 keeps 24 bits) */
EE_INLINE void ee_vclip(EECtx *c, const ee_vf *s, float w) {
    float lim = fabsf(w);
    uint32_t fl = 0;
    int k;
    for (k = 0; k < 3; k++) {
        if (s->f[k] > lim) fl |= 1u << (2 * k);
        if (s->f[k] < -lim) fl |= 2u << (2 * k);
    }
    c->vi[EE_VI_CLIP].u = ((c->vi[EE_VI_CLIP].u << 6) | fl) & 0xFFFFFFu;
}
/* VU R register (vrnext): the 23-bit LFSR PCSX2 uses */
EE_INLINE uint32_t ee_vrnext(uint32_t r) {
    uint32_t x = (r >> 4) & 1u, y = (r >> 22) & 1u;
    r = (r << 1) ^ x ^ y;
    return (r & 0x7FFFFFu) | 0x3F800000u;
}

/* ---- MMI ------------------------------------------------------------ */

EE_INLINE int32_t ee_sat32(int64_t v) {
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
}
EE_INLINE int16_t ee_sat16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}
EE_INLINE int8_t ee_sat8(int32_t v) {
    return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v;
}

#define EE_MMI_LANES(name, n, field, expr)                                   \
EE_INLINE void ee_##name(ee_u128 *d, ee_u128 s, ee_u128 t) {                 \
    ee_u128 r; int i;                                                        \
    for (i = 0; i < n; i++) r.field[i] = (expr);                             \
    *d = r;                                                                  \
}
EE_MMI_LANES(paddw, 4, w, s.w[i] + t.w[i])
EE_MMI_LANES(psubw, 4, w, s.w[i] - t.w[i])
EE_MMI_LANES(pcgtw, 4, w, s.sw[i] > t.sw[i] ? 0xFFFFFFFFu : 0u)
EE_MMI_LANES(pmaxw, 4, sw, s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i])
EE_MMI_LANES(paddh, 8, h, (uint16_t)(s.h[i] + t.h[i]))
EE_MMI_LANES(psubh, 8, h, (uint16_t)(s.h[i] - t.h[i]))
EE_MMI_LANES(pcgth, 8, h, s.sh[i] > t.sh[i] ? 0xFFFFu : 0u)
EE_MMI_LANES(pmaxh, 8, sh, s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i])
EE_MMI_LANES(paddb, 16, b, (uint8_t)(s.b[i] + t.b[i]))
EE_MMI_LANES(psubb, 16, b, (uint8_t)(s.b[i] - t.b[i]))
EE_MMI_LANES(pcgtb, 16, b, s.sb[i] > t.sb[i] ? 0xFFu : 0u)
EE_MMI_LANES(paddsw, 4, sw, ee_sat32((int64_t)s.sw[i] + t.sw[i]))
EE_MMI_LANES(psubsw, 4, sw, ee_sat32((int64_t)s.sw[i] - t.sw[i]))
EE_MMI_LANES(paddsh, 8, sh, ee_sat16((int32_t)s.sh[i] + t.sh[i]))
EE_MMI_LANES(psubsh, 8, sh, ee_sat16((int32_t)s.sh[i] - t.sh[i]))
EE_MMI_LANES(paddsb, 16, sb, ee_sat8((int32_t)s.sb[i] + t.sb[i]))
EE_MMI_LANES(psubsb, 16, sb, ee_sat8((int32_t)s.sb[i] - t.sb[i]))
EE_MMI_LANES(pceqw, 4, w, s.w[i] == t.w[i] ? 0xFFFFFFFFu : 0u)
EE_MMI_LANES(pminw, 4, sw, s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i])
EE_MMI_LANES(pceqh, 8, h, s.h[i] == t.h[i] ? 0xFFFFu : 0u)
EE_MMI_LANES(pminh, 8, sh, s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i])
EE_MMI_LANES(pceqb, 16, b, s.b[i] == t.b[i] ? 0xFFu : 0u)
EE_MMI_LANES(padduw, 4, w, (uint64_t)s.w[i] + t.w[i] > 0xFFFFFFFFull
             ? 0xFFFFFFFFu : s.w[i] + t.w[i])
EE_MMI_LANES(psubuw, 4, w, s.w[i] > t.w[i] ? s.w[i] - t.w[i] : 0u)
EE_MMI_LANES(padduh, 8, h, (uint32_t)s.h[i] + t.h[i] > 0xFFFFu
             ? 0xFFFFu : (uint16_t)(s.h[i] + t.h[i]))
EE_MMI_LANES(psubuh, 8, h, s.h[i] > t.h[i] ? (uint16_t)(s.h[i] - t.h[i]) : 0u)
EE_MMI_LANES(paddub, 16, b, (uint32_t)s.b[i] + t.b[i] > 0xFFu
             ? 0xFFu : (uint8_t)(s.b[i] + t.b[i]))
EE_MMI_LANES(psubub, 16, b, s.b[i] > t.b[i] ? (uint8_t)(s.b[i] - t.b[i]) : 0u)
EE_MMI_LANES(pand, 2, d, s.d[i] & t.d[i])
EE_MMI_LANES(por, 2, d, s.d[i] | t.d[i])
EE_MMI_LANES(pxor, 2, d, s.d[i] ^ t.d[i])
EE_MMI_LANES(pnor, 2, d, ~(s.d[i] | t.d[i]))
/* the "rd, rt" ones ignore s */
EE_MMI_LANES(pabsw, 4, w, t.sw[i] == INT32_MIN ? 0x7FFFFFFFu
             : (uint32_t)(t.sw[i] < 0 ? -t.sw[i] : t.sw[i]))
EE_MMI_LANES(pabsh, 8, h, t.sh[i] == -32768 ? 0x7FFFu
             : (uint16_t)(t.sh[i] < 0 ? -t.sh[i] : t.sh[i]))
EE_MMI_LANES(pext5, 4, w, ((t.w[i] & 0x1Fu) << 3) | ((t.w[i] & 0x3E0u) << 6)
             | ((t.w[i] & 0x7C00u) << 9) | ((t.w[i] & 0x8000u) << 16))
EE_MMI_LANES(ppac5, 4, w, ((t.w[i] >> 3) & 0x1Fu) | ((t.w[i] >> 6) & 0x3E0u)
             | ((t.w[i] >> 9) & 0x7C00u) | ((t.w[i] >> 16) & 0x8000u))
EE_MMI_LANES(padsbh, 8, h, i < 4 ? (uint16_t)(s.h[i] - t.h[i])
             : (uint16_t)(s.h[i] + t.h[i]))

/* interleaves and packs */
EE_MMI_LANES(pextlw, 4, w, (i & 1) ? s.w[i >> 1] : t.w[i >> 1])
EE_MMI_LANES(pextuw, 4, w, (i & 1) ? s.w[2 + (i >> 1)] : t.w[2 + (i >> 1)])
EE_MMI_LANES(pextlh, 8, h, (i & 1) ? s.h[i >> 1] : t.h[i >> 1])
EE_MMI_LANES(pextuh, 8, h, (i & 1) ? s.h[4 + (i >> 1)] : t.h[4 + (i >> 1)])
EE_MMI_LANES(pextlb, 16, b, (i & 1) ? s.b[i >> 1] : t.b[i >> 1])
EE_MMI_LANES(pextub, 16, b, (i & 1) ? s.b[8 + (i >> 1)] : t.b[8 + (i >> 1)])
EE_MMI_LANES(ppacw, 4, w, i < 2 ? t.w[2 * i] : s.w[2 * (i - 2)])
EE_MMI_LANES(ppach, 8, h, i < 4 ? t.h[2 * i] : s.h[2 * (i - 4)])
EE_MMI_LANES(ppacb, 16, b, i < 8 ? t.b[2 * i] : s.b[2 * (i - 8)])
EE_MMI_LANES(pinth, 8, h, (i & 1) ? s.h[4 + (i >> 1)] : t.h[i >> 1])
EE_MMI_LANES(pinteh, 8, h, (i & 1) ? s.h[i - 1] : t.h[i])
EE_MMI_LANES(pcpyld, 2, d, i ? s.d[0] : t.d[0])
EE_MMI_LANES(pcpyud, 2, d, i ? t.d[1] : s.d[1])
EE_MMI_LANES(pcpyh, 8, h, t.h[i & 4])
EE_MMI_LANES(pexeh, 8, h, t.h[(i & 4) | ((i & 1) ? (i & 3) : (2 - (i & 3)))])
EE_MMI_LANES(prevh, 8, h, t.h[(i & 4) | (3 - (i & 3))])
EE_MMI_LANES(pexch, 8, h, t.h[(i & 4) | ((i & 3) == 1 ? 2 : (i & 3) == 2 ? 1 : (i & 3))])
EE_MMI_LANES(pexew, 4, w, t.w[i == 0 ? 2 : i == 2 ? 0 : i])
EE_MMI_LANES(pexcw, 4, w, t.w[i == 1 ? 2 : i == 2 ? 1 : i])
EE_MMI_LANES(prot3w, 4, w, t.w[i == 0 ? 1 : i == 1 ? 2 : i == 2 ? 0 : 3])

/* plzcw: leading bits equal to the sign, minus one, for the two low words */
EE_INLINE uint32_t ee_clz32(uint32_t v) {
    uint32_t n = 0;
    if (!v) return 32;
#if defined(__GNUC__)
    n = (uint32_t)__builtin_clz(v);
#else
    while (!(v & 0x80000000u)) { v <<= 1; n++; }
#endif
    return n;
}
EE_INLINE void ee_plzcw(ee_u128 *d, ee_u128 s) {
    int i;
    for (i = 0; i < 2; i++) {
        uint32_t v = s.w[i];
        if (v & 0x80000000u) v = ~v;
        d->w[i] = ee_clz32(v) - 1u;
    }
}

/* shifts by the sa field */
#define EE_MMI_SHIFT(name, n, field, expr)                                  \
EE_INLINE void ee_##name(ee_u128 *d, ee_u128 t, unsigned sa) {              \
    ee_u128 r; int i;                                                       \
    for (i = 0; i < n; i++) r.field[i] = (expr);                            \
    *d = r;                                                                 \
}
EE_MMI_SHIFT(psllh, 8, h, (uint16_t)(t.h[i] << (sa & 15)))
EE_MMI_SHIFT(psrlh, 8, h, (uint16_t)(t.h[i] >> (sa & 15)))
EE_MMI_SHIFT(psrah, 8, sh, (int16_t)(t.sh[i] >> (sa & 15)))
EE_MMI_SHIFT(psllw, 4, w, t.w[i] << (sa & 31))
EE_MMI_SHIFT(psrlw, 4, w, t.w[i] >> (sa & 31))
EE_MMI_SHIFT(psraw, 4, sw, t.sw[i] >> (sa & 31))

/* variable shifts of words 0 and 2, results sign-extended to 64 bits */
EE_INLINE void ee_psllvw(ee_u128 *d, ee_u128 s, ee_u128 t) {
    d->d[0] = EE_S32(t.w[0] << (s.w[0] & 31));
    d->d[1] = EE_S32(t.w[2] << (s.w[2] & 31));
}
EE_INLINE void ee_psrlvw(ee_u128 *d, ee_u128 s, ee_u128 t) {
    d->d[0] = EE_S32(t.w[0] >> (s.w[0] & 31));
    d->d[1] = EE_S32(t.w[2] >> (s.w[2] & 31));
}
EE_INLINE void ee_psravw(ee_u128 *d, ee_u128 s, ee_u128 t) {
    d->d[0] = EE_S32(t.sw[0] >> (s.w[0] & 31));
    d->d[1] = EE_S32(t.sw[2] >> (s.w[2] & 31));
}

/* qfsrv: rs:rt (256 bits) shifted right by SA bytes, the low 128 kept */
EE_INLINE void ee_qfsrv(ee_u128 *d, ee_u128 s, ee_u128 t, uint32_t sa) {
    uint8_t tmp[32];
    memcpy(tmp, t.b, 16);
    memcpy(tmp + 16, s.b, 16);
    memcpy(d->b, tmp + (sa & 15), 16);
}

/* HI/LO users */
EE_INLINE void ee_pmulth(EECtx *c, ee_u128 *d, ee_u128 s, ee_u128 t, int acc,
                         int sub) {
    int32_t p[8];
    int i;
    for (i = 0; i < 8; i++) p[i] = (int32_t)s.sh[i] * t.sh[i];
    if (sub) for (i = 0; i < 8; i++) p[i] = -p[i];
    if (acc) {
        c->lo.w[0] += (uint32_t)p[0]; c->lo.w[1] += (uint32_t)p[1];
        c->hi.w[0] += (uint32_t)p[2]; c->hi.w[1] += (uint32_t)p[3];
        c->lo.w[2] += (uint32_t)p[4]; c->lo.w[3] += (uint32_t)p[5];
        c->hi.w[2] += (uint32_t)p[6]; c->hi.w[3] += (uint32_t)p[7];
    } else {
        c->lo.w[0] = (uint32_t)p[0]; c->lo.w[1] = (uint32_t)p[1];
        c->hi.w[0] = (uint32_t)p[2]; c->hi.w[1] = (uint32_t)p[3];
        c->lo.w[2] = (uint32_t)p[4]; c->lo.w[3] = (uint32_t)p[5];
        c->hi.w[2] = (uint32_t)p[6]; c->hi.w[3] = (uint32_t)p[7];
    }
    if (d) {
        d->w[0] = c->lo.w[0]; d->w[1] = c->hi.w[0];
        d->w[2] = c->lo.w[2]; d->w[3] = c->hi.w[2];
    }
}
/* phmadh / phmsbh: pairwise sums (differences) of the halfword products;
 * the odd words get the higher product (inverted for phmsbh), per PCSX2 */
EE_INLINE void ee_phmadh(EECtx *c, ee_u128 *d, ee_u128 s, ee_u128 t, int sub) {
    int k;
    for (k = 0; k < 4; k++) {
        int32_t hi_p = (int32_t)s.sh[2 * k + 1] * t.sh[2 * k + 1];
        int32_t lo_p = (int32_t)s.sh[2 * k] * t.sh[2 * k];
        uint32_t v = sub ? (uint32_t)hi_p - (uint32_t)lo_p
                         : (uint32_t)hi_p + (uint32_t)lo_p;
        ee_u128 *dst = (k & 1) ? &c->hi : &c->lo;
        int wi = (k >> 1) * 2;
        dst->w[wi] = v;
        dst->w[wi + 1] = sub ? ~(uint32_t)hi_p : (uint32_t)hi_p;
    }
    if (d) {
        d->w[0] = c->lo.w[0]; d->w[1] = c->hi.w[0];
        d->w[2] = c->lo.w[2]; d->w[3] = c->hi.w[2];
    }
}
/* pmultw/pmaddw/pmsubw (signed) and pmultuw/pmadduw (unsigned), words 0
 * and 2; mode 0 = mult, 1 = madd, 2 = msub */
EE_INLINE void ee_pmultw(EECtx *c, ee_u128 *d, ee_u128 s, ee_u128 t, int mode,
                         int uns) {
    int n;
    for (n = 0; n < 2; n++) {
        uint64_t acc = ((uint64_t)c->hi.w[2 * n] << 32) | c->lo.w[2 * n];
        uint64_t p = uns ? (uint64_t)s.w[2 * n] * t.w[2 * n]
                         : (uint64_t)((int64_t)s.sw[2 * n] * t.sw[2 * n]);
        uint64_t v = mode == 0 ? p : mode == 1 ? acc + p : acc - p;
        c->lo.d[n] = EE_S32(v);
        c->hi.d[n] = EE_S32(v >> 32);
        if (d) d->d[n] = v;
    }
}
EE_INLINE void ee_pdivw(EECtx *c, ee_u128 s, ee_u128 t) {
    ee_div(c, 0, s.sw[0], t.sw[0]);
    ee_div(c, 1, s.sw[2], t.sw[2]);
}
EE_INLINE void ee_pdivuw(EECtx *c, ee_u128 s, ee_u128 t) {
    ee_divu(c, 0, s.w[0], t.w[0]);
    ee_divu(c, 1, s.w[2], t.w[2]);
}
EE_INLINE void ee_pdivbw(EECtx *c, ee_u128 s, ee_u128 t) {
    int i;
    int32_t b = t.sh[0];
    for (i = 0; i < 4; i++) {
        int32_t a = s.sw[i], q, r;
        if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
        else if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
        else { q = a / b; r = a % b; }
        c->lo.sw[i] = q;
        c->hi.sw[i] = (int16_t)r;
    }
}
EE_INLINE void ee_pmfhl(EECtx *c, ee_u128 *d, int fmt) {
    ee_u128 r, hi = c->hi, lo = c->lo;
    int i;
    switch (fmt) {
    case 0: /* .lw */
        r.w[0] = lo.w[0]; r.w[1] = hi.w[0]; r.w[2] = lo.w[2]; r.w[3] = hi.w[2];
        break;
    case 1: /* .uw */
        r.w[0] = lo.w[1]; r.w[1] = hi.w[1]; r.w[2] = lo.w[3]; r.w[3] = hi.w[3];
        break;
    case 2: /* .slw */
        for (i = 0; i < 2; i++)
            r.sd[i] = ee_sat32((int64_t)(((uint64_t)hi.w[2 * i] << 32)
                                         | lo.w[2 * i]));
        break;
    case 3: /* .lh */
        r.h[0] = lo.h[0]; r.h[1] = lo.h[2]; r.h[2] = hi.h[0]; r.h[3] = hi.h[2];
        r.h[4] = lo.h[4]; r.h[5] = lo.h[6]; r.h[6] = hi.h[4]; r.h[7] = hi.h[6];
        break;
    default: /* .sh */
        r.sh[0] = ee_sat16(lo.sw[0]); r.sh[1] = ee_sat16(lo.sw[1]);
        r.sh[2] = ee_sat16(hi.sw[0]); r.sh[3] = ee_sat16(hi.sw[1]);
        r.sh[4] = ee_sat16(lo.sw[2]); r.sh[5] = ee_sat16(lo.sw[3]);
        r.sh[6] = ee_sat16(hi.sw[2]); r.sh[7] = ee_sat16(hi.sw[3]);
        break;
    }
    *d = r;
}
EE_INLINE void ee_pmthl(EECtx *c, ee_u128 s) {
    c->lo.w[0] = s.w[0]; c->hi.w[0] = s.w[1];
    c->lo.w[2] = s.w[2]; c->hi.w[2] = s.w[3];
}

#endif /* EE_OPS_H */
