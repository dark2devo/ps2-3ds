/* gs_mem.c -- GS local memory: the swizzled layouts, pixel access,
 * BITBLT transfers and the CLUT buffer.
 *
 * Layout (GS User's Manual, "local memory"; also described by the GSdx/
 * PCSX2 sources -- this is an independent implementation):
 *
 *   4 MB = 512 pages of 8 KB; page = 32 blocks of 256 bytes;
 *   block = 4 columns of 64 bytes (16 words).
 *
 *   PSM      page      block   column   blocks in a page
 *   CT32     64x32     8x8     8x2      bt32 (8 wide, 4 high)
 *   CT16     64x64     16x8    16x2     bt16 (4 wide, 8 high)
 *   CT16S    64x64     16x8    16x2     bt16s
 *   T8       128x64    16x16   16x4     bt32
 *   T4       128x128   32x16   32x4     bt16
 *   Z32/Z16/Z16S: as CT32/CT16/CT16S with the block number XOR 0x18
 *   CT24, Z24, T8H, T4HL, T4HH: the 32-bit layout (CT32 / Z32), using
 *   bits 0-23, 0-23, 24-31, 24-27 and 28-31 of the word.
 *
 * Inside a column the 16 words sit like CT32's 8x2 pixels:
 *
 *     col32 =  0  1  4  5  8  9 12 13
 *              2  3  6  7 10 11 14 15
 *
 *   CT32: pixel (x, y) -> word col32[y&1][x&7]
 *   CT16: halfword 2*col32[y&1][x&7] + ((x>>3)&1)    (16x2 pixels)
 *   T8:   byte 4*col32[y&1][(x+4r)&7] + 2*((x>>3)&1) + ((y>>1)&1)
 *   T4:   nibble 8*col32[y&1][(x+4r)&7] + 2*((x>>3)&3) + ((y>>1)&1)
 *         where r = ((y>>1) ^ (y>>2)) & 1: the 4-row T8/T4 columns rotate
 *         their word order by half a row on rows 2-3 of even columns and
 *         rows 0-1 of odd columns (y relative to the block).
 *
 * The block number is added (not ORed) to BP like the hardware, so a BP
 * that is not page aligned shifts every block of the buffer.
 */
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "../ps2rt/qcpy.h"

union gs_vram_u gs_mem;

u16 gs_tab32[32][64], gs_tabz32[32][64];
u16 gs_tab16[64][64], gs_tab16s[64][64], gs_tabz16[64][64], gs_tabz16s[64][64];
u16 gs_tab8[64][128];
u16 gs_tab4[128][128];

static const u8 bt32[4][8] = {
    {  0,  1,  4,  5, 16, 17, 20, 21 },
    {  2,  3,  6,  7, 18, 19, 22, 23 },
    {  8,  9, 12, 13, 24, 25, 28, 29 },
    { 10, 11, 14, 15, 26, 27, 30, 31 },
};
static const u8 bt16[8][4] = {
    {  0,  2,  8, 10 }, {  1,  3,  9, 11 }, {  4,  6, 12, 14 }, {  5,  7, 13, 15 },
    { 16, 18, 24, 26 }, { 17, 19, 25, 27 }, { 20, 22, 28, 30 }, { 21, 23, 29, 31 },
};
static const u8 bt16s[8][4] = {
    {  0,  2, 16, 18 }, {  1,  3, 17, 19 }, {  8, 10, 24, 26 }, {  9, 11, 25, 27 },
    {  4,  6, 20, 22 }, {  5,  7, 21, 23 }, { 12, 14, 28, 30 }, { 13, 15, 29, 31 },
};
static const u8 col32[2][8] = {
    { 0, 1, 4, 5,  8,  9, 12, 13 },
    { 2, 3, 6, 7, 10, 11, 14, 15 },
};

void gs_tables_init(void)
{
    int x, y;
    for (y = 0; y < 32; y++)
        for (x = 0; x < 64; x++) {
            u32 blk = bt32[y >> 3][x >> 3];
            u32 in = ((y >> 1) & 3) * 16 + col32[y & 1][x & 7];
            gs_tab32[y][x] = (u16)(blk * 64 + in);
            gs_tabz32[y][x] = (u16)((blk ^ 0x18) * 64 + in);
        }
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            u32 in = ((y >> 1) & 3) * 32 + col32[y & 1][x & 7] * 2 + ((x >> 3) & 1);
            u32 b = bt16[y >> 3][x >> 4], bs = bt16s[y >> 3][x >> 4];
            gs_tab16[y][x] = (u16)(b * 128 + in);
            gs_tab16s[y][x] = (u16)(bs * 128 + in);
            gs_tabz16[y][x] = (u16)((b ^ 0x18) * 128 + in);
            gs_tabz16s[y][x] = (u16)((bs ^ 0x18) * 128 + in);
        }
    for (y = 0; y < 64; y++)
        for (x = 0; x < 128; x++) {
            u32 yy = y & 15, r = ((yy >> 1) ^ (yy >> 2)) & 1;
            u32 w = col32[yy & 1][(x + 4 * r) & 7];
            u32 in = (yy >> 2) * 64 + w * 4 + ((x >> 3) & 1) * 2 + ((yy >> 1) & 1);
            gs_tab8[y][x] = (u16)(bt32[y >> 4][x >> 4] * 256 + in);
        }
    for (y = 0; y < 128; y++)
        for (x = 0; x < 128; x++) {
            u32 yy = y & 15, r = ((yy >> 1) ^ (yy >> 2)) & 1;
            u32 w = col32[yy & 1][(x + 4 * r) & 7];
            u32 in = (yy >> 2) * 128 + w * 8 + ((x >> 3) & 3) * 2 + ((yy >> 1) & 1);
            gs_tab4[y][x] = (u16)(bt16[y >> 4][x >> 5] * 512 + in);
        }
}

u32 gs_page_gen[GS_PAGES];
u32 gs_page_cgen[GS_PAGES];
u32 gs_blk_gen[GS_BLOCKS];
u32 gs_gen = 1;

void gs_pages_touch_all(void)
{
    int i;
    for (i = 0; i < GS_PAGES; i++) gs_page_touch((u32)i);
}

/* the caller may write anywhere through the pointer */
uint8_t *gs_vram(void) { gs_lazy_sync(); gs_pages_touch_all(); return gs_mem.b; }

int gs_psm_bits(int psm)
{
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return 32;
    case GS_PSMCT24: case GS_PSMZ24: return 24;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 16;
    case GS_PSMT8: return 8;
    case GS_PSMT4: return 4;
    case GS_PSMT8H: case GS_PSMT4HL: case GS_PSMT4HH: return 32;
    default: return 32;
    }
}

