/*
 * ps2recomp/vu/vu_native.c -- hand-written C for the hottest VU1 modules
 * (docs/ygo/vu-microcode.md, "Native modules").
 *
 * The recompiled code runs the microcode pair by pair: the cycle counter,
 * the Q and clip pipelines, every lane of every op, each value moved
 * between the integer and the float registers to test its exponent. A
 * native module does the same transformation per vertex in plain float
 * code and then leaves VUState exactly as the recompiled module would:
 * every VF/VI register it writes (the software pipeline's read-ahead and
 * the lanes nothing reads included), ACC, I, Q and its flags, the clip
 * flag, the cycle counter, the budget, the data memory, the XGKICKs.
 *
 * It is selected by program identity: vu_exec calls it instead of the
 * generated block when the block entered is one of these library modules
 * (the upload map says which library code sits at the address; the whole
 * block is checked uploaded). A native module first checks what its
 * shortcut needs, and declines (returns VU_NATIVE_DECLINE, nothing
 * changed) when a case is outside it -- the recompiled block then runs:
 *
 * * nothing in flight from before the module that it could observe or
 *   that would land later than in the recompiled run (a Q/P result, a
 *   flag or clip result still pending at the module's first div);
 * * the buffers it reads and writes do not wrap around VU memory and do
 *   not overlap each other (the microcode reads ahead of its stores);
 * * every float operand of the arithmetic below a bound (exponent < 2^40,
 *   2^28 for the lighting chain), so that no result can reach exponent
 *   255: the fast mode's exact fall-back is never needed, and float32 in
 *   round-toward-zero plus the exponent-0 flush is the whole float model
 *   (vu_float.h, "fast mode"); on the 3DS the VFP's flush-to-zero does
 *   the flush;
 * * the vertex counts in range and the budget not running out.
 *
 * Arithmetic: each microcode op on each lane is one float op here, in
 * the same order and with the same operands, so the results are the
 * fast mode's bit for bit (the PC flushes exponent-0 results as the fast
 * mode's vu_xz does; a product inside madd is not flushed, as there).
 * vu_native_mode 2 runs both and compares (vu_native_check).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vu_state.h"
#include "vu_float.h"

int vu_native_mode = 1;
VUNativeStats vu_native_stats;
void (*vu_xgkick_tap)(VUState *vu, uint16_t addr);

/* ---- helpers --------------------------------------------------------- */

#define QWI(a) ((((uint32_t)(a)) & 0x3ffu) * 4u)   /* VU1: word index of qword a */

