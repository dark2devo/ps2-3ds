/* gs_hw.h -- the GS model's hardware-rasteriser front end.
 *
 * With a back end installed (gs_hw_set_backend), the GS model keeps
 * everything but the pixels: GIF parsing, registers, local memory,
 * transfers, the CLUT and the decoded-texture cache stay in gs/, while
 * every primitive becomes triangles in window coordinates plus one
 * GSHwState that the back end turns into GPU state (the 3DS: citro3d on
 * the PICA200, platform/3ds-ygo/gs_pica.c). Without one, gs_draw.c
 * rasterises in software as before; the PC runner never installs one.
 *
 * The front end (gs_hw.c, portable C99) does the parts that are the same
 * for any GPU, and is unit-tested with a mock back end in gs/tests:
 *
 *  - state: the GS registers of the primitive's context folded into a
 *    GSHwState (blend equation mapped onto src*f +/- dst*f, the texture
 *    function, alpha/depth tests, fog, scissor), rebuilt only when a
 *    register, the CLUT or local memory changed;
 *  - vertices: XYOFFSET, 12.4 fixed point, Z normalised by the Z format,
 *    STQ or UV texel coordinates; sprites become two triangles, lines and
 *    points thin quads, flat shading copies the last colour;
 *  - textures: level 0 read through gs_draw.c's raw decoded-texture cache
 *    (validated by the 8 KB page write generations), the palette or TEXA
 *    applied, cached as back-end textures per (place, size, palette
 *    hash), valid while the texture's own 256-byte blocks are unwritten,
 *    and found again by the blocks' contents (hash, then an exact
 *    compare against a copy) when the game uploads them again;
 *  - frame buffers: a render target per (FBP, FBW, PSM) and a depth
 *    buffer per ZBP. A target the GPU drew into is "dirty": its pages in
 *    local memory are stale. Anything that reads those pages on the CPU
 *    side -- a texture or CLUT load, a local->host or local->local
 *    transfer -- first downloads the target into local memory; a transfer
 *    that writes into a target's pages is uploaded into it before the
 *    next draw. Every such event is counted and logged (gs_hw_stats);
 *  - display: PMODE/DISPLAY1/2/DISPFB1/2 become one or two textured quads
 *    from the targets (GSHwCircuit), the back end composes them.
 *
 * Colours: the GS's 0x80 = 1.0 alpha is stored doubled in the targets
 * (0x80 -> 0xff), so the GPU's blender can use As and Ad directly; the
 * back end doubles the combiner's alpha output, and downloads halve it.
 */
#ifndef GS_HW_H
#define GS_HW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* blend factors and equations, as most GPUs have them */
enum {
    GSHW_BF_ZERO, GSHW_BF_ONE,
    GSHW_BF_SRC_ALPHA, GSHW_BF_INV_SRC_ALPHA,
    GSHW_BF_DST_ALPHA, GSHW_BF_INV_DST_ALPHA,
    GSHW_BF_CONST_ALPHA, GSHW_BF_INV_CONST_ALPHA
};
enum { GSHW_BOP_ADD, GSHW_BOP_SUB /* src - dst */, GSHW_BOP_REVSUB /* dst - src */ };

/* depth and alpha test functions (the GS's ZTST/ATST values) */
enum { GSHW_NEVER, GSHW_ALWAYS, GSHW_LESS, GSHW_LEQUAL, GSHW_EQUAL,
       GSHW_GEQUAL, GSHW_GREATER, GSHW_NOTEQUAL };

