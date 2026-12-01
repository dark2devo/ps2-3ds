/* gs_hw_tests.c -- the hardware front end (gs_hw.c) against a mock back
 * end: state mapping, vertices, the texture cache, readback detection and
 * the display circuits. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gs.h"
#include "../gs_hw.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static int ntarget, ndepth, ndraw, nvert, ntex, nfree, ndown, nup, npresent;
static GSHwState last;
static GSHwVertex lastv[6];
static GSHwCircuit lastc[2];
static int lastn;
static uint32_t lasttex[16];
static int tid = 100;

static void *m_target(uint32_t fbp, uint32_t fbw, int psm) { (void)fbp; (void)fbw; (void)psm; ntarget++; return (void *)(size_t)(++tid); }
static void *m_depth(uint32_t zbp, uint32_t fbw, int psm) { (void)zbp; (void)fbw; (void)psm; ndepth++; return (void *)(size_t)(++tid); }
static void m_draw(const GSHwState *s, const GSHwVertex *v, int n)
{
    last = *s; ndraw++; nvert += n;
    memcpy(lastv, v, sizeof(GSHwVertex) * (size_t)(n > 6 ? 6 : n));
}
static void *m_tex(const uint32_t *rgba, int w, int h)
{
    memcpy(lasttex, rgba, sizeof lasttex); (void)w; (void)h; ntex++;
    return (void *)(size_t)(++tid);
}
static void m_free(void *t) { (void)t; nfree++; }
static int m_down(void *t, int x, int y, int w, int h, uint32_t *rgba)
{
    int i;
    (void)t; (void)x; (void)y;
    for (i = 0; i < w * h; i++) rgba[i] = 0xff112233u;   /* doubled alpha 0xff */
    ndown++;
    return 1;
}
static void m_up(void *t, int x, int y, int w, int h, const uint32_t *rgba) { (void)t; (void)x; (void)y; (void)w; (void)h; (void)rgba; nup++; }
static void m_present(const GSHwCircuit *c, int n, uint32_t bg) { memcpy(lastc, c, sizeof(GSHwCircuit) * (size_t)n); lastn = n; (void)bg; npresent++; }

static const GSHwBackend mock = { m_target, m_depth, m_draw, m_tex, m_free, m_down, m_up, m_present };

static void reg(int a, uint64_t v) { gs_write_reg(a, v); }

static void base_state(void)
{
    reg(GS_PRMODECONT, 1);
    reg(GS_FRAME_1, 0 | (10ull << 16));                 /* FBP 0, 640 wide, CT32 */
    reg(GS_ZBUF_1, 0x118 | (0xaull << 24));             /* Z16S */
    reg(GS_XYOFFSET_1, (1728ull << 4) | ((1824ull << 4) << 32));
    reg(GS_SCISSOR_1, 639ull << 16 | 447ull << 48);
    reg(GS_TEST_1, 1 | 5u << 1 | 2u << 4 | 1u << 16 | 2u << 17);   /* ATST GEQUAL 2, ZTST GEQUAL */
}

static void vtx(int x, int y, uint32_t z) { reg(GS_XYZ2, (uint64_t)((x + 1728) * 16) | (uint64_t)((y + 1824) * 16) << 16 | (uint64_t)z << 32); }
static void tri3(void) { vtx(30, 30, 1); vtx(40, 30, 1); vtx(30, 40, 1); }