uint32_t gs_mem_addr(int psm, uint32_t bp, uint32_t bw, int x, int y)
{
    switch (psm) {
    default:
    case GS_PSMCT32: case GS_PSMCT24: case GS_PSMT8H: case GS_PSMT4HL: case GS_PSMT4HH:
        return gs_a32(gs_tab32, bp, bw, (u32)x, (u32)y);
    case GS_PSMZ32: case GS_PSMZ24:
        return gs_a32(gs_tabz32, bp, bw, (u32)x, (u32)y);
    case GS_PSMCT16: return gs_a16(gs_tab16, bp, bw, (u32)x, (u32)y);
    case GS_PSMCT16S: return gs_a16(gs_tab16s, bp, bw, (u32)x, (u32)y);
    case GS_PSMZ16: return gs_a16(gs_tabz16, bp, bw, (u32)x, (u32)y);
    case GS_PSMZ16S: return gs_a16(gs_tabz16s, bp, bw, (u32)x, (u32)y);
    case GS_PSMT8: return gs_a8(bp, bw, (u32)x, (u32)y);
    case GS_PSMT4: return gs_a4(bp, bw, (u32)x, (u32)y);
    }
}

/* ---- blocks not copied yet (gs_internal.h, gs_lazy) ---- */

int gs_lazy_on;
const u8 *gs_lazy[GS_BLOCKS];
u32 gs_lazy_n;

void gs_lazy_put(u32 blk)
{
    qcpy(gs_mem.b + blk * 256u, gs_lazy[blk], 256);
    gs_lazy[blk] = NULL;
    gs_lazy_n--;
    gs_tp_stats.lazy_puts++;
}

/* the width and height of a block in pixels, and the shift from
 * gs_mem_addr's units to blocks */
void gs_blk_geom(int psm, u32 *bw, u32 *bh, u32 *sh)
{
    switch (gs_psm_bits(psm)) {
    case 16: *bw = 16; *bh = 8; *sh = 7; break;
    case 8: *bw = 16; *bh = 16; *sh = 8; break;
    case 4: *bw = 32; *bh = 16; *sh = 9; break;
    default: *bw = 8; *bh = 8; *sh = 6; break;
    }
}

void gs_lazy_rect(int psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h)
{
    u32 cw, ch, sh, x, y;
    if (!gs_lazy_n || !w || !h) return;
    gs_blk_geom(psm, &cw, &ch, &sh);
    for (y = y0 & ~(ch - 1); y < y0 + h; y += ch)
        for (x = x0 & ~(cw - 1); x < x0 + w; x += cw)
            gs_lazy_blk(gs_mem_addr(psm, bp, bw, (int)x, (int)y) >> sh);
}

/* before a host-to-local transfer writes x0, y0, w x h: the blocks it
 * writes whole (every bit: not CT24 and the H formats) are forgotten, the
 * others copied */
void gs_lazy_over(int psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h)
{
    u32 cw, ch, sh, x, y;
    int whole = psm == GS_PSMCT32 || psm == GS_PSMCT16 || psm == GS_PSMCT16S ||
                psm == GS_PSMT8 || psm == GS_PSMT4 || psm == GS_PSMZ32 ||
                psm == GS_PSMZ16 || psm == GS_PSMZ16S;
    if (!gs_lazy_n || !w || !h) return;
    gs_blk_geom(psm, &cw, &ch, &sh);
    for (y = y0 & ~(ch - 1); y < y0 + h; y += ch)
        for (x = x0 & ~(cw - 1); x < x0 + w; x += cw) {
            u32 b = (gs_mem_addr(psm, bp, bw, (int)x, (int)y) >> sh) & (GS_BLOCKS - 1);
            if (!gs_lazy[b]) continue;
            if (whole && x >= x0 && x + cw <= x0 + w && y >= y0 && y + ch <= y0 + h) {
                gs_lazy[b] = NULL;
                gs_lazy_n--;
            } else {
                gs_lazy_put(b);
            }
        }
}

void gs_lazy_sync(void)
{
    u32 i;
    for (i = 0; gs_lazy_n && i < GS_BLOCKS; i++) gs_lazy_blk(i);
}

void gs_lazy_reset(void)
{
    memset(gs_lazy, 0, sizeof gs_lazy);
    gs_lazy_n = 0;
}

static inline void lazy_addr(int psm, u32 a)
{
    u32 cw, ch, sh;
    if (!gs_lazy_n) return;
    gs_blk_geom(psm, &cw, &ch, &sh);
    gs_lazy_blk(a >> sh);
}

uint32_t gs_mem_read(int psm, uint32_t bp, uint32_t bw, int x, int y)
{
    u32 a = gs_mem_addr(psm, bp, bw, x, y);
    lazy_addr(psm, a);
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: return gs_mem.w[a];
    case GS_PSMCT24: case GS_PSMZ24: return gs_mem.w[a] & 0xffffffu;
    case GS_PSMT8H: return gs_mem.w[a] >> 24;
    case GS_PSMT4HL: return (gs_mem.w[a] >> 24) & 15;
    case GS_PSMT4HH: return gs_mem.w[a] >> 28;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return gs_mem.h[a];
    case GS_PSMT8: return gs_mem.b[a];
    case GS_PSMT4: return (gs_mem.b[a >> 1] >> ((a & 1) * 4)) & 15;
    default: return gs_mem.w[a];
    }
}

void gs_mem_write(int psm, uint32_t bp, uint32_t bw, int x, int y, uint32_t v)
{
    u32 a = gs_mem_addr(psm, bp, bw, x, y);
    lazy_addr(psm, a);
    switch (psm) {
    case GS_PSMCT32: case GS_PSMZ32: gs_mem.w[a] = v; break;
    case GS_PSMCT24: case GS_PSMZ24:
        gs_mem.w[a] = (gs_mem.w[a] & 0xff000000u) | (v & 0xffffffu); break;
    case GS_PSMT8H: gs_mem.w[a] = (gs_mem.w[a] & 0x00ffffffu) | (v << 24); break;
    case GS_PSMT4HL: gs_mem.w[a] = (gs_mem.w[a] & 0xf0ffffffu) | ((v & 15) << 24); break;
    case GS_PSMT4HH: gs_mem.w[a] = (gs_mem.w[a] & 0x0fffffffu) | ((v & 15) << 28); break;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S:
        gs_mem.h[a] = (u16)v; break;
    case GS_PSMT8: gs_mem.b[a] = (u8)v; break;
    case GS_PSMT4: {
        u8 *p = &gs_mem.b[a >> 1];
        int sh = (a & 1) * 4;
        *p = (u8)((*p & ~(15 << sh)) | ((v & 15) << sh));
        break;
    }
    default: gs_mem.w[a] = v; break;
    }
    switch (gs_psm_bits(psm)) {
    case 8: gs_blk_touch(a >> 8); break;
    case 4: gs_blk_touch(a >> 9); break;
    case 16: gs_blk_touch(a >> 7); break;
    default: gs_blk_touch(a >> 6); break;
    }
}

/* ---- transfers ---- */

