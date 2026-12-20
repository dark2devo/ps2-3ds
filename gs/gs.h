/* gs.h -- a portable C99 model of the PS2 Graphics Synthesizer.
 *
 * Used as the PC reference renderer for the Yu-Gi-Oh! CMC port and as the
 * semantic reference for the 3DS (PICA200) back end. See docs/ygo/gs.md.
 *
 * The core (gs_mem.c, gs_gif.c, gs_draw.c, gs_display.c) depends on the C
 * library only (string.h, stdlib.h, math.h) and assumes a little-endian
 * host (x86, ARM11 -- the 3DS -- both are). There is one GS: the state is
 * a global, like the hardware.
 *
 * Feeding it:
 *   gs_write_priv(GS_PMODE, v)        privileged registers (0x12000000 + off)
 *   gs_gif_transfer(path, q, n)       GIF packets (PATH1 xgkick, PATH2 VIF1
 *                                     DIRECT, PATH3 GIF DMA); a packet may be
 *                                     split over several calls
 *   gs_vsync()                        once per field: flips CSR.FIELD and
 *                                     raises VSINT
 * Reading it:
 *   gs_readback_display(rgba, &w, &h) the displayed picture, 640x448 RGBA8
 *   gs_read_priv(GS_CSR)              CSR (SIGNAL/FINISH/VSINT/FIELD...)
 *   gs_read_transfer(q, n)            local->host transfer data
 */
#ifndef GS_H
#define GS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One GIF quadword, little endian: lo = bits 0..63, hi = bits 64..127. */
typedef struct gs_u128 { uint64_t lo, hi; } gs_u128;

/* Twice the GS's 4 MB: a game whose texture area is let grow past them
 * (ps2rt/hle_draw.c, "More room for textures") gives block addresses of 15
 * bits. The 15th is where no game has one: TEX0 bit 19 (TBW above 31) for
 * TBP, bit 53 (no CPSM has it) for CBP, BITBLTBUF bits 14 and 46. */
#define GS_VRAM_SIZE (8u * 1024u * 1024u)
#define GS_VRAM_PS2  (4u * 1024u * 1024u)    /* a dump's snapshot */

/* The readback picture size (a full NTSC interlaced frame). */
#define GS_OUT_W 640
#define GS_OUT_H 448

/* ---- privileged registers: offsets from 0x12000000 ---- */
enum {
    GS_PMODE    = 0x0000,
    GS_SMODE1   = 0x0010,
    GS_SMODE2   = 0x0020,
    GS_SRFSH    = 0x0030,
    GS_SYNCH1   = 0x0040,
    GS_SYNCH2   = 0x0050,
    GS_SYNCV    = 0x0060,
    GS_DISPFB1  = 0x0070,
    GS_DISPLAY1 = 0x0080,
    GS_DISPFB2  = 0x0090,
    GS_DISPLAY2 = 0x00a0,
    GS_EXTBUF   = 0x00b0,
    GS_EXTDATA  = 0x00c0,
    GS_EXTWRITE = 0x00d0,
    GS_BGCOLOR  = 0x00e0,
    GS_CSR      = 0x1000,
    GS_IMR      = 0x1010,
    GS_BUSDIR   = 0x1040,
    GS_SIGLBLID = 0x1080
};

/* CSR bits */
#define GS_CSR_SIGNAL (1u << 0)
#define GS_CSR_FINISH (1u << 1)
#define GS_CSR_HSINT  (1u << 2)
#define GS_CSR_VSINT  (1u << 3)
#define GS_CSR_EDWINT (1u << 4)
#define GS_CSR_FLUSH  (1u << 8)
#define GS_CSR_RESET  (1u << 9)
#define GS_CSR_NFIELD (1u << 12)
#define GS_CSR_FIELD  (1u << 13)

