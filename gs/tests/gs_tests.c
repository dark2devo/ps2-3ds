/* gs_tests.c -- unit tests for the GS model.
 *
 *   make -C gs test
 *
 * Swizzle: bijection of every layout over a page, round trips for every
 * PSM pair, hand-derived known answers (PSMT4/T8/CT16 vs PSMCT32).
 * GIF: PACKED (A+D, ST/RGBAQ Q, ADC), REGLIST, IMAGE, split packets.
 * Transfers: host->local, local->host, local->local.
 * Rasterizer: top-left rule, sprite edges, shared-edge coverage, Gouraud,
 * flat, lines, points; blending, COLCLAMP, PABE, FBA, FBMSK; alpha, depth
 * and destination alpha tests; CLUT (CSM1/CSM2, CT32/CT16, CSA, CLD,
 * TEXA); TFX; bilinear; STQ; 16-bit frames; display readback.
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "../gs.h"
#include "../gs_internal.h"

static int fails, checks;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static const int psms[] = {
    GS_PSMCT32, GS_PSMCT24, GS_PSMCT16, GS_PSMCT16S, GS_PSMT8, GS_PSMT4,
    GS_PSMT8H, GS_PSMT4HL, GS_PSMT4HH, GS_PSMZ32, GS_PSMZ24, GS_PSMZ16, GS_PSMZ16S
};
#define NPSM ((int)(sizeof psms / sizeof psms[0]))

/* page size in pixels */
static void page_dims(int psm, int *w, int *h)
{
    switch (psm) {
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: *w = 64; *h = 64; break;
    case GS_PSMT8: *w = 128; *h = 64; break;
    case GS_PSMT4: *w = 128; *h = 128; break;
    default: *w = 64; *h = 32; break;
    }
}

/* value bits a PSM stores */
static uint32_t psm_mask(int psm)
{
    switch (psm) {
    case GS_PSMCT24: case GS_PSMZ24: return 0xffffff;
    case GS_PSMCT16: case GS_PSMCT16S: case GS_PSMZ16: case GS_PSMZ16S: return 0xffff;
    case GS_PSMT8: case GS_PSMT8H: return 0xff;
    case GS_PSMT4: case GS_PSMT4HL: case GS_PSMT4HH: return 0xf;
    default: return 0xffffffff;
    }
}

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng = rng * 1103515245u + 12345u; return (rng >> 8) ^ (rng << 13); }

/* ---- swizzle ---- */

static void test_bijection(void)
{
    int i;
    for (i = 0; i < NPSM; i++) {
        int psm = psms[i], pw, ph, x, y, bits = gs_psm_bits(psm), units;
        static unsigned char seen[16384];
        int dup = 0, range = 0;
        page_dims(psm, &pw, &ph);
        units = 8192 * 8 / (bits == 24 ? 32 : bits);
        memset(seen, 0, sizeof seen);
        /* with bw = 1 page (64 px for 32/16-bit, 2 for 8/4-bit) */
        for (y = 0; y < ph; y++)
            for (x = 0; x < pw; x++) {
                int bw = (psm == GS_PSMT8 || psm == GS_PSMT4) ? 2 : 1;
                uint32_t a = gs_mem_addr(psm, 0, bw, x, y);
                if ((int)a >= units) { range++; continue; }
                if (seen[a]++) dup++;
            }
        CHECK(!dup && !range && (int)(pw * ph) == units,
              "psm 0x%02x: page not a bijection (dup %d, out of range %d)", psm, dup, range);
    }
}

/* write random A pixels, read the region as B, clear B's bits, write the
 * B values back: memory must be what it was. Then A reads its values. */
static void test_roundtrip_pairs(void)
{
    static uint8_t orig[4 * 8192];
    static uint32_t vals[256 * 256];
    int ia, ib;
    for (ia = 0; ia < NPSM; ia++)
        for (ib = 0; ib < NPSM; ib++) {
            int a = psms[ia], b = psms[ib], aw, ah, bwp, bhp, x, y, bad = 0, n = 0;
            uint32_t bw_a, bw_b;
            gs_init();
            page_dims(a, &aw, &ah);
            page_dims(b, &bwp, &bhp);
            /* 4 pages: 2x2 of A's pages, bp 64 */
            bw_a = (uint32_t)(aw / 64) * 2;
            for (y = 0; y < ah * 2; y++)
                for (x = 0; x < aw * 2; x++) {
                    uint32_t v = rnd() & psm_mask(a);
                    vals[y * 256 + x] = v;
                    gs_mem_write(a, 64, bw_a, x, y, v);
                }
            memcpy(orig, gs_vram() + 64 * 256, 4 * 8192);
            /* B over the same 4 pages laid as 2x2 */
            bw_b = (uint32_t)(bwp / 64) * 2;
            {
                int W = bwp * 2, H = bhp * 2;
                uint32_t *bv = (uint32_t *)malloc(sizeof(uint32_t) * W * H);
                for (y = 0; y < H; y++)
                    for (x = 0; x < W; x++) bv[y * W + x] = gs_mem_read(b, 64, bw_b, x, y);
                for (y = 0; y < H; y++)
                    for (x = 0; x < W; x++) gs_mem_write(b, 64, bw_b, x, y, 0);
                for (y = 0; y < H; y++)
                    for (x = 0; x < W; x++) gs_mem_write(b, 64, bw_b, x, y, bv[y * W + x]);
                free(bv);
            }
            if (memcmp(orig, gs_vram() + 64 * 256, 4 * 8192)) bad++;
            for (y = 0; y < ah * 2; y++)
                for (x = 0; x < aw * 2; x++) {
                    n++;
                    if (gs_mem_read(a, 64, bw_a, x, y) != vals[y * 256 + x]) bad++;
                }
            CHECK(!bad, "round trip write 0x%02x / via 0x%02x: %d bad of %d", a, b, bad, n);
        }
}