/* what a GSHwState could only approximate (GSHwState.approx) */
#define GSHW_APPROX_BLEND     (1u << 0)   /* (A,B,C,D) with no GPU blend */
#define GSHW_APPROX_COLCLAMP  (1u << 1)   /* COLCLAMP=0: wraps on the GS */
#define GSHW_APPROX_AFAIL     (1u << 2)   /* AFAIL other than KEEP */
#define GSHW_APPROX_DATE      (1u << 3)   /* destination alpha test */
#define GSHW_APPROX_PABE      (1u << 4)
#define GSHW_APPROX_FBA       (1u << 5)
#define GSHW_APPROX_FBMSK     (1u << 6)   /* a mask that is not whole bytes */
#define GSHW_APPROX_DITHER    (1u << 7)
#define GSHW_APPROX_FRAME16   (1u << 8)   /* 16/24-bit frame buffer */
#define GSHW_APPROX_REGION    (1u << 9)   /* REGION_CLAMP/REPEAT */
#define GSHW_APPROX_MIPMAP    (1u << 10)  /* MXL > 0: level 0 only */
#define GSHW_APPROX_FOG       (1u << 11)  /* (unused: F is a vertex attribute) */
#define GSHW_APPROX_TEXTURE   (1u << 12)  /* texture not decodable */
#define GSHW_APPROX_PRIM      (1u << 13)  /* lines/points as thin quads */
#define GSHW_APPROX_COUNT     14

typedef struct GSHwState {
    void *target;          /* back-end render target (colour) */
    void *depth;           /* back-end depth buffer, or NULL (no Z access) */
    void *tex;             /* back-end texture, or NULL */
    float tex_w, tex_h;    /* the GS texture's size (texels) */
    uint8_t color_mask;    /* bits 0..3: R, G, B, A written */
    uint8_t ztest;         /* GSHW_ALWAYS/GEQUAL/GREATER/NEVER */
    uint8_t zwrite;
    uint8_t atest;         /* GSHW_* function; GSHW_ALWAYS = off */
    uint8_t aref;          /* GS units (0x80 = 1.0) */
    uint8_t blend;         /* 0: the source replaces the frame */
    uint8_t bop, bsrc, bdst;
    uint8_t bfix;          /* constant alpha for CONST_ALPHA, GS units */
    uint8_t src_scale;     /* the combiner outputs Cs*(1+X) (A=D=Cs): 1 X = As, 2 X = FIX */
    uint8_t tme, tfx, tcc; /* texture function (MODULATE, DECAL, ...) */
    uint8_t linear;        /* bilinear (MMAG; MMIN for minification) */
    uint8_t clamp_s, clamp_t;
    uint8_t fog;           /* fog on: colour = f*c + (1-f)*fogcol, f = F/255
                            * interpolated from the vertices' F */
    uint32_t fogcol;       /* 0x00BBGGRR */
    int16_t sc_x0, sc_y0, sc_x1, sc_y1;   /* scissor, inclusive, pixels */
    uint32_t approx;       /* GSHW_APPROX_* bits */
    /* changes whenever a field above may have: a back end may skip its
     * comparison of the state while it stays the same (last field) */
    uint32_t serial;
} GSHwState;

/* One vertex in GS window coordinates: x, y in pixels (pixel (px, py)
 * is sampled at (px, py), as on the GS), z in [0, 1] (Z / 2^bits), u, v
 * texture coordinates in texels at this vertex (already divided by Q),
 * q > 0 the perspective weight (1/w: attributes are interpolated as
 * (attr*q) / q; 1 for affine), r, g, b, a the GS colour (0x80 = 1.0),
 * f the fog coefficient F (255 = no fog; 255 when the state has no fog). */
typedef struct GSHwVertex {
    float x, y, z, q;
    float u, v;
    uint8_t r, g, b, a, f;
    /* nonzero: the same id means the same x, y, z, q, u, v for one value
     * of GSHwState.serial (a strip's vertex in its three triangles); the
     * colour may differ (flat shading) */
    uint32_t id;
} GSHwVertex;

/* The batched path (optional). A vertex as the back end's GPU takes it:
 * with w = 1/q (GSHwVertex), x = (x*kx + bx)*w, y = (y*ky + by)*w,
 * z = (z*kz)*w, s = u*ku, t = v*kv (GSHwXform, per state), colour and F as
 * in GSHwVertex (pad_ is not written). */
typedef struct GSHwOutVertex {
    float x, y, z, w;
    uint8_t r, g, b, a;
    uint8_t f, pad_[3];
    float s, t;
} GSHwOutVertex;
typedef struct GSHwXform { float kx, bx, ky, by, kz, ku, kv; } GSHwXform;

/* A display circuit for the back end's compose step: the window
 * (x, y, w, h) of a target, placed at (dx, dy, dw, dh) on a 0..1 canvas,
 * blended with alpha (0..255) over what is under it (or fixed when
 * use_src_alpha is 0). */
