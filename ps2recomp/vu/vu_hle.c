/*
 * ps2recomp/vu/vu_hle.c -- VU1 render chains taken over at a higher level
 * (vu_hle.h; docs/ygo/vu-microcode.md, "HLE chains").
 *
 * The chains (vu_hle.h), from the jump list EXECUTE_RENDERLIST set up at
 * qword 78 (vi01 at EXECUTE_CONVERT_COLOR points at the next entry):
 *
 *   EXECUTE_CONVERT_COLOR    colours (TOP+1.z) itof0 in place
 *   LIGHT_INFINITE_4_MC_AD   4 infinite lights, normals at TOP+1.y
 *   TRANS_MVP_SCALE          positions (TOP+1.x) to clip space, Q = 1/w
 *                            into STQ.z, colours *= qword 29
 *   TRANS_CONVERT_MVP_SCALE  EXECUTE_CONVERT_COLOR and TRANS_MVP_SCALE in
 *                            one module (the chain starts with it)
 *   TRANS_MV                 positions to eye space (qwords 0..3)
 *   TRANS_MVN                that, and normals by qwords 8..10
 *   TEXGEN_SPHERICAL         STQ.xy from the eye position and normal
 *   TRANS_MT_NONPROJECTIVE   STQ.xy = qwords 16..19 * STQ.xyz1
 *   TRANS_MP                 eye positions to clip space (12..15), Q
 *   SCALE_COLORS             colours *= qword 29
 *   [CLIP_TRIANGLESTRIP_ARRAY + CLIP_SHARED's exit for "no vertex outside
 *    the guard band"]
 *   FOG_LINEAR               STQ.w = clamp(w * fog.x + fog.y, 0, 255)
 *   VIEWPORT_KICK_END_ARRAY  per strip: the GIF tag from its template, per
 *                            vertex ST*Q, RGBA, XYZF; XGKICK
 *   CLIP_TRIANGLESTRIP, VIEWPORT_KICK_END  the same for one strip
 *   EXECUTE_ENDSTAGE         the program's end (E bit)
 *
 * vu_hle_build makes the packets with the fast mode's helpers in the
 * microcode's order of operations (as the native modules' exact paths
 * and the generated FOG_LINEAR do), so they are the recompiled chain's.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vu_state.h"
#include "vu_float.h"
#include "vu_hle.h"

int vu_hle_mode;
int vu_hle_clipcheck = 1;
int vu_hle_flat = 1;
int vu_hle_exact = 1;
int vu_hle_one = 1;
VuHleStats vu_hle_stats;
void (*vu_hle_emit)(const VuHleBatch *b);
int vu_hle_pending;

#define QWI(a) ((((uint32_t)(a)) & 0x3ffu) * 4u)

/* library offsets of the modules (vu_blocks) */
#define LIB_CONVERT   0x0c370u
#define LIB_SETCONV   0x0c420u      /* EXECUTE_SET_CONVERT_COLOR */
#define LIB_LIGHT     0x05de0u
#define LIB_LIGHT4    0x05990u      /* LIGHT_INFINITE_4 */
#define LIB_LIGHTL    0x08b00u      /* LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED */
#define LIB_TRANS     0x007e0u      /* TRANS_MVP_SCALE */
#define LIB_SETTRANS  0x00a20u      /* TRANS_SETCONVERT_MVP_SCALE */
#define LIB_CONVTRANS 0x00c30u      /* TRANS_CONVERT_MVP_SCALE */
#define LIB_MV        0x01010u
#define LIB_MVN       0x00e60u
#define LIB_MP        0x01120u
#define LIB_MTNP      0x01520u
#define LIB_TEXGEN    0x0be60u
#define LIB_SCALE     0x0c4a0u
#define LIB_CLIPTSA   0x0cbf0u
#define LIB_CLIPTS    0x0ccc0u      /* CLIP_TRIANGLESTRIP */
#define LIB_VKE       0x0b350u      /* VIEWPORT_KICK_END */
#define LIB_CLIPEXIT  0x0d280u      /* CLIP_SHARED + 0x270 */
#define LIB_CLIPTSAC  0x0cfa0u      /* CLIP_TRIANGLESTRIP_ARRAY_CULLFACE */
#define LIB_CLIPTC    0x0ce90u      /* CLIP_TRIANGLE_CULLFACE */
#define LIB_CLIPTSC   0x0cee0u      /* CLIP_TRIANGLESTRIP_CULLFACE */
#define LIB_CLIPSETUP 0x0d010u      /* CLIP_VERTEX_SETUP */
#define LIB_CULLBACK  0x0f1d0u
#define LIB_CULLFRONT 0x0f0d0u      /* CULL_FRONTFACE */
#define LIB_CLIPFOG   0x0ed70u      /* CLIP_FOG_LINEAR */
#define LIB_VKEC      0x0da80u      /* VIEWPORT_KICK_END_CLIP */
#define LIB_FOG       0x0e640u
#define LIB_VKEA      0x0b1b0u
#define LIB_ENDSTAGE  0x00140u

#define ONE 0x3f800000u
#define F255 0x437f0000u
#define TWO  0x40000000u
#define HALF 0x3f000000u

/* jump list entry (a micro address / 8) -> library offset, ~0: no code */
static uint32_t lib_at(const VUState *vu, uint32_t e)
{
    uint32_t pc = (e * 8u) & vu->micro_mask;
    uint16_t u = vu->umap[pc >> 3];
    return u ? (uint32_t)(u - 1u) * 8u : ~0u;
}

/* ---- one vertex through the chain ------------------------------------- */

typedef struct HV {
    uint32_t r[4];      /* clip position */
    uint32_t c[4];      /* colour after the light and the scale */
    uint32_t st[2];     /* STQ.xy */
    uint32_t qz, f;     /* STQ.z (0 + Q), STQ.w (F) */
} HV;

/* adda ACC,vf29(0),M3; maddax M0,x; madday M1,y; maddz M2,z */
static void trans(const uint32_t M[4][4], const uint32_t *x, uint32_t r[4])
{
    uint32_t l, acc;
    for (l = 0; l < 4; l++) {
        acc = vu_xmadd(vu_xmadd(vu_xadd(0u, M[3][l]), M[0][l], x[0]), M[1][l], x[1]);
        r[l] = vu_xmadd(acc, M[2][l], x[2]);
    }
}