/* host-side bits per pixel of a transfer */
static int trx_bits(int psm)
{
    switch (psm) {
    case GS_PSMT8: case GS_PSMT8H: return 8;
    case GS_PSMT4: case GS_PSMT4HL: case GS_PSMT4HH: return 4;
    default: return gs_psm_bits(psm);
    }
}

static void trx_next(GSTransfer *t)
{
    if (++t->x >= t->w) {
        t->x = 0;
        if (++t->y >= t->h) t->dir = 3;   /* done */
    }
}

/* the common formats by rows: gs_mem_write's stores and page touches for
 * the run of pixels left in the current row (the swizzle row looked up
 * once), then trx_next's step (a texture upload is a few hundred
 * thousand pixels a frame on some screens). Each takes up to n pixels
 * (PSMT4: nibbles, starting at nibble j of d) and returns how many. */
static size_t trx_row8(GSTransfer *t, const u8 *d, size_t n)
{
    u32 y = (t->y0 + t->y) & 2047, x = t->x0 + t->x, run = t->w - t->x, k, last = ~0u;
    u32 base = t->bp * 256u + (y >> 6) * (t->bw >> 1) * 8192u;
    const u16 *tab = gs_tab8[y & 63];
    if (run > n) run = (u32)n;
    for (k = 0; k < run; k++, x++) {
        u32 xx = x & 2047, a = (base + (xx >> 7) * 8192u + tab[xx & 127]) & 0x3fffffu;
        gs_mem.b[a] = d[k];
        if ((a >> 8) != last) { last = a >> 8; gs_blk_touch(last); }
    }
    t->x += run;
    if (t->x >= t->w) { t->x = 0; if (++t->y >= t->h) t->dir = 3; }
    return run;
}

/* Whole columns: from a row start, with 4 rows of data at d (rows of
 * w pixels) and the transfer aligned to columns (x0, w multiples of 16
 * (PSMT8) or 32 (PSMT4), y0 + y a multiple of 4, no wrap at 2048), each
 * column's 64 bytes are written from the 4 rows at once. The same memory
 * and page touches as trx_row8/trx_row4 row by row. */
static int trx_cols_ok(const GSTransfer *t, u32 cw, size_t avail)
{
    return t->x == 0 && !(t->x0 & (cw - 1)) && !(t->w & (cw - 1)) &&
           !((t->y0 + t->y) & 3) && t->y + 4 <= t->h && t->x0 + t->w <= 2048 &&
           t->y0 + t->h <= 2048 && avail >= 4u * t->w;
}

static void trx_rows_done(GSTransfer *t)
{
    t->y += 4;
    if (t->y >= t->h) t->dir = 3;
}

/* little-endian 32-bit words: one load or store (the model assumes a
 * little-endian host; byte by byte, x86 GCC built them from bytes) */
