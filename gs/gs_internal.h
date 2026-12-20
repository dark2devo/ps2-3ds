/* gs_internal.h -- GS state shared by the core files. Not a public API. */
#ifndef GS_INTERNAL_H
#define GS_INTERNAL_H

#include "gs.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;

/* bit field of a 64-bit register */
#define GS_BITS(v, lo, n) ((u32)(((v) >> (lo)) & ((1ull << (n)) - 1)))

/* addresses wrap at the memory's end, in words, halfwords, bytes, nibbles */
#define GS_MASK32 (GS_VRAM_SIZE / 4u - 1u)
#define GS_MASK16 (GS_VRAM_SIZE / 2u - 1u)
#define GS_MASK8  (GS_VRAM_SIZE - 1u)
#define GS_MASK4  (GS_VRAM_SIZE * 2u - 1u)

/* block addresses with their 15th bit (GS_VRAM_SIZE in gs.h), and the
 * fields that lose a bit to it */
#define GS_TEX0_TBP(v)  (GS_BITS(v, 0, 14) | GS_BITS(v, 19, 1) << 14)
#define GS_TEX0_TBW(v)  GS_BITS(v, 14, 5)
#define GS_TEX0_CBP(v)  (GS_BITS(v, 37, 14) | GS_BITS(v, 53, 1) << 14)
#define GS_TEX0_CPSM(v) (GS_BITS(v, 51, 4) & 11u)
#define GS_BLT_SBP(v)   GS_BITS(v, 0, 15)
#define GS_BLT_DBP(v)   GS_BITS(v, 32, 15)

/* ---- swizzle tables (gs_mem.c) ----
 * Offset of pixel (x, y) inside one 8 KB page, in the PSM's units. */
extern u16 gs_tab32[32][64];    /* PSMCT32/24, T8H/T4HL/T4HH: word */
extern u16 gs_tabz32[32][64];   /* PSMZ32/24 */
extern u16 gs_tab16[64][64];    /* PSMCT16: halfword */
extern u16 gs_tab16s[64][64];   /* PSMCT16S */
extern u16 gs_tabz16[64][64];   /* PSMZ16 */
extern u16 gs_tabz16s[64][64];  /* PSMZ16S */
extern u16 gs_tab8[64][128];    /* PSMT8: byte */
extern u16 gs_tab4[128][128];   /* PSMT4: nibble */

extern union gs_vram_u { u8 b[GS_VRAM_SIZE]; u16 h[GS_VRAM_SIZE / 2];
                         u32 w[GS_VRAM_SIZE / 4]; u64 d[GS_VRAM_SIZE / 8]; } gs_mem;

void gs_tables_init(void);

/* Write generations of the 8 KB pages, for the decoded-texture and
 * palette caches of gs_draw.c: a write to a page stores gs_gen in its
 * entry; a cache entry made when gs_gen was G is valid while every page
 * it covers stays <= G. */
#define GS_PAGES  (GS_VRAM_SIZE / 8192u)
#define GS_BLOCKS (GS_VRAM_SIZE / 256u)
extern u32 gs_page_gen[GS_PAGES];
extern u32 gs_gen;
/* Finer, for gs_hw.c's textures: the transfers and gs_mem_write store
 * gs_gen per 256-byte block written (gs_blk_touch; the page's entry too).
 * Writes that only know their pages (the software rasteriser, a whole
 * VRAM reset) store it in gs_page_cgen as well (gs_page_touch). A block b
 * was written after G if gs_blk_gen[b] > G or gs_page_cgen[b >> 5] > G. */
extern u32 gs_page_cgen[GS_PAGES];
extern u32 gs_blk_gen[GS_BLOCKS];
static inline void gs_page_touch(u32 page)
{
    gs_page_gen[page & (GS_PAGES - 1)] = gs_gen;
    gs_page_cgen[page & (GS_PAGES - 1)] = gs_gen;
}
static inline void gs_blk_touch(u32 blk)
{
    gs_blk_gen[blk & (GS_BLOCKS - 1)] = gs_gen;
    gs_page_gen[(blk >> 5) & (GS_PAGES - 1)] = gs_gen;
}
void gs_pages_touch_all(void);

/* Blocks a prepared transfer has "written" that are not in gs_mem yet
 * (gs_lazy_on): their 256 bytes, NULL for the rest. Whoever reads a block
 * or writes part of it calls one of these first; gs_mem_read and
 * gs_mem_write do. */