/* the clip position of v */
static void clip_pos(const VuHleBatch *b, const uint32_t *p, uint32_t r[4])
{
    uint32_t e[4];
    if (b->kind & VU_HLE_MV) {
        trans(b->par->mat, p, e);                             /* TRANS_MV(N) */
        trans(b->par->mp, e, r);                              /* TRANS_MP */
    } else {
        trans(b->par->mat, p, r);                             /* TRANS_MVP_SCALE */
    }
}

/* TEXGEN_SPHERICAL for one vertex: eye position e, eye normal n */
static void texgen(const VuHleBatch *b, const uint32_t *e, const uint32_t *n,
                   uint32_t st[2])
{
    uint32_t s2, q, d, r[3], A, v15[4], m[2], P, sti, l;
    s2 = vu_xmadd(vu_xadd(vu_xmul(e[0], e[0]), vu_xmul(e[1], e[1])), ONE,
                  vu_xmul(e[2], e[2]));                  /* |e|^2 */
    q = vu_xrsqrt(ONE, s2, &sti);                        /* rsqrt Q,vf09x,vf14x */
    d = vu_xmadd(vu_xadd(vu_xmul(n[0], e[0]), vu_xmul(n[1], e[1])), ONE,
                 vu_xmul(n[2], e[2]));                   /* n.e */
    for (l = 0; l < 3; l++) {
        r[l] = vu_xmsub(vu_xadd(0u, e[l]), vu_xmul(n[l], TWO), d);
        r[l] = vu_xmul(r[l], q);                         /* mulq.xyz vf08 */
    }
    for (l = 0; l < 3; l++) {
        A = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(b->par->tgm[0][l], r[0]), b->par->tgm[1][l], r[1]),
                              b->par->tgm[2][l], r[2]),
                     b->par->tgm[3][l], ONE);
        v15[l] = vu_xmadd(A, l == 2 ? ONE : 0u, ONE);    /* maddw vf15,vf13 */
        if (l < 2)
            m[l] = vu_xmadd(A, 0u, 0u);                  /* madd vf08,vf00,vf00 */
    }
    v15[3] = 0u;
    P = vu_efu(VU_EFU_ERLENG, v15, 0);
    for (l = 0; l < 2; l++)
        st[l] = vu_xmadd(vu_xadd(0u, HALF), vu_xmul(m[l], HALF), P);
}

/* the material's colours times 255 (alpha 128), as LIGHT_LOCAL_N has them */
static uint32_t mate255(const VuHlePar *p, uint32_t i, uint32_t l)
{
    return vu_xmul(p->mate[i][l], l < 3 ? F255 : 0x43000000u);
}

/* what LIGHT_LOCAL_N fills the colours with */
static void local_base(VuHlePar *p)
{
    uint32_t l;
    for (l = 0; l < 3; l++)
        p->amb[l] = vu_xmadd(vu_xmul(mate255(p, 0, l), ONE), mate255(p, 1, l), p->mate[3][l]);
    p->amb[3] = 0u;             /* the alpha is lcol[0].w */
}

/* its local lights on the colour C of a vertex (vu_native.c, the exact
 * path of nat_light_local_n) */
static void local_lights(const VuHlePar *p, const VuHleVtx *v, uint32_t C[3])
{
    uint32_t i, l, st;
    for (i = 0; i < p->nloc; i++) {
        const uint32_t (*L)[4] = p->loc[i];
        uint32_t d[3], x[3], len, sq, at, q, a, dot, qa;
        for (l = 0; l < 3; l++)
            d[l] = vu_xsub(L[1][l], v->p[l]);
        len = vu_efu(VU_EFU_ELENG, d, 2);
        sq = vu_xmul(len, len);
        at = vu_xmadd(vu_xmadd(vu_xmul(L[0][0], ONE), len, L[0][1]), sq, L[0][2]);
        q = vu_xdiv(ONE, len, &st);
        for (l = 0; l < 3; l++)
            x[l] = vu_xmul(vu_xmul(d[l], q), v->n[l]);
        a = vu_xmadd(vu_xmul(ONE, x[0]), ONE, x[1]);
        dot = vu_fmax(vu_xmadd(a, ONE, x[2]), 0u);
        qa = vu_xdiv(ONE, at, &st);
        for (l = 0; l < 3; l++) {
            a = vu_xmadd(vu_xmul(vu_xmul(mate255(p, 2, l), L[3][l]), dot), mate255(p, 1, l), L[2][l]);
            C[l] = vu_xmadd(vu_xmul(a, qa), C[l], ONE);
        }
    }
}