static inline float fl(uint32_t b)
{
    float f;
    memcpy(&f, &b, 4);
    return f;
}
static inline uint32_t fb(float f)
{
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

/* an exponent-0 result is a signed zero (vu_xz); the 3DS's VFP runs in
 * flush-to-zero mode, where it is one already */
#if defined(__3DS__)
#  define FZ(x) (x)
#else
static inline float FZ(float x)
{
    uint32_t b = fb(x);
    return (b & 0x7f800000u) ? x : fl(b & 0x80000000u);
}
#endif

/* exponent field >= e (e = 127 + n: |x| >= 2^n) */
#define BIG(b, e) (((b) & 0x7f800000u) >= ((uint32_t)(e) << 23))
#define E16 (127u + 16u)
#define E40 (127u + 40u)
#define E60 (127u + 60u)

/* FTOI4 of a float value (vu_xftoi(fb(v), 4)) */
static inline uint32_t ftoi4f(float v)
{
    uint32_t b = fb(v);
    if (((b >> 23) & 0xffu) >= 154u)
        return vu_ftoi(b, 4);
    return (uint32_t)(int32_t)(v * 16.0f);
}

/* [a, a + na) and [b, b + nb) in qwords, both inside 0..1023 */
static inline int disj(uint32_t a, uint32_t na, uint32_t b, uint32_t nb)
{
    return a + na <= b || b + nb <= a;
}
static inline int outside(uint32_t q, uint32_t a, uint32_t na)
{
    return q < a || q >= a + na;
}

/* Everything in flight from before the module (Q, P, MAC/status, clip)
 * lands by cycle t, the first point where the module could see it or
 * stall for it: then it is committed now, which leaves the same state. */
static int settle(VUState *vu, uint32_t t)
{
    if ((vu->q_busy && !VU_DUE(t, vu->q_ready)) ||
            (vu->p_busy && !VU_DUE(t, vu->p_ready)) ||
            (vu->fl_n && !VU_DUE(t, vu->fl_ready[vu->fl_n - 1])) ||
            (vu->cl_n && !VU_DUE(t, vu->cl_ready[vu->cl_n - 1])))
        return 0;
    vu_sync(vu, t);
    return 1;
}

static int (*kick_rec)(VUState *vu, uint16_t addr);

static void nkick(VUState *vu, uint16_t addr)
{
    if (kick_rec)
        kick_rec(vu, addr);
    else
        vu_xgkick(vu, addr);
}

static inline void setvf(VUState *vu, int r, uint32_t x, uint32_t y,
                         uint32_t z, uint32_t w)
{
    vu->vf[r].u[0] = x; vu->vf[r].u[1] = y;
    vu->vf[r].u[2] = z; vu->vf[r].u[3] = w;
}
static inline void setvq(VUState *vu, int r, const uint32_t *q)
{
    memcpy(vu->vf[r].u, q, 16);
}

/* ---- TRANS_MVP_SCALE (library 0x007e0) --------------------------------
 *
 * Batch header at TOP: +0.x vertex count n; +1.x positions (in place),
 * +1.z colours (in place), +1.w STQ out. Per vertex: p = M p (vf01..vf04,
 * qwords 4..7, w = 1 implied: ACC = 0 + vf04), clip codes, Q = 1/p.w into
 * STQ.zw = (Q, 0), colour *= qword 29. Pairs of vertices (n rounded up
 * to even, at least 2). The clip flags of the batch go to qword 32
 * (x: OR of the 12-bit clip values, y: AND of the 6-bit codes); the jump
 * list pointer is parked in qword 77.x.
 */

/* one vertex with the fast mode's helpers (any operands); acc: the ACC
 * after madday */
static void trans_x(const uint32_t mat[4][4], const uint32_t a0[4],
                    const uint32_t s30[4], uint32_t *pv, uint32_t *cv,
                    uint32_t acc[4])
{
    uint32_t x = pv[0], y = pv[1], z = pv[2], l;
    for (l = 0; l < 4; l++) {
        acc[l] = vu_xmadd(vu_xmadd(a0[l], mat[0][l], x), mat[1][l], y);
        pv[l] = vu_xmadd(acc[l], mat[2][l], z);
    }
    for (l = 0; l < 4; l++)
        cv[l] = vu_xmul(cv[l], s30[l]);
}

static int nat_trans_mvp_scale(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    uint16_t n, pos0, col0, stq0, vi4, vi9 = 63, vi14 = 0, v1, vi2f;
    uint32_t pos, col, stq, k, P, j, l, clip, q = 0, st, sticky = 0, lst = 0;
    uint32_t mat[4][4], s30[4], a0b[4], c7[4] = {0}, accb[4] = {0};
    uint32_t raw5[4];
    float mf[4][4], a0[4], s30f[4];
    int s, fast = 1;

    if (vu->data_mask != 0x3fffu || ((vi3 + 1u) & 0x3ffu) == 77u)
        return VU_NATIVE_DECLINE;
    n = (uint16_t)m[QWI(vi3)];
    pos0 = (uint16_t)m[QWI(vi3 + 1u)];
    col0 = (uint16_t)m[QWI(vi3 + 1u) + 2];
    stq0 = (uint16_t)m[QWI(vi3 + 1u) + 3];
    s = (int16_t)(uint16_t)(n - 2u);
    k = s > 0 ? ((uint32_t)s + 1u) / 2u : 0u;
    P = 2u + 2u * k;
    pos = pos0 & 0x3ffu;
    col = col0 & 0x3ffu;
    stq = stq0 & 0x3ffu;
    if (P > 1000u || pos + P + 1u > 1024u || col + P > 1024u ||
            stq + P > 1024u || !disj(pos, P + 1u, col, P) ||
            !disj(pos, P + 1u, stq, P) || !disj(col, P, stq, P))
        return VU_NATIVE_DECLINE;
    for (l = 0; l < 2; l++) {
        uint32_t f = l ? 77u : 32u;
        if (!outside(f, pos, P + 1u) || !outside(f, col, P) ||
                !outside(f, stq, P))
            return VU_NATIVE_DECLINE;
    }
    if (k > 0 && vu->budget < (int32_t)(k - 1u))
        return VU_NATIVE_DECLINE;
    /* the first div is at pair 20 */
    if (!settle(vu, c0 + 20u))
        return VU_NATIVE_DECLINE;

    m[QWI(77)] = vi1;                                    /* isw.x vi01,77 */
    for (l = 0; l < 4; l++) {
        mat[0][l] = m[QWI(4) + l];                       /* vf01 */
        mat[1][l] = m[QWI(5) + l];                       /* vf02 */
        mat[2][l] = m[QWI(6) + l];                       /* vf03 */
        mat[3][l] = m[QWI(7) + l];                       /* vf04 */
        s30[l] = m[QWI(29) + l];
        a0b[l] = vu_xadd(0u, mat[3][l]);                 /* adda vf29,vf04 */
    }
    /* bounds: matrix and position < 2^40 (p < 2^82), colour and scale
     * < 2^60 */
    for (j = 0; j < 4; j++)
        for (l = 0; l < 4; l++) {
            fast &= !BIG(mat[j][l], E40);
            mf[j][l] = fl(mat[j][l]);
        }
    for (l = 0; l < 4; l++) {
        fast &= !BIG(s30[l], E60);
        a0[l] = fl(a0b[l]);
        s30f[l] = fl(s30[l]);
    }
    vi4 = (uint16_t)m[QWI(vi1)];
    clip = vu->clip;
    for (j = 0; j < P; j++) {
        uint32_t *pv = m + (pos + j) * 4u, *cv = m + (col + j) * 4u;
        uint32_t *sv = m + (stq + j) * 4u, bits = 0;
        if (fast && j + 1u < P && !BIG(pv[0], E40) && !BIG(pv[1], E40) &&
                !BIG(pv[2], E40) && !BIG(cv[0], E60) && !BIG(cv[1], E60) &&
                !BIG(cv[2], E60) && !BIG(cv[3], E60)) {
            float x = fl(pv[0]), y = fl(pv[1]), z = fl(pv[2]), r[4], aw;
            for (l = 0; l < 4; l++) {
                r[l] = FZ(FZ(FZ(a0[l] + mf[0][l] * x) + mf[1][l] * y) +
                          mf[2][l] * z);
                pv[l] = fb(r[l]);
            }
            /* vu_clipbits: |p| > |w| per lane (no exponent-0 values here) */
            aw = r[3] < 0.0f ? -r[3] : r[3];
            for (l = 0; l < 3; l++) {
                if (r[l] > aw)
                    bits |= 1u << (2 * l);
                else if (r[l] < -aw)
                    bits |= 2u << (2 * l);
            }
            for (l = 0; l < 4; l++)
                cv[l] = fb(FZ(fl(cv[l]) * s30f[l]));
        } else {
            trans_x(mat, a0b, s30, pv, cv, accb);
            vu_native_stats.exact_vtx[0]++;
            bits = vu_clipbits(pv[0], pv[1], pv[2], pv[3]);
        }
        clip = ((clip << 6) | bits) & 0xffffffu;
        v1 = (uint16_t)(clip & 0xfffu);
        if (j == 0) {
            vi14 = (uint16_t)(v1 & 63u);
            vi9 = (uint16_t)(v1 & 63u);
        } else {
            vi9 &= v1;
            vi14 |= v1;
        }
        q = vu_xdiv(VU_ONE, pv[3], &st);
        sticky |= st;
        lst = st;
        sv[2] = vu_xadd(0u, q);                          /* addq.z vf08 */
        sv[3] = 0u;                                      /* vf08.w = 0 */
        if (j + 2u == P)
            memcpy(c7, cv, 16);
    }
    memcpy(raw5, m + (pos + P) * 4u, 16);                /* read-ahead */
    vi2f = (uint16_t)(n - P);
    if (vi2f != 0)
        vi14 &= 4032u;
    m[QWI(32) + 1] = vi9;
    m[QWI(32)] = vi14;

    setvq(vu, 1, mat[0]);
    setvq(vu, 2, mat[1]);
    setvq(vu, 3, mat[2]);
    setvq(vu, 4, mat[3]);
    setvq(vu, 5, raw5);
    setvq(vu, 7, c7);
    vu->vf[8].u[2] = vu_xadd(0u, q);
    vu->vf[8].u[3] = 0u;
    setvq(vu, 19, m + (pos + P - 1u) * 4u);
    setvq(vu, 22, m + (col + P - 1u) * 4u);
    setvf(vu, 29, 0u, 0u, 0u, 0u);
    setvq(vu, 30, s30);
    memcpy(vu->acc.u, accb, 16);
    vu->vi[1] = (uint16_t)((uint16_t)m[QWI(77)] + 1u);
    vu->vi[2] = vi2f;
    vu->vi[4] = vi4;
    vu->vi[5] = 4032u;
    vu->vi[6] = (uint16_t)(col0 + P);
    vu->vi[7] = (uint16_t)(col0 + P);
    vu->vi[8] = (uint16_t)(stq0 + P);
    vu->vi[9] = vi9;
    vu->vi[13] = (uint16_t)(pos0 + P + 1u);
    vu->vi[14] = vi14;
    vu->vi[15] = (uint16_t)(pos0 + P);
    vu->clip = clip;
    vu->q = q;
    vu->q_next = q;
    vu->q_flags = lst;
    vu->q_busy = 0;
    vu->q_ready = c0 + 30u + 21u * k + 7u;
    vu->status = (vu->status & ~0x30u) | lst | (sticky << 6);
    vu->cycle = c0 + 30u + 21u * k + (vi2f == 0 ? 19u : 20u);
    if (k > 0)
        vu->budget -= (int32_t)(k - 1u);
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- TRANS_MP (library 0x01120) ---------------------------------------
 *
 * TRANS_MVP_SCALE without the colours: the matrix at qwords 12..15 (vi05
 * = 12), batch header at TOP +0.x count n, +1.x positions (in place),
 * +1.w STQ out (z = Q, w = 0). Per vertex p = M p (w = 1 implied), clip
 * codes, Q = 1/p.w. Pairs of vertices, the same clip bookkeeping into
 * qword 32 and the jump list pointer parked in qword 77.x. The prologue's
 * "add.xyzw vf00,vf00,vfNN" pairs only take time (vf00 is constant, the
 * fast mode keeps no MAC/status flags for them). Pairs: 27 + 18 per loop
 * + 16 (15 when the count was even and reached 0); the first div at 18.
 */
static int nat_trans_mp(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    uint16_t n, pos0, stq0, vi4, vi9 = 63, vi14 = 0, v1, vi2f;
    uint32_t pos, stq, k, P, j, l, clip, q = 0, st, sticky = 0, lst = 0;
    uint32_t mat[4][4], a0b[4], accb[4] = {0}, raw5[4], none[4];
    float mf[4][4], a0[4];
    int s, fast = 1;

    if (vu->data_mask != 0x3fffu || ((vi3 + 1u) & 0x3ffu) == 77u)
        return VU_NATIVE_DECLINE;
    n = (uint16_t)m[QWI(vi3)];
    pos0 = (uint16_t)m[QWI(vi3 + 1u)];
    stq0 = (uint16_t)m[QWI(vi3 + 1u) + 3];
    s = (int16_t)(uint16_t)(n - 2u);
    k = s > 0 ? ((uint32_t)s + 1u) / 2u : 0u;
    P = 2u + 2u * k;
    pos = pos0 & 0x3ffu;
    stq = stq0 & 0x3ffu;
    if (P > 1000u || pos + P + 1u > 1024u || stq + P > 1024u ||
            !disj(pos, P + 1u, stq, P))
        return VU_NATIVE_DECLINE;
    for (l = 0; l < 2; l++) {
        uint32_t f = l ? 77u : 32u;
        if (!outside(f, pos, P + 1u) || !outside(f, stq, P) ||
                !outside(f, 12u, 4u))
            return VU_NATIVE_DECLINE;
    }
    /* the matrix is read once, before any store: not inside the buffers */
    if (!disj(12u, 4u, pos, P + 1u) || !disj(12u, 4u, stq, P))
        return VU_NATIVE_DECLINE;
    if (k > 0 && vu->budget < (int32_t)(k - 1u))
        return VU_NATIVE_DECLINE;
    /* the first div is at pair 18 */
    if (!settle(vu, c0 + 18u))
        return VU_NATIVE_DECLINE;

    m[QWI(77)] = vi1;                                    /* isw.x vi01,77 */
    for (l = 0; l < 4; l++) {
        mat[0][l] = m[QWI(12) + l];                      /* vf01 */
        mat[1][l] = m[QWI(13) + l];                      /* vf02 */
        mat[2][l] = m[QWI(14) + l];                      /* vf03 */
        mat[3][l] = m[QWI(15) + l];                      /* vf04 */
        a0b[l] = vu_xadd(0u, mat[3][l]);                 /* adda vf29,vf04 */
    }
    /* bounds: matrix and position < 2^40 (p < 2^82) */
    for (j = 0; j < 4; j++)
        for (l = 0; l < 4; l++) {
            fast &= !BIG(mat[j][l], E40);
            mf[j][l] = fl(mat[j][l]);
        }
    for (l = 0; l < 4; l++)
        a0[l] = fl(a0b[l]);
    vi4 = (uint16_t)m[QWI(vi1)];
    clip = vu->clip;
    for (j = 0; j < P; j++) {
        uint32_t *pv = m + (pos + j) * 4u, *sv = m + (stq + j) * 4u, bits = 0;
        if (fast && j + 1u < P && !BIG(pv[0], E40) && !BIG(pv[1], E40) &&
                !BIG(pv[2], E40)) {
            float x = fl(pv[0]), y = fl(pv[1]), z = fl(pv[2]), r[4], aw;
            for (l = 0; l < 4; l++) {
                r[l] = FZ(FZ(FZ(a0[l] + mf[0][l] * x) + mf[1][l] * y) +
                          mf[2][l] * z);
                pv[l] = fb(r[l]);
            }
            /* vu_clipbits: |p| > |w| per lane (no exponent-0 values here) */
            aw = r[3] < 0.0f ? -r[3] : r[3];
            for (l = 0; l < 3; l++) {
                if (r[l] > aw)
                    bits |= 1u << (2 * l);
                else if (r[l] < -aw)
                    bits |= 2u << (2 * l);
            }
        } else {
            /* trans_x without the colour (a scratch colour, unused) */
            memset(none, 0, sizeof none);
            trans_x(mat, a0b, none, pv, none, accb);
            vu_native_stats.exact_vtx[3]++;
            bits = vu_clipbits(pv[0], pv[1], pv[2], pv[3]);
        }
        clip = ((clip << 6) | bits) & 0xffffffu;
        v1 = (uint16_t)(clip & 0xfffu);
        if (j == 0) {
            vi14 = (uint16_t)(v1 & 63u);
            vi9 = (uint16_t)(v1 & 63u);
        } else {
            vi9 &= v1;
            vi14 |= v1;
        }
        q = vu_xdiv(VU_ONE, pv[3], &st);
        sticky |= st;
        lst = st;
        sv[2] = vu_xadd(0u, q);                          /* addq.z vf08 */
        sv[3] = 0u;                                      /* vf08.w = 0 */
    }
    memcpy(raw5, m + (pos + P) * 4u, 16);                /* read-ahead */
    vi2f = (uint16_t)(n - P);
    if (vi2f != 0)
        vi14 &= 4032u;
    m[QWI(32) + 1] = vi9;
    m[QWI(32)] = vi14;

    setvq(vu, 1, mat[0]);
    setvq(vu, 2, mat[1]);
    setvq(vu, 3, mat[2]);
    setvq(vu, 4, mat[3]);
    setvq(vu, 5, raw5);
    vu->vf[8].u[2] = vu_xadd(0u, q);
    vu->vf[8].u[3] = 0u;
    setvq(vu, 19, m + (pos + P - 1u) * 4u);
    setvf(vu, 29, 0u, 0u, 0u, 0u);
    memcpy(vu->acc.u, accb, 16);
    vu->vi[1] = (uint16_t)((uint16_t)m[QWI(77)] + 1u);
    vu->vi[2] = vi2f;
    vu->vi[4] = vi4;
    vu->vi[5] = 4032u;
    vu->vi[8] = (uint16_t)(stq0 + P);
    vu->vi[9] = vi9;
    vu->vi[13] = (uint16_t)(pos0 + P + 1u);
    vu->vi[14] = vi14;
    vu->vi[15] = (uint16_t)(pos0 + P);
    vu->clip = clip;
    vu->q = q;
    vu->q_next = q;
    vu->q_flags = lst;
    vu->q_busy = 0;
    vu->q_ready = c0 + 27u + 18u * k + 7u;
    vu->status = (vu->status & ~0x30u) | lst | (sticky << 6);
    vu->cycle = c0 + 27u + 18u * k + (vi2f == 0 ? 15u : 16u);
    if (k > 0)
        vu->budget -= (int32_t)(k - 1u);
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- LIGHT_INFINITE_4_MC_AD (library 0x05de0) --------------------------
 *
 * Four infinite lights, material colour as ambient and diffuse. Batch
 * header: +0.x count n (the module lights max(n, 1) + 4 vertices), +1.y
 * normals, +1.z colours (in place). Parameters at qword 75.z: light
 * directions (3 qwords, one light per lane), +6..+9 light colours, +14
 * ambient, +15 emissive. Per vertex:
 *   D = dirs * N, M = max(D, 0), L.xyz = lightcols * M + ambient,
 *   O.xyz = L * C + emissive, O.w = C.w, out = min(O, 255.0);
 * the last vertex's O is L * C (no emissive, w = 1 * C.w).
 */

/* one vertex with the fast mode's helpers; the intermediate values (the
 * registers the last vertex leaves) in D, M, La (ACC), L, O */
static void light_x(const uint32_t prm[9][4], const uint32_t *nv,
                    uint32_t *cv, int last, uint32_t D[4], uint32_t M[4],
                    uint32_t La[4], uint32_t L[4], uint32_t O[4])
{
    uint32_t l;
    for (l = 0; l < 4; l++) {
        D[l] = vu_xmadd(vu_xmadd(vu_xmul(prm[0][l], nv[0]), prm[1][l], nv[1]),
                        prm[2][l], nv[2]);
        M[l] = vu_fmax(D[l], 0u);
    }
    for (l = 0; l < 4; l++)
        La[l] = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(prm[3][l], M[0]),
                                           prm[4][l], M[1]),
                                  prm[5][l], M[2]),
                         prm[6][l], M[3]);
    for (l = 0; l < 3; l++)
        L[l] = vu_xmadd(La[l], prm[7][l], VU_ONE);
    L[3] = VU_ONE;
    if (last) {
        for (l = 0; l < 4; l++)
            O[l] = vu_xmul(L[l], cv[l]);
    } else {
        for (l = 0; l < 3; l++)
            O[l] = vu_xmadd(vu_xmul(L[l], cv[l]), prm[8][l], VU_ONE);
        O[3] = cv[3];
    }
    for (l = 0; l < 4; l++)
        cv[l] = vu_fmin(O[l], 0x437f0000u);
}