static inline u32 ld32(const u8 *p)
{
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
static inline void st32(u8 *p, u32 v)
{
    memcpy(p, &v, 4);
}
#if defined(__GNUC__)
#define GS_INLINE static inline __attribute__((always_inline))
#else
#define GS_INLINE static inline
#endif

/*
 * A column of a PSMT8 or PSMT4 block (4 rows: 16 pixels of a byte or 32 of
 * a nibble, i.e. 16 bytes each) is 16 words. Word 4k + 2h + j (h: 0 for
 * rows 0 and 2, 1 for rows 1 and 3; j: 0, 1) interleaves row h and row
 * h + 2; in columns 1 and 3 of a block (odd ci) words 0..7 and 8..15
 * trade places. With R and Q the 4 words of rows h and h + 2:
 *   PSMT8: word 4k + 2h + j holds pixels R:(2k' + j, +8) and Q:(+4, +12)
 *          (k = 0, 1: 2k' = 2k; k = 2, 3: from R:4.., Q:0..);
 *   PSMT4: with T[b], U[b] the bytes b of R[0..3], Q[0..3] (a 4x4 byte
 *          transpose), word 4k + 2h + j holds the low (j = 0) or high
 *          (j = 1) nibbles of T[k] and U[k ^ 2], alternating.
 * (As gs_tab8/gs_tab4 lay them out; gs_tests checks the uploads against
 * gs_mem_write's pixel at a time.)
 */
GS_INLINE void col8_pair(u8 *o, u32 a, u32 c, u32 b, u32 d)
{
    u32 ac_lo = (a & 0xffffu) | (c << 16), ac_hi = (a >> 16) | (c & 0xffff0000u);
    u32 bd_lo = (b & 0xffffu) | (d << 16), bd_hi = (b >> 16) | (d & 0xffff0000u);
    st32(o, (ac_lo & 0x00ff00ffu) | (bd_lo & 0x00ff00ffu) << 8);
    st32(o + 4, (ac_lo >> 8 & 0x00ff00ffu) | (bd_lo & 0xff00ff00u));
    st32(o + 16, (ac_hi & 0x00ff00ffu) | (bd_hi & 0x00ff00ffu) << 8);
    st32(o + 20, (ac_hi >> 8 & 0x00ff00ffu) | (bd_hi & 0xff00ff00u));
}

GS_INLINE void col8_put(u8 *o, const u8 *s, u32 w, u32 odd)
{
    u32 h, sw = odd ? 32 : 0;
    for (h = 0; h < 2; h++) {
        const u8 *r = s + h * w, *q = s + (h + 2) * w;
        u32 r0 = ld32(r), r1 = ld32(r + 4), r2 = ld32(r + 8), r3 = ld32(r + 12);
        u32 q0 = ld32(q), q1 = ld32(q + 4), q2 = ld32(q + 8), q3 = ld32(q + 12);
        col8_pair(o + (8 * h ^ sw), r0, r2, q1, q3);
        col8_pair(o + ((8 * h + 32) ^ sw), r1, r3, q0, q2);
    }
}

/* T[b]: byte b of a, b, c, d */
GS_INLINE void tr4(u32 a, u32 b, u32 c, u32 d, u32 t[4])
{
    u32 ab_lo = (a & 0x00ff00ffu) | (b & 0x00ff00ffu) << 8;
    u32 ab_hi = (a >> 8 & 0x00ff00ffu) | (b & 0xff00ff00u);
    u32 cd_lo = (c & 0x00ff00ffu) | (d & 0x00ff00ffu) << 8;
    u32 cd_hi = (c >> 8 & 0x00ff00ffu) | (d & 0xff00ff00u);
    t[0] = (ab_lo & 0xffffu) | cd_lo << 16;
    t[1] = (ab_hi & 0xffffu) | cd_hi << 16;
    t[2] = (ab_lo >> 16) | (cd_lo & 0xffff0000u);
    t[3] = (ab_hi >> 16) | (cd_hi & 0xffff0000u);
}

GS_INLINE void col4_put(u8 *o, const u8 *s, u32 rb, u32 odd)
{
    u32 h, k, sw = odd ? 32 : 0;
    for (h = 0; h < 2; h++) {
        const u8 *r = s + h * rb, *q = s + (h + 2) * rb;
        u32 T[4], U[4];
        tr4(ld32(r), ld32(r + 4), ld32(r + 8), ld32(r + 12), T);
        tr4(ld32(q), ld32(q + 4), ld32(q + 8), ld32(q + 12), U);
        for (k = 0; k < 4; k++) {
            u32 x = T[k], y = U[k ^ 2];
            u8 *p = o + ((16 * k + 8 * h) ^ sw);
            st32(p, (x & 0x0f0f0f0fu) | (y & 0x0f0f0f0fu) << 4);
            st32(p + 4, (x >> 4 & 0x0f0f0f0fu) | (y & 0xf0f0f0f0u));
        }
    }
}

static void trx_cols8(GSTransfer *t, const u8 *d)
{
    u32 y = t->y0 + t->y, w = t->w, x, odd = (y >> 2) & 1;
    u32 base = t->bp * 256u + (y >> 6) * (t->bw >> 1) * 8192u;
    const u16 *tab = gs_tab8[y & 63];
    for (x = 0; x < w; x += 16) {
        u32 xx = t->x0 + x, a = (base + (xx >> 7) * 8192u + (tab[xx & 127] & ~63u)) & 0x3fffffu;
        col8_put(&gs_mem.b[a], d + x, w, odd);
        gs_blk_touch(a >> 8);
    }
    trx_rows_done(t);
}

static void trx_cols4(GSTransfer *t, const u8 *d)
{
    u32 y = t->y0 + t->y, w = t->w, rb = w / 2, x, odd = (y >> 2) & 1;
    u32 base = t->bp * 512u + (y >> 7) * (t->bw >> 1) * 16384u;
    const u16 *tab = gs_tab4[y & 127];
    for (x = 0; x < w; x += 32) {
        u32 xx = t->x0 + x, a = (base + (xx >> 7) * 16384u + (tab[xx & 127] & ~127u)) & 0x7fffffu;
        col4_put(&gs_mem.b[a >> 1], d + x / 2, rb, odd);
        gs_blk_touch(a >> 9);
    }
    trx_rows_done(t);
}

static size_t trx_row4(GSTransfer *t, const u8 *d, size_t j, size_t n)
{
    u32 y = (t->y0 + t->y) & 2047, x = t->x0 + t->x, run = t->w - t->x, k, last = ~0u;
    u32 base = t->bp * 512u + (y >> 7) * (t->bw >> 1) * 16384u;
    const u16 *tab = gs_tab4[y & 127];
    if (run > n) run = (u32)n;
    for (k = 0; k < run; k++, x++, j++) {
        u32 xx = x & 2047, a = (base + (xx >> 7) * 16384u + tab[xx & 127]) & 0x7fffffu;
        u32 v = (u32)(d[j >> 1] >> ((j & 1) * 4)) & 15;
        u8 *p = &gs_mem.b[a >> 1];
        int sh = (int)(a & 1) * 4;
        *p = (u8)((*p & ~(15 << sh)) | (v << sh));
        if ((a >> 9) != last) { last = a >> 9; gs_blk_touch(last); }
    }
    t->x += run;
    if (t->x >= t->w) { t->x = 0; if (++t->y >= t->h) t->dir = 3; }
    return run;
}

/* The formats in the 32-bit layout (CT32, Z32, CT24, Z24, T8H, T4HL,
 * T4HH), and the 16-bit ones, by rows as above. Eight pixels of a
 * 32-bit row from x = 8k are words 0 1 4 5 8 9 12 13 from the first one's;
 * sixteen of a 16-bit row the same words, each pixels i and i + 8
 * (gs_tab32, gs_tab16: col32). n and the return: pixels; nib: the first
 * one's nibble at d (T4HL, T4HH). */
static const u8 col_w[8] = { 0, 1, 4, 5, 8, 9, 12, 13 };

static void trx_row_end(GSTransfer *t, u32 run)
{
    t->x += run;
    if (t->x >= t->w) { t->x = 0; if (++t->y >= t->h) t->dir = 3; }
}

GS_INLINE void put_w(int psm, u32 *p, const u8 *d, u32 i, u32 nib)
{
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24:
        d += 3 * i;
        *p = (*p & 0xff000000u) | d[0] | (u32)d[1] << 8 | (u32)d[2] << 16;
        break;
    case GS_PSMT8H: ((u8 *)p)[3] = d[i]; break;
    case GS_PSMT4HL: case GS_PSMT4HH: {
        u8 *q = (u8 *)p + 3;
        u32 v = (u32)(d[(nib + i) >> 1] >> (((nib + i) & 1) * 4)) & 15;
        *q = psm == GS_PSMT4HL ? (u8)((*q & 0xf0u) | v) : (u8)((*q & 0x0fu) | v << 4);
        break;
    }
    default: *p = ld32(d + 4 * i); break;
    }
}

GS_INLINE size_t trx_row32x(GSTransfer *t, int psm, const u8 *d, u32 nib, size_t n)
{
    u32 y = (t->y0 + t->y) & 2047, x = t->x0 + t->x, run = t->w - t->x, k = 0, j, last = ~0u;
    u32 base = t->bp * 64u + (y >> 5) * t->bw * 2048u;
    const u16 *tab = (psm & 0x30) == 0x30 ? gs_tabz32[y & 31] : gs_tab32[y & 31];
    if (run > n) run = (u32)n;
    while (k < run) {
        u32 xx = (x + k) & 2047, a = (base + (xx >> 6) * 2048u + tab[xx & 63]) & 0xfffffu;
        if ((a >> 6) != last) { last = a >> 6; gs_blk_touch(last); }
        if (!(xx & 7) && k + 8 <= run) {
            for (j = 0; j < 8; j++)
                put_w(psm, &gs_mem.w[a + col_w[j]], d, k + j, nib);
            k += 8;
        } else {
            put_w(psm, &gs_mem.w[a], d, k, nib);
            k++;
        }
    }
    trx_row_end(t, run);
    return run;
}

static size_t trx_row_w(GSTransfer *t, const u8 *d, u32 nib, size_t n)
{
    switch (t->psm) {
    case GS_PSMCT24: return trx_row32x(t, GS_PSMCT24, d, nib, n);
    case GS_PSMZ24: return trx_row32x(t, GS_PSMZ24, d, nib, n);
    case GS_PSMT8H: return trx_row32x(t, GS_PSMT8H, d, nib, n);
    case GS_PSMT4HL: return trx_row32x(t, GS_PSMT4HL, d, nib, n);
    case GS_PSMT4HH: return trx_row32x(t, GS_PSMT4HH, d, nib, n);
    default: return trx_row32x(t, GS_PSMZ32, d, nib, n);
    }
}

