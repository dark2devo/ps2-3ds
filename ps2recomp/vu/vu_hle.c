/*
 * ps2recomp/vu/vu_hle.c -- VU1 render chains taken over at a higher level
 * (vu_hle.h; docs/ygo/vu-microcode.md, "HLE chains").
 *
 * The chain (VU_HLE_LIGHT_FOG), from the jump list EXECUTE_RENDERLIST set
 * up at qword 78 (vi01 at EXECUTE_CONVERT_COLOR points at the next entry):
 *
 *   EXECUTE_CONVERT_COLOR    colours (TOP+1.z) itof0 in place
 *   LIGHT_INFINITE_4_MC_AD   4 infinite lights, normals at TOP+1.y
 *   TRANS_MVP_SCALE          positions (TOP+1.x) to clip space, Q = 1/w
 *                            into STQ.z, colours *= qword 29
 *   [CLIP_TRIANGLESTRIP_ARRAY + CLIP_SHARED's exit for "no vertex outside
 *    the guard band"]
 *   FOG_LINEAR               STQ.w = clamp(w * fog.x + fog.y, 0, 255)
 *   VIEWPORT_KICK_END_ARRAY  per strip: the GIF tag from its template, per
 *                            vertex ST*Q, RGBA, XYZF; XGKICK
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
VuHleStats vu_hle_stats;
void (*vu_hle_emit)(const VuHleBatch *b);
int vu_hle_pending;

#define QWI(a) ((((uint32_t)(a)) & 0x3ffu) * 4u)

/* library offsets of the modules (vu_blocks) */
#define LIB_CONVERT   0x0c370u
#define LIB_LIGHT     0x05de0u
#define LIB_TRANS     0x007e0u
#define LIB_CLIPTSA   0x0cbf0u
#define LIB_CLIPEXIT  0x0d280u      /* CLIP_SHARED + 0x270 */
#define LIB_FOG       0x0e640u
#define LIB_VKEA      0x0b1b0u
#define LIB_ENDSTAGE  0x00140u

#define ONE 0x3f800000u
#define F255 0x437f0000u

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
    uint32_t qz, f;     /* STQ.z (0 + Q), STQ.w (F) */
} HV;

static void chain_vertex(const VuHleBatch *b, const VuHleVtx *v, HV *o)
{
    uint32_t C[4], D[4], M[4], La, L, a0, acc, q, st, F, l;
    for (l = 0; l < 4; l++)
        C[l] = vu_xitof(v->c[l], 0);                     /* EXECUTE_CONVERT_COLOR */
    /* LIGHT_INFINITE_4_MC_AD (light_x, not the last vertex) */
    for (l = 0; l < 4; l++) {
        D[l] = vu_xmadd(vu_xmadd(vu_xmul(b->ldir[0][l], v->n[0]), b->ldir[1][l], v->n[1]),
                        b->ldir[2][l], v->n[2]);
        M[l] = vu_fmax(D[l], 0u);
    }
    for (l = 0; l < 3; l++) {
        La = vu_xmadd(vu_xmadd(vu_xmadd(vu_xmul(b->lcol[0][l], M[0]), b->lcol[1][l], M[1]),
                               b->lcol[2][l], M[2]),
                      b->lcol[3][l], M[3]);
        L = vu_xmadd(La, b->amb[l], ONE);
        o->c[l] = vu_fmin(vu_xmadd(vu_xmul(L, C[l]), b->emis[l], ONE), F255);
    }
    o->c[3] = vu_fmin(C[3], F255);
    /* TRANS_MVP_SCALE (trans_x) */
    for (l = 0; l < 4; l++) {
        a0 = vu_xadd(0u, b->mat[3][l]);
        acc = vu_xmadd(vu_xmadd(a0, b->mat[0][l], v->p[0]), b->mat[1][l], v->p[1]);
        o->r[l] = vu_xmadd(acc, b->mat[2][l], v->p[2]);
    }
    for (l = 0; l < 4; l++)
        o->c[l] = vu_xmul(o->c[l], b->cscale[l]);
    q = vu_xdiv(ONE, o->r[3], &st);
    o->qz = vu_xadd(0u, q);
    /* FOG_LINEAR: mulay.w ACC,vf00,vf23y; maddx.w; minii.w I=255; maxi.w
     * I=0; add.w with STQ.w (0 after TRANS) */
    F = vu_xmadd(vu_xmul(ONE, b->fog[1]), o->r[3], b->fog[0]);
    F = vu_fmax(vu_fmin(F, F255), 0u);
    o->f = vu_xadd(F, 0u);
}