static int nat_light_inf4_mc_ad(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    uint16_t n, vi7, vi12, nrm0, col0, vi4, vi2f;
    uint32_t nrm, col, k, V, j, l, prm[9][4], last2[4], last13[4];
    uint32_t D[4], M[4], La[4], L[4], O[4];
    float pf[9][4];
    int s, fast = 1;

    if (vu->data_mask != 0x3fffu)
        return VU_NATIVE_DECLINE;
    n = (uint16_t)m[QWI(vi3)];
    vi7 = (uint16_t)m[QWI(75) + 2];
    nrm0 = (uint16_t)m[QWI(vi3 + 1u) + 1];
    col0 = (uint16_t)m[QWI(vi3 + 1u) + 2];
    vi12 = (uint16_t)(vi7 + 6u);
    s = (int16_t)n;
    if (s < -1000 || s > 1000)
        return VU_NATIVE_DECLINE;
    k = s >= 1 ? (uint32_t)s : 1u;
    V = k + 4u;
    nrm = nrm0 & 0x3ffu;
    col = col0 & 0x3ffu;
    /* the microcode reads normal j + 4 before it stores colour j; here
     * vertex by vertex: the colours may overlap the normals from below,
     * or start more than 4 qwords into them */
    if (nrm + V > 1024u || col + V > 1024u ||
            !(disj(nrm, V, col, V) || col <= nrm || col > nrm + 4u) ||
            !outside(vi1 & 0x3ffu, col, V) ||
            vu->budget < (int32_t)(k - 1u))
        return VU_NATIVE_DECLINE;
    /* no Q/P/flag/clip reads: whatever is in flight lands before the end
     * (the shortest run is 93 pairs) */
    if (!settle(vu, c0 + 92u))
        return VU_NATIVE_DECLINE;

    /* vf03 vf04 vf05, vf08..vf11, vf12, vf19 */
    for (l = 0; l < 4; l++) {
        prm[0][l] = m[QWI(vi7) + l];
        prm[1][l] = m[QWI(vi7 + 1u) + l];
        prm[2][l] = m[QWI(vi7 + 2u) + l];
        prm[3][l] = m[QWI(vi12) + l];
        prm[4][l] = m[QWI(vi12 + 1u) + l];
        prm[5][l] = m[QWI(vi12 + 2u) + l];
        prm[6][l] = m[QWI(vi12 + 3u) + l];
        prm[7][l] = m[QWI(vi12 + 8u) + l];
        prm[8][l] = m[QWI(vi12 + 9u) + l];
    }
    /* bounds: directions, normals, light colours < 2^16 (D < 2^34, La <
     * 2^52); ambient, emissive, colours < 2^60 (L * C < 2^121) */
    for (j = 0; j < 9; j++)
        for (l = 0; l < 4; l++) {
            if (j < 7)
                fast &= !BIG(prm[j][l], E16);
            else if (l < 3)
                fast &= !BIG(prm[j][l], E60);
            pf[j][l] = fl(prm[j][l]);
        }
    for (j = 0; j + 1u < V; j++) {
        uint32_t *nv = m + (nrm + j) * 4u, *cv = m + (col + j) * 4u;
        if (fast && !BIG(nv[0], E16) && !BIG(nv[1], E16) &&
                !BIG(nv[2], E16) && !BIG(cv[0], E60) && !BIG(cv[1], E60) &&
                !BIG(cv[2], E60)) {
            float nx = fl(nv[0]), ny = fl(nv[1]), nz = fl(nv[2]);
            float Mf[4], Lf, Of;
            for (l = 0; l < 4; l++) {
                float d = FZ(FZ(FZ(pf[0][l] * nx) + pf[1][l] * ny) +
                             pf[2][l] * nz);
                Mf[l] = d > 0.0f ? d : 0.0f;             /* max: -0 -> +0 */
            }
            for (l = 0; l < 3; l++) {
                Lf = FZ(FZ(FZ(FZ(FZ(pf[3][l] * Mf[0]) + pf[4][l] * Mf[1]) +
                              pf[5][l] * Mf[2]) + pf[6][l] * Mf[3]) +
                        pf[7][l] * 1.0f);
                Of = FZ(FZ(Lf * fl(cv[l])) + pf[8][l] * 1.0f);
                cv[l] = Of <= 255.0f ? fb(Of) : 0x437f0000u;
            }
            cv[3] = vu_fmin(cv[3], 0x437f0000u);
        } else {
            light_x(prm, nv, cv, 0, D, M, La, L, O);
            vu_native_stats.exact_vtx[1]++;
        }
    }
    memcpy(last2, m + (nrm + V - 1u) * 4u, 16);
    memcpy(last13, m + (col + V - 1u) * 4u, 16);
    light_x(prm, last2, m + (col + V - 1u) * 4u, 1, D, M, La, L, O);
    vi4 = (uint16_t)m[QWI(vi1)];
    vi2f = (uint16_t)((s >= 1 ? 0u : (uint32_t)n - 1u) - 3u);

    setvq(vu, 2, last2);
    setvq(vu, 3, prm[0]);
    setvq(vu, 4, prm[1]);
    setvq(vu, 5, prm[2]);
    setvq(vu, 6, D);
    setvq(vu, 7, M);
    setvq(vu, 8, prm[3]);
    setvq(vu, 9, prm[4]);
    setvq(vu, 10, prm[5]);
    setvq(vu, 11, prm[6]);
    setvq(vu, 12, prm[7]);
    setvq(vu, 13, last13);
    setvq(vu, 16, m + (col + V - 1u) * 4u);
    setvq(vu, 17, O);
    setvq(vu, 18, L);
    setvq(vu, 19, prm[8]);
    memcpy(vu->acc.u, La, 16);
    vu->i = 0x437f0000u;                                 /* loi 255.0 */
    vu->vi[1] = (uint16_t)(vi1 + 1u);
    vu->vi[2] = vi2f;
    vu->vi[4] = vi4;
    vu->vi[7] = vi7;
    vu->vi[8] = (uint16_t)(nrm0 + V);
    vu->vi[10] = (uint16_t)(col0 + V);
    vu->vi[11] = (uint16_t)(col0 + V);
    vu->vi[12] = vi12;
    vu->cycle = c0 + 81u + 12u * k;
    vu->budget -= (int32_t)(k - 1u);
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- VIEWPORT_KICK_END_ARRAY (library 0x0b1b0) -------------------------
 *
 * Batch header: +0.y strip count, +1.x positions (with up to 16 GIF tag
 * templates 16 qwords before them), +1.z colours, +1.w STQ; qword 44
 * viewport scale, 45 offset, 76.x the packet's offset from TOP. Per
 * strip: a GIF tag (NLOOP from the template's x, EOP) and per vertex
 * STQ (S*Q, T*Q, Q, ...), RGBA = ftoi0(colour), XYZF = ftoi4(p * scale *
 * Q + offset, F); then XGKICK. Vertices in pairs; an odd strip's extra
 * vertex is computed and written past the packet, the pointers backed up.
 */
#define VK_MAXS 64u

static int nat_viewport_kick_end_array(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    const uint32_t vf18w = vu->vf[18].u[3];
    uint16_t s0, col0, pos0, stq0, vi9_0, vi9, vi13, vi4;
    uint32_t col, pos, stq, tags, S, t, a, i, l, out0, outend, rmax, budget;
    uint32_t cyc, nl_t[VK_MAXS], m_t[VK_MAXS], a_t[VK_MAXS], sl_t[VK_MAXS];
    uint32_t v4[4], v5[4], accb[3], tag[4] = {0};
    float acc[3], s4[3];
    uint16_t vi2 = 0, vi8 = 0, vi15 = 0;
    int s, fast = 1;

    if (vu->data_mask != 0x3fffu)
        return VU_NATIVE_DECLINE;
    s0 = (uint16_t)m[QWI(vi3) + 1];                      /* ilw.y */
    vi9 = vi9_0 = (uint16_t)((uint16_t)m[QWI(76)] + vi3);
    col0 = (uint16_t)m[QWI(vi3 + 1u) + 2];
    pos0 = (uint16_t)m[QWI(vi3 + 1u)];
    stq0 = (uint16_t)m[QWI(vi3 + 1u) + 3];
    vi13 = (uint16_t)(pos0 - 16u);
    s = (int16_t)s0;
    if (s < -1000 || s > (int)VK_MAXS)
        return VU_NATIVE_DECLINE;
    S = s >= 1 ? (uint32_t)s : 1u;
    col = col0 & 0x3ffu;
    pos = pos0 & 0x3ffu;
    stq = stq0 & 0x3ffu;
    tags = vi13 & 0x3ffu;
    out0 = vi9 & 0x3ffu;
    if (tags + S > 1024u)
        return VU_NATIVE_DECLINE;
    /* the strips' layout: vertices from a_t, m_t pairs, packet at sl_t */
    a = 0;
    budget = S - 1u;
    outend = out0;
    rmax = 0;
    {
        uint32_t o = out0;
        for (t = 0; t < S; t++) {
            int sn;
            nl_t[t] = (uint16_t)m[(tags + t) * 4u];
            sn = (int16_t)nl_t[t];
            if (sn > 1000)
                return VU_NATIVE_DECLINE;
            m_t[t] = sn >= 1 ? ((uint32_t)sn + 1u) / 2u : 1u;
            a_t[t] = a;
            sl_t[t] = o;
            budget += m_t[t] - 1u;
            if (o + 1u + 6u * m_t[t] > outend)
                outend = o + 1u + 6u * m_t[t];
            if (a + 2u * m_t[t] > rmax)
                rmax = a + 2u * m_t[t];
            o += 1u + 6u * m_t[t];
            a += 2u * m_t[t];
            if ((uint16_t)(nl_t[t] - 2u * m_t[t]) != 0) {
                o -= 3u;
                a -= 1u;
            }
            if (a > 2000u || o > 2048u)
                return VU_NATIVE_DECLINE;
        }
    }
    rmax += 1u;                    /* vertices read: 0 .. rmax - 1 */
    if (vu->budget < (int32_t)budget || outend > 1024u || col + rmax > 1024u ||
            pos + rmax > 1024u || stq + rmax > 1024u ||
            !disj(out0, outend - out0, col, rmax) ||
            !disj(out0, outend - out0, pos, rmax) ||
            !disj(out0, outend - out0, stq, rmax) ||
            !disj(out0, outend - out0, tags, S))
        return VU_NATIVE_DECLINE;
    if (!settle(vu, c0 + 16u))
        return VU_NATIVE_DECLINE;

    for (l = 0; l < 4; l++) {
        v4[l] = m[QWI(44) + l];
        v5[l] = m[QWI(45) + l];
    }
    /* bounds: scale, offset, S, T, Q, position < 2^40 (< 2^121) */
    for (l = 0; l < 3; l++) {
        accb[l] = vu_xmul(v5[l], VU_ONE);                /* mulaw.xyz */
        fast &= !BIG(v4[l], E40) && !BIG(v5[l], E40);
        acc[l] = fl(accb[l]);
        s4[l] = fl(v4[l]);
    }
    vi4 = (uint16_t)m[QWI(vi1)];
    cyc = c0 + 16u;
    for (t = 0; t < S; t++) {
        uint32_t o = sl_t[t] + 1u;
        memcpy(tag, m + (tags + t) * 4u, 16);
        vi15 = (uint16_t)(vi9_0 + (sl_t[t] - out0));
        vi8 = (uint16_t)(0x8000u | nl_t[t]);
        tag[0] = (uint32_t)(int32_t)(int16_t)vi8;        /* mfir.x */
        /* vertices in pairs: the first's STQ is (S*Q, T*Q, 0 + Q, vf18.w),
         * the second's (S*Q, T*Q, Q, its own w) */
        for (i = 0; i < 2u * m_t[t]; i++, o += 3u) {
            uint32_t u = a_t[t] + i;
            const uint32_t *pv = m + (pos + u) * 4u;
            const uint32_t *sv = m + (stq + u) * 4u;
            const uint32_t *cv = m + (col + u) * 4u;
            uint32_t *ost = m + o * 4u, *ocl = ost + 4, *oxy = ost + 8;
            if (fast && !BIG(sv[0], E40) && !BIG(sv[1], E40) &&
                    !BIG(sv[2], E40) && !BIG(pv[0], E40) &&
                    !BIG(pv[1], E40) && !BIG(pv[2], E40)) {
                float q = fl(sv[2]);
                for (l = 0; l < 3; l++)
                    oxy[l] = ftoi4f(FZ(acc[l] + FZ(s4[l] * q) * fl(pv[l])));
                ost[0] = fb(FZ(fl(sv[0]) * q));
                ost[1] = fb(FZ(fl(sv[1]) * q));
                ost[2] = (i & 1u) ? sv[2] : fb(FZ(0.0f + q));
            } else {
                for (l = 0; l < 3; l++)
                    oxy[l] = vu_xftoi(vu_xmadd(accb[l], vu_xmul(v4[l], sv[2]),
                                               pv[l]), 4);
                ost[0] = vu_xmul(sv[0], sv[2]);
                ost[1] = vu_xmul(sv[1], sv[2]);
                ost[2] = (i & 1u) ? sv[2] : vu_xadd(0u, sv[2]);
                vu_native_stats.exact_vtx[2]++;
            }
            oxy[3] = vu_xftoi(sv[3], 4);
            ost[3] = (i & 1u) ? sv[3] : vf18w;
            for (l = 0; l < 4; l++)
                ocl[l] = vu_xftoi(cv[l], 0);
        }
        memcpy(m + sl_t[t] * 4u, tag, 16);
        vi9 = (uint16_t)(vi15 + 1u + 6u * m_t[t]);
        vi2 = (uint16_t)(nl_t[t] - 2u * m_t[t]);
        nkick(vu, vi15);
        cyc += 5u + 18u * m_t[t] + 4u;
        if (vi2 != 0) {
            vi9 = (uint16_t)(vi9 - 3u);
            cyc += 7u;
        }
    }
    cyc += 2u;

    /* the registers as the last strip leaves them: its last pair (u, w),
     * the read-ahead vertex R (vf13, vf18.xy, vf15 from it), vf02 vf03
     * vf06 reloaded with R - 1 if the strip was odd */
    {
        uint32_t R = a_t[S - 1] + 2u * m_t[S - 1], L = vi2 != 0 ? R - 1u : R;
        uint32_t w = R - 1u, ow = sl_t[S - 1] + 1u + 6u * m_t[S - 1] - 3u;
        const uint32_t *sr = m + (stq + R) * 4u, *sw = m + (stq + w) * 4u;
        for (l = 0; l < 3; l++) {
            vu->vf[13].u[l] = vu_xmul(v4[l], sr[2]);
            vu->vf[14].u[l] = vu_xmul(v4[l], sw[2]);
            vu->acc.u[l] = accb[l];
        }
        vu->vf[18].u[0] = vu_xmul(sr[0], sr[2]);
        vu->vf[18].u[1] = vu_xmul(sr[1], sr[2]);
        vu->vf[18].u[2] = vu_xadd(0u, m[(stq + w - 1u) * 4u + 2]);
        for (l = 0; l < 4; l++)
            vu->vf[15].u[l] = vu_xftoi(m[(col + R) * 4u + l], 0);
        setvq(vu, 11, m + ow * 4u);
        setvq(vu, 9, m + (ow + 1u) * 4u);
        setvq(vu, 10, m + (ow + 2u) * 4u);
        setvq(vu, 2, m + (col + L) * 4u);
        setvq(vu, 3, m + (pos + L) * 4u);
        setvq(vu, 6, m + (stq + L) * 4u);
        a = L + 1u;
    }
    setvq(vu, 1, tag);
    setvq(vu, 4, v4);
    setvq(vu, 5, v5);
    vu->vi[1] = (uint16_t)(vi1 + 1u);
    vu->vi[2] = vi2;
    vu->vi[4] = vi4;
    vu->vi[6] = (uint16_t)(col0 + a);
    vu->vi[7] = (uint16_t)(pos0 + a);
    vu->vi[8] = vi8;
    vu->vi[9] = vi9;
    vu->vi[10] = (uint16_t)(stq0 + a);
    vu->vi[12] = (uint16_t)(s0 - 1u - S);
    vu->vi[13] = (uint16_t)(vi13 + S);
    vu->vi[14] = 0x8000u;
    vu->vi[15] = vi15;
    vu->cycle = cyc;
    vu->budget -= (int32_t)budget;
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED (library 0x08b00) ---------
 *
 * The characters of the battle animations: any number of local lights,
 * then four infinite ones. Batch header: +0.x count n (max(n, 1) vertices
 * are lit), +1.x positions, +1.y normals, +1.z colours (written).
 * Parameters at p = qword 75.z: p.x local lights (max(.., 1) run); p + 1
 * emissive, p + 2 ambient, p + 3 diffuse of the material, p + 5 the
 * scene's ambient; five qwords a light: attenuation (a0, a1, a2),
 * position, ambient, diffuse, one more; then the infinite lights'
 * directions (3 qwords, one light per lane) and colours (4).
 *   C = (emissive * 255) + (ambient * 255) * scene, filled in by fours;
 *   per local light: d = pos - P, len = |d|, dir = d * (1 / len),
 *     C.xyz += (D * light.diffuse * max(dir . N, 0) + A * light.ambient)
 *              * (1 / (a0 + a1 len + a2 len^2));
 *   infinite: C.xyz += lightcols * max(dirs * N, 0); out = min(C, 255).
 * D, A: the material's, times 255. The microcode reads up to five
 * vertices ahead: what that leaves in the registers is worked out for the
 * last light by the fast mode's helpers.
 */
/* cycles: the module, a light, a vertex of a light; Q's and P's last */
#define LLC_0 44u
#define LLC_L 96u
#define LLC_V 21u
#define LLC_Q 33u
#define LLC_P 31u
typedef struct LLV { uint32_t d[3], len, sq, att, q, dir[3], v22[3], dot, qa; } LLV;

static uint32_t ll_eleng(const uint32_t *v)
{
    if (!BIG(v[0], E60) && !BIG(v[1], E60) && !BIG(v[2], E60)) {
        float x = fl(v[0]), y = fl(v[1]), z = fl(v[2]);
        uint32_t s = fb(FZ(FZ(FZ(x * x) + FZ(y * y)) + FZ(z * z)));
        return (s & 0x7f800000u) ? fb(__builtin_sqrtf(fl(s))) : 0u;
    }
    return vu_efu(VU_EFU_ELENG, v, 2);
}

/* a vertex of one local light by the helpers; st: the divisions' flags */
static void ll_vtx(LLV *o, const uint32_t *att, const uint32_t *lp,
                   const uint32_t *P, const uint32_t *N, uint32_t *st)
{
    uint32_t a, l, s;
    for (l = 0; l < 3; l++)
        o->d[l] = vu_xsub(lp[l], P[l]);
    o->len = ll_eleng(o->d);
    o->sq = vu_xmul(o->len, o->len);
    a = vu_xmul(att[0], VU_ONE);
    a = vu_xmadd(a, o->len, att[1]);
    o->att = vu_xmadd(a, o->sq, att[2]);
    o->q = vu_xdiv(VU_ONE, o->len, &s);
    *st = s;
    for (l = 0; l < 3; l++) {
        o->dir[l] = vu_xmul(o->d[l], o->q);
        o->v22[l] = N ? vu_xmul(o->dir[l], N[l]) : 0u;
    }
    a = vu_xmul(VU_ONE, o->v22[0]);
    a = vu_xmadd(a, VU_ONE, o->v22[1]);
    o->dot = vu_xmadd(a, VU_ONE, o->v22[2]);
}

static int nat_light_local_n(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    const uint32_t w16 = vu->vf[16].u[3];
    uint32_t base[4], A[4], C[4], E[4], c11, c15[3] = { 0 }, amb[3], acc[4];
    uint32_t att[4] = { 0 }, lp[4] = { 0 }, la[4], ld[4], D1[4], M[4], out[4];
    uint32_t pr, nl, L, k, F, i, j, l, q, st, sticky = 0, lst = 0;
    uint32_t sum[3] = { 0, 0, 0 }, o16[3] = { 0, 0, 0 };
    uint16_t pos0, nrm0, col0, n, vi4;
    uint32_t pos, nrm, col;
    LLV v[6];
    int s;

    if (vu->data_mask != 0x3fffu)
        return VU_NATIVE_DECLINE;
    pr = (uint16_t)m[QWI(75) + 2];
    n = (uint16_t)m[QWI(vi3)];
    pos0 = (uint16_t)m[QWI(vi3 + 1u)];
    nrm0 = (uint16_t)m[QWI(vi3 + 1u) + 1];
    col0 = (uint16_t)m[QWI(vi3 + 1u) + 2];
    s = (int16_t)n;
    if (pr + 14u > 1024u || s < 1 || s > 500)
        return VU_NATIVE_DECLINE;
    nl = (uint16_t)m[QWI(pr)];
    L = (int16_t)nl >= 1 ? nl : 1u;
    k = (uint32_t)s;
    F = (k + 3u) / 4u;
    pos = pos0 & 0x3ffu;
    nrm = nrm0 & 0x3ffu;
    col = col0 & 0x3ffu;
    q = pr + 6u + 5u * L;                       /* the infinite lights */
    /* nothing it writes (the colours, filled in by fours, and qword 77)
     * is read as something else; colour k is only read */
    if (L > 64u || q + 7u > 1024u || pos + k + 5u > 1024u ||
            nrm + k + 4u > 1024u || col + 4u * F + 4u > 1024u ||
            !disj(col, 4u * F, pos, k + 5u) ||
            !disj(col, 4u * F, nrm, k + 4u) ||
            !disj(col, 4u * F, pr, q + 7u - pr) ||
            !outside(vi1 & 0x3ffu, col, 4u * F) ||
            !outside(vi3 & 0x3ffu, col, 4u * F) ||
            !outside((vi3 + 1u) & 0x3ffu, col, 4u * F) ||
            !outside(77u, col, 4u * F) || !outside(77u, pos, k + 5u) ||
            !outside(77u, nrm, k + 4u) || !outside(77u, pr, q + 7u - pr) ||
            (vi1 & 0x3ffu) == 77u || (vi3 & 0x3ffu) == 77u ||
            ((vi3 + 1u) & 0x3ffu) == 77u ||
            vu->budget < (int32_t)(F - 1u + L * k + k))
        return VU_NATIVE_DECLINE;
    if (!settle(vu, c0 + 30u))
        return VU_NATIVE_DECLINE;
    m[QWI(77)] = vi1;
    vi4 = (uint16_t)m[QWI(vi1)];

    for (l = 0; l < 4; l++) {
        uint32_t f = l < 3 ? 0x437f0000u : 0x43000000u;      /* 255, 128 */
        E[l] = vu_xmul(m[QWI(pr + 1u) + l], f);
        A[l] = vu_xmul(m[QWI(pr + 2u) + l], f);
        C[l] = vu_xmul(m[QWI(pr + 3u) + l], f);
        base[l] = l < 3 ? vu_xmadd(vu_xmul(E[l], VU_ONE), A[l],
                                   m[QWI(pr + 5u) + l])
                        : vu_xmul(C[3], VU_ONE);
    }
    for (j = 0; j < 4u * F; j++)
        memcpy(m + (col + j) * 4u, base, 16);

    for (i = 0; i < L; i++) {
        uint32_t lq = pr + 6u + 5u * i;
        float a0, a1, a2, lx, ly, lz, cf[3], af[3];
        int fast = 1, dark = 1;
        memcpy(att, m + lq * 4u, 16);
        memcpy(lp, m + (lq + 1u) * 4u, 16);
        memcpy(la, m + (lq + 2u) * 4u, 16);
        memcpy(ld, m + (lq + 3u) * 4u, 16);
        for (l = 0; l < 3; l++) {
            c15[l] = vu_xmul(C[l], ld[l]);
            amb[l] = vu_xmul(A[l], la[l]);
            fast &= !BIG(att[l], E16) && !BIG(lp[l], E40) &&
                    !BIG(c15[l], E40) && !BIG(A[l], E16) && !BIG(la[l], E16);
            dark &= (amb[l] & 0x7f800000u) == 0;
            cf[l] = fl(c15[l]);
            af[l] = fl(A[l]);
        }
        a0 = FZ(fl(att[0]) * 1.0f);
        a1 = fl(att[1]);
        a2 = fl(att[2]);
        lx = fl(lp[0]);
        ly = fl(lp[1]);
        lz = fl(lp[2]);
        for (j = 0; j < k; j++) {
            const uint32_t *P = m + (pos + j) * 4u, *N = m + (nrm + j) * 4u;
            uint32_t *cv = m + (col + j) * 4u;
            if (fast && !BIG(P[0], E40) && !BIG(P[1], E40) &&
                    !BIG(P[2], E40) && !BIG(N[0], E16) && !BIG(N[1], E16) &&
                    !BIG(N[2], E16) && !BIG(cv[0], E60) && !BIG(cv[1], E60) &&
                    !BIG(cv[2], E60)) {
                float dx = FZ(lx - fl(P[0])), dy = FZ(ly - fl(P[1]));
                float dz = FZ(lz - fl(P[2]));
                float nx = fl(N[0]), ny = fl(N[1]), nz = fl(N[2]);
                float sx = dx * nx, sy = dy * ny, sz = dz * nz;
                float len, sq, at, iq, dot, qa;
                /* well away from the light: no diffuse part, whatever the
                 * roundings; without an ambient part the light adds +0 */
                if (dark && sx + sy + sz <
                        -1e-3f * (__builtin_fabsf(sx) + __builtin_fabsf(sy) +
                                  __builtin_fabsf(sz)) - 1e-20f) {
                    cv[0] = fb(FZ(0.0f + fl(cv[0])));
                    cv[1] = fb(FZ(0.0f + fl(cv[1])));
                    cv[2] = fb(FZ(0.0f + fl(cv[2])));
                    cv[3] = w16;
                    continue;
                }
                sq = FZ(FZ(FZ(dx * dx) + FZ(dy * dy)) + FZ(dz * dz));
                if (sq > 1e-24f) {
                    len = __builtin_sqrtf(sq);
                    at = FZ(FZ(a0 + len * a1) + FZ(len * len) * a2);
                    if (at > 1e-12f) {
                        iq = FZ(1.0f / len);
                        dot = FZ(FZ(FZ(FZ(dx * iq) * nx) +
                                    FZ(FZ(dy * iq) * ny)) +
                                 FZ(FZ(dz * iq) * nz));
                        if (!(dot > 0.0f))
                            dot = 0.0f;
                        qa = FZ(1.0f / at);
                        for (l = 0; l < 3; l++) {
                            float t = FZ(FZ(cf[l] * dot) +
                                         af[l] * fl(la[l]));
                            cv[l] = fb(FZ(FZ(t * qa) + fl(cv[l]) * 1.0f));
                        }
                        cv[3] = w16;
                        continue;
                    }
                }
            }
            {
                LLV t;
                uint32_t ndl, s1, s2;
                ll_vtx(&t, att, lp, P, N, &s1);
                ndl = vu_fmax(t.dot, 0u);
                t.qa = vu_xdiv(VU_ONE, t.att, &s2);
                sticky |= s1 | s2;
                for (l = 0; l < 3; l++) {
                    uint32_t x = vu_xmadd(vu_xmul(c15[l], ndl), A[l], la[l]);
                    cv[l] = vu_xmadd(vu_xmul(x, t.qa), cv[l], VU_ONE);
                }
                cv[3] = w16;
                vu_native_stats.exact_vtx[4]++;
            }
        }
        /* the divisions of the vertices read ahead (their D flag sticks;
         * the last one's is the status left) */
        for (j = 0; j < 4; j++) {
            const uint32_t *N = m + (nrm + k + j) * 4u;
            ll_vtx(&v[j], att, lp, m + (pos + k + j) * 4u, j < 2 ? N : NULL,
                   &st);
            if (j < 3) {
                sticky |= st;
                lst = st;
            }
        }
        if (i + 1u < L)
            continue;
        /* the registers the last vertex of the last light leaves */
        {
            LLV t;
            uint32_t ndl;
            const uint32_t *cv = m + (col + k - 1u) * 4u;
            ll_vtx(&t, att, lp, m + (pos + k - 1u) * 4u,
                   m + (nrm + k - 1u) * 4u, &st);
            ndl = vu_fmax(t.dot, 0u);
            for (l = 0; l < 3; l++) {
                sum[l] = vu_xmadd(vu_xmul(c15[l], ndl), A[l], la[l]);
                o16[l] = cv[l];
            }
        }
    }
    {
        const uint32_t y18 = vu->vf[18].u[1], z18 = vu->vf[18].u[2];
        const uint32_t w18 = vu->vf[18].u[3], w9 = vu->vf[9].u[3];
        setvq(vu, 14, (const uint32_t[4]){ v[2].d[0], v[2].d[1], v[2].d[2], w9 });
        memcpy(vu->vf[15].u, c15, 12);
        memcpy(vu->vf[16].u, o16, 12);
        setvq(vu, 17, att);
        setvf(vu, 18, v[2].att, y18, z18, w18);
        setvf(vu, 19, v[1].att, y18, z18, w18);
        memcpy(vu->vf[20].u, v[2].dir, 12);
        vu->vf[21].u[0] = vu_fmax(v[0].dot, 0u);
        memcpy(vu->vf[22].u, v[1].v22, 12);
        memcpy(vu->vf[23].u, sum, 12);
        vu->vf[26].u[0] = v[1].dot;
        setvf(vu, 27, v[0].att, y18, z18, w18);
    }
    setvf(vu, 25, VU_ONE, VU_ONE, VU_ONE, VU_ONE);
    setvf(vu, 28, 0x437f0000u, 0x437f0000u, 0x437f0000u, 0x43000000u);
    setvq(vu, 24, m + (col + k) * 4u);
    vu->p = vu->p_next = v[3].len;
    vu->p_busy = 0;
    vu->q = vu->q_next = v[2].q;
    vu->q_flags = lst;
    vu->q_busy = 0;
    vu->status = (vu->status & ~0x30u) | lst | (sticky << 6);

    /* the infinite lights */
    {
        uint32_t dm[3][4], cm[4][4];
        float df[3][4], lf[4][4];
        int fast = 1;
        for (j = 0; j < 3; j++)
            for (l = 0; l < 4; l++) {
                dm[j][l] = m[QWI(q + j) + l];
                fast &= !BIG(dm[j][l], E16);
                df[j][l] = fl(dm[j][l]);
            }
        for (j = 0; j < 4; j++)
            for (l = 0; l < 4; l++) {
                cm[j][l] = m[QWI(q + 3u + j) + l];
                fast &= !BIG(cm[j][l], E16);
                lf[j][l] = fl(cm[j][l]);
            }
        c11 = vu_xmul(cm[0][3], VU_ONE);                  /* vf11.w */
        for (j = 0; j < k; j++) {
            const uint32_t *N = m + (nrm + j) * 4u;
            uint32_t *cv = m + (col + j) * 4u;
            if (fast && !BIG(N[0], E16) && !BIG(N[1], E16) &&
                    !BIG(N[2], E16) && !BIG(cv[0], E60) && !BIG(cv[1], E60) &&
                    !BIG(cv[2], E60)) {
                float nx = fl(N[0]), ny = fl(N[1]), nz = fl(N[2]), Mf[4];
                for (l = 0; l < 4; l++) {
                    float d = FZ(FZ(FZ(df[0][l] * nx) + df[1][l] * ny) +
                                 df[2][l] * nz);
                    Mf[l] = d > 0.0f ? d : 0.0f;
                }
                for (l = 0; l < 3; l++) {
                    float o = FZ(FZ(FZ(FZ(FZ(lf[0][l] * Mf[0]) +
                                          lf[1][l] * Mf[1]) +
                                       lf[2][l] * Mf[2]) +
                                    lf[3][l] * Mf[3]) + fl(cv[l]) * 1.0f);
                    cv[l] = o <= 255.0f ? fb(o) : 0x437f0000u;
                }
            } else {
                for (l = 0; l < 4; l++)
                    M[l] = vu_fmax(vu_xmadd(vu_xmadd(vu_xmul(dm[0][l], N[0]),
                                                     dm[1][l], N[1]),
                                            dm[2][l], N[2]), 0u);
                for (l = 0; l < 3; l++) {
                    uint32_t a = vu_xmul(cm[0][l], M[0]);
                    a = vu_xmadd(a, cm[1][l], M[1]);
                    a = vu_xmadd(a, cm[2][l], M[2]);
                    a = vu_xmadd(a, cm[3][l], M[3]);
                    cv[l] = vu_fmin(vu_xmadd(a, cv[l], VU_ONE), 0x437f0000u);
                }
            }
            cv[3] = vu_fmin(c11, 0x437f0000u);
        }
        /* vertex k (lit, not stored) and the normals after it */
        {
            const uint32_t *N = m + (nrm + k) * 4u, *N1 = N + 4;
            const uint32_t *cv = m + (col + k) * 4u;
            for (l = 0; l < 4; l++) {
                M[l] = vu_fmax(vu_xmadd(vu_xmadd(vu_xmul(dm[0][l], N[0]),
                                                 dm[1][l], N[1]),
                                        dm[2][l], N[2]), 0u);
                D1[l] = vu_xmadd(vu_xmadd(vu_xmul(dm[0][l], N1[0]),
                                          dm[1][l], N1[1]), dm[2][l], N1[2]);
            }
            for (l = 0; l < 4; l++) {
                acc[l] = vu_xmul(cm[0][l], M[0]);
                acc[l] = vu_xmadd(acc[l], cm[1][l], M[1]);
                acc[l] = vu_xmadd(acc[l], cm[2][l], M[2]);
                acc[l] = vu_xmadd(acc[l], cm[3][l], M[3]);
                out[l] = l < 3 ? vu_xmadd(acc[l], cv[l], VU_ONE) : c11;
            }
            setvq(vu, 10, cv);
            setvq(vu, 12, N1 + 4);
        }
        for (j = 0; j < 3; j++)
            setvq(vu, 1 + (int)j, dm[j]);
        for (j = 0; j < 4; j++)
            setvq(vu, 4 + (int)j, cm[j]);
    }
    setvq(vu, 8, D1);
    setvq(vu, 9, M);
    setvq(vu, 11, out);
    setvq(vu, 13, m + (col + k - 1u) * 4u);
    memcpy(vu->acc.u, acc, 16);
    vu->i = 0x437f0000u;
    vu->vi[1] = (uint16_t)(vi1 + 1u);
    vu->vi[2] = 0;
    vu->vi[4] = vi4;
    vu->vi[5] = (uint16_t)q;
    vu->vi[6] = (uint16_t)(q + 3u);
    vu->vi[7] = (uint16_t)(nl - L);
    vu->vi[8] = (uint16_t)(col0 + k + 1u);
    vu->vi[9] = (uint16_t)(col0 + k);
    vu->vi[10] = (uint16_t)(nrm0 + k + 3u);
    vu->vi[11] = (uint16_t)(pos0 + k + 5u);
    vu->cycle = c0 + LLC_0 + 6u * F + L * (LLC_L + LLC_V * k) + 10u * k;
    vu->q_ready = vu->cycle - 10u * k - LLC_Q;
    vu->p_ready = vu->cycle - 10u * k - LLC_P;
    vu->budget -= (int32_t)(F - 1u + L * (k - 1u) + L - 1u + k - 1u);
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- BLEND_W2_NORMAL (library 0x13a40) ---------------------------------
 *
 * Skinning with two bones a vertex, positions and normals in place. Batch
 * header: +0.x count n, +1.x positions, +1.y normals; qword 75: .x the
 * weights (x, y), .y the bone numbers (x, y), both from TOP, .w the first
 * bone's matrix (4 qwords each). Per vertex:
 *   P = (Mx P) * w.x + (My P) * w.y,  N = Mx N (no translation).
 * The bone's address is trunc(base + number * 4.000001): the product is at
 * least 4 * number and less than one more.
 */
static int nat_blend_w2_normal(VUState *vu)
{
    uint32_t *m = vu->mem.w;
    const uint32_t c0 = vu->cycle;
    const uint16_t vi1 = vu->vi[1], vi3 = vu->vi[3];
    const uint32_t hdr = QWI(vi3), par = QWI(75);
    const uint16_t pos0 = (uint16_t)m[QWI(vi3 + 1u)];
    const uint16_t nrm0 = (uint16_t)m[QWI(vi3 + 1u) + 1];
    const uint16_t idx0 = (uint16_t)(m[par + 1] + vi3);
    const uint16_t wgt0 = (uint16_t)(m[par] + vi3);
    const uint16_t bb = (uint16_t)m[par + 3], vi4 = (uint16_t)m[QWI(vi1)];
    const int n = (int16_t)m[hdr];
    const uint32_t pos = pos0 & 0x3ffu, nrm = nrm0 & 0x3ffu;
    const uint32_t idx = idx0 & 0x3ffu, wgt = wgt0 & 0x3ffu;
    uint32_t seen[8], bad[8], j, l, hi = 0, N, X, idx_z, idx_w;
    uint32_t oldp[4], oldn[4], a16[4], a17[4], M[4][4], acc[4], v21[4];
    uint32_t f5, r, q;

    if (vu->data_mask != 0x3fffu || n < 1 || n > 500 || bb > 1023u)
        return VU_NATIVE_DECLINE;
    N = (uint32_t)n;
    /* what it reads past the batch is read after the loop here: from three
     * vertices on that sees the same stores */
    X = N < 3u ? 2u : 0u;
    if (pos + N + 2u > 1024u || nrm + N + 2u > 1024u || idx + N + 2u > 1024u ||
            wgt + N + 2u > 1024u || !disj(pos, N + X, nrm, N + X) ||
            !disj(pos, N + X, idx, N + X) || !disj(pos, N + X, wgt, N + X) ||
            !disj(nrm, N + X, idx, N + X) || !disj(nrm, N + X, wgt, N + X) ||
            vu->budget < (int32_t)N)
        return VU_NATIVE_DECLINE;
    for (j = 0; j < N; j++) {
        const uint32_t x = m[(idx + j) * 4u], y = m[(idx + j) * 4u + 1];
        if (x > 255u || y > 255u)
            return VU_NATIVE_DECLINE;
        hi = x > hi ? x : hi;
        hi = y > hi ? y : hi;
    }
    if (bb + 4u * hi + 4u > 1024u || !disj(bb, 4u * hi + 4u, pos, N) ||
            !disj(bb, 4u * hi + 4u, nrm, N) || !settle(vu, c0 + 50u))
        return VU_NATIVE_DECLINE;

    memset(seen, 0, sizeof seen);
    memset(bad, 0, sizeof bad);
    idx_z = m[idx * 4u + 2];
    idx_w = m[idx * 4u + 3];
    memcpy(oldp, m + (pos + N - 1u) * 4u, 16);
    memcpy(oldn, m + (nrm + N - 1u) * 4u, 16);
    for (j = 0; j < N; j++) {
        const uint32_t *b = m + (idx + j) * 4u, *w = m + (wgt + j) * 4u;
        const uint32_t bx = b[0], by = b[1];
        const uint32_t *mx = m + (bb + 4u * bx) * 4u;
        const uint32_t *my = m + (bb + 4u * by) * 4u;
        uint32_t *pv = m + (pos + j) * 4u, *nv = m + (nrm + j) * 4u;
        if (!(seen[bx >> 5] >> (bx & 31u) & 1u)) {
            seen[bx >> 5] |= 1u << (bx & 31u);
            for (l = 0; l < 16; l++)
                if (BIG(mx[l], E40))
                    bad[bx >> 5] |= 1u << (bx & 31u);
        }
        if (!(seen[by >> 5] >> (by & 31u) & 1u)) {
            seen[by >> 5] |= 1u << (by & 31u);
            for (l = 0; l < 16; l++)
                if (BIG(my[l], E40))
                    bad[by >> 5] |= 1u << (by & 31u);
        }
        if (j + 1u < N && !((bad[bx >> 5] >> (bx & 31u) |
                             bad[by >> 5] >> (by & 31u)) & 1u) &&
                !BIG(pv[0], E40) && !BIG(pv[1], E40) && !BIG(pv[2], E40) &&
                !BIG(nv[0], E40) && !BIG(nv[1], E40) && !BIG(nv[2], E40) &&
                !BIG(w[0], E16) && !BIG(w[1], E16)) {
            const float x = fl(pv[0]), y = fl(pv[1]), z = fl(pv[2]);
            const float nx = fl(nv[0]), ny = fl(nv[1]), nz = fl(nv[2]);
            const float wx = fl(w[0]), wy = fl(w[1]);
            for (l = 0; l < 4; l++) {
                const float m0 = fl(mx[l]), m1 = fl(mx[4 + l]);
                const float m2 = fl(mx[8 + l]);
                float a = FZ(FZ(FZ(FZ(m0 * x) + m1 * y) + m2 * z) +
                             fl(mx[12 + l]) * 1.0f);
                a = FZ(a * wx);
                nv[l] = fb(FZ(FZ(FZ(m0 * nx) + m1 * ny) + m2 * nz));
                /* a second weight of 0 adds a zero */
                if (w[1] != 0u || a == 0.0f) {
                    const float c = FZ(FZ(FZ(FZ(fl(my[l]) * x) +
                                             fl(my[4 + l]) * y) +
                                          fl(my[8 + l]) * z) +
                                       fl(my[12 + l]) * 1.0f);
                    a = FZ(a + c * wy);
                }
                pv[l] = fb(a);
            }
        } else {
            uint32_t P[3], Q[3];
            memcpy(P, pv, 12);
            memcpy(Q, nv, 12);
            for (l = 0; l < 4; l++) {
                r = vu_xmadd(vu_xmul(mx[l], P[0]), mx[4 + l], P[1]);
                a16[l] = vu_xmadd(vu_xmadd(r, mx[8 + l], P[2]), mx[12 + l],
                                  VU_ONE);
                r = vu_xmadd(vu_xmul(my[l], P[0]), my[4 + l], P[1]);
                a17[l] = vu_xmadd(vu_xmadd(r, my[8 + l], P[2]), my[12 + l],
                                  VU_ONE);
                pv[l] = vu_xmadd(vu_xmul(a16[l], w[0]), a17[l], w[1]);
                r = vu_xmadd(vu_xmul(mx[l], Q[0]), mx[4 + l], Q[1]);
                nv[l] = vu_xmadd(r, mx[8 + l], Q[2]);
            }
            vu_native_stats.exact_vtx[5]++;
        }
    }

    /* the read-ahead: bones of vertex n, bone numbers of n + 1 */
    f5 = vu_xitof((uint32_t)(int32_t)(int16_t)bb, 0);
    r = vu_xadd(0u, f5);
    for (j = 0; j < 2; j++)
        for (l = 0; l < 2; l++) {
            const uint32_t t = vu_xitof(m[(idx + N + j) * 4u + l], 0);
            const uint32_t a = vu_xmadd(r, t, 0x40800002u);
            const uint32_t i = vu_xftoi(a, 0);
            if (j == 0) {
                vu->vi[9 + l] = (uint16_t)i;
            } else {
                vu->vf[3].u[l] = t;
                vu->vf[6].u[l] = a;
                vu->vf[8].u[l] = i;
            }
        }
    vu->vf[3].u[2] = vu_xitof(idx_z, 0);
    vu->vf[3].u[3] = vu_xitof(idx_w, 0);
    /* that matrix was loaded before the last vertex's stores */
    for (j = 0; j < 4; j++) {
        q = (vu->vi[9] + j) & 0x3ffu;
        memcpy(M[j], q == pos + N - 1u ? oldp : q == nrm + N - 1u ? oldn :
               m + q * 4u, 16);
        setvq(vu, 12 + (int)j, M[j]);
    }
    {
        const uint32_t *nv = m + (nrm + N) * 4u;
        for (l = 0; l < 4; l++) {
            acc[l] = vu_xmadd(vu_xmul(M[0][l], nv[0]), M[1][l], nv[1]);
            v21[l] = vu_xmadd(acc[l], M[2][l], nv[2]);
        }
    }
    setvq(vu, 1, m + (idx + N + 1u) * 4u);
    setvf(vu, 5, f5, f5, f5, f5);
    setvq(vu, 16, a16);
    setvq(vu, 17, a17);
    setvq(vu, 20, m + (nrm + N + 1u) * 4u);
    setvq(vu, 21, v21);
    setvq(vu, 22, m + (wgt + N) * 4u);
    setvq(vu, 23, m + (pos + N) * 4u);
    setvq(vu, 24, m + (pos + N - 1u) * 4u);
    memcpy(vu->acc.u, acc, 16);
    vu->i = 0x40800002u;
    vu->vi[1] = (uint16_t)(vi1 + 1u);
    vu->vi[2] = 0;
    vu->vi[4] = vi4;
    vu->vi[6] = (uint16_t)(idx0 + N + 2u);
    vu->vi[7] = bb;
    vu->vi[8] = (uint16_t)(pos0 + N);
    vu->vi[13] = (uint16_t)(nrm0 + N);
    vu->vi[14] = (uint16_t)(wgt0 + N + 1u);
    vu->cycle = c0 + 36u + 18u * N;
    vu->budget -= (int32_t)(N - 1u);
    vu->tpc = ((uint32_t)vi4 * 8u) & vu->micro_mask;
    return VU_RET_JUMP;
}

/* ---- the table ----------------------------------------------------------- */

static const struct {
    uint32_t lo, hi;
    const char *name;
    VUNativeFn fn;
} natives[VU_NATIVE_N] = {
    { 0x007e0, 0x00a20, "TRANS_MVP_SCALE", nat_trans_mvp_scale },
    { 0x05de0, 0x060d0, "LIGHT_INFINITE_4_MC_AD", nat_light_inf4_mc_ad },
    { 0x0b1b0, 0x0b350, "VIEWPORT_KICK_END_ARRAY",
      nat_viewport_kick_end_array },
    { 0x01120, 0x01310, "TRANS_MP", nat_trans_mp },
    { 0x08b00, 0x08fe0, "LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED",
      nat_light_local_n },
    { 0x13a40, 0x13bf0, "BLEND_W2_NORMAL", nat_blend_w2_normal },
};

/* per block: native index + 1, 0 = none */
uint8_t vu_native_blk[VU_MAX_BLOCKS];

void vu_native_init(void)
{
    uint32_t b, k;
    for (b = 0; b < vu_nblocks && b < VU_MAX_BLOCKS; b++) {
        uint8_t v = 0;
        for (k = 0; k < VU_NATIVE_N; k++)
            if (vu_blocks[b].lo == natives[k].lo &&
                    vu_blocks[b].hi == natives[k].hi &&
                    !strcmp(vu_blocks[b].name, natives[k].name))
                v = (uint8_t)(k + 1);
        vu_native_blk[b] = v;
    }
}

const char *vu_native_name(int k)
{
    return k >= 0 && k < VU_NATIVE_N ? natives[k].name : "?";
}

/* ---- check mode: both, compared ------------------------------------------ */

typedef struct KLog {
    uint8_t *b;
    size_t n, cap;
    uint32_t kicks;
} KLog;
static KLog klog[2];
static VUState chk;
static uint8_t *sv_a, *sv_b;

static void klog_put(KLog *k, const void *p, size_t n)
{
    if (k->n + n > k->cap) {
        k->cap = (k->n + n) * 2 + 4096;
        k->b = (uint8_t *)realloc(k->b, k->cap);
    }
    memcpy(k->b + k->n, p, n);
    k->n += n;
}

/* the packet at addr: tags until EOP (as vu_check_main.c's walk) */
static void klog_kick(KLog *k, const VUState *vu, uint16_t addr)
{
    uint32_t a = addr & 0x3ffu, t;
    klog_put(k, &a, 4);
    for (t = 0; t < 64; t++) {
        uint32_t lo = vu->mem.w[a * 4], hi = vu->mem.w[a * 4 + 1];
        uint32_t nloop = lo & 0x7fffu, eop = (lo >> 15) & 1u;
        uint32_t flg = (hi >> 26) & 3u, nreg = hi >> 28, nq, q;
        if (nreg == 0)
            nreg = 16;
        nq = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2
                                                : nloop;
        if (nq > 1024)
            nq = 1024;
        for (q = 0; q <= nq; q++)
            klog_put(k, vu->mem.b + ((a + q) & 0x3ffu) * 16, 16);
        a = (a + nq + 1) & 0x3ffu;
        if (eop)
            break;
    }
    k->kicks++;
}

static int rec_native(VUState *vu, uint16_t addr)
{
    klog_kick(&klog[0], vu, addr);
    return 0;
}
static void tap_ref(VUState *vu, uint16_t addr)
{
    klog_kick(&klog[1], vu, addr);
}

int vu_native_check(VUState *vu, int k, VUBlockFn ref, uint32_t base)
{
    size_t ss = vu_state_size();
    int r1, r2;
    if (!sv_a) {
        sv_a = (uint8_t *)malloc(ss);
        sv_b = (uint8_t *)malloc(ss);
    }
    memcpy(&chk, vu, sizeof chk);
    klog[0].n = klog[1].n = 0;
    klog[0].kicks = klog[1].kicks = 0;
    kick_rec = rec_native;
    r1 = natives[k].fn(&chk);
    kick_rec = NULL;
    if (r1 == VU_NATIVE_DECLINE) {
        vu_native_stats.declined[k]++;
        return ref(vu, 0, base);
    }
    vu_xgkick_tap = tap_ref;
    r2 = ref(vu, 0, base);
    vu_xgkick_tap = NULL;
    vu_native_stats.checked[k]++;
    vu_state_save(&chk, sv_a);
    vu_state_save(vu, sv_b);
    if (r1 != r2 || memcmp(sv_a, sv_b, ss) || klog[0].kicks != klog[1].kicks ||
            klog[0].n != klog[1].n || memcmp(klog[0].b, klog[1].b, klog[0].n)) {
        if (vu_native_stats.mismatched[k]++ < 8) {
            size_t w, shown = 0;
            fprintf(stderr, "vu_native: %s differs (ret %d/%d, kicks %u/%u, "
                    "%u/%u bytes)\n", natives[k].name, r1, r2,
                    (unsigned)klog[0].kicks, (unsigned)klog[1].kicks,
                    (unsigned)klog[0].n, (unsigned)klog[1].n);
            for (w = 0; w + 4 <= ss && shown < 12; w += 4) {
                uint32_t x, y;
                memcpy(&x, sv_a + w, 4);
                memcpy(&y, sv_b + w, 4);
                if (x != y) {
                    fprintf(stderr, "  state word %u: native %08x recomp %08x\n",
                            (unsigned)(w / 4), (unsigned)x, (unsigned)y);
                    shown++;
                }
            }
            for (w = 0; w < klog[0].n && w < klog[1].n && shown < 20; w += 4) {
                uint32_t x, y;
                memcpy(&x, klog[0].b + w, 4);
                memcpy(&y, klog[1].b + w, 4);
                if (x != y) {
                    fprintf(stderr, "  kick word %u: native %08x recomp %08x\n",
                            (unsigned)(w / 4), (unsigned)x, (unsigned)y);
                    shown++;
                }
            }
        }
    }
    return r2;
}

int vu_native_run(VUState *vu, int k, VUBlockFn ref, uint32_t base)
{
    int r;
    if (vu_native_mode == 2)
        return vu_native_check(vu, k, ref, base);
    r = natives[k].fn(vu);
    if (r != VU_NATIVE_DECLINE) {
        vu_native_stats.ran[k]++;
        return r;
    }
    vu_native_stats.declined[k]++;
    return ref(vu, 0, base);
}