static void chain_vertex(const VuHleBatch *b, const VuHleVtx *v, HV *o)
{
    uint32_t C[4], D[4], M[4], La, L, q, st, F, l, e[4], ne[3];
    const unsigned k = b->kind;
    for (l = 0; l < 4; l++)
        C[l] = vu_xitof(v->c[l], 0);                     /* EXECUTE_CONVERT_COLOR */
    if (k & VU_HLE_LMAT)
        C[3] = b->par->lcol[0][3];                            /* LIGHT_INFINITE_4 */
    if (k & VU_HLE_LIGHT) {
        /* LIGHT_INFINITE_4_MC_AD (light_x) */
        for (l = 0; l < 4; l++) {
            D[l] = vu_xmadd(vu_xmadd(vu_xmul(b->par->ldir[0][l], v->n[0]), b->par->ldir[1][l], v->n[1]),
                            b->par->ldir[2][l], v->n[2]);
            M[l] = vu_fmax(D[l], 0u);
        }
        if (k & VU_HLE_LOCAL) {
            uint32_t cv[3];
            memcpy(cv, b->par->amb, sizeof cv);
            local_lights(b->par, v, cv);
            for (l = 0; l < 3; l++) {
                La = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(b->par->lcol[0][l], M[0]), b->par->lcol[1][l], M[1]),
                                       b->par->lcol[2][l], M[2]),
                              b->par->lcol[3][l], M[3]);
                o->c[l] = vu_fmin(vu_xmadd(La, cv[l], ONE), F255);
            }
        } else
        for (l = 0; l < 3; l++) {
            La = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(b->par->lcol[0][l], M[0]), b->par->lcol[1][l], M[1]),
                                   b->par->lcol[2][l], M[2]),
                          b->par->lcol[3][l], M[3]);
            L = vu_xmadd(La, b->par->amb[l], ONE);
            o->c[l] = vu_fmin(vu_xmadd(vu_xmul(L, C[l]), b->par->emis[l], ONE), F255);
        }
        o->c[3] = vu_fmin(C[3], F255);
    } else {
        memcpy(o->c, C, sizeof C);
    }
    o->st[0] = v->st[0];
    o->st[1] = v->st[1];
    if (k & VU_HLE_MV) {
        trans(b->par->mat, v->p, e);                          /* TRANS_MV(N) */
        if (k & VU_HLE_TEXGEN) {
            for (l = 0; l < 3; l++)                      /* TRANS_MVN's normals */
                ne[l] = vu_xmadd(vu_xmadd(vu_xmul(b->par->nmat[0][l], v->n[0]),
                                          b->par->nmat[1][l], v->n[1]),
                                 b->par->nmat[2][l], v->n[2]);
            texgen(b, e, ne, o->st);
        } else if (k & VU_HLE_TEXMAT) {
            for (l = 0; l < 2; l++)                      /* TRANS_MT_NONPROJECTIVE */
                o->st[l] = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(b->par->tmat[0][l], v->st[0]),
                                                      b->par->tmat[1][l], v->st[1]),
                                             b->par->tmat[2][l], v->st[2]),
                                    b->par->tmat[3][l], ONE);
        }
        trans(b->par->mp, e, o->r);                           /* TRANS_MP */
    } else {
        trans(b->par->mat, v->p, o->r);                       /* TRANS_MVP_SCALE */
    }
    for (l = 0; l < 4; l++)
        o->c[l] = vu_xmul(o->c[l], b->par->cscale[l]);        /* or SCALE_COLORS */
    q = vu_xdiv(ONE, o->r[3], &st);
    o->qz = vu_xadd(0u, q);
    o->f = 0u;
    if (k & VU_HLE_FOG) {
        /* FOG_LINEAR: mulay.w ACC,vf00,vf23y; maddx.w; minii.w I=255;
         * maxi.w I=0; add.w with STQ.w (0 after TRANS) */
        F = vu_xmadd(vu_xmul(ONE, b->par->fog[1]), o->r[3], b->par->fog[0]);
        F = vu_fmax(vu_fmin(F, F255), 0u);
        o->f = vu_xadd(F, 0u);
    }
}

/* ---- the packets ------------------------------------------------------- */

/* CLIP_STANDARD's loop over the triangles where none is clipped: one
 * packet a triangle CULL_BACKFACE leaves (the sign of the area clear;
 * CULL_FRONTFACE: set), by VIEWPORT_KICK_END_CLIP */
static void build_cull(const VuHleBatch *b,
                       void (*kick)(void *user, const uint32_t *qw, uint32_t n),
                       void *user)
{
    static HV h[VU_HLE_MAXV];
    uint32_t pk[4 * 10], t, i, j, l, a = 0;
    const uint32_t front = (b->kind & VU_HLE_CULLF) != 0;
    const uint32_t step = (b->kind & VU_HLE_TRI) ? 3u : 1u;
    const uint32_t *tags = vu_hle_tags(b);
    const VuHleVtx *vt = vu_hle_vtx(b);
    for (i = 0; i < b->nv; i++)
        chain_vertex(b, &vt[i], &h[i]);
    memcpy(pk, b->par->ctag, 16);
    pk[0] = 0xffff8003u;
    for (t = 0; t < b->ns; t++) {
        uint32_t nl = tags[4 * t] & 0xffffu, sg = ONE;
        for (i = 0; i + 2 < nl; i += step, sg ^= step == 1u ? 0x80000000u : 0u) {
            const HV *v = &h[a + i];
            uint32_t x[3], y[3], z = 0u, c, *o = pk + 4;
            for (j = 0; j < 3; j++) {
                x[j] = vu_xmul(v[j].r[0], v[j].qz);
                y[j] = vu_xmul(v[j].r[1], v[j].qz);
            }
            for (j = 0; j < 3; j++) {
                uint32_t n = j == 2 ? 0 : j + 1;
                c = vu_xmsub(vu_xmul(x[j], y[n]), x[n], y[j]);
                z = j ? vu_xmadd(z, c, sg) : vu_xmul(c, sg);
            }
            if ((z >> 31) ^ front)
                continue;
            for (j = 0; j < 3; j++, o += 12) {
                o[0] = vu_xmul(v[j].st[0], v[j].qz);
                o[1] = vu_xmul(v[j].st[1], v[j].qz);
                o[2] = v[j].qz;
                o[3] = v[j].f;
                for (l = 0; l < 4; l++)
                    o[4 + l] = vu_xftoi(v[j].c[l], 0);
                for (l = 0; l < 3; l++)
                    o[8 + l] = vu_xftoi(vu_xmadd(vu_xadd(b->par->voff[l], 0u), b->par->vscale[l],
                                                 vu_xmul(v[j].r[l], v[j].qz)), 4);
                o[11] = vu_xftoi(v[j].f, 4);
            }
            kick(user, pk, 10);
        }
        a += nl;
    }
}

void vu_hle_build(const VuHleBatch *b,
                  void (*kick)(void *user, const uint32_t *qw, uint32_t n),
                  void *user)
{
    static uint32_t pk[4 * (1u + 3u * VU_HLE_MAXV)];
    const uint32_t *tags = vu_hle_tags(b);
    const VuHleVtx *vt = vu_hle_vtx(b);
    uint32_t accb[3], t, i, l, a = 0;
    const int one = (b->kind & VU_HLE_ONE) != 0;
    if (b->kind & VU_HLE_CULL) {
        build_cull(b, kick, user);
        return;
    }
    for (l = 0; l < 3; l++)
        accb[l] = vu_xmul(b->par->voff[l], ONE);              /* mulaw.xyz ACC,vf05,vf00w */
    for (t = 0; t < b->ns; t++) {
        uint32_t nl = tags[4 * t] & 0xffffu, *o = pk + 4;
        memcpy(pk, tags + 4 * t, 16);
        pk[0] = (uint32_t)(int32_t)(int16_t)(uint16_t)(0x8000u | nl);
        for (i = 0; i < nl; i++, o += 12) {
            HV h;
            const VuHleVtx *v = &vt[a + i];
            chain_vertex(b, v, &h);
            o[0] = vu_xmul(h.st[0], h.qz);
            o[1] = vu_xmul(h.st[1], h.qz);
            o[2] = (i & 1u) || one ? h.qz : vu_xadd(0u, h.qz);
            o[3] = (i & 1u) || one ? h.f : b->vf18w;
            for (l = 0; l < 4; l++)
                o[4 + l] = vu_xftoi(h.c[l], 0);
            for (l = 0; l < 3; l++)
                o[8 + l] = vu_xftoi(vu_xmadd(accb[l], vu_xmul(b->par->vscale[l], h.qz), h.r[l]), 4);
            o[11] = vu_xftoi(h.f, 4);
        }
        kick(user, pk, 1u + 3u * nl);
        a += nl;
    }
}