/* ---- general registers (A+D addresses) ---- */
enum {
    GS_PRIM = 0x00, GS_RGBAQ = 0x01, GS_ST = 0x02, GS_UV = 0x03,
    GS_XYZF2 = 0x04, GS_XYZ2 = 0x05, GS_TEX0_1 = 0x06, GS_TEX0_2 = 0x07,
    GS_CLAMP_1 = 0x08, GS_CLAMP_2 = 0x09, GS_FOG = 0x0a,
    GS_XYZF3 = 0x0c, GS_XYZ3 = 0x0d,
    GS_TEX1_1 = 0x14, GS_TEX1_2 = 0x15, GS_TEX2_1 = 0x16, GS_TEX2_2 = 0x17,
    GS_XYOFFSET_1 = 0x18, GS_XYOFFSET_2 = 0x19,
    GS_PRMODECONT = 0x1a, GS_PRMODE = 0x1b, GS_TEXCLUT = 0x1c,
    GS_SCANMSK = 0x22,
    GS_MIPTBP1_1 = 0x34, GS_MIPTBP1_2 = 0x35,
    GS_MIPTBP2_1 = 0x36, GS_MIPTBP2_2 = 0x37,
    GS_TEXA = 0x3b, GS_FOGCOL = 0x3d, GS_TEXFLUSH = 0x3f,
    GS_SCISSOR_1 = 0x40, GS_SCISSOR_2 = 0x41,
    GS_ALPHA_1 = 0x42, GS_ALPHA_2 = 0x43,
    GS_DIMX = 0x44, GS_DTHE = 0x45, GS_COLCLAMP = 0x46,
    GS_TEST_1 = 0x47, GS_TEST_2 = 0x48, GS_PABE = 0x49,
    GS_FBA_1 = 0x4a, GS_FBA_2 = 0x4b,
    GS_FRAME_1 = 0x4c, GS_FRAME_2 = 0x4d,
    GS_ZBUF_1 = 0x4e, GS_ZBUF_2 = 0x4f,
    GS_BITBLTBUF = 0x50, GS_TRXPOS = 0x51, GS_TRXREG = 0x52,
    GS_TRXDIR = 0x53, GS_HWREG = 0x54,
    GS_SIGNAL = 0x60, GS_FINISH = 0x61, GS_LABEL = 0x62
};

/* ---- pixel storage modes ---- */
enum {
    GS_PSMCT32 = 0x00, GS_PSMCT24 = 0x01, GS_PSMCT16 = 0x02,
    GS_PSMCT16S = 0x0a, GS_PSMT8 = 0x13, GS_PSMT4 = 0x14,
    GS_PSMT8H = 0x1b, GS_PSMT4HL = 0x24, GS_PSMT4HH = 0x2c,
    GS_PSMZ32 = 0x30, GS_PSMZ24 = 0x31, GS_PSMZ16 = 0x32, GS_PSMZ16S = 0x3a
};

/* primitive types */
enum {
    GS_POINT = 0, GS_LINE = 1, GS_LINESTRIP = 2, GS_TRIANGLE = 3,
    GS_TRISTRIP = 4, GS_TRIFAN = 5, GS_SPRITE = 6
};

/* ---- lifecycle ---- */
void gs_init(void);            /* also a full reset: VRAM cleared */

/* ---- privileged registers ---- */
void gs_write_priv(uint32_t reg, uint64_t v);  /* reg: offset or full address */
uint64_t gs_read_priv(uint32_t reg);

/* ---- GIF ---- */
void gs_gif_transfer(int path, const gs_u128 *qwords, size_t n);
/* One general register write (what A+D does). */
void gs_write_reg(int addr, uint64_t v);
/* One whole GIF packet (GIFtags up to and including the EOP one) from a
 * ring of qwords -- what XGKICK does with VU1 data memory: mem = the VU1
 * memory (1024 qwords), start = the XGKICK address (vi & 0x3ff). Returns
 * the qwords consumed. The runner's vu_xgkick() is a one-liner around it. */
size_t gs_gif_kick(int path, const gs_u128 *mem, size_t mem_qwords, size_t start);
/* True when the path is between packets (no GIFtag pending). */
int gs_gif_idle(int path);