extern const u8 *gs_lazy[GS_BLOCKS];
extern u32 gs_lazy_n;                   /* how many */
void gs_lazy_put(u32 blk);              /* copy block blk (it is noted) */
static inline void gs_lazy_blk(u32 blk)
{
    if (gs_lazy[blk & (GS_BLOCKS - 1)]) gs_lazy_put(blk & (GS_BLOCKS - 1));
}
void gs_blk_geom(int psm, u32 *bw, u32 *bh, u32 *sh);
void gs_lazy_rect(int psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h);
void gs_lazy_sync(void);                /* all of them */
void gs_lazy_over(int psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h);
void gs_lazy_reset(void);               /* forget them (VRAM cleared) */

/* Addresses. bp: block pointer (256-byte units), bw: buffer width in 64
 * pixel units. Coordinates wrap at 2048 like the hardware's 11-bit ones. */
static inline u32 gs_a32(u16 (*t)[64], u32 bp, u32 bw, u32 x, u32 y)
{
    x &= 2047; y &= 2047;
    return (bp * 64u + ((y >> 5) * bw + (x >> 6)) * 2048u + t[y & 31][x & 63]) & GS_MASK32;
}
static inline u32 gs_a16(u16 (*t)[64], u32 bp, u32 bw, u32 x, u32 y)
{
    x &= 2047; y &= 2047;
    return (bp * 128u + ((y >> 6) * bw + (x >> 6)) * 4096u + t[y & 63][x & 63]) & GS_MASK16;
}
static inline u32 gs_a8(u32 bp, u32 bw, u32 x, u32 y)
{
    x &= 2047; y &= 2047;
    return (bp * 256u + ((y >> 6) * (bw >> 1) + (x >> 7)) * 8192u + gs_tab8[y & 63][x & 127]) & GS_MASK8;
}
static inline u32 gs_a4(u32 bp, u32 bw, u32 x, u32 y)
{
    x &= 2047; y &= 2047;
    return (bp * 512u + ((y >> 7) * (bw >> 1) + (x >> 7)) * 16384u + gs_tab4[y & 127][x & 127]) & GS_MASK4;
}

/* ---- state ---- */
typedef struct GSVertex {
    s32 x, y;          /* 12.4 primitive coordinates (before XYOFFSET) */
    u32 z;
    u8 r, g, b, a, f;
    float s, t, q;
    s32 u, v;          /* 10.4 texel coordinates */
    u32 id;            /* serial number (gs.vid): the GPU back end's
                          conversion cache for strips and fans */
} GSVertex;

typedef struct GSContext {
    u64 tex0, clamp, tex1, xyoffset, miptbp1, miptbp2, scissor, alpha,
        test, fba, frame, zbuf;
} GSContext;

typedef struct GSPath {
    int active;        /* a GIFtag is being processed */
    int flg, nreg, eop, pre;
    u32 nloop;         /* loops left */
    int reg;           /* next register in the loop */
    int stq;           /* PACKED ST, RGBAQ, XYZF2 (4) or XYZ2 (5), else 0 */
    u8 regs[16];
    u64 prim;
} GSPath;

typedef struct GSTransfer {
    int dir;           /* 0 host->local, 1 local->host, 2 local->local, 3 off */
    int psm;
    u32 bp, bw;
    u32 x0, y0, w, h;  /* destination rectangle */
    u32 x, y;          /* the next pixel (relative) */
    u8 pend[8];
    int npend;
    /* host->local: a hash of the bytes as they come (gs_trx_key) */
    u32 kh[2], kgot, ktotal;
    int kok;
} GSTransfer;

typedef struct GSState {
    /* privileged */
    u64 pmode, smode1, smode2, srfsh, synch1, synch2, syncv;
    u64 dispfb[2], display[2], extbuf, extdata, extwrite, bgcolor;
    u64 csr, imr, busdir, siglblid;
    /* general */
    u64 prim, prmodecont, prmode, rgbaq, st, uv, fog, texclut, scanmsk;
    u64 texa, fogcol, dimx, dthe, colclamp, pabe;
    u64 bitbltbuf, trxpos, trxreg, trxdir;
    GSContext ctx[2];
    float packed_q;    /* PACKED ST's Q, applied by the next RGBAQ */
    /* vertex queue */
    /* the vertex queue: gs.vq[gs.qs[0..nv-1]], oldest first (a ring of
     * slots, so a strip moves slot numbers, not vertices) */
    GSVertex vq[4];
    u8 qs[4];
    int nv;
    u32 vid;           /* the last vertex's id */
    /* CLUT buffer: 512 halfwords (a CT32 entry is lo at i, hi at i+256) */
    u16 clut[512];
    u64 clut_key;      /* the transfer (gs_trx_key) whose 256 CT32 entries
                          the buffer holds, 0: not known */
    u64 clut_gen;      /* changes when a CLUT load changes the CLUT (and
                          with gs_init) */
    u32 regs_gen;      /* changes with every register that changes but
                          vertex data, and with transfers (gs_hw.c's state) */
    u32 cbp0, cbp1;
    GSPath path[4];
    GSTransfer trx;
    u8 *rd_buf;        /* local->host data */
    size_t rd_len, rd_pos;
    gs_irq_fn irq;
    void *irq_user;
    int weave;
    gs_stats stats;
} GSState;