/* ---- capture ----------------------------------------------------------- */

static uint32_t cap_buf[(sizeof(VuHleBatch) + sizeof(VuHlePar) + 16u * VU_HLE_MAXS +
                         sizeof(VuHleVtx) * VU_HLE_MAXV + 16u) / 4u];

static void cp4(uint32_t d[4], const uint32_t *m, uint32_t qw)
{
    memcpy(d, m + QWI(qw), 16);
}

/* nv vertices from their four arrays in VU memory, none of which wraps;
 * the colours from c, or 1 (c NULL: VU_HLE_LMAT). 0: a colour not 0..255 */
static int cap_vtx(VuHleVtx *d, const uint32_t *p, const uint32_t *nr,
                   const uint32_t *c, const uint32_t *s, uint32_t nv)
{
    uint32_t big = 0, k;
#if defined(__arm__) && !defined(__thumb__)
    VuHleVtx *o = d;
    if (!nv)
        return 1;
    k = nv;
    __asm__ volatile(
        "1: ldmia %[p], {r4, r5, r6}\n"
        "   add   %[p], %[p], #16\n"
        "   ldmia %[nr], {r7, r8, r9}\n"
        "   add   %[nr], %[nr], #16\n"
        "   subs  %[k], %[k], #1\n"
        "   stmia %[o], {r4, r5, r6, r7, r8, r9}\n"
        "   add   %[o], %[o], #40\n"
        "   bne   1b\n"
        : [p] "+r"(p), [nr] "+r"(nr), [o] "+r"(o), [k] "+r"(k)
        : : "r4", "r5", "r6", "r7", "r8", "r9", "cc", "memory");
#else
    for (k = 0; k < nv; k++) {
        memcpy(d[k].p, p + 4 * k, 12);
        memcpy(d[k].n, nr + 4 * k, 12);
    }
#endif
    for (k = 0; k < nv; k++, s += 4) {
        d[k].st[0] = s[0];
        d[k].st[1] = s[1];
        d[k].st[2] = 0;
    }
    for (k = 0; k < nv; k++) {
        uint32_t x = 1, y = 1, z = 1, w = 1;
        if (c) {
            x = c[0]; y = c[1]; z = c[2]; w = c[3];
            c += 4;
            big |= x | y | z | w;
        }
        x |= y << 8 | z << 16 | w << 24;
        memcpy(d[k].c, &x, 4);      /* little endian, as the arrays are */
    }
    return big <= 255u;
}

/* the batch at TOP into cap_buf; 0: declined */
void *(*vu_hle_buf)(uint32_t max);

/* The parameters of the last batch sent (par_kind: its kind, ~0 none). Most
 * batches (5 of 6 in the duel) have the ones of the batch before: such a
 * batch goes without them, 450 bytes less to write, to read and to compare
 * on the other side. Compared are only the fields its kind reads. */
static VuHlePar par_sent __attribute__((aligned(32)));
static uint32_t par_kind = ~0u;

void vu_hle_par_reset(void)
{
    par_kind = ~0u;
}

/* LIGHT_LOCAL_N's local lights (its loop runs at least once) */
static uint32_t local_n(const uint32_t *m, uint32_t vi7)
{
    uint32_t n = (uint16_t)m[QWI(vi7)];
    return (int16_t)n >= 1 ? n : 1u;
}

static void cap_params(VuHlePar *b, const uint32_t *m, unsigned kind, uint16_t vi7)
{
    uint32_t l;
    for (l = 0; l < 4; l++) {
        cp4(b->mat[l], m, ((kind & VU_HLE_MV) ? 0u : 4u) + l);
        cp4(b->mp[l], m, 12u + l);
        cp4(b->tmat[l], m, 16u + l);
        cp4(b->tgm[l], m, 20u + l);
    }
    for (l = 0; l < 3; l++)
        cp4(b->nmat[l], m, 8u + l);
    cp4(b->cscale, m, 29);
    b->nloc = 0;
    if (kind & VU_HLE_LOCAL) {
        uint32_t i, q;
        b->nloc = local_n(m, vi7);
        q = vi7 + 6u + 5u * b->nloc;
        for (l = 0; l < 3; l++)
            cp4(b->mate[l], m, vi7 + 1u + l);
        cp4(b->mate[3], m, vi7 + 5u);
        for (i = 0; i < b->nloc; i++)
            for (l = 0; l < 4; l++)
                cp4(b->loc[i][l], m, vi7 + 6u + 5u * i + l);
        for (l = 0; l < 3; l++)
            cp4(b->ldir[l], m, q + l);
        for (l = 0; l < 4; l++)
            cp4(b->lcol[l], m, q + 3u + l);
        local_base(b);
    } else {
        for (l = 0; l < 3; l++)
            cp4(b->ldir[l], m, vi7 + l);
        for (l = 0; l < 4; l++)
            cp4(b->lcol[l], m, vi7 + 6u + l);
        cp4(b->amb, m, vi7 + 14u);
    }
    if (kind & VU_HLE_LMAT)
        memset(b->emis, 0, 16);
    else
        cp4(b->emis, m, vi7 + 15u);
    cp4(b->ctag, m, 25);
    cp4(b->fog, m, 31);
    cp4(b->vscale, m, 44);
    cp4(b->voff, m, 45);
}

/* n qwords from qw on */
static int par_eq(const uint32_t *a, const uint32_t *m, uint32_t qw, uint32_t n)
{
    for (; n; n--, qw++, a += 4) {
        const uint32_t *b = m + QWI(qw);
        if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]))
            return 0;
    }
    return 1;
}