/* ---- signals ---- */
/* Called when SIGNAL/FINISH/VSINT become set and are unmasked by IMR.
 * bits: the GS_CSR_* bits that were just raised. */
typedef void (*gs_irq_fn)(void *user, uint32_t bits);
void gs_set_irq_callback(gs_irq_fn fn, void *user);
void gs_vsync(void);           /* toggle FIELD, set VSINT */

/* ---- output ---- */
/* The displayed picture per PMODE/SMODE2/DISPFB/DISPLAY/BGCOLOR, scaled to
 * GS_OUT_W x GS_OUT_H RGBA8 (alpha 255). rgba must hold W*H*4 bytes.
 * Returns 0 when neither circuit is enabled (the picture is BGCOLOR). */
int gs_readback_display(uint8_t *rgba, int *w, int *h);
/* The same picture sampled (nearest) straight from the canvas at
 * ow x oh (at most GS_OUT_W x GS_OUT_H) -- for a small screen, without
 * building the full-size picture first. No weaving. */
int gs_readback_display_scaled(uint8_t *rgba, int ow, int oh);
/* Interlace handling for half-height (FFMD=1 FRAME-mode) displays:
 * 0 = line doubling (default), 1 = weave the current field into the
 * persistent frame (call once per field). */
void gs_set_deinterlace(int weave);

/* Profiling (optional): with a clock set, the time of the thread that
 * runs the GS stage by what it was doing, exclusive (a part entered from
 * another is not counted twice): one clock read at each switch, at coarse
 * boundaries (a GIF transfer, a PACKED vertex run, a state build, a
 * texture lookup, a back-end call), never per vertex or pixel.
 *   OTHER    outside everything below (the caller's own work and waits)
 *   GIF      GIF tag parsing and register writes (gs_gif.c's loop, the
 *            per-register vertex kicks)
 *   UPLOAD   IMAGE data into the VRAM model (gs_trx_write: the swizzle)
 *   VERTEX   the batched PACKED vertex path (gs_hw_packed_stq), with the
 *            GIFtags between two of its strips
 *   CLIP     clipping to the target (gs_pica_clip)
 *   STATE    state builds (gs_hw.c) and the back end's state apply
 *   TEX      texture lookups, decoding, conversion and creation
 *   DRAW     the back end's draw calls and frame submission (citro3d)
 *   GPUWAIT  waiting for the GPU (the back end's frame begin)
 *   PRESENT  the present (as the platform layer marks it)
 *   RB       render-target readbacks and uploads (back end)
 * gs_cat_enter returns the part to give back to gs_cat_leave; entering the
 * part already on reads no clock. */
enum { GS_CAT_OTHER, GS_CAT_GIF, GS_CAT_UPLOAD, GS_CAT_VERTEX, GS_CAT_CLIP, GS_CAT_STATE,
       GS_CAT_TEX, GS_CAT_DRAW, GS_CAT_GPUWAIT, GS_CAT_PRESENT, GS_CAT_RB, GS_CAT_N };
void gs_set_prof_clock(uint64_t (*clock)(void));
extern uint64_t gs_cat_ticks[GS_CAT_N];
extern uint64_t gs_cat_switches;
extern uint64_t (*gs_prof_clock)(void);
uint64_t gs_cat_other_at(uint64_t t);
int gs_cat_switch(int k);
int gs_cat_now(void);               /* the part on (a stall report) */
/* Long stays: with gs_cat_long_ticks set, a part's single stretches of
 * that length or more are counted (gs_cat_long_n) and the longest kept
 * (gs_cat_long_max), with gs_cat_where -- a label the code sets at the
 * points worth telling apart (NULL: none) -- as it was when that one
 * ended. A stall in a part (a blocking call, the thread preempted) shows
 * as a few long stays, steady work as many short ones. */
extern uint64_t gs_cat_long_ticks;
extern uint32_t gs_cat_long_n[GS_CAT_N];
extern uint64_t gs_cat_long_max[GS_CAT_N];
extern const char *gs_cat_long_where[GS_CAT_N];
extern const char *gs_cat_where;
static inline int gs_cat_enter(int k) { return gs_prof_clock ? gs_cat_switch(k) : 0; }
static inline void gs_cat_leave(int prev) { if (gs_prof_clock) gs_cat_switch(prev); }