typedef struct GSHwCircuit {
    void *target;
    float x, y, w, h;
    float dx, dy, dw, dh;
    int alpha;             /* 0..255, or -1: the target's alpha */
} GSHwCircuit;

typedef struct GSHwBackend {
    /* the render target for frame buffer (FBP*32, FBW, PSM); may return
     * NULL (the primitive is dropped). Called once per new key. */
    void *(*target_create)(uint32_t fbp, uint32_t fbw, int psm);
    void *(*depth_create)(uint32_t zbp, uint32_t fbw, int zpsm);
    /* triangles: n vertices (a multiple of 3) drawn with state s */
    void (*draw)(const GSHwState *s, const GSHwVertex *v, int n);
    /* a texture from w x h texels of RGBA8 (0xAABBGGRR, GS alpha);
     * w, h powers of two. NULL if out of memory. */
    void *(*tex_create)(const uint32_t *rgba, int w, int h);
    void (*tex_free)(void *tex);   /* the GPU may still use it this frame */
    /* copy w x h pixels at (x, y) of a target out to rgba (0xAABBGGRR,
     * doubled alpha as stored) / in from rgba; the back end scales */
    int (*download)(void *target, int x, int y, int w, int h, uint32_t *rgba);
    void (*upload)(void *target, int x, int y, int w, int h, const uint32_t *rgba);
    /* show the circuits (0, 1 or 2, circuit 2 first) over bg (0x00BBGGRR) */
    void (*present)(const GSHwCircuit *c, int n, uint32_t bg);
    /* Optional (both or neither): indexed triangles straight into the
     * back end's vertex memory, for whole strips and fans (the PACKED
     * ST/RGBAQ/XYZ lists). batch: room for nv vertices and ni indices
     * drawn with state s; *idx gets the index array, *base the index of
     * the first vertex, *xf the state's mapping. batch_done: how many
     * were written (the triangles are drawn in index order, after
     * everything handed over before). No other back-end call comes
     * between the two; a batch may stay open across GIF transfers until
     * the next back-end call or gs_hw_flush(). */
    GSHwOutVertex *(*batch)(const GSHwState *s, int nv, int ni, uint16_t **idx,
                            uint32_t *base, GSHwXform *xf);
    void (*batch_done)(int nv, int ni);
    /* Optional: the top left w x h pixels of a target as a texture of that
     * size (GS alpha, as tex_create's), copied by the GPU; the back end's
     * own, valid until the next call. NULL: the target is downloaded. */
    void *(*target_tex)(void *target, int w, int h);
    /* Optional: tex_create of the picture pal[ix[]] (n colours, 256 or 16) */
    void *(*tex_create_pal)(const uint8_t *ix, const uint32_t *pal, int n, int w, int h);
} GSHwBackend;

/* Strips a back end transforms itself (its own vertex shader: a VU1
 * render chain taken over, ps2rt/gsvu.c). gs_hw_hle_begin writes PRIM as
 * the strips' GIFtag would and makes the state current, as the first
 * strip of a PACKED ST/RGBAQ/XYZF2 packet would: 0 if the back end
 * cannot draw them so (no target, not Gouraud, UV texture coordinates,
 * not triangles) -- then nothing else changed but PRIM. The mapping of a
 * GS window position to the state's target is the back end's own; *h
 * gives what comes before it: window x = X - ofx (X in pixels), z = Z *
 * zscale. gs_hw_hle_done: the strips were drawn (tris triangles); the
 * GS registers RGBAQ, ST and FOG are not set to the last vertex's. */
typedef struct GSHwHleInfo {
    const GSHwState *s;
    float ofx, ofy;        /* XYOFFSET, pixels */
    float zscale;          /* Z to 0..1 */
} GSHwHleInfo;
int gs_hw_hle_begin(uint64_t prim, GSHwHleInfo *h);
void gs_hw_hle_done(uint32_t tris);

/* Installs (or with NULL removes) the back end; resets the front end's
 * targets and texture cache. */
void gs_hw_set_backend(const GSHwBackend *be);
int gs_hw_active(void);