static int par_local_same(const uint32_t *m, uint16_t vi7)
{
    const VuHlePar *p = &par_sent;
    uint32_t i, q = vi7 + 6u + 5u * p->nloc;
    if (p->nloc != local_n(m, vi7) || !par_eq(p->mate[0], m, vi7 + 1u, 3) ||
            !par_eq(p->mate[3], m, vi7 + 5u, 1) || !par_eq(p->ldir[0], m, q, 3) ||
            !par_eq(p->lcol[0], m, q + 3u, 4))
        return 0;
    for (i = 0; i < p->nloc; i++)
        if (!par_eq(p->loc[i][0], m, vi7 + 6u + 5u * i, 4))
            return 0;
    return 1;
}

static int par_same(const uint32_t *m, unsigned kind, uint16_t vi7)
{
    const VuHlePar *p = &par_sent;
    return par_kind == kind &&
           par_eq(p->mat[0], m, (kind & VU_HLE_MV) ? 0u : 4u, 4) &&
           par_eq(p->cscale, m, 29, 1) && par_eq(p->vscale, m, 44, 2) &&
           (!(kind & VU_HLE_LOCAL) || par_local_same(m, vi7)) &&
           ((kind & (VU_HLE_LIGHT | VU_HLE_LOCAL)) != VU_HLE_LIGHT ||
            (par_eq(p->ldir[0], m, vi7, 3) && par_eq(p->lcol[0], m, vi7 + 6u, 4) &&
             par_eq(p->amb, m, vi7 + 14u, 1) &&
             ((kind & VU_HLE_LMAT) || par_eq(p->emis, m, vi7 + 15u, 1)))) &&
           (!(kind & VU_HLE_FOG) || par_eq(p->fog, m, 31, 1)) &&
           (!(kind & VU_HLE_MV) || par_eq(p->mp[0], m, 12, 4)) &&
           (!(kind & VU_HLE_TEXGEN) || (par_eq(p->nmat[0], m, 8, 3) && par_eq(p->tgm[0], m, 20, 4))) &&
           (!(kind & VU_HLE_TEXMAT) || par_eq(p->tmat[0], m, 16, 4)) &&
           (!(kind & VU_HLE_CULL) || par_eq(p->ctag, m, 25, 1));
}

/* b's parameters, before its tags: with it or not. They count as sent
 * (par_done) only once b is */
static void par_put(VuHleBatch *b, const uint32_t *m, unsigned kind, uint16_t vi7)
{
    b->npar = !par_same(m, kind, vi7);
    b->par = &par_sent;
    if (b->npar) {
        par_kind = ~0u;
        cap_params(&par_sent, m, kind, vi7);
        memcpy(b + 1, &par_sent, sizeof par_sent);
    }
}

static void par_done(const VuHleBatch *b)
{
    par_kind = b->kind;
}

void vu_hle_take(VuHleBatch *b)
{
    static VuHlePar got __attribute__((aligned(32)));
    static uint32_t serial;
    if (b->npar) {
        memcpy(&got, b + 1, sizeof got);
        got.serial = ++serial;
    }
    b->par = &got;
}