static size_t trx_row16(GSTransfer *t, const u8 *d, size_t n)
{
    u32 y = (t->y0 + t->y) & 2047, x = t->x0 + t->x, run = t->w - t->x, k = 0, j, last = ~0u;
    u32 base = t->bp * 128u + (y >> 6) * t->bw * 4096u;
    const u16 *tab = t->psm == GS_PSMCT16 ? gs_tab16[y & 63] : t->psm == GS_PSMCT16S ? gs_tab16s[y & 63]
                   : t->psm == GS_PSMZ16 ? gs_tabz16[y & 63] : gs_tabz16s[y & 63];
    if (run > n) run = (u32)n;
    while (k < run) {
        u32 xx = (x + k) & 2047, a = (base + (xx >> 6) * 4096u + tab[xx & 63]) & 0x1fffffu;
        if ((a >> 7) != last) { last = a >> 7; gs_blk_touch(last); }
        if (!(xx & 15) && k + 16 <= run) {
            u32 *p = &gs_mem.w[a >> 1];
            const u8 *s = d + 2 * k;
            for (j = 0; j < 8; j += 2) {
                u32 l = ld32(s + 2 * j), h = ld32(s + 2 * j + 16);
                p[col_w[j]] = (l & 0xffffu) | h << 16;
                p[col_w[j + 1]] = l >> 16 | (h & 0xffff0000u);
            }
            k += 16;
        } else {
            gs_mem.h[a] = (u16)(d[2 * k] | d[2 * k + 1] << 8);
            k++;
        }
    }
    trx_row_end(t, run);
    return run;
}

static size_t trx_row32(GSTransfer *t, const u8 *d, size_t n)
{
    return trx_row32x(t, GS_PSMCT32, d, 0, n);
}

static void trx_put32(GSTransfer *t, u32 v)
{
    u8 b[4];
    b[0] = (u8)v; b[1] = (u8)(v >> 8); b[2] = (u8)(v >> 16); b[3] = (u8)(v >> 24);
    trx_row32(t, b, 1);
}

static void trx_put(GSTransfer *t, u32 v)
{
    gs_mem_write(t->psm, t->bp, t->bw, (int)((t->x0 + t->x) & 2047),
                 (int)((t->y0 + t->y) & 2047), v);
    trx_next(t);
}

static void local_to_local(void)
{
    u64 b = gs.bitbltbuf, p = gs.trxpos;
    int spsm = GS_BITS(b, 24, 6), dpsm = GS_BITS(b, 56, 6);
    u32 sbp = GS_BITS(b, 0, 14), sbw = GS_BITS(b, 16, 6);
    u32 dbp = GS_BITS(b, 32, 14), dbw = GS_BITS(b, 48, 6);
    int sx = GS_BITS(p, 0, 11), sy = GS_BITS(p, 16, 11);
    int dx = GS_BITS(p, 32, 11), dy = GS_BITS(p, 48, 11), dir = GS_BITS(p, 59, 2);
    int w = GS_BITS(gs.trxreg, 0, 12), h = GS_BITS(gs.trxreg, 32, 12);
    int i, j;
    /* DIR: 0 upper-left -> lower-right, 1 lower-left -> upper-right,
     *      2 upper-right -> lower-left, 3 lower-right -> upper-left */
    for (j = 0; j < h; j++) {
        int y = (dir & 1) ? h - 1 - j : j;
        for (i = 0; i < w; i++) {
            int x = (dir & 2) ? w - 1 - i : i;
            u32 v = gs_mem_read(spsm, sbp, sbw, (sx + x) & 2047, (sy + y) & 2047);
            gs_mem_write(dpsm, dbp, dbw, (dx + x) & 2047, (dy + y) & 2047, v);
        }
    }
    gs.stats.transfers_bytes += (u64)w * h * (u64)trx_bits(dpsm) / 8;
    gs_tp_stats.ll_bytes += (u64)w * h * (u64)trx_bits(dpsm) / 8;
}

static void local_to_host(void)
{
    u64 b = gs.bitbltbuf, p = gs.trxpos;
    int spsm = GS_BITS(b, 24, 6);
    u32 sbp = GS_BITS(b, 0, 14), sbw = GS_BITS(b, 16, 6);
    int sx = GS_BITS(p, 0, 11), sy = GS_BITS(p, 16, 11);
    int w = GS_BITS(gs.trxreg, 0, 12), h = GS_BITS(gs.trxreg, 32, 12);
    int bits = trx_bits(spsm), x, y;
    size_t n = ((size_t)w * h * bits / 8 + 15) & ~(size_t)15, o = 0;
    u8 *buf = (u8 *)calloc(n ? n : 16, 1);
    u32 nib = 0;
    if (!buf) return;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            u32 v = gs_mem_read(spsm, sbp, sbw, (sx + x) & 2047, (sy + y) & 2047);
            switch (bits) {
            case 32: memcpy(buf + o, &v, 4); o += 4; break;
            case 24: buf[o] = (u8)v; buf[o + 1] = (u8)(v >> 8); buf[o + 2] = (u8)(v >> 16); o += 3; break;
            case 16: buf[o] = (u8)v; buf[o + 1] = (u8)(v >> 8); o += 2; break;
            case 8: buf[o++] = (u8)v; break;
            case 4:
                if (nib & 1) buf[o++] |= (u8)((v & 15) << 4);
                else buf[o] = (u8)(v & 15);
                nib++;
                break;
            }
        }
    free(gs.rd_buf);
    gs.rd_buf = buf;
    gs.rd_len = n;
    gs.rd_pos = 0;
}

size_t gs_read_transfer(gs_u128 *out, size_t n)
{
    size_t q = 0;
    while (q < n && gs.rd_buf && gs.rd_pos + 16 <= gs.rd_len) {
        memcpy(&out[q].lo, gs.rd_buf + gs.rd_pos, 8);
        memcpy(&out[q].hi, gs.rd_buf + gs.rd_pos + 8, 8);
        gs.rd_pos += 16;
        q++;
    }
    return q;
}

/* ---- the content of whole transfers (gs_trx_key) ----
 *
 * Games stream textures through a VRAM area, each frame or each draw:
 * the texture caches then find a texture again by its content, which
 * costs a compare of all its bytes. A host->local transfer is hashed as
 * its bytes come (tk_hash, a pass over the bytes the upload has just
 * read, against the compare's two), and the last ones are kept by BP:
 * while none of a texture's blocks was written after its transfer, the
 * hash is the texture's content. */
#define TK_N 128
static struct {
    u32 bp, bw, w, h, gen;
    int psm;
    u64 key;
} tk[TK_N];
static u32 tk_bp[TK_N];      /* what the lookups scan: bp + 1, 0 for none (a bp is there once) */
static u32 tk_next;

static void tk_begin(GSTransfer *t)
{
    u64 total = (u64)t->w * t->h * (u32)trx_bits(t->psm);
    /* the bytes alone (w and h go in at tk_key): another thread can hash
     * a transfer's bytes without the GS's registers (gs_trx_hash) */
    t->kh[0] = 0x811c9dc5u;
    t->kh[1] = 0x9e3779b9u;
    t->kgot = 0;
    t->ktotal = (u32)(total / 8);
    /* whole words of whole pixels, from 0, 0 */
    t->kok = !(total & 31) && t->x0 == 0 && t->y0 == 0 && total / 8 >= 256;
}