extern GSState gs;

/* gs_mem.c */
void gs_trx_start(void);                    /* TRXDIR written */
void gs_trx_write(const u8 *data, size_t n);/* HWREG / IMAGE bytes */
void gs_clut_load(u64 tex0);                /* on TEX0/TEX2 with CLD */
/* the newest write generation of the pages a rectangle of a buffer covers */
u32 gs_rect_newest(u32 bp, u32 bw, int psm, int x0, int x1, int y0, int y1);
/* The last whole host->local transfer to (bp, bw, psm) at 0, 0 of w x h:
 * a hash of its bytes (and of the rectangle) and gs_gen after it -- its
 * blocks hold those bytes while none was written after gen. 0: none. */
int gs_trx_key(u32 bp, u32 bw, int psm, u32 w, u32 h, u64 *key, u32 *gen);

/* gs_texpack.c: a whole transfer's key -- its blocks copied from the pack
 * (1), or 0; a transfer just written, to the capture file */
extern int gs_texpack_on;
int gs_texpack_psm_ok(int psm);
/* 1: written; 2: rows 0..gs_tp_tail_y written, the rest to write by
 * pixels; 0: not prepared */
int gs_texpack_blit(const GSTransfer *t, u64 key);
extern u32 gs_tp_tail_y;
/* key's blocks at bp, none written after gen G (already in place) */
int gs_texpack_unchanged(const GSTransfer *t, u64 key, u32 g);
void gs_texpack_record(const GSTransfer *t, u64 key);

/* gs_draw.c */
void gs_vertex_kick(int draw);

/* the queue slot for the next vertex (gs_vertex_kick then takes it) */
static inline GSVertex *gs_vq_new(void)
{
    unsigned used = 0;
    int i;
    for (i = 0; i < gs.nv; i++) used |= 1u << gs.qs[i];
    i = !(used & 1) ? 0 : !(used & 2) ? 1 : !(used & 4) ? 2 : 3;
    gs.qs[gs.nv & 3] = (u8)i;
    return &gs.vq[i];
}

/* the raw decoded-texture cache of gs_draw.c: level 0 of a texture read
 * out of the swizzled memory into a linear array of its stored values
 * (palette indices, 16-bit or 32-bit words; 2^tw x 2^th, row-major),
 * valid while none of its pages is written (gs_page_gen > gen) */
typedef struct TexEntry {
    u32 bp, bw;
    int psm, tw, th, size;   /* size: bytes per element (1, 2, 4) */
    u32 gen;                 /* gs_gen when decoded */
    u64 used;
    void *data;
} TexEntry;
const TexEntry *gs_tc_get(int psm, u32 bp, u32 bw, int w, int h);
/* texels gs_tc_get has read out of the swizzled memory (its misses) */
extern u64 gs_tc_texels;
/* malloc failing in gs_tc_get: things let go for room, textures not read
 * at all; and where more room can be made (0: none left) */
extern u32 gs_tc_short, gs_tc_fails;
extern int (*gs_tc_make_room)(void);

/* gs_hw.c: the hardware back end's front end (gs_hw.h) */
extern int gs_hw_on;
void gs_hw_kick(int prim, const GSVertex *const *vq);
/* the back end takes batches: gs_hw_packed_stq may be used */
extern int gs_hw_fast;
/* loops PACKED loops of ST, RGBAQ, XYZF2 (xyz 4) or XYZ2 (5), for a
 * triangle, strip or fan; 0: not taken (use the register path) */
int gs_hw_packed_stq(const gs_u128 *q, u32 loops, int xyz);
/* local memory about to be read / just written on the CPU side: a
 * rectangle (inclusive pixel bounds) of a buffer */
enum { GSHW_RD_TEXTURE, GSHW_RD_CLUT, GSHW_RD_LOCAL_HOST, GSHW_RD_LOCAL_LOCAL };
enum { GSHW_WR_HOST_LOCAL, GSHW_WR_LOCAL_LOCAL };
void gs_hw_vram_read(int why, u32 bp, u32 bw, int psm, int x0, int y0, int x1, int y1);
void gs_hw_vram_write(int why, u32 bp, u32 bw, int psm, int x0, int y0, int x1, int y1);

/* gs_gif.c */
void gs_raise(u32 bits);

#endif