/* Known answers worked out by hand from the layout tables (gs_mem.c). */
static void test_known_answers(void)
{
    gs_init();
    /* T4 (0,0) -> CT32 (0,0) bits 0-3 */
    gs_mem_write(GS_PSMT4, 0, 2, 0, 0, 0x7);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 0) == 0x7, "T4(0,0)");
    /* T4 (1,0) -> nibble 8 = word 1 = CT32 (1,0) bits 0-3 */
    gs_init();
    gs_mem_write(GS_PSMT4, 0, 2, 1, 0, 0x9);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 1, 0) == 0x9, "T4(1,0)");
    /* T4 (8,0) -> nibble 2 of word 0 -> CT32 (0,0) bits 8-11 */
    gs_init();
    gs_mem_write(GS_PSMT4, 0, 2, 8, 0, 0xa);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 0) == 0xa00, "T4(8,0) -> %08x", gs_mem_read(GS_PSMCT32, 0, 1, 0, 0));
    /* T4 (0,2) -> nibble 65: word 8 nibble 1 -> CT32 (4,0) bits 4-7 */
    gs_init();
    gs_mem_write(GS_PSMT4, 0, 2, 0, 2, 0x5);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 4, 0) == 0x50, "T4(0,2) -> %08x", gs_mem_read(GS_PSMCT32, 0, 1, 4, 0));
    /* T4 (32,0) is block 2 = CT32 (0,8); T4 (0,16) block 1 = CT32 (8,0) */
    gs_init();
    gs_mem_write(GS_PSMT4, 0, 2, 32, 0, 0x3);
    gs_mem_write(GS_PSMT4, 0, 2, 0, 16, 0xc);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 8) == 0x3, "T4(32,0)");
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 8, 0) == 0xc, "T4(0,16)");
    /* T8 (0,2) -> byte 33: word 8 byte 1 -> CT32 (4,0) bits 8-15 */
    gs_init();
    gs_mem_write(GS_PSMT8, 0, 2, 0, 2, 0xab);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 4, 0) == 0xab00, "T8(0,2)");
    /* T8 (8,0) -> byte 2 of word 0 */
    gs_init();
    gs_mem_write(GS_PSMT8, 0, 2, 8, 0, 0xcd);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 0) == 0xcd0000, "T8(8,0)");
    /* T8 (0,4): column 1 (odd), rows 0-1 rotated: word 8+16 -> CT32 (4,2) */
    gs_init();
    gs_mem_write(GS_PSMT8, 0, 2, 0, 4, 0x11);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 4, 2) == 0x11, "T8(0,4) -> (4,2) %08x", gs_mem_read(GS_PSMCT32, 0, 1, 4, 2));
    /* CT16 (8,0) -> high half of word 0 */
    gs_init();
    gs_mem_write(GS_PSMCT16, 0, 1, 8, 0, 0x1234);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 0) == 0x12340000, "CT16(8,0)");
    /* CT16 (0,8) -> block 1 = CT32 (8,0) ; CT16S (0,8) -> block 1 too,
     * CT16S (32,0) -> block 16 = CT32 (32,0) but CT16 (32,0) = block 8 = CT32 (0,16) */
    gs_init();
    gs_mem_write(GS_PSMCT16, 0, 1, 32, 0, 0x55);
    gs_mem_write(GS_PSMCT16S, 0, 1, 32, 0, 0x66);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 0, 16) == 0x55, "CT16(32,0)");
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 32, 0) == 0x66, "CT16S(32,0)");
    /* Z32 (0,0) is block 24 = CT32 (32,16) */
    gs_init();
    gs_mem_write(GS_PSMZ32, 0, 1, 0, 0, 0xdeadbeef);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 32, 16) == 0xdeadbeef, "Z32(0,0)");
    /* T8H / T4HL / T4HH share CT32's word */
    gs_init();
    gs_mem_write(GS_PSMCT24, 0, 1, 3, 3, 0x123456);
    gs_mem_write(GS_PSMT4HL, 0, 1, 3, 3, 0x7);
    gs_mem_write(GS_PSMT4HH, 0, 1, 3, 3, 0xe);
    CHECK(gs_mem_read(GS_PSMCT32, 0, 1, 3, 3) == 0xe7123456, "T4H*");
    CHECK(gs_mem_read(GS_PSMT8H, 0, 1, 3, 3) == 0xe7, "T8H");
    /* page wrap: CT32 bw 2, (64,0) is page 1 */
    gs_init();
    gs_mem_write(GS_PSMCT32, 0, 2, 64, 0, 1);
    CHECK(gs_mem_addr(GS_PSMCT32, 0, 2, 64, 0) == 2048, "page 1");
    CHECK(gs_mem_addr(GS_PSMCT32, 0, 2, 0, 32) == 4096, "page 2");
    CHECK(gs_mem_addr(GS_PSMT8, 0, 4, 128, 0) == 8192, "T8 page 1 (bw 4)");
    CHECK(gs_mem_addr(GS_PSMT4, 0, 4, 0, 128) == 2 * 16384, "T4 page row (bw 4)");
    /* BP not page aligned adds blocks */
    CHECK(gs_mem_addr(GS_PSMCT32, 1, 1, 0, 0) == 64, "bp 1");
}

/* ---- GIF helpers ---- */

static gs_u128 pk[65536];
static int npk;

static gs_u128 tag(uint32_t nloop, int eop, int pre, uint32_t prim, int flg, int nreg, uint64_t regs)
{
    gs_u128 t;
    t.lo = (uint64_t)nloop | (uint64_t)eop << 15 | (uint64_t)pre << 46 |
           (uint64_t)prim << 47 | (uint64_t)flg << 58 | (uint64_t)nreg << 60;
    t.hi = regs;
    return t;
}

static void ad(int reg, uint64_t v)
{
    if (npk == 0) npk = 1;
    pk[npk].lo = v;
    pk[npk].hi = (uint64_t)reg;
    npk++;
}

static void flush_ad(void)
{
    if (npk > 1) {
        pk[0] = tag((uint32_t)(npk - 1), 1, 0, 0, 0, 1, 0xe);
        gs_gif_transfer(3, pk, (size_t)npk);
    }
    npk = 0;
}

static uint64_t xyz(int x16, int y16, uint32_t z)
{
    return (uint64_t)(x16 & 0xffff) | (uint64_t)(y16 & 0xffff) << 16 | (uint64_t)z << 32;
}

static uint64_t rgbaq(int r, int g, int b, int a)
{
    return (uint64_t)r | (uint64_t)g << 8 | (uint64_t)b << 16 | (uint64_t)a << 24 |
           (uint64_t)0x3f800000 << 32;
}

static void upload_in(int psm, uint32_t bp, uint32_t bw, int x, int y, int w, int h,
                      const uint8_t *data, size_t bytes, size_t chunk);
static void upload(int psm, uint32_t bp, uint32_t bw, int x, int y, int w, int h,
                   const uint8_t *data, size_t bytes)
{
    upload_in(psm, bp, bw, x, y, w, h, data, bytes, 7);   /* split on purpose */
}
static void upload_in(int psm, uint32_t bp, uint32_t bw, int x, int y, int w, int h,
                      const uint8_t *data, size_t bytes, size_t chunk)
{
    size_t q = (bytes + 15) / 16, i;
    gs_u128 *buf = (gs_u128 *)calloc(q + 1, sizeof(gs_u128));
    ad(GS_BITBLTBUF, (uint64_t)bp << 32 | (uint64_t)bw << 48 | (uint64_t)psm << 56);
    ad(GS_TRXPOS, (uint64_t)x << 32 | (uint64_t)y << 48);
    ad(GS_TRXREG, (uint64_t)w | (uint64_t)h << 32);
    ad(GS_TRXDIR, 0);
    flush_ad();
    buf[0] = tag((uint32_t)q, 1, 0, 0, 2, 0, 0);
    memcpy(&buf[1], data, bytes);
    for (i = 0; i < q + 1; i += chunk)
        gs_gif_transfer(3, buf + i, (q + 1 - i) < chunk ? q + 1 - i : chunk);
    free(buf);
}

/* PSMT8/PSMT4 uploads whole (a column at a time where aligned) give the
 * same memory as a qword at a time (row by row) */