/* two lanes, 16 bytes a step: a multiply-add and an xor-shift each (the
 * shift carries high bits down, so that changes only in high bits do not
 * cancel); about 3 instructions a word on the ARM11 */
static void tk_steps(u32 *pa, u32 *pb, const u8 *d, u32 k)
{
    u32 a = *pa, b = *pb, i, v[4];
    for (i = 0; i + 16 <= k; i += 16) {
        memcpy(v, d + i, 16);
        a = (a ^ v[0]) * 0x9e3779b1u + v[1];
        a ^= a >> 15;
        b = (b ^ v[2]) * 0x85ebca77u + v[3];
        b ^= b >> 13;
    }
    *pa = a;
    *pb = b;
}

void gs_trx_hash(const u8 *d, size_t n, u32 h[2])
{
    h[0] = 0x811c9dc5u;
    h[1] = 0x9e3779b9u;
    tk_steps(&h[0], &h[1], d, (u32)n & ~15u);
}

static struct { const u8 *d; size_t n; u32 h[2]; } tk_hints[GS_TRX_HINTS];
static int tk_nhints;

void gs_trx_hint(const u8 *d, size_t n, const u32 h[2])
{
    if (tk_nhints < GS_TRX_HINTS) {
        tk_hints[tk_nhints].d = d;
        tk_hints[tk_nhints].n = n;
        tk_hints[tk_nhints].h[0] = h[0];
        tk_hints[tk_nhints].h[1] = h[1];
        tk_nhints++;
    }
}

void gs_trx_hints_clear(void)
{
    tk_nhints = 0;
}

/* a whole transfer of n bytes at d, hashed before (gs_trx_hint) */
static int tk_hinted(GSTransfer *t, const u8 *d, size_t n)
{
    int i;
    if (!t->kok || t->kgot || n != t->ktotal)
        return 0;
    for (i = 0; i < tk_nhints; i++)
        if (tk_hints[i].d == d && tk_hints[i].n == n) {
            t->kh[0] = tk_hints[i].h[0];
            t->kh[1] = tk_hints[i].h[1];
            t->kgot = t->ktotal;
            gs_tp_stats.hinted++;
            return 1;
        }
    return 0;
}

static void tk_hash(GSTransfer *t, const u8 *d, size_t n)
{
    u32 a = t->kh[0], b = t->kh[1], k, i, v[4];
    if ((n & 3) || ((uintptr_t)d & 3)) { t->kok = 0; return; }
    k = t->ktotal - t->kgot < n ? t->ktotal - t->kgot : (u32)n;
    tk_steps(&a, &b, d, k);
    i = k & ~15u;
    for (; i < k; i += 4) {
        memcpy(v, d + i, 4);
        a = (a ^ v[0]) * 0x9e3779b1u;
        a ^= a >> 15;
    }
    t->kh[0] = a;
    t->kh[1] = b;
    t->kgot += k;
}

static u64 tk_key(const GSTransfer *t)
{
    u32 a = t->kh[0] ^ (t->w * 0x9e3779b1u), b = t->kh[1] ^ (t->h * 0x85ebca77u);
    a ^= a >> 15;
    b ^= b >> 13;
    return (((u64)a << 32 | b) ^ ((u64)t->psm << 56) ^ ((u64)t->bw << 48)) | 1;
}

static void tk_end(GSTransfer *t)
{
    u32 i, slot = tk_next;
    if (!t->kok || t->kgot != t->ktotal) return;
    for (i = 0; i < TK_N; i++)
        if (tk_bp[i] == t->bp + 1u) { slot = i; break; }
    if (slot == tk_next) tk_next = (tk_next + 1) % TK_N;
    tk[slot].bp = t->bp;
    tk_bp[slot] = t->bp + 1u;
    tk[slot].bw = t->bw;
    tk[slot].psm = t->psm;
    tk[slot].w = t->w;
    tk[slot].h = t->h;
    tk[slot].key = tk_key(t);
    tk[slot].gen = gs_gen++;
}

int gs_trx_key(u32 bp, u32 bw, int psm, u32 w, u32 h, u64 *key, u32 *gen)
{
    u32 i;
    for (i = 0; i < TK_N; i++)
        if (tk_bp[i] == bp + 1u && tk[i].key && tk[i].bp == bp && tk[i].bw == bw && tk[i].psm == psm &&
            tk[i].w == w && tk[i].h == h) {
            *key = tk[i].key;
            *gen = tk[i].gen;
            return 1;
        }
    return 0;
}

void gs_trx_start(void)
{
    GSTransfer *t = &gs.trx;
    u64 b = gs.bitbltbuf, p = gs.trxpos;
    t->dir = GS_BITS(gs.trxdir, 0, 2);
    t->npend = 0;
    switch (t->dir) {
    case 0:
        t->psm = GS_BITS(b, 56, 6);
        t->bp = GS_BITS(b, 32, 14);
        t->bw = GS_BITS(b, 48, 6);
        t->x0 = GS_BITS(p, 32, 11);
        t->y0 = GS_BITS(p, 48, 11);
        t->w = GS_BITS(gs.trxreg, 0, 12);
        t->h = GS_BITS(gs.trxreg, 32, 12);
        t->x = t->y = 0;
        tk_begin(t);
        if (!t->w || !t->h) t->dir = 3;
        else if (gs_hw_on)
            gs_hw_vram_write(GSHW_WR_HOST_LOCAL, t->bp, t->bw, t->psm, (int)t->x0,
                             (int)t->y0, (int)(t->x0 + t->w - 1), (int)(t->y0 + t->h - 1));
        break;
    case 1:
        if (gs_hw_on)
            gs_hw_vram_read(GSHW_RD_LOCAL_HOST, GS_BITS(b, 0, 14), GS_BITS(b, 16, 6),
                            GS_BITS(b, 24, 6), GS_BITS(p, 0, 11), GS_BITS(p, 16, 11),
                            GS_BITS(p, 0, 11) + GS_BITS(gs.trxreg, 0, 12) - 1,
                            GS_BITS(p, 16, 11) + GS_BITS(gs.trxreg, 32, 12) - 1);
        local_to_host(); t->dir = 3; break;
    case 2:
        if (gs_hw_on)
            gs_hw_vram_read(GSHW_RD_LOCAL_LOCAL, GS_BITS(b, 0, 14), GS_BITS(b, 16, 6),
                            GS_BITS(b, 24, 6), GS_BITS(p, 0, 11), GS_BITS(p, 16, 11),
                            GS_BITS(p, 0, 11) + GS_BITS(gs.trxreg, 0, 12) - 1,
                            GS_BITS(p, 16, 11) + GS_BITS(gs.trxreg, 32, 12) - 1);
        local_to_local();
        if (gs_hw_on)
            gs_hw_vram_write(GSHW_WR_LOCAL_LOCAL, GS_BITS(b, 32, 14), GS_BITS(b, 48, 6),
                             GS_BITS(b, 56, 6), GS_BITS(p, 32, 11), GS_BITS(p, 48, 11),
                             GS_BITS(p, 32, 11) + GS_BITS(gs.trxreg, 0, 12) - 1,
                             GS_BITS(p, 48, 11) + GS_BITS(gs.trxreg, 32, 12) - 1);
        t->dir = 3; break;
    default: break;
    }
}

