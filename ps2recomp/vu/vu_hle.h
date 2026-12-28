/*
 * ps2recomp/vu/vu_hle.h -- VU1 render chains taken over at a higher level
 * (docs/ygo/vu-microcode.md, "HLE chains").
 *
 * A VU1 program that runs a known chain of modules over one batch is not
 * run. vu_exec hands it to vu_hle_try at the chain's first module; the
 * batch's inputs (the vertices as the VIF unpacked them, the matrix, the
 * lights, fog, viewport and the GIF tag templates) are captured into a
 * VuHleBatch, given to vu_hle_emit, and the program goes on at the jump
 * list's EXECUTE_ENDSTAGE as if the chain had run. What consumes the
 * batch draws it: on the GPU with a vertex shader doing the chain's work
 * (the 3DS), or by vu_hle_build, which makes the GIF packets the chain
 * would have kicked, bit for bit (the PC, and the fall-back).
 *
 * vu_hle_mode 2 (check) captures, builds the packets, then runs the chain
 * as usual and compares its XGKICKs with them.
 */
#ifndef PS2RECOMP_VU_HLE_H
#define PS2RECOMP_VU_HLE_H

#include <stdint.h>
#include "vu_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* the chains: EXECUTE_CONVERT_COLOR, then (kind, a set of these)
 *   [LIGHT_INFINITE_4_MC_AD]                       VU_HLE_LIGHT
 *   TRANS_MVP_SCALE                                (no MV)
 *   | TRANS_MV [TRANS_MT_NONPROJECTIVE] TRANS_MP SCALE_COLORS
 *                                                  VU_HLE_MV [| TEXMAT]
 *   | TRANS_MVN TEXGEN_SPHERICAL TRANS_MP SCALE_COLORS
 *                                                  VU_HLE_MV | NRM | TEXGEN
 *   (or, for EXECUTE_CONVERT_COLOR and TRANS_MVP_SCALE without light,
 *   TRANS_CONVERT_MVP_SCALE, the two in one module)
 *   [CLIP_TRIANGLESTRIP_ARRAY, CLIP_SHARED's no-clip exit]   (clip)
 *   | CLIP_TRIANGLESTRIP_ARRAY_CULLFACE, CLIP_STANDARD with CULL_BACKFACE
 *     (or CULL_FRONTFACE: VU_HLE_CULLF)
 *   [CLIP_FOG_LINEAR] VIEWPORT_KICK_END_CLIP a triangle      VU_HLE_CULL
 *   [FOG_LINEAR]                                   VU_HLE_FOG
 *   VIEWPORT_KICK_END_ARRAY, EXECUTE_ENDSTAGE
 *   or, for one strip, CLIP_TRIANGLESTRIP and VIEWPORT_KICK_END in the places
 *   of the two _ARRAYs                             VU_HLE_ONE
 * LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED starts a chain as LIGHT_INFINITE_4
 * does (VU_HLE_LOCAL; the monsters of the attack scene, after BLEND_* or
 * with vertices the EE skinned), TRANS_SETCONVERT_MVP_SCALE one as
 * TRANS_CONVERT_MVP_SCALE and EXECUTE_SET_CONVERT_COLOR one as
 * EXECUTE_CONVERT_COLOR (both VU_HLE_SETC). CLIP_TRIANGLESTRIP_CULLFACE and
 * CLIP_TRIANGLE_CULLFACE (VU_HLE_TRI) are the culling chain for one strip
 * and for loose triangles (VU_HLE_ONE too, VIEWPORT_KICK_END in the list) */
enum {
    VU_HLE_LIGHT  = 1,      /* 4 infinite lights on the colours */
    VU_HLE_MV     = 2,      /* eye = mat * p, clip = mp * eye (else clip = mat * p) */
    VU_HLE_NRM    = 4,      /* eye normals = nmat * n (for TEXGEN) */
    VU_HLE_TEXGEN = 8,      /* S, T: sphere map of the eye reflection, tgm */
    VU_HLE_TEXMAT = 16,     /* S, T = tmat * (S, T, R, 1) */
    VU_HLE_FOG    = 32,     /* F from the clip w (else 0) */
    VU_HLE_LMAT   = 64,     /* with LIGHT: LIGHT_INFINITE_4, which starts the
                               chain: the colour is the light's alone, alpha
                               lcol[0].w; the vertices' c are 1 */
    VU_HLE_ONE    = 256,    /* one strip of all the vertices, its tag at qword 24;
                               every vertex as an _ARRAY strip's odd ones */
    VU_HLE_LOCAL  = 512,    /* with LIGHT and LMAT: local lights too, amb what
                               the colour starts from */
    VU_HLE_SETC   = 1024,   /* the vertices' c are all qword 27 */
    VU_HLE_CULL   = 128,    /* back faces not drawn: a strip's triangle i is
                               where (-1)^i * (its area in x/w, y/w) < 0 */
    VU_HLE_CULLF  = 2048,   /* with CULL: CULL_FRONTFACE, the other way:
                               drawn where that is negative */
    VU_HLE_TRI    = 4096    /* with CULL and ONE: every three vertices a
                               triangle, all as a strip's even ones */
};
/* the first chain taken over */
#define VU_HLE_LIGHT_FOG (VU_HLE_LIGHT | VU_HLE_FOG)

#define VU_HLE_MAXV 1024u
#define VU_HLE_MAXS 64u
#define VU_HLE_MAXL 4u         /* local lights; the game has 2 */

/* one vertex as unpacked: position and normal (float bits), the colour
 * (the unpacked integers, 0..255), S, T and the third texture word (float
 * bits; the third 0 unless VU_HLE_TEXMAT, the one chain that reads it).
 * 40 bytes, the GPU's vertex format for the chains */
typedef struct VuHleVtx {
    uint32_t p[3];
    uint32_t n[3];
    uint8_t  c[4];
    uint32_t st[3];
} VuHleVtx;

/* a chain's parameters, as VU words */
typedef struct VuHlePar {
    uint32_t mat[4][4];      /* qwords 4..7: clip = mat * (p, 1); with
                                VU_HLE_MV qwords 0..3, eye = mat * (p, 1) */
    uint32_t cscale[4];      /* qword 29: colour scale after the light */
    uint32_t ldir[3][4];     /* light directions: row k = component k, lane l = light l */
    uint32_t lcol[4][4];     /* light l's colour */
    uint32_t amb[4], emis[4];
    uint32_t fog[4];         /* qword 31: F = w * x + y, clamped 0..255 */
    uint32_t vscale[4], voff[4];   /* qwords 44, 45 */
    uint32_t mp[4][4];       /* qwords 12..15: clip = mp * (eye.xyz, 1) */
    uint32_t nmat[3][4];     /* qwords 8..10: eye normal = nmat * n */
    uint32_t tmat[4][4];     /* qwords 16..19: the texture matrix */
    uint32_t tgm[4][4];      /* qwords 20..23: TEXGEN_SPHERICAL's matrix */
    uint32_t ctag[4];        /* VU_HLE_CULL: qword 25, a triangle's GIF tag */
    uint32_t mate[4][4];     /* VU_HLE_LOCAL: the material's emissive, ambient
                                and diffuse, the scene's ambient */
    uint32_t loc[VU_HLE_MAXL][4][4];   /* a light's attenuation, position,
                                ambient, diffuse */
    uint32_t serial;         /* the receiver's: new with every set of them */
    uint32_t nloc, pad[2];   /* local lights */
} VuHlePar;

/* a model whose vertices are kept (gsvu.c, VtMdl) */
typedef struct VuHleMdl {
    float box[6];            /* the vertices' middle and half extent, x y z */
    uint32_t cnt;            /* how many there are */
    uint32_t gpu;            /* the GS back end's: where it keeps them; 0 when made */
} VuHleMdl;

/* a captured batch: this header, the parameters if npar (else they are the
 * ones of the last batch that had them), ns GIF tag templates (4 words
 * each), then nv vertices. The strips are consecutive: strip t has the
 * NLOOP of its tag (low 15 bits of word 0) vertices. */
typedef struct VuHleBatch {
    uint32_t size;           /* bytes, everything; a multiple of 16 */
    uint16_t kind, ns;       /* kind: VU_HLE_* */
    uint16_t nv;
    uint8_t  clip, npar;     /* clip: the chain had the clip stage */
    uint32_t vf18w;          /* VIEWPORT's ST.w of even vertices */
    union {
        struct {
            const VuHlePar *par;    /* vu_hle.c's, then the receiver's copy
                                       (vu_hle_take) */
            const VuHleVtx *vx;     /* the vertices are here, not behind the
                                       tags (vu_hle_model); else NULL */
            VuHleMdl *mdl;          /* with vx */
        };
        uint8_t pad[sizeof(void *) == 4 ? 16 : 32];
    };
} VuHleBatch;

static inline const uint32_t *vu_hle_tags(const VuHleBatch *b)
{
    return (const uint32_t *)(const void *)((const uint8_t *)(b + 1) +
                                            (b->npar ? sizeof(VuHlePar) : 0));
}
static inline const VuHleVtx *vu_hle_vtx(const VuHleBatch *b)
{
    return b->vx ? b->vx : (const VuHleVtx *)(const void *)(vu_hle_tags(b) + 4u * b->ns);
}
/* the receiver of a batch (of every one, in order): its parameters */
void vu_hle_take(VuHleBatch *b);
/* the next batch has its parameters with it, whatever the last one had */
void vu_hle_par_reset(void);

typedef struct VuHleStats {
    uint32_t runs, verts;            /* taken over */
    uint32_t declined, clipped;      /* declined; of which the clip stage would clip */
    uint32_t flat;                   /* 2D batches left to the microcode */
    uint32_t local;                  /* taken, with local lights (VU_HLE_LOCAL) */
    uint32_t checked, mismatched;
    uint32_t kind_runs[256];         /* taken (or checked), by kind */
} VuHleStats;

/* 0 off (default), 1 on, 2 check */
extern int vu_hle_mode;
/* chains with the clip stage: 1 decline the batches the microcode would
 * clip (the transform runs here to find out; for vu_hle_build, which has
 * no clipping), 0 take them all (a GPU clips) */
extern int vu_hle_clipcheck;
/* batches whose matrix gives every vertex the same w (2D: text, HUD): 1
 * take them, 0 leave them to the microcode (a GPU back end: the chain
 * truncates positions to 1/16 pixel, a shader does not, and text drawn
 * texel on pixel loses rows by it) */
extern int vu_hle_flat;
/* 1 (default): batches whose microcode lights the first normals by mistake
 * (LIGHT runs past its colours into them) are left to it. 0: taken, with
 * the normals as they were sent (a GPU back end) */
extern int vu_hle_exact;
/* 0: one-strip chains (VU_HLE_ONE) run as microcode */
extern int vu_hle_one;
extern VuHleStats vu_hle_stats;
/* where a captured batch goes (mode 1); NULL: nowhere */
extern void (*vu_hle_emit)(const VuHleBatch *b);
/* optional: where to capture a batch of at most max bytes (16-byte
 * aligned), so vu_hle_emit gets it in place instead of a copy (the VU
 * thread's queue to the GS stage); NULL: a buffer of vu_hle.c's own */
extern void *(*vu_hle_buf)(uint32_t max);

/* vu_exec, entering a block at its start at library offset lib_off:
 * nonzero if the chain was taken over (vu->tpc is where to go on) */
int vu_hle_try(VUState *vu, uint32_t lib_off);
/* what the last batch taken over was: its chain and where its arrays were
 * (from TOP, qwords) */
typedef struct VuHleTmpl {
    uint16_t kind, clip;
    uint16_t pos, nrm, col, stq;
    uint32_t z31;                   /* qword 31.z, which vu_hle_try reads */
} VuHleTmpl;
extern VuHleTmpl vu_hle_last;
/* a batch whose vertices are known already, sent the same way again with
 * the parameters now in VU memory: cnt vertices at vx, n and ns as its
 * header has them. 0: not done (run the program) */
int vu_hle_model(VUState *vu, const VuHleTmpl *t, uint32_t top, uint32_t n,
                 uint32_t ns, const VuHleVtx *vx, VuHleMdl *mdl);
/* vu_exec, returning: the check of a chain run in mode 2 */
extern int vu_hle_pending;
void vu_hle_end(void);

/* The GIF packets of the batch, one per strip, as the chain makes them:
 * kick(user, qwords, n) with the tag and its 3 * NLOOP qwords. */
void vu_hle_build(const VuHleBatch *b,
                  void (*kick)(void *user, const uint32_t *qw, uint32_t n),
                  void *user);

#ifdef __cplusplus
}
#endif
#endif