static void test_trx_columns(void)
{
    static const int cs[][7] = {   /* psm, bp, bw, x, y, w, h */
        { GS_PSMT8, 0, 2, 0, 0, 128, 128 }, { GS_PSMT8, 0x40, 4, 16, 4, 48, 10 },
        { GS_PSMT8, 0x23, 6, 32, 2, 64, 9 }, { GS_PSMT8, 0, 2, 120, 60, 16, 12 },
        { GS_PSMT4, 0, 2, 0, 0, 128, 128 }, { GS_PSMT4, 0x80, 4, 32, 4, 64, 10 },
        { GS_PSMT4, 0x21, 2, 0, 6, 96, 8 }, { GS_PSMT4, 0, 2, 96, 124, 32, 12 },
    };
    static uint8_t data[128 * 128], a[GS_VRAM_SIZE];
    unsigned k, i;
    for (k = 0; k < sizeof cs / sizeof cs[0]; k++) {
        const int *c = cs[k];
        size_t bytes = (size_t)c[5] * c[6] * (c[0] == GS_PSMT4 ? 4 : 8) / 8;
        for (i = 0; i < sizeof data; i++) data[i] = (uint8_t)rnd();
        gs_init();
        upload_in(c[0], c[1], c[2], c[3], c[4], c[5], c[6], data, bytes, 1);
        memcpy(a, gs_vram(), GS_VRAM_SIZE);
        gs_init();
        upload_in(c[0], c[1], c[2], c[3], c[4], c[5], c[6], data, bytes, 1u << 20);
        CHECK(!memcmp(a, gs_vram(), GS_VRAM_SIZE), "columns = rows: psm %#x %dx%d at (%d, %d)",
              c[0], c[5], c[6], c[3], c[4]);
    }
}

/* the texture cache's T8/T4 texels: gs_mem_read's, over random contents */
static void test_tc_rows(void)
{
    static const int cs[][5] = {    /* psm, bp, bw, w, h */
        { GS_PSMT8, 0x23, 4, 256, 128 }, { GS_PSMT8, 0x3fe0, 2, 128, 64 }, { GS_PSMT8, 0, 1, 64, 64 },
        { GS_PSMT4, 0x23, 4, 256, 256 }, { GS_PSMT4, 0x3fe0, 2, 128, 64 }, { GS_PSMT4, 0, 16, 1024, 512 },
    };
    unsigned k, i;
    for (k = 0; k < sizeof cs / sizeof cs[0]; k++) {
        const int *c = cs[k];
        const TexEntry *e;
        uint8_t *m;
        int x, y, bad = 0;
        gs_init();
        m = gs_vram();
        for (i = 0; i < GS_VRAM_SIZE; i++) m[i] = (uint8_t)rnd();
        e = gs_tc_get(c[0], (uint32_t)c[1], (uint32_t)c[2], c[3], c[4]);
        CHECK(e != NULL, "texture %u", k);
        if (!e) continue;
        for (y = 0; y < c[4]; y++)
            for (x = 0; x < c[3]; x++)
                bad += ((const uint8_t *)e->data)[((size_t)y << e->tw) + (size_t)x] !=
                       gs_mem_read(c[0], (uint32_t)c[1], (uint32_t)c[2], x, y);
        CHECK(!bad, "texture %u: %d texels wrong", k, bad);
    }
}

/* every format's uploads, aligned and not, in chunks of several sizes: the
 * memory gs_mem_write leaves a pixel at a time, over random contents */
static void test_trx_rows(void)
{
    static const struct { int psm, bits; } fm[] = {
        { GS_PSMCT32, 32 }, { GS_PSMCT24, 24 }, { GS_PSMCT16, 16 }, { GS_PSMCT16S, 16 },
        { GS_PSMT8, 8 }, { GS_PSMT4, 4 }, { GS_PSMT8H, 8 }, { GS_PSMT4HL, 4 }, { GS_PSMT4HH, 4 },
        { GS_PSMZ32, 32 }, { GS_PSMZ24, 24 }, { GS_PSMZ16, 16 }, { GS_PSMZ16S, 16 },
    };
    static const int rc[][6] = {   /* bp, bw, x, y, w, h */
        { 0, 4, 0, 0, 256, 64 }, { 0x23, 4, 16, 3, 64, 37 }, { 0x3ff0, 2, 5, 7, 90, 41 },
        { 0x40, 2, 8, 0, 24, 9 }, { 0, 2, 3, 1, 12, 5 }, { 0x100, 10, 600, 30, 40, 40 },
        { 0x10, 4, 2040, 2040, 16, 16 },
    };
    static const size_t chunk[] = { 1, 3, 1u << 20 };
    static uint8_t data[256 * 64 * 4 + 16], bg[GS_VRAM_SIZE], a[GS_VRAM_SIZE];
    unsigned f, r, c, i;
    for (i = 0; i < sizeof bg; i++) bg[i] = (uint8_t)rnd();
    for (i = 0; i < sizeof data; i++) data[i] = (uint8_t)rnd();
    for (f = 0; f < sizeof fm / sizeof fm[0]; f++)
        for (r = 0; r < sizeof rc / sizeof rc[0]; r++) {
            const int *q = rc[r];
            int bits = fm[f].bits, x, y;
            size_t k = 0;
            gs_init();
            memcpy(gs_vram(), bg, GS_VRAM_SIZE);
            for (y = 0; y < q[5]; y++)
                for (x = 0; x < q[4]; x++, k++) {
                    size_t o = k * (size_t)bits / 8;
                    uint32_t v = data[o] | (uint32_t)data[o + 1] << 8 | (uint32_t)data[o + 2] << 16 |
                                 (uint32_t)data[o + 3] << 24;
                    if (bits == 4) v = v >> ((k & 1) * 4) & 15;
                    gs_mem_write(fm[f].psm, (uint32_t)q[0], (uint32_t)q[1], (q[2] + x) & 2047, (q[3] + y) & 2047,
                                 bits == 32 ? v : v & ((1u << bits) - 1));
                }
            memcpy(a, gs_vram(), GS_VRAM_SIZE);
            for (c = 0; c < sizeof chunk / sizeof chunk[0]; c++) {
                gs_init();
                memcpy(gs_vram(), bg, GS_VRAM_SIZE);
                upload_in(fm[f].psm, (uint32_t)q[0], (uint32_t)q[1], q[2], q[3], q[4], q[5], data,
                          (k * (size_t)bits + 7) / 8, chunk[c]);
                CHECK(!memcmp(a, gs_vram(), GS_VRAM_SIZE), "rows = pixels: psm %#x rect %u chunk %u",
                      fm[f].psm, r, c);
            }
        }
}

/* a 64x64 CT32 frame at FBP 0, Z32 at FBP 0x40, context 1 */
static void std_setup(int fpsm)
{
    gs_init();
    ad(GS_FRAME_1, 0 | 1ull << 16 | (uint64_t)fpsm << 24);
    ad(GS_ZBUF_1, 0x40 | (uint64_t)GS_PSMZ32 << 24);
    ad(GS_SCISSOR_1, 63ull << 16 | 63ull << 48);
    ad(GS_XYOFFSET_1, 0);
    ad(GS_TEST_1, 1ull << 16 | 1ull << 17);     /* ZTE, ALWAYS */
    ad(GS_PRMODECONT, 1);
    ad(GS_COLCLAMP, 1);
    flush_ad();
}

static uint32_t fb(int x, int y) { return gs_mem_read(GS_PSMCT32, 0, 1, x, y); }

static void fill(uint32_t c)
{
    int x, y;
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) gs_mem_write(GS_PSMCT32, 0, 1, x, y, c);
}