static void trx_write(GSTransfer *t, const u8 *d, size_t n);

void gs_trx_write(const u8 *d, size_t n)
{
    GSTransfer *t = &gs.trx;
    if (t->dir != 0) return;
    gs.regs_gen++;
    gs.stats.transfers_bytes += n;
    if (gs_texpack_on && t->kok && t->kgot == 0 && n >= t->ktotal &&
        gs_texpack_psm_ok(t->psm)) {
        /* the whole transfer at hand: by its key, from the pack */
        if (!tk_hinted(t, d, n))
            tk_hash(t, d, n);
        if (t->kok && t->kgot == t->ktotal) {
            u64 key = tk_key(t);
            u64 k0;
            u32 g;
            if (gs_trx_key(t->bp, t->bw, t->psm, t->w, t->h, &k0, &g) &&
                k0 == key && gs_texpack_unchanged(t, key, g)) {
                /* the same texture, still in place since: nothing to
                 * write (as a blit would, a new generation for it) */
                t->x = 0;
                t->y = t->h;
                t->dir = 3;
                tk_end(t);
                return;
            }
            int r = gs_texpack_blit(t, key);
            if (r == 2) {
                /* the rows below the whole blocks: by pixels, from the
                 * bytes for them (whole rows: the width is whole blocks) */
                u32 y = gs_tp_tail_y;
                size_t off = (size_t)y * t->w * (u32)trx_bits(t->psm) / 8u;
                gs_lazy_rect(t->psm, t->bp, t->bw, 0, y, t->w, t->h - y);
                t->x = 0;
                t->y = y;
                trx_write(t, d + off, n - off);
                t->x = 0;
                t->y = t->h;
                t->dir = 3;
                tk_end(t);
                return;
            }
            if (r) {
                t->x = 0;
                t->y = t->h;
                t->dir = 3;
                tk_end(t);
                return;
            }
            trx_write(t, d, n);
            if (t->dir != 0) {
                tk_end(t);
                gs_texpack_record(t, key);
            }
            return;
        }
    }
    if (t->kok && !tk_hinted(t, d, n)) tk_hash(t, d, n);
    trx_write(t, d, n);
    if (t->dir != 0) tk_end(t);
}

static void trx_write(GSTransfer *t, const u8 *d, size_t n)
{
    size_t i = 0;
    int bits = trx_bits(t->psm);
    gs_tp_stats.px_bytes[t->psm & 63] += n;
    if (!t->x && !t->y && !t->npend)    /* the first of the transfer */
        gs_lazy_over(t->psm, t->bp, t->bw, t->x0, t->y0, t->w, t->h);
    switch (bits) {
    case 32:
        if (t->psm == GS_PSMCT32) {
            while (i < n && t->dir == 0 && t->npend) {
                t->pend[t->npend++] = d[i++];
                if (t->npend == 4) {
                    trx_put32(t, (u32)t->pend[0] | (u32)t->pend[1] << 8 |
                                 (u32)t->pend[2] << 16 | (u32)t->pend[3] << 24);
                    t->npend = 0;
                }
            }
            while (i + 4 <= n && t->dir == 0)
                i += 4 * trx_row32(t, d + i, (n - i) / 4);
            while (i < n && t->dir == 0)
                t->pend[t->npend++] = d[i++];
            break;
        }
        if (!t->npend)
            while (i + 4 <= n && t->dir == 0)
                i += 4 * trx_row_w(t, d + i, 0, (n - i) / 4);
        while (i < n && t->dir == 0) {
            t->pend[t->npend++] = d[i++];
            if (t->npend == 4) {
                trx_put(t, (u32)t->pend[0] | (u32)t->pend[1] << 8 |
                           (u32)t->pend[2] << 16 | (u32)t->pend[3] << 24);
                t->npend = 0;
            }
        }
        break;
    case 24:
        while (i < n && t->dir == 0) {
            /* (a packet's 16 bytes end inside a pixel) */
            if (!t->npend && i + 3 <= n) {
                i += 3 * trx_row_w(t, d + i, 0, (n - i) / 3);
                continue;
            }
            t->pend[t->npend++] = d[i++];
            if (t->npend == 3) {
                trx_put(t, (u32)t->pend[0] | (u32)t->pend[1] << 8 | (u32)t->pend[2] << 16);
                t->npend = 0;
            }
        }
        break;
    case 16:
        if (!t->npend)
            while (i + 2 <= n && t->dir == 0)
                i += 2 * trx_row16(t, d + i, (n - i) / 2);
        while (i < n && t->dir == 0) {
            t->pend[t->npend++] = d[i++];
            if (t->npend == 2) {
                trx_put(t, (u32)t->pend[0] | (u32)t->pend[1] << 8);
                t->npend = 0;
            }
        }
        break;
    case 8:
        if (t->psm == GS_PSMT8)
            while (i < n && t->dir == 0) {
                if (trx_cols_ok(t, 16, n - i)) {
                    trx_cols8(t, d + i);
                    i += 4u * t->w;
                } else {
                    i += trx_row8(t, d + i, n - i);
                }
            }
        else
            while (i < n && t->dir == 0) i += trx_row_w(t, d + i, 0, n - i);
        break;
    case 4:
        if (t->psm == GS_PSMT4) {
            /* nibbles, low then high; a byte whose second pixel is past
             * the end of the transfer counts as taken, as below */
            size_t j = 0;
            while (j < 2 * n && t->dir == 0) {
                if (!(j & 1) && trx_cols_ok(t, 32, 2 * n - j)) {
                    trx_cols4(t, d + j / 2);
                    j += 4u * t->w;
                } else {
                    j += trx_row4(t, d, j, 2 * n - j);
                }
            }
            break;
        }
        {
            size_t j = 0;
            while (j < 2 * n && t->dir == 0)
                j += trx_row_w(t, d + j / 2, (u32)(j & 1), 2 * n - j);
        }
        break;
    }
}

/* ---- CLUT ---- */

static int psm_indexed(int psm)
{
    return psm == GS_PSMT8 || psm == GS_PSMT4 || psm == GS_PSMT8H ||
           psm == GS_PSMT4HL || psm == GS_PSMT4HH;
}

/* the last CLUT load: if the next one reads the same entries from the
 * same place and no page there was written since, the CLUT already holds
 * what it would load */
static struct {
    int ok, cpsm, csm, eight, off;
    u32 cbp, gen;
    u64 texclut;
} clut_last;

/* 256 or 16 CT32 entries in CSM1 order from cbp, into entries off..; 1 if
 * they changed. The entries of one 16x16 (8x2) rectangle: their block
 * after cbp and word in it are the same at every cbp. */