/* conv: the chain's first module converts and transforms in one */
static VuHleBatch *capture(VUState *vu, unsigned kind, int clip, int conv)
{
    const uint32_t *m = vu->mem.w;
    const uint16_t vi3 = vu->vi[3];
    VuHleBatch *b;
    uint32_t *tags;
    VuHleVtx *vt;
    uint16_t n = (uint16_t)m[QWI(vi3)], ns = (uint16_t)m[QWI(vi3) + 1];
    uint16_t pos0 = (uint16_t)m[QWI(vi3 + 1u)], nrm0 = (uint16_t)m[QWI(vi3 + 1u) + 1];
    uint16_t col0 = (uint16_t)m[QWI(vi3 + 1u) + 2], stq0 = (uint16_t)m[QWI(vi3 + 1u) + 3];
    uint16_t vi7 = (uint16_t)m[QWI(75) + 2];
    uint32_t t, j, nv = 0;
    int16_t sn = (int16_t)n;
    if (kind & VU_HLE_ONE)
        ns = 1;
    if (sn < 1 || sn > 1000 || ns < 1 || ns > VU_HLE_MAXS)
        return NULL;
    if (kind & VU_HLE_LOCAL) {
        /* it fills the colours in by fours before it reads the rest */
        uint32_t c0 = col0 & 0x3ffu, c1 = c0 + ((uint32_t)(sn + 3) & ~3u);
        uint32_t p0 = pos0 & 0x3ffu, n0 = nrm0 & 0x3ffu, nl = local_n(m, vi7);
        if (nl > VU_HLE_MAXL || vi7 + 13u + 5u * nl > 1024u || c1 > 1024u ||
                (c0 < p0 + (uint32_t)sn && p0 < c1) || (c0 < n0 + (uint32_t)sn && n0 < c1) ||
                (c0 < vi7 + 13u + 5u * nl && vi7 < c1))
            return NULL;
    }
    if ((kind & VU_HLE_SETC) && (m[QWI(27)] | m[QWI(27) + 1] | m[QWI(27) + 2] | m[QWI(27) + 3]) > 255u)
        return NULL;
    if ((kind & VU_HLE_SETC) && !conv) {
        /* the colours are written, by fours, before the rest is read */
        uint32_t c0 = col0 & 0x3ffu, c1 = c0 + ((uint32_t)(sn + 3) & ~3u), k;
        const uint32_t a[3] = { pos0 & 0x3ffu, nrm0 & 0x3ffu, stq0 & 0x3ffu };
        if (c1 > 1024u)
            return NULL;
        for (k = 0; k < 3; k++)
            if ((k != 1 || (kind & (VU_HLE_LIGHT | VU_HLE_NRM))) && c0 < a[k] + (uint32_t)sn && a[k] < c1)
                return NULL;
    }
    b = vu_hle_buf ? (VuHleBatch *)vu_hle_buf((uint32_t)(sizeof(VuHleBatch) + sizeof(VuHlePar)) + 16u * ns +
                                              (uint32_t)sizeof(VuHleVtx) * (uint32_t)sn + 16u)
                   : NULL;
    if (!b)                     /* none, or no queue (not threaded) */
        b = (VuHleBatch *)(void *)cap_buf;
    b->vx = NULL;
    b->mdl = NULL;
    par_put(b, m, kind, vi7);
    tags = (uint32_t *)(uintptr_t)vu_hle_tags(b);
    if (kind & VU_HLE_ONE) {
        memcpy(tags, m + QWI(24), 16);
        tags[0] = (uint32_t)sn;
        if (kind & VU_HLE_CULL) {
            tags[1] = (m[QWI(25) + 1] & ~(7u << 15)) | 4u << 15;
            tags[2] = m[QWI(25) + 2];
            tags[3] = m[QWI(25) + 3];
        }
        nv = (uint32_t)sn;
    } else
    for (t = 0; t < ns; t++) {
        uint32_t nl = (uint16_t)m[QWI(pos0 - 16u + t)];
        if (nl < 1 || nl > 1000)
            return NULL;
        memcpy(tags + 4 * t, m + QWI(pos0 - 16u + t), 16);
        if (kind & VU_HLE_CULL) {
            /* the strip as it would be with the triangles' tag */
            tags[4 * t + 1] = (m[QWI(25) + 1] & ~(7u << 15)) | 4u << 15;
            tags[4 * t + 2] = m[QWI(25) + 2];
            tags[4 * t + 3] = m[QWI(25) + 3];
        }
        nv += nl;
    }
    if (nv > (uint32_t)sn)
        return NULL;
    /* LIGHT writes max(n, 1) + 4 colours: where that runs into the normals
     * TRANS_MVN reads afterwards, the microcode transforms lit colours
     * (not reproduced: such a batch runs as microcode; vu_hle_exact 0 takes
     * it with the normals as they are now, if only those extra colours run
     * into them) */
    if ((kind & (VU_HLE_LIGHT | VU_HLE_NRM)) == (VU_HLE_LIGHT | VU_HLE_NRM)) {
        uint32_t c0 = col0 & 0x3ffu, n0 = nrm0 & 0x3ffu;
        uint32_t x = vu_hle_exact ? 4u : 0u;
        if (c0 < n0 + (uint32_t)sn + x / 2u && n0 < c0 + (uint32_t)sn + x)
            return NULL;
    }
    b->kind = (uint16_t)kind;
    b->ns = ns;
    b->nv = (uint16_t)nv;
    b->clip = (uint8_t)clip;
    /* VIEWPORT's even ST.w: vf18.w, written last by TRANS_MVN (a raw
     * normal's w: the last it loads), else by LIGHT (1), else as it was */
    if (kind & VU_HLE_NRM) {
        uint32_t i = (sn & 1) ? (uint32_t)sn : (uint32_t)sn - 1u;
        b->vf18w = m[QWI(nrm0 + (i ? i : 1u)) + 3];
    } else {
        b->vf18w = (kind & VU_HLE_LIGHT) && !(kind & VU_HLE_LMAT) ? ONE : vu->vf[18].u[3];
    }
    vt = (VuHleVtx *)(void *)(tags + 4 * ns);
    if ((pos0 & 0x3ffu) + nv <= 1024u && (nrm0 & 0x3ffu) + nv <= 1024u &&
            (col0 & 0x3ffu) + nv <= 1024u && (stq0 & 0x3ffu) + nv <= 1024u &&
            !(kind & VU_HLE_TEXMAT)) {
        if (kind & VU_HLE_SETC) {
            uint32_t x = m[QWI(27)] | m[QWI(27) + 1] << 8 | m[QWI(27) + 2] << 16 | m[QWI(27) + 3] << 24;
            cap_vtx(vt, m + QWI(pos0), m + QWI(nrm0), NULL, m + QWI(stq0), nv);
            for (j = 0; j < nv; j++)
                memcpy(vt[j].c, &x, 4);
        } else if (!cap_vtx(vt, m + QWI(pos0), m + QWI(nrm0),
                     (kind & VU_HLE_LMAT) ? NULL : m + QWI(col0), m + QWI(stq0), nv))
            return NULL;
    } else
    for (j = 0; j < nv; j++) {
        const uint32_t *p = m + QWI(pos0 + j), *nr = m + QWI(nrm0 + j);
        const uint32_t *c = m + QWI(col0 + j), *s = m + QWI(stq0 + j);
        static const uint32_t c1[4] = { 1u, 1u, 1u, 1u };
        if (kind & VU_HLE_LMAT)
            c = c1;
        if (kind & VU_HLE_SETC)
            c = m + QWI(27);
        if ((c[0] | c[1] | c[2] | c[3]) > 255u)
            return NULL;
        vt[j].p[0] = p[0]; vt[j].p[1] = p[1]; vt[j].p[2] = p[2];
        vt[j].n[0] = nr[0]; vt[j].n[1] = nr[1]; vt[j].n[2] = nr[2];
        vt[j].c[0] = (uint8_t)c[0]; vt[j].c[1] = (uint8_t)c[1];
        vt[j].c[2] = (uint8_t)c[2]; vt[j].c[3] = (uint8_t)c[3];
        vt[j].st[0] = s[0]; vt[j].st[1] = s[1];
        vt[j].st[2] = (kind & VU_HLE_TEXMAT) ? s[2] : 0u;
    }
    b->size = ((uint32_t)((uint8_t *)vt - (uint8_t *)b) + (uint32_t)sizeof(VuHleVtx) * nv + 15u) & ~15u;
    if (clip && vu_hle_clipcheck) {
        /* the clip stage's test: any of the count's vertices outside the
         * guard band (TRANS_MVP_SCALE's clip codes) */
        for (j = 0; j < (uint32_t)sn; j++) {
            uint32_t r[4];
            clip_pos(b, m + QWI(pos0 + j), r);
            if (vu_clipbits(r[0], r[1], r[2], r[3])) {
                vu_hle_stats.clipped++;
                return NULL;
            }
        }
    }
    return b;
}

/* ---- check mode --------------------------------------------------------- */

typedef struct HLog { uint8_t *b; size_t n, cap; uint32_t kicks; } HLog;
static HLog hlog[2];
static unsigned hle_kind;

static void hlog_put(HLog *k, const void *p, size_t n)
{
    if (k->n + n > k->cap) {
        k->cap = (k->n + n) * 2 + 4096;
        k->b = (uint8_t *)realloc(k->b, k->cap);
    }
    memcpy(k->b + k->n, p, n);
    k->n += n;
}