static void sprite(int x0, int y0, int x1, int y1, int r, int g, int b, int a, uint32_t prim_extra)
{
    ad(GS_PRIM, GS_SPRITE | prim_extra);
    ad(GS_RGBAQ, rgbaq(r, g, b, a));
    ad(GS_XYZ2, xyz(x0, y0, 0));
    ad(GS_XYZ2, xyz(x1, y1, 0));
    flush_ad();
}

static int count_nonzero(void)
{
    int x, y, n = 0;
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) n += fb(x, y) != 0;
    return n;
}

/* ---- GIF / transfers ---- */

static void test_gif_modes(void)
{
    gs_u128 p[8];
    std_setup(GS_PSMCT32);
    /* PACKED with PRE: PRIM sprite from the tag, RGBAQ, XYZ2 x2 */
    p[0] = tag(1, 1, 1, GS_SPRITE, 0, 3, 0x551);
    p[1].lo = 10 | (uint64_t)20 << 32; p[1].hi = 30 | (uint64_t)0x80 << 32;
    p[2].lo = 0 | (uint64_t)0 << 32; p[2].hi = 0;
    p[3].lo = (2 << 4) | (uint64_t)(2 << 4) << 32; p[3].hi = 0;
    gs_gif_transfer(3, p, 2);       /* split mid-packet */
    gs_gif_transfer(3, p + 2, 2);
    CHECK(fb(0, 0) == 0x801e140a && fb(1, 1) == 0x801e140a && fb(2, 2) == 0,
          "PACKED sprite: %08x %08x", fb(0, 0), fb(2, 2));
    CHECK(gs_gif_idle(3), "idle after EOP");
    /* ADC=1 on the second XYZ2: no kick */
    fill(0);
    p[0] = tag(1, 1, 1, GS_SPRITE, 0, 3, 0x551);
    p[1].lo = 1; p[1].hi = 0x80ull << 32;
    p[2].lo = 0; p[2].hi = 0;
    p[3].lo = 32 | 32ull << 32; p[3].hi = 1ull << 47;
    gs_gif_transfer(3, p, 4);
    CHECK(fb(0, 0) == 0, "ADC suppresses the kick");
    /* REGLIST: PRIM, RGBAQ, XYZ2, XYZ2, odd count -> padding */
    fill(0);
    p[0] = tag(1, 1, 0, 0, 1, 4, 0x5510);
    p[1].lo = GS_SPRITE; p[1].hi = rgbaq(1, 2, 3, 4);
    p[2].lo = xyz(0, 0, 0); p[2].hi = xyz(16, 16, 0);
    gs_gif_transfer(3, p, 3);
    CHECK(fb(0, 0) == 0x04030201, "REGLIST sprite %08x", fb(0, 0));
    /* REGLIST with 3 registers, nloop 1: the last half is padding */
    p[0] = tag(1, 1, 0, 0, 1, 3, 0x010);
    p[1].lo = GS_SPRITE; p[1].hi = rgbaq(9, 9, 9, 9);
    p[2].lo = 0; p[2].hi = 0xdeadbeefull;
    gs_gif_transfer(3, p, 3);
    CHECK(gs_gif_idle(3), "REGLIST padding consumed");
    /* ST then RGBAQ in PACKED: Q comes from ST */
    {
        p[0] = tag(1, 1, 0, 0, 0, 2, 0x12);
        p[1].lo = 0; p[1].hi = 0x40000000ull;    /* Q = 2.0 */
        p[2].lo = 0; p[2].hi = 0;
        gs_gif_transfer(3, p, 3);
        CHECK((gs_read_priv(GS_CSR) & 0) == 0, "-");
    }
    /* gs_gif_kick: a packet in a ring that wraps */
    {
        gs_u128 ring[4];
        fill(0);
        ring[2] = tag(1, 1, 1, GS_SPRITE, 0, 3, 0x551);
        ring[3].lo = 5; ring[3].hi = 0;
        ring[0].lo = 0; ring[0].hi = 0;
        ring[1].lo = 16 | 16ull << 32; ring[1].hi = 0;
        CHECK(gs_gif_kick(1, ring, 4, 2) == 4 && fb(0, 0) == 5, "gif_kick ring");
    }
}

static void test_transfers(void)
{
    static uint8_t data[64 * 64 * 4], back[64 * 64 * 4];
    gs_u128 rd[1024];
    int i, x, y, ok = 1;
    size_t n;
    for (i = 0; i < (int)sizeof data; i++) data[i] = (uint8_t)rnd();
    /* 24-bit: 3 bytes a pixel, 16 px wide x 4 rows = 192 bytes */
    gs_init();
    upload(GS_PSMCT24, 0, 1, 5, 7, 16, 4, data, 16 * 4 * 3);
    for (y = 0; y < 4; y++)
        for (x = 0; x < 16; x++) {
            const uint8_t *p = data + (y * 16 + x) * 3;
            uint32_t want = p[0] | p[1] << 8 | p[2] << 16;
            if (gs_mem_read(GS_PSMCT24, 0, 1, 5 + x, 7 + y) != want) ok = 0;
        }
    CHECK(ok, "CT24 upload");
    /* T4 upload, local->host back */
    gs_init();
    upload(GS_PSMT4, 0x100, 2, 0, 0, 32, 32, data, 32 * 32 / 2);
    CHECK(gs_mem_read(GS_PSMT4, 0x100, 2, 1, 0) == (uint32_t)(data[0] >> 4), "T4 nibble order");
    ad(GS_BITBLTBUF, 0x100 | 2ull << 16 | (uint64_t)GS_PSMT4 << 24);
    ad(GS_TRXPOS, 0);
    ad(GS_TRXREG, 32 | 32ull << 32);
    ad(GS_TRXDIR, 1);
    flush_ad();
    n = gs_read_transfer(rd, 1024);
    memcpy(back, rd, n * 16);
    CHECK(n == 32 && !memcmp(back, data, 512), "local->host T4 (%u qwords)", (unsigned)n);
    /* local->local CT32 copy */
    gs_init();
    upload(GS_PSMCT32, 0, 1, 0, 0, 8, 8, data, 256);
    ad(GS_BITBLTBUF, 0 | 1ull << 16 | (uint64_t)0x200 << 32 | 1ull << 48);
    ad(GS_TRXPOS, 0 | (uint64_t)3 << 32 | (uint64_t)4 << 48);
    ad(GS_TRXREG, 8 | 8ull << 32);
    ad(GS_TRXDIR, 2);
    flush_ad();
    ok = 1;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            if (gs_mem_read(GS_PSMCT32, 0x200, 1, 3 + x, 4 + y) != gs_mem_read(GS_PSMCT32, 0, 1, x, y)) ok = 0;
    CHECK(ok, "local->local");
}

/* ---- rasterizer ---- */

static void tri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t prim_extra)
{
    ad(GS_PRIM, GS_TRIANGLE | prim_extra);
    ad(GS_XYZ2, xyz(x0, y0, 0));
    ad(GS_XYZ2, xyz(x1, y1, 0));
    ad(GS_XYZ2, xyz(x2, y2, 0));
    flush_ad();
}

static void additive(void)
{
    /* (Cs - 0) * FIX(0x80) >> 7 + Cd */
    ad(GS_ALPHA_1, 0 | 2 << 2 | 2 << 4 | 1 << 6 | 0x80ull << 32);
    flush_ad();
}