/* ---- the packets ------------------------------------------------------- */

void vu_hle_build(const VuHleBatch *b,
                  void (*kick)(void *user, const uint32_t *qw, uint32_t n),
                  void *user)
{
    static uint32_t pk[4 * (1u + 3u * VU_HLE_MAXV)];
    const uint32_t *tags = vu_hle_tags(b);
    const VuHleVtx *vt = vu_hle_vtx(b);
    uint32_t accb[3], t, i, l, a = 0;
    for (l = 0; l < 3; l++)
        accb[l] = vu_xmul(b->voff[l], ONE);              /* mulaw.xyz ACC,vf05,vf00w */
    for (t = 0; t < b->ns; t++) {
        uint32_t nl = tags[4 * t] & 0xffffu, *o = pk + 4;
        memcpy(pk, tags + 4 * t, 16);
        pk[0] = (uint32_t)(int32_t)(int16_t)(uint16_t)(0x8000u | nl);
        for (i = 0; i < nl; i++, o += 12) {
            HV h;
            const VuHleVtx *v = &vt[a + i];
            chain_vertex(b, v, &h);
            o[0] = vu_xmul(v->st[0], h.qz);
            o[1] = vu_xmul(v->st[1], h.qz);
            o[2] = (i & 1u) ? h.qz : vu_xadd(0u, h.qz);
            o[3] = (i & 1u) ? h.f : b->vf18w;
            for (l = 0; l < 4; l++)
                o[4 + l] = vu_xftoi(h.c[l], 0);
            for (l = 0; l < 3; l++)
                o[8 + l] = vu_xftoi(vu_xmadd(accb[l], vu_xmul(b->vscale[l], h.qz), h.r[l]), 4);
            o[11] = vu_xftoi(h.f, 4);
        }
        kick(user, pk, 1u + 3u * nl);
        a += nl;
    }
}

/* ---- capture ----------------------------------------------------------- */

static uint32_t cap_buf[(sizeof(VuHleBatch) + 16u * VU_HLE_MAXS +
                         sizeof(VuHleVtx) * VU_HLE_MAXV + 16u) / 4u];

static void cp4(uint32_t d[4], const uint32_t *m, uint32_t qw)
{
    memcpy(d, m + QWI(qw), 16);
}