/* Composes the displayed picture through the back end (no CPU readback).
 * Returns 0 when no circuit is on (the back end got BGCOLOR alone). */
int gs_hw_present(void);

/* Closes the open batch (batch_done), e.g. before the back end ends its
 * frame on its own. */
void gs_hw_flush(void);

/* Writes every dirty target back to local memory (e.g. before a software
 * readback of the display, for checking the GPU path). */
void gs_hw_sync_all(void);

/* Parts of the texture path timed with gs_hw_set_clock: LOOKUP the page
 * generations, palette and place lookup; HASH tex_pages + content_hash;
 * COMPARE content_equal; RAW gs_tc_get (VRAM read out of the swizzle);
 * CONVERT the palette/TEXA to RGBA8; CREATE the back end's tex_create
 * (and tex_free); COPY the page copies kept for content hits. */
enum { GSHW_TT_LOOKUP, GSHW_TT_HASH, GSHW_TT_COMPARE, GSHW_TT_RAW, GSHW_TT_CONVERT,
       GSHW_TT_CREATE, GSHW_TT_COPY, GSHW_TT_N };

/* Counters since the back end was installed. */
typedef struct GSHwStats {
    uint64_t prims, tris, state_builds;
    uint64_t tex_hits, tex_misses, tex_bytes, tex_evictions;
    uint64_t downloads, uploads, target_copies;
    uint64_t rb_texture, rb_clut, rb_local_host, rb_local_local, wr_host_local, wr_local_local;
    uint64_t approx[GSHW_APPROX_COUNT];   /* primitives per GSHW_APPROX_ bit */
    /* Texture lookups (one per state build with TME): hits at the same
     * place, hits by content (the same VRAM contents decoded before,
     * found by hash and compare), misses by why: new (no entry at that
     * place and size), stale (one, its pages written since), palette
     * (one, its pages current, decoded with another palette or TEXA).
     * tex_texels: texels converted to RGBA8 for the back end; raw_texels:
     * read out of the swizzled VRAM (gs_tc_get misses). */
    uint64_t tex_lookups, tex_hit_place, tex_hit_content;
    uint64_t tex_hit_block;    /* of tex_hit_place: its pages were written,
                                * its own blocks were not */
    uint64_t tex_hit_trx;      /* of tex_hit_content: by the hash of the
                                * transfer that wrote it (no compare) */
    uint64_t tex_miss_new, tex_miss_stale, tex_miss_pal;
    /* out of memory: things let go for a texture; drawn without theirs */
    uint32_t tex_short, tex_none;
    uint64_t tex_hashes, tex_hash_bytes, tex_compares, tex_compare_bytes, tex_compare_fails;
    uint64_t tex_texels, tex_raw_texels;
    /* with gs_hw_set_clock: clock ticks in the texture path by part */
    uint64_t tex_ticks[GSHW_TT_N];
} GSHwStats;
const GSHwStats *gs_hw_stats(void);

/* Optional log of the readback events and of the first use of each
 * approximation (one line each, no newline). */
typedef void (*gs_hw_log_fn)(const char *line);
void gs_hw_set_log(gs_hw_log_fn fn);

/* A clock for GSHwStats.tex_ticks (NULL: not timed). Read a few times per
 * texture lookup only (not per vertex). */
void gs_hw_set_clock(uint64_t (*clock)(void));

/* The texture cache's budget in bytes of RGBA8 (default 8 MB). */
void gs_hw_set_tex_budget(uint32_t bytes);
/* the bytes the back end keeps for a w x h texture (the budget counts
 * these; NULL: w * h * 4) */
extern uint32_t (*gs_hw_tex_bytes)(int w, int h);

/* The width of lines and the size of points, in GS pixels (default 1): a
 * back end that draws the frame scaled down raises it so that they stay at
 * least one of its pixels wide. */
void gs_hw_set_min_size(float px);

/* the display registers (what gs_hw_present composes), for diagnostics */
typedef struct GSHwDisplayRegs {
    uint64_t pmode, smode2, dispfb[2], display[2], bgcolor;
} GSHwDisplayRegs;
void gs_hw_display_regs(GSHwDisplayRegs *r);

#ifdef __cplusplus
}
#endif
#endif