int main(void)
{
    gs_init();
    gs_hw_set_backend(&mock);
    base_state();

    /* a Gouraud triangle with alpha blending (Cs-Cd)*As+Cd */
    reg(GS_ALPHA_1, 0x44);                              /* A=Cs B=Cd C=As D=Cd */
    reg(GS_PRIM, GS_TRIANGLE | 1 << 3 | 1 << 6);
    reg(GS_RGBAQ, 0x80ff0000ull | 0x3f800000ull << 32);
    vtx(10, 10, 100); vtx(20, 10, 200); vtx(10, 20, 65535);
    CHECK(ndraw == 1 && nvert == 3, "one triangle (%d draws %d verts)", ndraw, nvert);
    CHECK(ntarget == 1 && ndepth == 1, "a target and a depth buffer");
    CHECK(last.blend && last.bop == GSHW_BOP_ADD && last.bsrc == GSHW_BF_SRC_ALPHA &&
          last.bdst == GSHW_BF_INV_SRC_ALPHA, "standard blend %d %d %d %d", last.blend, last.bop, last.bsrc, last.bdst);
    CHECK(last.ztest == GSHW_GEQUAL && last.zwrite && last.atest == GSHW_GEQUAL && last.aref == 2, "tests");
    CHECK(lastv[0].x == 10.0f && lastv[1].x == 20.0f && lastv[2].y == 20.0f, "XYOFFSET");
    CHECK(lastv[2].z > 0.9999f && lastv[2].z < 1.0f && lastv[0].z == 100.0f / 65536.0f, "Z16 scale");
    CHECK(lastv[0].a == 0x80 && lastv[0].b == 0xff, "colour");

    /* the other equations the game uses */
    reg(GS_ALPHA_1, 0x68 | 0x40ull << 32);              /* Cs*FIX + Cd */
    tri3();
    CHECK(last.bop == GSHW_BOP_ADD && last.bsrc == GSHW_BF_CONST_ALPHA && last.bdst == GSHW_BF_ONE &&
          last.bfix == 0x40, "additive FIX");
    reg(GS_ALPHA_1, 0x62 | 0x13ull << 32);              /* A=0 B=Cs C=FIX D=Cd: Cd - Cs*FIX */
    tri3();
    CHECK(last.bop == GSHW_BOP_REVSUB && last.bsrc == GSHW_BF_CONST_ALPHA && last.bdst == GSHW_BF_ONE,
          "subtractive FIX");
    reg(GS_ALPHA_1, 0x48);                              /* Cs*As + Cd (A=Cs B=0 C=As D=Cd) */
    tri3();
    CHECK(last.bop == GSHW_BOP_ADD && last.bsrc == GSHW_BF_SRC_ALPHA && last.bdst == GSHW_BF_ONE, "additive As");
    reg(GS_ALPHA_1, 0x45);                              /* A=Cd B=Cd... = D: Cd -> keep dst */
    tri3();
    CHECK(last.bsrc == GSHW_BF_ZERO && last.bdst == GSHW_BF_ONE, "A=B: D %d %d %d", last.bop, last.bsrc, last.bdst);
    reg(GS_ALPHA_1, 0x01 | 0 << 2 | 0 << 4 | 1 << 6);   /* A=Cd B=Cs C=As D=Cd: unmappable */
    tri3();
    CHECK(last.approx & GSHW_APPROX_BLEND, "Cd*(1+X) flagged");

    /* sprite: two triangles, flat colour of the second vertex */
    reg(GS_PRIM, GS_SPRITE);
    reg(GS_RGBAQ, 0x11223344);
    vtx(0, 0, 5);
    reg(GS_RGBAQ, 0x80aabbcc);
    vtx(640, 448, 5);
    CHECK(lastv[0].r == 0xcc && lastv[4].x == 640.0f && lastv[4].y == 448.0f,
          "sprite (%d verts, r %02x)", nvert, lastv[0].r);
    CHECK(!last.blend, "sprite without ABE");

    /* textured: a 16x16 T8 with a CT32 CLUT */
    {
        int i;
        uint64_t img[32];
        gs_u128 q[1 + 16];
        memset(img, 0, sizeof img);
        for (i = 0; i < 256; i++) ((uint8_t *)img)[i] = (uint8_t)i;
        for (i = 0; i < 256; i++) gs_mem_write(GS_PSMCT32, 0x3f00, 1, i & 15, i >> 4, 0x80000000u | (uint32_t)i * 0x010101u);
        for (i = 0; i < 256; i++) gs_mem_write(GS_PSMT8, 0x3000, 2, i & 15, i >> 4, (uint32_t)i);
        (void)q;
        reg(GS_TEX0_1, 0x3000ull | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 |
            1ull << 34 | 0x3f00ull << 37 | 1ull << 61);
        reg(GS_PRIM, GS_SPRITE | 1 << 4 | 1 << 8);   /* TME, FST (UV) */
        reg(GS_UV, 0); vtx(0, 0, 0);
        reg(GS_UV, 16 * 16 | (16 * 16) << 16); vtx(16, 16, 0);
        CHECK(ntex == 1 && last.tme && last.tex_w == 16.0f && lastv[4].u == 16.0f, "texture (%d)", ntex);
        CHECK((lasttex[1] & 0xffffff) == 0x010101 && lasttex[1] >> 24 == 0x80, "palette applied %08x", lasttex[1]);
        vtx(0, 0, 0); vtx(16, 16, 0);
        CHECK(ntex == 1, "texture cached");
        gs_mem_write(GS_PSMT8, 0x3000, 2, 3, 3, 7);
        reg(GS_TEXFLUSH, 0);
        vtx(0, 0, 0); vtx(16, 16, 0);
        CHECK(ntex == 2 && nfree == 1, "texture re-decoded after a write (%d %d)", ntex, nfree);
    }

    /* render to texture: sampling the frame buffer downloads it */
    {
        reg(GS_TEX0_1, 0ull | 10ull << 14 | (uint64_t)GS_PSMCT32 << 20 | 6ull << 26 | 6ull << 30 | 1ull << 34);
        reg(GS_TEXFLUSH, 0);
        vtx(0, 0, 0); vtx(16, 16, 0);
        CHECK(ndown == 1 && gs_hw_stats()->rb_texture == 1, "download for a texture read (%d)", ndown);
        CHECK(gs_mem_read(GS_PSMCT32, 0, 10, 5, 5) == 0x80112233u, "downloaded, alpha halved %08x",
              gs_mem_read(GS_PSMCT32, 0, 10, 5, 5));
    }

    /* a host->local transfer into the frame buffer is uploaded */
    {
        int nup0 = nup;
        reg(GS_BITBLTBUF, (uint64_t)0 << 32 | 10ull << 48);
        reg(GS_TRXPOS, 0);
        reg(GS_TRXREG, 2 | 2ull << 32);
        reg(GS_TRXDIR, 0);
        reg(GS_HWREG, 0); reg(GS_HWREG, 0);
        CHECK(gs_hw_stats()->wr_host_local == 1, "write detected");
        reg(GS_TEX0_1, 0x3000ull | 2ull << 14 | (uint64_t)GS_PSMT8 << 20 | 4ull << 26 | 4ull << 30 | 0x3f00ull << 37);
        vtx(0, 0, 0); vtx(16, 16, 0);
        CHECK(nup == nup0 + 1, "uploaded before the next draw (%d)", nup);
    }

    /* the display: the game's flicker filter (circuit 2 one line down) */
    gs_write_priv(GS_PMODE, 0x8067);
    gs_write_priv(GS_SMODE2, 1);
    gs_write_priv(GS_DISPFB1, 0x1400);
    gs_write_priv(GS_DISPFB2, 0x80000001400ull);
    gs_write_priv(GS_DISPLAY1, 0x1bf9ff01832280ull);
    gs_write_priv(GS_DISPLAY2, 0x1be9ff01832280ull);
    CHECK(gs_hw_present() == 1 && lastn == 2, "two circuits (%d)", lastn);
    CHECK(lastc[0].alpha == 255 && lastc[1].alpha == 0x80 && lastc[0].y == 1.0f && lastc[1].w == 640.0f &&
          lastc[1].h == 448.0f, "circuits %d %d %g %g %g", lastc[0].alpha, lastc[1].alpha,
          (double)lastc[0].y, (double)lastc[1].w, (double)lastc[1].h);

    gs_hw_set_backend(NULL);
    printf("gs_hw: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