/* the batch at TOP into cap_buf; 0: declined */
static VuHleBatch *capture(VUState *vu, int clip)
{
    const uint32_t *m = vu->mem.w;
    const uint16_t vi3 = vu->vi[3];
    VuHleBatch *b = (VuHleBatch *)(void *)cap_buf;
    uint32_t *tags = (uint32_t *)(void *)(b + 1);
    VuHleVtx *vt;
    uint16_t n = (uint16_t)m[QWI(vi3)], ns = (uint16_t)m[QWI(vi3) + 1];
    uint16_t pos0 = (uint16_t)m[QWI(vi3 + 1u)], nrm0 = (uint16_t)m[QWI(vi3 + 1u) + 1];
    uint16_t col0 = (uint16_t)m[QWI(vi3 + 1u) + 2], stq0 = (uint16_t)m[QWI(vi3 + 1u) + 3];
    uint16_t vi7 = (uint16_t)m[QWI(75) + 2];
    uint32_t t, j, nv = 0, l;
    int16_t sn = (int16_t)n;
    if (sn < 1 || sn > 1000 || ns < 1 || ns > VU_HLE_MAXS)
        return NULL;
    for (t = 0; t < ns; t++) {
        uint32_t nl = (uint16_t)m[QWI(pos0 - 16u + t)];
        if (nl < 1 || nl > 1000)
            return NULL;
        memcpy(tags + 4 * t, m + QWI(pos0 - 16u + t), 16);
        nv += nl;
    }
    if (nv > (uint32_t)sn)
        return NULL;
    b->kind = VU_HLE_LIGHT_FOG;
    b->ns = ns;
    b->nv = (uint16_t)nv;
    b->clip = (uint16_t)clip;
    b->vf18w = ONE;                       /* LIGHT leaves vf18 = (L, 1) */
    for (l = 0; l < 4; l++)
        cp4(b->mat[l], m, 4u + l);
    cp4(b->cscale, m, 29);
    for (l = 0; l < 3; l++)
        cp4(b->ldir[l], m, vi7 + l);
    for (l = 0; l < 4; l++)
        cp4(b->lcol[l], m, vi7 + 6u + l);
    cp4(b->amb, m, vi7 + 14u);
    cp4(b->emis, m, vi7 + 15u);
    cp4(b->fog, m, 31);
    cp4(b->vscale, m, 44);
    cp4(b->voff, m, 45);
    vt = (VuHleVtx *)(void *)(tags + 4 * ns);
    for (j = 0; j < nv; j++) {
        const uint32_t *p = m + QWI(pos0 + j), *nr = m + QWI(nrm0 + j);
        const uint32_t *c = m + QWI(col0 + j), *s = m + QWI(stq0 + j);
        if ((c[0] | c[1] | c[2] | c[3]) > 255u)
            return NULL;
        vt[j].p[0] = p[0]; vt[j].p[1] = p[1]; vt[j].p[2] = p[2];
        vt[j].n[0] = nr[0]; vt[j].n[1] = nr[1]; vt[j].n[2] = nr[2];
        vt[j].c[0] = (uint8_t)c[0]; vt[j].c[1] = (uint8_t)c[1];
        vt[j].c[2] = (uint8_t)c[2]; vt[j].c[3] = (uint8_t)c[3];
        vt[j].st[0] = s[0]; vt[j].st[1] = s[1];
    }
    b->size = ((uint32_t)sizeof(VuHleBatch) + 16u * ns + (uint32_t)sizeof(VuHleVtx) * nv + 15u) & ~15u;
    if (clip && vu_hle_clipcheck) {
        /* the clip stage's test: any of the count's vertices outside the
         * guard band (TRANS_MVP_SCALE's clip codes) */
        for (j = 0; j < (uint32_t)sn; j++) {
            const uint32_t *p = m + QWI(pos0 + j);
            uint32_t r[4], acc;
            for (l = 0; l < 4; l++) {
                acc = vu_xmadd(vu_xmadd(vu_xadd(0u, b->mat[3][l]), b->mat[0][l], p[0]),
                               b->mat[1][l], p[1]);
                r[l] = vu_xmadd(acc, b->mat[2][l], p[2]);
            }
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
            fprintf(stderr, "vu_hle: chain differs (kicks %u/%u, %u/%u bytes)\n",
                    (unsigned)hlog[0].kicks, (unsigned)hlog[1].kicks,
                    (unsigned)hlog[0].n, (unsigned)hlog[1].n);
            for (w = 0; w + 4 <= hlog[0].n && w + 4 <= hlog[1].n && shown < 12; w += 4) {
                uint32_t x, y;
                memcpy(&x, hlog[0].b + w, 4);
                memcpy(&y, hlog[1].b + w, 4);
                if (x != y) {
                    fprintf(stderr, "  word %u (qword %u): hle %08x recomp %08x\n",
                            (unsigned)(w / 4), (unsigned)(w / 16), (unsigned)x, (unsigned)y);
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
    uint32_t e[7], k, j, end;
    VuHleBatch *b;
    int clip = 0;
    if (lib_off != LIB_CONVERT || vu->data_mask != 0x3fffu || vu_hle_pending)
        return 0;
    vi1 = vu->vi[1];
    for (j = 0; j < 7; j++)
        e[j] = (uint16_t)m[QWI(vi1 + j)];
    if (lib_at(vu, e[0]) != LIB_LIGHT || lib_at(vu, e[1]) != LIB_TRANS)
        return 0;
    k = 2;
    if (lib_at(vu, e[2]) == LIB_CLIPTSA) {
        if (lib_at(vu, e[3]) != LIB_CLIPEXIT)
            return 0;
        clip = 1;
        k = 4;
    }
    if (lib_at(vu, e[k]) != LIB_FOG || lib_at(vu, e[k + 1]) != LIB_VKEA ||
            lib_at(vu, e[k + 2]) != LIB_ENDSTAGE)
        return 0;
    end = k + 2;
    b = capture(vu, clip);
    if (!b) {
        vu_hle_stats.declined++;
        return 0;
    }
    if (vu_hle_mode == 2) {
        /* the chain runs; its kicks are compared with these at the end */
        hlog[0].n = hlog[1].n = 0;
        hlog[0].kicks = hlog[1].kicks = 0;
        vu_hle_build(b, hle_kick_rec, NULL);
        vu_xgkick_tap = hle_tap;
        vu_hle_pending = 1;
        return 0;
    }
    vu_hle_stats.runs++;
    vu_hle_stats.verts += b->nv;
    if (vu_hle_emit)
        vu_hle_emit(b);
    /* on at EXECUTE_ENDSTAGE, as VIEWPORT_KICK_END_ARRAY's jr leaves it */
    vu->vi[1] = (uint16_t)(vi1 + end + 1u);
    vu->tpc = (e[end] * 8u) & vu->micro_mask;
    return 1;
}