static int clut_load32(u32 cbp, int eight, int off)
{
    static u8 at[2][256];               /* block << 6 | word */
    static int ok;
    const u32 *blk[4];
    u16 *lo = &gs.clut[off], *hi = &gs.clut[256 + off];
    const u8 *a = at[eight];
    u32 i, n = eight ? 256 : 16, d = 0;
    if (!ok) {
        for (i = 0; i < 256; i++) {
            u32 p = (i & 0xe7) | ((i & 8) << 1) | ((i & 16) >> 1);
            at[1][i] = (u8)gs_tab32[p >> 4][p & 15];
            at[0][i] = (u8)(i < 16 ? gs_tab32[i >> 3][i & 7] : 0);
        }
        ok = 1;
    }
    for (i = 0; i < 4; i++) {
        u32 b = (cbp + i) & (GS_BLOCKS - 1);
        blk[i] = gs_lazy[b] ? (const u32 *)(const void *)gs_lazy[b] : &gs_mem.w[b * 64u];
    }
    for (i = 0; i < n; i++) {
        u32 v = blk[a[i] >> 6][a[i] & 63];
        d |= (v ^ lo[i]) << 16 | ((v >> 16) ^ hi[i]);
        lo[i] = (u16)v;
        hi[i] = (u16)(v >> 16);
    }
    return d != 0;
}

void gs_clut_load(u64 tex0)
{
    int psm = GS_BITS(tex0, 20, 6);
    u32 cbp = GS_BITS(tex0, 37, 14);
    int cpsm = GS_BITS(tex0, 51, 4), csm = GS_BITS(tex0, 55, 1);
    int csa = GS_BITS(tex0, 56, 5), cld = GS_BITS(tex0, 61, 3);
    int eight, n, i, off, changed = 0;
    int rx0, rx1, ry0, ry1;
    u32 rbw;
    if (!psm_indexed(psm)) return;
    switch (cld) {
    case 1: break;
    case 2: gs.cbp0 = cbp; break;
    case 3: gs.cbp1 = cbp; break;
    case 4: if (cbp == gs.cbp0) return; gs.cbp0 = cbp; break;
    case 5: if (cbp == gs.cbp1) return; gs.cbp1 = cbp; break;
    default: return;
    }
    eight = psm == GS_PSMT8 || psm == GS_PSMT8H;
    n = eight ? 256 : 16;
    if (gs_hw_on) {
        if (csm == 0)
            gs_hw_vram_read(GSHW_RD_CLUT, cbp, 1, cpsm, 0, 0, eight ? 15 : 7, eight ? 15 : 1);
        else
            gs_hw_vram_read(GSHW_RD_CLUT, cbp, GS_BITS(gs.texclut, 0, 6), cpsm,
                            GS_BITS(gs.texclut, 6, 6) * 16, GS_BITS(gs.texclut, 12, 10),
                            GS_BITS(gs.texclut, 6, 6) * 16 + n - 1, GS_BITS(gs.texclut, 12, 10));
    }
    /* the rectangle the entries come from (a download above has touched
     * its pages if the GPU drew there) */
    if (csm == 0) {
        rbw = 1; rx0 = 0; ry0 = 0; rx1 = eight ? 15 : 7; ry1 = eight ? 15 : 1;
    } else {
        rbw = GS_BITS(gs.texclut, 0, 6);
        rx0 = GS_BITS(gs.texclut, 6, 6) * 16; rx1 = rx0 + n - 1;
        ry0 = ry1 = GS_BITS(gs.texclut, 12, 10);
    }
    /* CT32: CSA picks one of 16 sets of 16 (the high halves live 256
     * halfwords up); CT16: one of 32 sets. 8-bit CLUTs ignore CSA. */
    off = eight ? 0 : (cpsm == GS_PSMCT32 ? (csa & 15) : csa) * 16;
    if (clut_last.ok && clut_last.cbp == cbp && clut_last.cpsm == cpsm &&
        clut_last.csm == csm && clut_last.eight == eight && clut_last.off == off &&
        (csm == 0 || clut_last.texclut == (gs.texclut & 0x3fffff)) && rbw &&
        gs_rect_newest(cbp, rbw, cpsm, rx0, rx1, ry0, ry1) <= clut_last.gen)
        return;
    if (csm == 0 && cpsm == GS_PSMCT32) {
        /* a palette sent whole: known by its transfer's hash, and not
         * read again if it is the one the buffer holds */
        u64 key = 0;
        u32 g;
        if (eight && gs_trx_key(cbp, 1, GS_PSMCT32, 16, 16, &key, &g))
            for (i = 0; i < 4; i++) {
                u32 b = (cbp + (u32)i) & (GS_BLOCKS - 1);
                if (gs_blk_gen[b] > g || gs_page_cgen[b >> 5] > g) key = 0;
            }
        if (!key || key != gs.clut_key) {
            changed = clut_load32(cbp, eight, off);
            if (changed || key) gs.clut_key = key;
        }
        goto done;
    }
    for (i = 0; i < n; i++) {
        int x, y;
        u32 bw = 1, v;
        u32 bp = cbp;
        if (csm == 0) {
            if (eight) {
                /* CSM1: 16x16, index bits 3 and 4 swapped */
                int p = (i & 0xe7) | ((i & 8) << 1) | ((i & 16) >> 1);
                x = p & 15; y = p >> 4;
            } else {
                x = i & 7; y = i >> 3;   /* 8x2 */
            }
        } else {
            /* CSM2: one line at (COU*16, CBV) of a CBW*64-wide buffer */
            bw = GS_BITS(gs.texclut, 0, 6);
            x = GS_BITS(gs.texclut, 6, 6) * 16 + i;
            y = GS_BITS(gs.texclut, 12, 10);
        }
        v = gs_mem_read(cpsm == GS_PSMCT32 ? GS_PSMCT32 : cpsm, bp, bw, x, y);
        if (cpsm == GS_PSMCT32 || cpsm == GS_PSMCT24) {
            u16 *lo = &gs.clut[(off + i) & 255], *hi = &gs.clut[256 + ((off + i) & 255)];
            changed |= *lo != (u16)v || *hi != (u16)(v >> 16);
            *lo = (u16)v;
            *hi = (u16)(v >> 16);
        } else {
            u16 *e = &gs.clut[(off + i) & 511];
            changed |= *e != (u16)v;
            *e = (u16)v;
        }
    }
    if (changed) gs.clut_key = 0;
done:
    /* the palette caches (gs_draw.c, gs_hw.c) key on clut_gen */
    if (changed) gs.clut_gen++;
    clut_last.ok = 1;
    clut_last.cbp = cbp; clut_last.cpsm = cpsm; clut_last.csm = csm;
    clut_last.eight = eight; clut_last.off = off;
    clut_last.texclut = gs.texclut & 0x3fffff;
    /* later writes to these pages get a newer generation */
    clut_last.gen = gs_gen++;
}