static void hle_kick_rec(void *user, const uint32_t *qw, uint32_t n)
{
    (void)user;
    hlog_put(&hlog[0], qw, (size_t)n * 16u);
    hlog[0].kicks++;
}

/* the recompiled chain's packet: one GIF tag (EOP) and its PACKED data */
static void hle_tap(VUState *vu, uint16_t addr)
{
    uint32_t a = addr & 0x3ffu, lo = vu->mem.w[a * 4], hi = vu->mem.w[a * 4 + 1];
    uint32_t nreg = hi >> 28, nq, q;
    if (nreg == 0)
        nreg = 16;
    nq = ((hi >> 26) & 3u) == 0 ? (lo & 0x7fffu) * nreg : 0u;
    if (nq > 1023)
        nq = 1023;
    for (q = 0; q <= nq; q++)
        hlog_put(&hlog[1], vu->mem.b + ((a + q) & 0x3ffu) * 16, 16);
    hlog[1].kicks++;
}

void vu_hle_end(void)
{
    vu_hle_pending = 0;
    vu_xgkick_tap = NULL;
    vu_hle_stats.checked++;
    if (hlog[0].kicks != hlog[1].kicks || hlog[0].n != hlog[1].n ||
            memcmp(hlog[0].b, hlog[1].b, hlog[0].n)) {
        if (vu_hle_stats.mismatched++ < 8) {
            size_t w, shown = 0;
            fprintf(stderr, "vu_hle: chain %02x differs (kicks %u/%u, %u/%u bytes)\n",
                    (unsigned)hle_kind, (unsigned)hlog[0].kicks, (unsigned)hlog[1].kicks,
                    (unsigned)hlog[0].n, (unsigned)hlog[1].n);
            for (w = 0; w + 4 <= hlog[0].n && w + 4 <= hlog[1].n && shown < 12; w += 4) {
                uint32_t x, y;
                memcpy(&x, hlog[0].b + w, 4);
                memcpy(&y, hlog[1].b + w, 4);
                if (x != y) {
                    float fx, fy, qx, qy;
                    memcpy(&fx, &x, 4); memcpy(&fy, &y, 4);
                    memcpy(&qx, hlog[0].b + (w & ~15u) + 8, 4);
                    memcpy(&qy, hlog[1].b + (w & ~15u) + 8, 4);
                    fprintf(stderr, "  word %u (qword %u): hle %08x recomp %08x (/q: %g %g)\n",
                            (unsigned)(w / 4), (unsigned)(w / 16), (unsigned)x, (unsigned)y,
                            fx / qx, fy / qy);
                    shown++;
                }
            }
        }
    }
}

/* ---- the entry ---------------------------------------------------------- */

int vu_hle_try(VUState *vu, uint32_t lib_off)
{
    const uint32_t *m = vu->mem.w;
    uint16_t vi1;
    uint32_t e[10], L[10], k = 0, j, end;
    unsigned kind = 0;
    VuHleBatch *b;
    int clip = 0;
    if ((lib_off != LIB_CONVERT && lib_off != LIB_CONVTRANS && lib_off != LIB_LIGHT4 &&
         lib_off != LIB_SETCONV && lib_off != LIB_LIGHTL && lib_off != LIB_SETTRANS) || vu->data_mask != 0x3fffu || vu_hle_pending)
        return 0;
    vi1 = vu->vi[1];
    for (j = 0; j < 10; j++) {
        e[j] = (uint16_t)m[QWI(vi1 + j)];
        L[j] = lib_at(vu, e[j]);
    }
    if ((lib_off == LIB_CONVERT || lib_off == LIB_SETCONV) && L[k] == LIB_LIGHT) {
        kind |= VU_HLE_LIGHT;
        k++;
    }
    if (lib_off == LIB_LIGHT4)
        kind |= VU_HLE_LIGHT | VU_HLE_LMAT;
    if (lib_off == LIB_LIGHTL)
        kind |= VU_HLE_LIGHT | VU_HLE_LMAT | VU_HLE_LOCAL;
    if (lib_off == LIB_SETTRANS || lib_off == LIB_SETCONV)
        kind |= VU_HLE_SETC;
    if (lib_off == LIB_CONVTRANS || lib_off == LIB_SETTRANS) {
        /* converted and transformed already: the clip stage or on */
    } else if (L[k] == LIB_TRANS) {
        k++;
    } else {
        if (L[k] == LIB_MV) {
            k++;
            if (L[k] == LIB_MTNP) {
                kind |= VU_HLE_TEXMAT;
                k++;
            }
        } else if (L[k] == LIB_MVN && L[k + 1] == LIB_TEXGEN) {
            kind |= VU_HLE_NRM | VU_HLE_TEXGEN;
            k += 2;
        } else {
            return 0;
        }
        if (L[k] != LIB_MP || L[k + 1] != LIB_SCALE)
            return 0;
        kind |= VU_HLE_MV;
        k += 2;
    }
    if (L[k] == LIB_CLIPTSA || L[k] == LIB_CLIPTS) {
        if (L[k + 1] != LIB_CLIPEXIT)
            return 0;
        clip = L[k] == LIB_CLIPTS ? 2 : 1;
        k += 2;
    } else if (L[k] == LIB_CLIPTSAC || (vu_hle_one && (L[k] == LIB_CLIPTC || L[k] == LIB_CLIPTSC))) {
        /* the stages a triangle goes through: qwords 33.x, 35.x on */
        uint32_t f = L[k + 2] == LIB_FOG, cull = lib_at(vu, (uint16_t)m[QWI(35)]);
        if (L[k + 1] != LIB_CLIPEXIT ||
                lib_at(vu, (uint16_t)m[QWI(33)]) != LIB_CLIPSETUP ||
                (cull != LIB_CULLBACK && cull != LIB_CULLFRONT) ||
                (f && lib_at(vu, (uint16_t)m[QWI(36)]) != LIB_CLIPFOG) ||
                lib_at(vu, (uint16_t)m[QWI(36u + f)]) != LIB_VKEC ||
                m[QWI(31) + 2] != (f ? ONE : 0u))
            return 0;
        clip = 1;
        kind |= VU_HLE_CULL | (cull == LIB_CULLFRONT ? VU_HLE_CULLF : 0u);
        if (L[k] != LIB_CLIPTSAC)
            kind |= VU_HLE_ONE | (L[k] == LIB_CLIPTC ? VU_HLE_TRI : 0u);
        k += 2;
    }
    if (L[k] == LIB_FOG) {
        kind |= VU_HLE_FOG;
        k++;
    }
    if (k + 1 >= 10 || L[k + 1] != LIB_ENDSTAGE)
        return 0;
    if ((kind & VU_HLE_ONE) && L[k] == LIB_VKE)
        ;                       /* culled, one strip or loose triangles */
    else if (kind & VU_HLE_ONE)
        return 0;
    else if (L[k] == LIB_VKE && clip != 1 && vu_hle_one)
        kind |= VU_HLE_ONE;
    else if (L[k] != LIB_VKEA || clip == 2)
        return 0;
    clip = clip != 0;
    end = k + 1;
    if (!vu_hle_flat && !(kind & VU_HLE_MV) &&
        !((m[QWI(4) + 3] | m[QWI(5) + 3] | m[QWI(6) + 3]) & 0x7fffffffu)) {
        vu_hle_stats.flat++;
        return 0;
    }
    b = capture(vu, kind, clip, lib_off == LIB_SETTRANS);
    if (!b) {
        vu_hle_stats.declined++;
        return 0;
    }
    {
        uint32_t t3 = vu->vi[3];
        const uint32_t *q = m + QWI(t3 + 1u);
        vu_hle_last.kind = (uint16_t)kind;
        vu_hle_last.clip = (uint16_t)clip;
        vu_hle_last.pos = (uint16_t)((q[0] - t3) & 0x3ffu);
        vu_hle_last.nrm = (uint16_t)((q[1] - t3) & 0x3ffu);
        vu_hle_last.col = (uint16_t)((q[2] - t3) & 0x3ffu);
        vu_hle_last.stq = (uint16_t)((q[3] - t3) & 0x3ffu);
        vu_hle_last.z31 = m[QWI(31) + 2];
    }
    vu_hle_stats.kind_runs[kind & 255u]++;
    vu_hle_stats.local += (kind & VU_HLE_LOCAL) != 0;
    if (vu_hle_mode == 2) {
        /* the chain runs; its kicks are compared with these at the end */
        hlog[0].n = hlog[1].n = 0;
        hlog[0].kicks = hlog[1].kicks = 0;
        vu_hle_build(b, hle_kick_rec, NULL);
        if (kind & VU_HLE_CULL)                  /* the loop's end: an empty tag */
            hle_kick_rec(NULL, m + QWI(73), 1);
        vu_xgkick_tap = hle_tap;
        hle_kind = kind;
        vu_hle_pending = 1;
        return 0;
    }
    vu_hle_stats.runs++;
    vu_hle_stats.verts += b->nv;
    par_done(b);
    if (vu_hle_emit)
        vu_hle_emit(b);
    /* on at EXECUTE_ENDSTAGE, as VIEWPORT_KICK_END_ARRAY's jr leaves it */
    vu->vi[1] = (uint16_t)(vi1 + end + 1u);
    vu->tpc = (e[end] * 8u) & vu->micro_mask;
    return 1;
}