/* Local->host transfer: after TRXDIR=1 the data is queued; returns the
 * qwords copied. */
size_t gs_read_transfer(gs_u128 *out, size_t n);

/* ---- direct access (tools, tests) ---- */
uint8_t *gs_vram(void);
uint32_t gs_mem_read(int psm, uint32_t bp, uint32_t bw, int x, int y);
void gs_mem_write(int psm, uint32_t bp, uint32_t bw, int x, int y, uint32_t v);
/* Address of a pixel in the PSM's own units (32-bit word for the 32/24-bit
 * and the 8H/4HL/4HH modes, halfword for 16-bit, byte for 8-bit, nibble
 * for 4-bit). */
uint32_t gs_mem_addr(int psm, uint32_t bp, uint32_t bw, int x, int y);
/* Bits per pixel as stored (32 for T8H/T4HL/T4HH: they live in a word). */
int gs_psm_bits(int psm);
/* Statistics since gs_init. */
typedef struct gs_stats {
    uint64_t prims, pixels, qwords, transfers_bytes;
} gs_stats;
const gs_stats *gs_get_stats(void);

/* Prepared textures (gs_texpack.c): a pack of the blocks known transfers
 * leave in VRAM, by the hash of their bytes. load: the number of entries,
 * or < 0 (no file, not a pack, no memory); check: write by pixels anyway
 * and compare. capture: append each transfer not seen yet to a file (for
 * tools/ygo_texpack.py). */
int gs_texpack_load(const char *path, int check);
int gs_texpack_capture(const char *path);
void gs_texpack_close(void);
/* Transfers learnt while running: the blocks of a transfer seen a second
 * time are kept (up to bytes in all, the least recently used go first),
 * and it is prepared from then on, as if the pack had it. 0: off. */
void gs_texlearn(size_t bytes);
/* Prepared transfers are not copied into VRAM but noted per block, and
 * copied when something reads the block or writes part of it. Only with
 * the GPU back end (gs_hw.c): the software rasteriser reads VRAM freely. */
extern int gs_lazy_on;
/* The transfer hash of n bytes (n a multiple of 16), the same as a
 * host->local transfer of exactly those bytes gets: a thread that has the
 * bytes before the GS stage (the VU thread) hashes them, and the GS stage
 * is told so (gs_trx_hint) instead of hashing them itself. */
void gs_trx_hash(const uint8_t *d, size_t n, uint32_t h[2]);
/* the next gs_trx_write of exactly n bytes at d: their hash is h (up to
 * GS_TRX_HINTS of them, until gs_trx_hints_clear) */
#define GS_TRX_HINTS 8
void gs_trx_hint(const uint8_t *d, size_t n, const uint32_t h[2]);
void gs_trx_hints_clear(void);
typedef struct gs_texpack_stats {
    uint64_t hits, misses, hit_bytes, check_fails;
    uint64_t skips, skip_bytes;     /* hits already in place: not copied */
    uint64_t hinted;                /* transfers hashed before the GS stage */
    uint64_t captured, capture_partial;
    uint64_t learnt, learnt_hits;   /* textures learnt; hits on them */
    uint64_t lazy_blocks, lazy_puts;/* blocks noted; copied after all */
    uint64_t learnt_bytes;          /* kept now */
    /* transfers written by pixels and not learnt, by why (GS_LT_*), and
     * the last such of 64 KB or more */
    uint64_t refused[6];
    uint32_t ref_psm, ref_bw, ref_w, ref_h, ref_why;
    uint64_t px_bytes[64];          /* written by pixels, by PSM */
    uint64_t ll_bytes;              /* local to local */
    uint32_t entries;
    uint64_t bytes;
} gs_texpack_stats;
extern gs_texpack_stats gs_tp_stats;

#ifdef __cplusplus
}
#endif
#endif