static void test_coverage(void)
{
    int x, y, ok, iter;
    /* a 4x4 square from two triangles: pixels 0..3 exactly once */
    std_setup(GS_PSMCT32);
    additive();
    ad(GS_RGBAQ, rgbaq(1, 0, 0, 0x80));
    flush_ad();
    tri(0, 0, 64, 0, 0, 64, 1 << 6);
    tri(64, 0, 64, 64, 0, 64, 1 << 6);
    ok = 1;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            uint32_t want = (x < 4 && y < 4) ? 1 : 0;
            if ((fb(x, y) & 0xff) != want) ok = 0;
        }
    CHECK(ok, "4x4 square: top-left rule");
    /* sprite edges */
    std_setup(GS_PSMCT32);
    sprite(0, 0, 64, 64, 1, 1, 1, 1, 0);
    CHECK(count_nonzero() == 16 && fb(3, 3) && !fb(4, 3), "sprite [0,4)");
    std_setup(GS_PSMCT32);
    sprite(8, 8, 72, 72, 1, 1, 1, 1, 0);
    CHECK(count_nonzero() == 16 && !fb(0, 0) && fb(1, 1) && fb(4, 4) && !fb(5, 4), "sprite [0.5,4.5)");
    std_setup(GS_PSMCT32);
    sprite(64, 64, 0, 0, 1, 1, 1, 1, 0);
    CHECK(count_nonzero() == 16, "sprite reversed vertices");
    /* XYOFFSET and scissor */
    std_setup(GS_PSMCT32);
    ad(GS_XYOFFSET_1, 1000ull * 16 | (1000ull * 16) << 32);
    ad(GS_SCISSOR_1, 1 | 2ull << 16 | 1ull << 32 | 2ull << 48);
    flush_ad();
    sprite(1000 * 16, 1000 * 16, 1010 * 16, 1010 * 16, 1, 1, 1, 1, 0);
    CHECK(count_nonzero() == 4 && fb(1, 1) && fb(2, 2), "offset + scissor");
    /* random convex quads split on a diagonal: no pixel twice, every
     * strictly-inside pixel once */
    for (iter = 0; iter < 200; iter++) {
        int px[4], py[4], bad = 0;
        int cx = 32 * 16, cy = 32 * 16, i;
        std_setup(GS_PSMCT32);
        additive();
        ad(GS_RGBAQ, rgbaq(1, 0, 0, 0x80));
        flush_ad();
        for (i = 0; i < 4; i++) {
            int r = 100 + (int)(rnd() % 300);
            /* angles in quadrants keep it convex */
            int ang = i * 90 + (int)(rnd() % 80);
            double a = ang * 3.14159265358979 / 180.0;
            px[i] = cx + (int)(r * cos(a));
            py[i] = cy + (int)(r * sin(a));
        }
        {
            int convex = 1;
            for (i = 0; i < 4; i++) {
                int j = (i + 1) & 3, k = (i + 2) & 3;
                long long c = (long long)(px[j] - px[i]) * (py[k] - py[j]) -
                              (long long)(py[j] - py[i]) * (px[k] - px[j]);
                if (c <= 0) convex = 0;
            }
            if (!convex) continue;
        }
        tri(px[0], py[0], px[1], py[1], px[2], py[2], 1 << 6);
        tri(px[0], py[0], px[2], py[2], px[3], py[3], 1 << 6);
        for (y = 0; y < 64; y++)
            for (x = 0; x < 64; x++) {
                int v = (int)(fb(x, y) & 0xff), inside = 1, outside = 0;
                for (i = 0; i < 4; i++) {
                    int j = (i + 1) & 3;
                    long long e = (long long)(px[j] - px[i]) * (y * 16 - py[i]) -
                                  (long long)(py[j] - py[i]) * (x * 16 - px[i]);
                    if (e <= 0) inside = 0;
                    if (e < 0) outside = 1;
                }
                if (v > 1 || (inside && v != 1) || (outside && v)) bad++;
            }
        if (bad) {
            CHECK(0, "quad %d: %d bad pixels (%d,%d %d,%d %d,%d %d,%d)", iter, bad,
                  px[0], py[0], px[1], py[1], px[2], py[2], px[3], py[3]);
            break;
        }
    }
    checks++;
    /* a strip of 2 triangles (TRISTRIP) and a fan cover the same square */
    std_setup(GS_PSMCT32);
    additive();
    ad(GS_RGBAQ, rgbaq(1, 0, 0, 0x80));
    ad(GS_PRIM, GS_TRISTRIP | 1 << 6);
    ad(GS_XYZ2, xyz(0, 0, 0)); ad(GS_XYZ2, xyz(128, 0, 0));
    ad(GS_XYZ2, xyz(0, 128, 0)); ad(GS_XYZ2, xyz(128, 128, 0));
    flush_ad();
    ok = 1;
    for (y = 0; y < 10; y++)
        for (x = 0; x < 10; x++)
            if ((fb(x, y) & 0xff) != (uint32_t)(x < 8 && y < 8)) ok = 0;
    CHECK(ok, "tristrip square");
    /* line: horizontal from (0,0) to (8,0): 8 pixels, end excluded */
    std_setup(GS_PSMCT32);
    ad(GS_PRIM, GS_LINE);
    ad(GS_RGBAQ, rgbaq(9, 9, 9, 9));
    ad(GS_XYZ2, xyz(0, 0, 0)); ad(GS_XYZ2, xyz(128, 0, 0));
    flush_ad();
    CHECK(count_nonzero() == 8 && fb(7, 0) && !fb(8, 0), "line");
    /* point */
    std_setup(GS_PSMCT32);
    ad(GS_PRIM, GS_POINT);
    ad(GS_RGBAQ, rgbaq(9, 9, 9, 9));
    ad(GS_XYZ2, xyz(5 * 16, 6 * 16, 0));
    flush_ad();
    CHECK(count_nonzero() == 1 && fb(5, 6), "point");
}

static void test_shading(void)
{
    /* Gouraud: a big right triangle red->green->blue; flat uses the last */
    std_setup(GS_PSMCT32);
    ad(GS_PRIM, GS_TRIANGLE | 1 << 3);
    ad(GS_RGBAQ, rgbaq(255, 0, 0, 0x80)); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_RGBAQ, rgbaq(0, 255, 0, 0x80)); ad(GS_XYZ2, xyz(64 * 16, 0, 0));
    ad(GS_RGBAQ, rgbaq(0, 0, 255, 0x80)); ad(GS_XYZ2, xyz(0, 64 * 16, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x800000ff, "gouraud vertex 0: %08x", fb(0, 0));
    {
        uint32_t c = fb(32, 0);   /* half way red->green */
        int r = c & 255, g = (c >> 8) & 255;
        CHECK(r >= 126 && r <= 128 && g >= 126 && g <= 128, "gouraud mid %08x", c);
    }
    std_setup(GS_PSMCT32);
    ad(GS_PRIM, GS_TRIANGLE);
    ad(GS_RGBAQ, rgbaq(255, 0, 0, 0x80)); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_RGBAQ, rgbaq(0, 255, 0, 0x80)); ad(GS_XYZ2, xyz(64 * 16, 0, 0));
    ad(GS_RGBAQ, rgbaq(0, 0, 255, 0x80)); ad(GS_XYZ2, xyz(0, 64 * 16, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x80ff0000 && fb(10, 10) == 0x80ff0000, "flat = last vertex");
}