VuHleTmpl vu_hle_last;

int vu_hle_model(VUState *vu, const VuHleTmpl *t, uint32_t top, uint32_t n,
                 uint32_t ns, const VuHleVtx *vx, VuHleMdl *mdl)
{
    const uint32_t *m = vu->mem.w;
    const unsigned kind = t->kind;
    VuHleBatch *b;
    uint32_t *tags, nv = 0, j;
    if (vu_hle_mode != 1 || vu_hle_pending || (kind & (VU_HLE_ONE | VU_HLE_TEXMAT | VU_HLE_LOCAL | VU_HLE_SETC)) ||
            ((kind & VU_HLE_NRM) && vu_hle_exact) ||
            n < 1 || n > mdl->cnt || ns < 1 || ns > 16u || m[QWI(31) + 2] != t->z31)
        return 0;
    if (!vu_hle_flat && !(kind & VU_HLE_MV) &&
            !((m[QWI(4) + 3] | m[QWI(5) + 3] | m[QWI(6) + 3]) & 0x7fffffffu))
        return 0;
    b = vu_hle_buf ? (VuHleBatch *)vu_hle_buf((uint32_t)(sizeof(VuHleBatch) + sizeof(VuHlePar)) + 16u * ns) : NULL;
    if (!b)
        b = (VuHleBatch *)(void *)cap_buf;
    b->vx = vx;
    b->mdl = mdl;
    par_put(b, m, kind, (uint16_t)m[QWI(75) + 2]);
    tags = (uint32_t *)(uintptr_t)vu_hle_tags(b);
    for (j = 0; j < ns; j++) {
        const uint32_t *g = m + QWI(top + t->pos - 16u + j);
        uint32_t nl = (uint16_t)g[0];
        if (nl < 1 || nl > 1000)
            return 0;
        memcpy(tags + 4 * j, g, 16);
        if (kind & VU_HLE_CULL) {
            tags[4 * j + 1] = (m[QWI(25) + 1] & ~(7u << 15)) | 4u << 15;
            tags[4 * j + 2] = m[QWI(25) + 2];
            tags[4 * j + 3] = m[QWI(25) + 3];
        }
        nv += nl;
    }
    if (nv > n)
        return 0;
    b->kind = (uint16_t)kind;
    b->ns = (uint16_t)ns;
    b->nv = (uint16_t)nv;
    b->clip = (uint8_t)t->clip;
    b->vf18w = (kind & VU_HLE_LIGHT) && !(kind & VU_HLE_LMAT) ? ONE : vu->vf[18].u[3];
    b->size = (uint32_t)((uint8_t *)(tags + 4 * ns) - (uint8_t *)b);
    if (t->clip && vu_hle_clipcheck)
        for (j = 0; j < n; j++) {
            uint32_t r[4];
            clip_pos(b, vx[j].p, r);
            if (vu_clipbits(r[0], r[1], r[2], r[3]))
                return 0;       /* (counted when the program runs) */
        }
    vu_hle_stats.kind_runs[kind & 255u]++;
    vu_hle_stats.runs++;
    vu_hle_stats.verts += nv;
    par_done(b);
    if (vu_hle_emit)
        vu_hle_emit(b);
    return 1;
}