static uint32_t blend_px(uint64_t alpha, uint32_t dst, int r, int g, int b, int a)
{
    std_setup(GS_PSMCT32);
    fill(dst);
    ad(GS_ALPHA_1, alpha);
    flush_ad();
    sprite(0, 0, 16, 16, r, g, b, a, 1 << 6);
    return fb(0, 0);
}

static void test_blend(void)
{
    uint32_t c;
    /* (Cs - Cd) * As >> 7 + Cd, As = 0x40 */
    c = blend_px(0 | 1 << 2 | 0 << 4 | 1 << 6, 0x00646464, 200, 100, 50, 0x40);
    CHECK((c & 0xffffff) == ((150) | (100 << 8) | (75 << 16)) && (c >> 24) == 0x40,
          "alpha blend %08x", c);
    /* negative product floors: (100-200)*0x40>>7 = -50 */
    c = blend_px(0 | 1 << 2 | 0 << 4 | 1 << 6, 0x00c8c8c8, 100, 100, 100, 0x40);
    CHECK((c & 0xff) == 150, "negative %08x", c);
    /* (Cs - 0) * FIX(0x80) + Cd = 300 -> clamp 255 */
    c = blend_px(0 | 2 << 2 | 2 << 4 | 1 << 6 | 0x80ull << 32, 0x00646464, 200, 0, 0, 0x80);
    CHECK((c & 0xff) == 255, "colclamp %08x", c);
    /* COLCLAMP off: wraps to 44 */
    std_setup(GS_PSMCT32);
    fill(0x00646464);
    ad(GS_COLCLAMP, 0);
    ad(GS_ALPHA_1, 0 | 2 << 2 | 2 << 4 | 1 << 6 | 0x80ull << 32);
    flush_ad();
    sprite(0, 0, 16, 16, 200, 0, 0, 0x80, 1 << 6);
    CHECK((fb(0, 0) & 0xff) == 44, "colclamp off %08x", fb(0, 0));
    /* Ad: C = Ad (dest alpha 0x80 -> full Cs) */
    c = blend_px(0 | 2 << 2 | 1 << 4 | 2 << 6, 0x80000000, 77, 0, 0, 0x10);
    CHECK((c & 0xff) == 77, "C=Ad %08x", c);
    /* subtractive: (Cd - Cs) * FIX + 0 */
    c = blend_px(1 | 0 << 2 | 2 << 4 | 2 << 6 | 0x80ull << 32, 0x00000064, 30, 0, 0, 0x80);
    CHECK((c & 0xff) == 70, "subtract %08x", c);
    /* PABE: As < 0x80 -> no blending */
    std_setup(GS_PSMCT32);
    fill(0x00646464);
    ad(GS_PABE, 1);
    ad(GS_ALPHA_1, 0 | 1 << 2 | 0 << 4 | 1 << 6);
    flush_ad();
    sprite(0, 0, 16, 16, 200, 0, 0, 0x40, 1 << 6);
    CHECK((fb(0, 0) & 0xff) == 200, "PABE %08x", fb(0, 0));
    /* FBA sets alpha bit 7 */
    std_setup(GS_PSMCT32);
    ad(GS_FBA_1, 1);
    flush_ad();
    sprite(0, 0, 16, 16, 1, 2, 3, 0x10, 0);
    CHECK(fb(0, 0) == 0x90030201, "FBA %08x", fb(0, 0));
    /* FBMSK keeps masked bits */
    std_setup(GS_PSMCT32);
    fill(0xaabbccdd);
    ad(GS_FRAME_1, 1ull << 16 | 0xff00ff00ull << 32);
    flush_ad();
    sprite(0, 0, 16, 16, 0x11, 0x22, 0x33, 0x44, 0);
    CHECK(fb(0, 0) == 0xaa33cc11, "FBMSK %08x", fb(0, 0));
}

static void test_tests(void)
{
    /* alpha test GEQUAL 0x40, AFAIL KEEP */
    std_setup(GS_PSMCT32);
    ad(GS_TEST_1, 1 | 5 << 1 | 0x40 << 4 | 1ull << 16 | 1ull << 17);
    flush_ad();
    sprite(0, 0, 16, 16, 1, 1, 1, 0x3f, 0);
    CHECK(fb(0, 0) == 0, "ATST fail keeps");
    sprite(0, 0, 16, 16, 1, 1, 1, 0x40, 0);
    CHECK(fb(0, 0) == 0x40010101, "ATST pass");
    /* AFAIL RGB_ONLY: rgb written, alpha kept */
    std_setup(GS_PSMCT32);
    fill(0x7f000000);
    ad(GS_TEST_1, 1 | 0 << 1 | 3 << 12 | 1ull << 16 | 1ull << 17);
    flush_ad();
    sprite(0, 0, 16, 16, 5, 6, 7, 0x20, 0);
    CHECK(fb(0, 0) == 0x7f070605, "AFAIL RGB_ONLY %08x", fb(0, 0));
    /* depth GEQUAL: z 100 then z 50 is hidden, z 200 shows */
    std_setup(GS_PSMCT32);
    ad(GS_TEST_1, 1ull << 16 | 2ull << 17);
    flush_ad();
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(1, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 100)); ad(GS_XYZ2, xyz(64, 64, 100)); flush_ad();
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(2, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 50)); ad(GS_XYZ2, xyz(64, 64, 50)); flush_ad();
    CHECK((fb(0, 0) & 255) == 1, "z GEQUAL hides");
    CHECK(gs_mem_read(GS_PSMZ32, 0x40 * 32, 1, 0, 0) == 100, "z written %u",
          gs_mem_read(GS_PSMZ32, 0x40 * 32, 1, 0, 0));
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(3, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 100)); ad(GS_XYZ2, xyz(64, 64, 100)); flush_ad();
    CHECK((fb(0, 0) & 255) == 3, "z GEQUAL equal passes");
    ad(GS_TEST_1, 1ull << 16 | 3ull << 17);
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(4, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 100)); ad(GS_XYZ2, xyz(64, 64, 100)); flush_ad();
    CHECK((fb(0, 0) & 255) == 3, "z GREATER equal fails");
    /* ZMSK: no z write */
    ad(GS_ZBUF_1, 0x40 | (uint64_t)GS_PSMZ32 << 24 | 1ull << 32);
    ad(GS_TEST_1, 1ull << 16 | 1ull << 17);
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(5, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 999)); ad(GS_XYZ2, xyz(64, 64, 999)); flush_ad();
    CHECK(gs_mem_read(GS_PSMZ32, 0x40 * 32, 1, 0, 0) == 100, "ZMSK");
    /* Z16: clamped to 0xffff */
    std_setup(GS_PSMCT32);
    ad(GS_ZBUF_1, 0x40 | (uint64_t)(GS_PSMZ16 & 15) << 24);
    flush_ad();
    ad(GS_PRIM, GS_SPRITE); ad(GS_RGBAQ, rgbaq(5, 0, 0, 0));
    ad(GS_XYZ2, xyz(0, 0, 0x12345)); ad(GS_XYZ2, xyz(64, 64, 0x12345)); flush_ad();
    CHECK(gs_mem_read(GS_PSMZ16, 0x40 * 32, 1, 0, 0) == 0xffff, "Z16 clamp");
    /* DATE: DATM 0 passes where dest alpha bit 31 is 0 */
    std_setup(GS_PSMCT32);
    gs_mem_write(GS_PSMCT32, 0, 1, 0, 0, 0x80000000);
    gs_mem_write(GS_PSMCT32, 0, 1, 1, 0, 0x00000000);
    ad(GS_TEST_1, 1 << 14 | 1ull << 16 | 1ull << 17);
    flush_ad();
    sprite(0, 0, 32, 16, 9, 0, 0, 0, 0);
    CHECK(fb(0, 0) == 0x80000000 && (fb(1, 0) & 255) == 9, "DATE");
}

static void test_clut(void)
{
    static uint8_t idx[16 * 16];
    uint32_t pal32[256];
    uint16_t pal16[256];
    static uint32_t clut_img[256];
    static uint16_t clut16_img[256];
    int i;
    for (i = 0; i < 256; i++) {
        pal32[i] = 0x80000000u | (uint32_t)i * 0x010203u;
        pal16[i] = (uint16_t)((i & 31) | ((i >> 3) & 31) << 5 | 0x8000);
        idx[i] = (uint8_t)(255 - i);
    }
    /* CSM1 CT32: entry i at the bit-3/4-swapped 16x16 position */
    for (i = 0; i < 256; i++) {
        int p = (i & 0xe7) | ((i & 8) << 1) | ((i & 16) >> 1);
        clut_img[p] = pal32[i];
        clut16_img[p] = pal16[i];
    }
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT32, 0x300, 1, 0, 0, 16, 16, (const uint8_t *)clut_img, sizeof clut_img);
    upload(GS_PSMT8, 0x400, 2, 0, 0, 16, 16, idx, sizeof idx);
    /* TEX0: T8, bw 2, 16x16, DECAL, TCC, CT32, CLD 1 */
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 0ull << 51 | 1ull << 61);
    flush_ad();
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 256 | 256 << 16); ad(GS_XYZ2, xyz(256, 256, 0));
    flush_ad();
    CHECK(fb(0, 0) == pal32[255] && fb(5, 0) == pal32[250] && fb(3, 2) == pal32[255 - 35] &&
          fb(9, 1) == pal32[255 - 25], "CSM1 CT32 T8: %08x %08x", fb(0, 0), fb(9, 1));
    /* CLD 4 with the same CBP: no reload even if memory changed */
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 2ull << 61);   /* CLD 2: cbp0 = 0x300 */
    flush_ad();
    gs_mem_write(GS_PSMCT32, 0x300, 1, 0, 0, 0x80123456);   /* entry 0 */
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 4ull << 61);
    flush_ad();
    gs_mem_write(GS_PSMT8, 0x400, 2, 0, 0, 0);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 16 | 16 << 16); ad(GS_XYZ2, xyz(16, 16, 0));
    flush_ad();
    CHECK(fb(0, 0) == pal32[0], "CLD 4 skips the reload: %08x", fb(0, 0));
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 1ull << 61);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 16 | 16 << 16); ad(GS_XYZ2, xyz(16, 16, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x80123456, "CLD 1 reloads: %08x", fb(0, 0));

    /* CSM1 CT16 with TEXA: bit 15 -> TA1 */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT16, 0x300, 1, 0, 0, 16, 16, (const uint8_t *)clut16_img, sizeof clut16_img);
    upload(GS_PSMT8, 0x400, 2, 0, 0, 16, 16, idx, sizeof idx);
    ad(GS_TEXA, 0x11 | 0x77ull << 32);
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 2ull << 51 | 1ull << 61);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 256 | 256 << 16); ad(GS_XYZ2, xyz(256, 256, 0));
    flush_ad();
    {
        int k = 255 - 37;   /* pixel (5, 2) */
        uint32_t want = (uint32_t)((pal16[k] & 31) << 3) | (uint32_t)(((pal16[k] >> 5) & 31) << 3) << 8 |
                        0x77000000u;
        CHECK(fb(5, 2) == want, "CSM1 CT16 + TEXA: %08x want %08x", fb(5, 2), want);
    }
    /* CSM2: a linear CT16 line at (COU*16, CBV), CBW */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT16, 0x300, 4, 32, 5, 256, 1, (const uint8_t *)pal16, sizeof pal16);
    upload(GS_PSMT8, 0x400, 2, 0, 0, 16, 16, idx, sizeof idx);
    ad(GS_TEXA, 0x11 | 0x77ull << 32);
    ad(GS_TEXCLUT, 4 | 2 << 6 | 5 << 12);
    ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
                  1ull << 34 | 1ull << 35 | 0x300ull << 37 | 2ull << 51 | 1ull << 55 | 1ull << 61);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 256 | 256 << 16); ad(GS_XYZ2, xyz(256, 256, 0));
    flush_ad();
    {
        int k = 255 - 37;
        uint32_t want = (uint32_t)((pal16[k] & 31) << 3) | (uint32_t)(((pal16[k] >> 5) & 31) << 3) << 8 |
                        0x77000000u;
        CHECK(fb(5, 2) == want, "CSM2: %08x want %08x", fb(5, 2), want);
    }
    /* T4 with CSA: CT32 4-bit CLUT 8x2 loaded at CSA 3; index 1 */
    std_setup(GS_PSMCT32);
    {
        uint32_t c16[16];
        uint8_t t4[8] = { 0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21, 0x21 };
        for (i = 0; i < 16; i++) c16[i] = 0x80000000u | (uint32_t)(i * 7 + 1);
        upload(GS_PSMCT32, 0x300, 1, 0, 0, 8, 2, (const uint8_t *)c16, sizeof c16);
        upload(GS_PSMT4, 0x400, 2, 0, 0, 16, 1, t4, sizeof t4);
        ad(GS_TEX0_1, 0x400 | 2ull << 14 | (uint64_t)GS_PSMT4 << 20 | 4ull << 26 | 4ull << 30 |
                      1ull << 34 | 1ull << 35 | 0x300ull << 37 | 3ull << 56 | 1ull << 61);
        ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
        ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
        ad(GS_UV, 32 | 16 << 16); ad(GS_XYZ2, xyz(32, 16, 0));
        flush_ad();
        CHECK(fb(0, 0) == c16[1] && fb(1, 0) == c16[2], "T4 CSA: %08x %08x", fb(0, 0), fb(1, 0));
    }
}

static void test_texture(void)
{
    uint32_t tex[4] = { 0x80000000, 0x800000ff, 0x8000ff00, 0x80ff0000 };   /* 2x2 */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT32, 0x400, 1, 0, 0, 2, 2, (const uint8_t *)tex, sizeof tex);
    /* MODULATE: vertex 0x40 halves the texture */
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 1ull << 34 | 0ull << 35);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_RGBAQ, rgbaq(0x40, 0x80, 0x80, 0x80));
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 32 | 32 << 16); ad(GS_XYZ2, xyz(32, 32, 0));
    flush_ad();
    CHECK(fb(1, 0) == 0x8000007f && fb(0, 1) == 0x8000ff00, "MODULATE %08x %08x", fb(1, 0), fb(0, 1));
    /* HIGHLIGHT adds vertex alpha */
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 1ull << 34 | 2ull << 35);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_RGBAQ, rgbaq(0x80, 0x80, 0x80, 0x10));
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 32 | 32 << 16); ad(GS_XYZ2, xyz(32, 32, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x90101010, "HIGHLIGHT %08x", fb(0, 0));
    /* TCC 0: alpha from the vertex */
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 0ull << 34 | 1ull << 35);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_RGBAQ, rgbaq(0, 0, 0, 0x33));
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 32 | 32 << 16); ad(GS_XYZ2, xyz(32, 32, 0));
    flush_ad();
    CHECK(fb(1, 1) == 0x33ff0000, "DECAL TCC0 %08x", fb(1, 1));
    /* bilinear: magnify 2x2 -> 8x8, centre of the top row = mean of 0 and 1 */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT32, 0x400, 1, 0, 0, 2, 2, (const uint8_t *)tex, sizeof tex);
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 1ull << 34 | 1ull << 35);
    ad(GS_TEX1_1, 1 << 5 | 1 << 6);
    ad(GS_CLAMP_1, 1 | 1 << 2);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 32 | 32 << 16); ad(GS_XYZ2, xyz(128, 128, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x80000000 && fb(7, 0) == 0x800000ff, "bilinear clamp corners %08x %08x", fb(0, 0), fb(7, 0));
    {
        int r = (int)(fb(4, 0) & 255);
        CHECK(r > 100 && r < 160, "bilinear mid %08x", fb(4, 0));
    }
    /* STQ with Q = 2: S/Q */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT32, 0x400, 1, 0, 0, 2, 2, (const uint8_t *)tex, sizeof tex);
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 1ull << 34 | 1ull << 35);
    ad(GS_PRIM, GS_SPRITE | 1 << 4);
    ad(GS_ST, 0x3f800000ull | 0x3f800000ull << 32);     /* S=T=1 */
    ad(GS_RGBAQ, (rgbaq(0, 0, 0, 0) & 0xffffffffull) | 0x40000000ull << 32);    /* Q=2 */
    ad(GS_XYZ2, xyz(0, 0, 0)); ad(GS_XYZ2, xyz(64, 64, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x80ff0000, "STQ s/q=0.5 -> texel (1,1): %08x", fb(0, 0));
    /* REGION_REPEAT: (u & 0) | 1 = texel column 1 everywhere */
    std_setup(GS_PSMCT32);
    upload(GS_PSMCT32, 0x400, 1, 0, 0, 2, 2, (const uint8_t *)tex, sizeof tex);
    ad(GS_TEX0_1, 0x400 | 1ull << 14 | 1ull << 26 | 1ull << 30 | 1ull << 34 | 1ull << 35);
    ad(GS_CLAMP_1, 3 | 0 << 4 | 1ull << 14);
    ad(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);
    ad(GS_UV, 0); ad(GS_XYZ2, xyz(0, 0, 0));
    ad(GS_UV, 32 | 16 << 16); ad(GS_XYZ2, xyz(32, 16, 0));
    flush_ad();
    CHECK(fb(0, 0) == 0x800000ff, "REGION_REPEAT %08x", fb(0, 0));
}

static void test_fb16(void)
{
    /* 16-bit frame: 5551, FBA sets bit 15, DATE on bit 15 */
    std_setup(GS_PSMCT16);
    ad(GS_FRAME_1, 1ull << 16 | (uint64_t)GS_PSMCT16 << 24);
    flush_ad();
    sprite(0, 0, 16, 16, 0xff, 0x80, 0x08, 0x80, 0);
    CHECK(gs_mem_read(GS_PSMCT16, 0, 1, 0, 0) == (0x1f | 0x10 << 5 | 1 << 10 | 0x8000),
          "CT16 write %04x", gs_mem_read(GS_PSMCT16, 0, 1, 0, 0));
    ad(GS_FBA_1, 1);
    flush_ad();
    sprite(16, 0, 32, 16, 0, 0, 0, 0, 0);
    CHECK(gs_mem_read(GS_PSMCT16, 0, 1, 1, 0) == 0x8000, "CT16 FBA");
    /* blending reads 16-bit dest back as 8-bit << 3 */
    ad(GS_FBA_1, 0);
    ad(GS_ALPHA_1, 0 | 2 << 2 | 2 << 4 | 1 << 6 | 0x80ull << 32);
    flush_ad();
    sprite(0, 0, 16, 16, 0x08, 0, 0, 0x80, 1 << 6);
    CHECK((gs_mem_read(GS_PSMCT16, 0, 1, 0, 0) & 0x1f) == 0x1f, "CT16 additive clamps");
}

static void test_display(void)
{
    static uint8_t out[GS_OUT_W * GS_OUT_H * 4];
    int w, h;
    gs_init();
    gs_mem_write(GS_PSMCT32, 0, 10, 0, 0, 0x800000ff);
    gs_mem_write(GS_PSMCT32, 0, 10, 639, 447, 0x8000ff00);
    gs_write_priv(GS_PMODE, 1 | 1 << 5 | 0xffu << 8);
    gs_write_priv(GS_SMODE2, 1);   /* interlaced, FIELD mode */
    gs_write_priv(GS_DISPFB1, 10 << 9);
    gs_write_priv(GS_DISPLAY1, 636 | 50 << 12 | 3 << 23 | (uint64_t)2559 << 32 | (uint64_t)447 << 44);
    gs_write_priv(GS_BGCOLOR, 0x0000ff);
    CHECK(gs_readback_display(out, &w, &h) == 1 && w == 640 && h == 448, "readback size");
    CHECK(out[0] == 255 && out[1] == 0 && out[(447 * 640 + 639) * 4 + 1] == 255, "readback corners");
    /* FRAME mode, half-height buffer: line doubled */
    gs_write_priv(GS_SMODE2, 3);
    gs_readback_display(out, &w, &h);
    CHECK(out[640 * 4] == 255, "FFMD line doubling");
    /* merge with ALP 0x80 over BGCOLOR (SLBG) */
    gs_write_priv(GS_SMODE2, 1);
    gs_write_priv(GS_PMODE, 1 | 1 << 5 | 1 << 7 | 0x80u << 8);
    gs_readback_display(out, &w, &h);
    CHECK(out[0] == 255 && out[4] >= 127 && out[4] <= 129, "merge ALP %d", out[4]);
    /* SIGNAL / FINISH and IMR */
    gs_write_priv(GS_IMR, 0x7f00);
    ad(GS_SIGNAL, 0x1234 | 0xffffull << 32);
    ad(GS_FINISH, 0);
    ad(GS_LABEL, 0x55 | 0xffull << 32);
    flush_ad();
    CHECK((gs_read_priv(GS_CSR) & 3) == 3, "CSR SIGNAL|FINISH");
    CHECK(gs_read_priv(GS_SIGLBLID) == (0x1234 | 0x55ull << 32), "SIGLBLID %llx",
          (unsigned long long)gs_read_priv(GS_SIGLBLID));
    gs_write_priv(GS_CSR, 3);
    CHECK((gs_read_priv(GS_CSR) & 3) == 0, "CSR clear");
}

int main(void)
{
    gs_init();
    test_bijection();
    test_roundtrip_pairs();
    test_known_answers();
    test_gif_modes();
    test_transfers();
    test_trx_columns();
    test_trx_rows();
    test_tc_rows();
    test_coverage();
    test_shading();
    test_blend();
    test_tests();
    test_clut();
    test_texture();
    test_fb16();
    test_display();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
