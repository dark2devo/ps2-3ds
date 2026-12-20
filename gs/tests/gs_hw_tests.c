/* gs_hw_tests.c -- the hardware front end (gs_hw.c) against a mock back
 * end: state mapping, vertices, the texture cache, readback detection and
 * the display circuits. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gs.h"
#include "../gs_hw.h"
#include "../gs_hw_pica.h"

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

static const GSHwBackend mock = { m_target, m_depth, m_draw, m_tex, m_free, m_down, m_up, m_present,
                                  NULL, NULL };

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

/* ---- the batched PACKED path against draw(): same triangles ---- */

static GSHwOutVertex cap[2][256];
static int ncap[2], capk;
static GSHwOutVertex bbuf[512];
static uint16_t bidx[1024];
static void c_out(const GSHwState *s, const GSHwVertex *v)
{
    GSHwOutVertex *o = &cap[capk][ncap[capk]++ & 255];
    float w = 1.0f / v->q, iu = s->tme ? 1.0f / s->tex_w : 0.0f, iv = s->tme ? 1.0f / s->tex_h : 0.0f;
    o->x = (v->x * 0.5f + 0.25f) * w; o->y = (v->y * 0.75f - 1.0f) * w; o->z = -v->z * w; o->w = w;
    o->r = v->r; o->g = v->g; o->b = v->b; o->a = v->a; o->f = v->f;
    o->s = v->u * iu; o->t = v->v * iv;
}
static void c_draw(const GSHwState *s, const GSHwVertex *v, int n) { int i; for (i = 0; i < n; i++) c_out(s, &v[i]); }
static GSHwOutVertex *c_batch(const GSHwState *s, int nv, int ni, uint16_t **idx, uint32_t *base, GSHwXform *xf)
{
    if (nv > 512 || ni > 1024) return NULL;
    *idx = bidx; *base = 3;
    xf->kx = 0.5f; xf->bx = 0.25f; xf->ky = 0.75f; xf->by = -1.0f; xf->kz = -1.0f;
    xf->ku = s->tme ? 1.0f / s->tex_w : 0.0f; xf->kv = s->tme ? 1.0f / s->tex_h : 0.0f;
    return bbuf;
}
static void c_done(int nv, int ni) { int i; (void)nv; for (i = 0; i < ni; i++) cap[1][ncap[1]++ & 255] = bbuf[bidx[i] - 3]; }

/* equal but for s, t (S/Q by one division in the batched path: rounding) */
static int same_verts(const GSHwOutVertex *a, const GSHwOutVertex *b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        GSHwOutVertex x = a[i], y = b[i];
        if (fabsf(x.s - y.s) > 1e-6f * (1.0f + fabsf(x.s)) ||
            fabsf(x.t - y.t) > 1e-6f * (1.0f + fabsf(x.t)))
            return 0;
        x.s = y.s; x.t = y.t;
        if (memcmp(&x, &y, sizeof x)) return 0;
    }
    return 1;
}

static void packed_run(int k, uint64_t prim, int flat)
{
    static const GSHwBackend a = { m_target, m_depth, c_draw, m_tex, m_free, m_down, m_up, m_present, NULL, NULL };
    static const GSHwBackend b = { m_target, m_depth, c_draw, m_tex, m_free, m_down, m_up, m_present, c_batch, c_done };
    gs_u128 q[1 + 3 * 9];
    int i;
    capk = k;
    ncap[k] = 0;
    gs_init();
    gs_hw_set_backend(k ? &b : &a);
    base_state();
    reg(GS_PRMODECONT, 0);
    reg(GS_PRMODE, (flat ? 0 : 1u << 3) | 1u << 5);    /* fog: F per vertex */
    /* GIFtag: NLOOP 9, EOP, PRE, PRIM, PACKED, NREG 3: ST RGBAQ XYZF2 */
    q[0].lo = 9 | 1u << 15 | 1ull << 46 | prim << 47 | 3ull << 60;
    q[0].hi = 0x412;
    for (i = 0; i < 9; i++) {
        float st[3] = { 0.1f * (float)i, 0.5f, 1.0f + 0.25f * (float)i };
        uint32_t b0, b1, b2;
        memcpy(&b0, &st[0], 4); memcpy(&b1, &st[1], 4); memcpy(&b2, &st[2], 4);
        q[1 + 3 * i].lo = b0 | (uint64_t)b1 << 32;
        q[1 + 3 * i].hi = b2;
        q[2 + 3 * i].lo = (uint64_t)(10 * i) | (uint64_t)(200 - i) << 32;
        q[2 + 3 * i].hi = (uint64_t)(5 * i) | (uint64_t)(0x40 + i) << 32;
        q[3 + 3 * i].lo = (uint64_t)((1728 + 10 * i) * 16) | (uint64_t)((1824 + 7 * (i & 1)) * 16) << 32;
        q[3 + 3 * i].hi = (uint64_t)(100 + i) << 4 | (uint64_t)(i < 5 ? 3 : 9) << 36 |
                          (uint64_t)(i == 4) << 47;               /* ADC on vertex 4 */
    }
    /* the tag split across two transfers, mid-loop */
    gs_gif_transfer(3, q, 8);
    gs_gif_transfer(3, q + 8, 1 + 3 * 9 - 8);
    /* and the strip carried on by the register path */
    reg(GS_RGBAQ, 0x80102030ull | 0x3f800000ull << 32);
    vtx(5, 5, 7);
    gs_hw_flush();   /* a batch may still be open */
}

/* where texel (x, y) is in a tiled w x h picture */
static int tiled(int x, int y, int w, int h)
{
    int m = h - 1 - y, i, o = 0;
    for (i = 0; i < 3; i++) o |= (x >> i & 1) << (2 * i) | (m >> i & 1) << (2 * i + 1);
    return (((m >> 3) * (w >> 3) + (x >> 3)) << 6) + o;
}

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
        CHECK(ntex == 2 && nfree == 0, "texture re-decoded after a write, the old one kept for its "
              "contents (%d %d)", ntex, nfree);
        /* the old contents back (a game streaming textures through one
         * area): the first decode is found by content */
        gs_mem_write(GS_PSMT8, 0x3000, 2, 3, 3, 3 * 16 + 3);
        reg(GS_TEXFLUSH, 0);
        vtx(0, 0, 0); vtx(16, 16, 0);
        CHECK(ntex == 2 && nfree == 0 && (lasttex[1] & 0xffffff) == 0x010101,
              "texture found again by content (%d %d)", ntex, nfree);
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

    /* the 3D scenes' depth: a Z-only clear (sprite, ZTST ALWAYS, every
     * frame bit masked) then GEQUAL geometry with Z writes. Both reach the
     * back end with the one depth buffer, the clear with depth writes and
     * no colour, so the back end must enable its depth buffer's reads and
     * writes for both (gs_pica.c bind_target: C3D_FrameBufDepth) */
    {
        void *zclear;
        base_state();
        reg(GS_FRAME_1, 0 | (10ull << 16) | 0xffffffffull << 32);
        reg(GS_TEST_1, 1u << 16 | 1u << 17);           /* ZTST ALWAYS */
        reg(GS_PRIM, GS_SPRITE);
        reg(GS_RGBAQ, 0x80000000u);
        vtx(0, 0, 0);
        vtx(640, 448, 0);
        zclear = last.depth;
        CHECK(zclear && last.zwrite && last.ztest == GSHW_ALWAYS && last.color_mask == 0,
              "Z clear: depth %p write %d test %d mask %x", zclear, last.zwrite, last.ztest, last.color_mask);
        base_state();
        reg(GS_PRIM, GS_TRIANGLE | 1 << 3);
        vtx(10, 10, 6218); vtx(20, 10, 6218); vtx(10, 20, 6218);
        CHECK(last.depth == zclear && last.zwrite && last.ztest == GSHW_GEQUAL && last.color_mask == 15,
              "GEQUAL geometry on the cleared depth buffer");
    }

    gs_hw_set_backend(NULL);
    {
        static const uint64_t prims[3] = { GS_TRISTRIP, GS_TRIFAN, GS_TRIANGLE };
        int pi, flat;
        for (pi = 0; pi < 3; pi++)
            for (flat = 0; flat < 2; flat++) {
                packed_run(0, prims[pi], flat);
                packed_run(1, prims[pi], flat);
                CHECK(ncap[0] > 0 && ncap[0] == ncap[1] && same_verts(cap[0], cap[1], ncap[0]),
                      "PACKED batch = draw(): prim %d flat %d, %d / %d vertices",
                      (int)prims[pi], flat, ncap[0], ncap[1]);
            }
    }
    /* gs_pica_clip: the 3DS back end's clipping to the target */
    {
        static GSHwOutVertex v[64];
        static uint16_t ix[64], tmp[64];
        GSPicaClipStats cs;
        int nv = 9, ni, i, ok = 1;
        static const float xy[9][3] = {   /* x, y, w (clip coordinates) */
            { -0.5f, -0.5f, 1 }, { 0.5f, -0.5f, 1 }, { 0, 0.5f, 1 },       /* inside */
            { -2, 0, 2 }, { 6, 0, 2 }, { -2, 1, 2 },                       /* x past +w */
            { 3, 3, 1 }, { 4, 3, 1 }, { 3, 5, 1 } };                       /* wholly out */
        memset(&cs, 0, sizeof cs);
        for (i = 0; i < 9; i++) {
            v[i].x = xy[i][0]; v[i].y = xy[i][1]; v[i].w = xy[i][2];
            v[i].z = -0.5f * v[i].w;
            v[i].r = (uint8_t)(i * 20); v[i].s = (float)i;
            ix[i] = (uint16_t)(100 + i);
        }
        ni = gs_pica_clip(v, 100, &nv, 64, ix, 9, 64, tmp, &cs);
        CHECK(ni == 9 && cs.clipped == 1 && cs.dropped == 1 && cs.added_tris == 1 && nv == 11,
              "clip: %d indices, %u clipped %u dropped %u added, %d vertices", ni, cs.clipped,
              cs.dropped, cs.added_tris, nv);
        CHECK(ix[0] == 100 && ix[1] == 101 && ix[2] == 102, "clip: the inside triangle first, as it was");
        for (i = 3; i < ni; i++) {
            const GSHwOutVertex *p = &v[ix[i] - 100];
            if (p->x > p->w * 1.00001f || -p->x > p->w * 1.00001f || p->y > p->w || -p->y > p->w)
                ok = 0;
        }
        CHECK(ok, "clip: the clipped triangles inside |x|, |y| <= w");
        /* the cut of the edge (-2,0,2)-(6,0,2) at x = w: t = 1/2 */
        CHECK(v[9].x == 2.0f && v[9].w == 2.0f && v[9].s == 3.5f && v[9].r == 70,
              "clip: attributes interpolated in clip space (%g %g %g %d)", v[9].x, v[9].w,
              v[9].s, v[9].r);
    }
    /* gs_pica_tex_fill by tiles and gs_pica_mip_fill: the plain formulas */
    {
        static const int sz[][2] = { { 256, 256 }, { 64, 128 }, { 16, 32 }, { 512, 16 } };
        static uint32_t in[512 * 256], out[512 * 256], mip[256 * 128];
        unsigned k, r = 1;
        for (k = 0; k < 4; k++) {
            int w = sz[k][0], h = sz[k][1], x, y, bad = 0, i, j;
            for (i = 0; i < w * h; i++) {
                r = r * 1103515245u + 12345u;
                in[i] = (r >> 8) * 2654435761u;
                if (r >> 29 == 0) in[i] &= 0xffffffu;       /* clear texels */
            }
            gs_pica_tex_fill(in, w, h, 0, out);
            for (y = 0; y < h; y++)
                for (x = 0; x < w; x++) {
                    uint32_t v = in[y * w + x], s[3] = { 0, 0, 0 }, n = 0, g;
                    for (j = -1; !(v >> 24) && j < 2; j++)
                        for (i = -1; i < 2; i++)
                            if (x + i >= 0 && x + i < w && y + j >= 0 && y + j < h &&
                                (g = in[(y + j) * w + x + i]) >> 24) {
                                s[0] += g & 255; s[1] += g >> 8 & 255; s[2] += g >> 16 & 255; n++;
                            }
                    if (n) v = s[0] / n | (s[1] / n) << 8 | (s[2] / n) << 16;
                    bad += out[tiled(x, y, w, h)] != (v >> 24 | (v >> 8 & 0xff00u) | (v << 8 & 0xff0000u) | v << 24);
                }
            CHECK(!bad, "tex_fill %dx%d: %d texels wrong", w, h, bad);
            gs_pica_mip_fill(out, w, h, mip);
            bad = 0;
            for (y = 0; y < h / 2; y++)
                for (x = 0; x < w / 2; x++) {
                    uint32_t v = 0;
                    for (i = 0; i < 32; i += 8)
                        v |= (((out[tiled(2 * x, 2 * y, w, h)] >> i & 255) +
                               (out[tiled(2 * x + 1, 2 * y, w, h)] >> i & 255) +
                               (out[tiled(2 * x, 2 * y + 1, w, h)] >> i & 255) +
                               (out[tiled(2 * x + 1, 2 * y + 1, w, h)] >> i & 255) + 2) >> 2) << i;
                    bad += mip[tiled(x, y, w / 2, h / 2)] != v;
                }
            CHECK(!bad, "mip_fill %dx%d: %d texels wrong", w, h, bad);
        }
    }
    /* over the cap: the alpha-weighted mean by divisions, then the fill of
     * the smaller picture (checked above) */
    {
        static const int sz[][2] = { { 64, 64 }, { 64, 32 }, { 32, 64 } };
        static uint32_t in[64 * 64], half[32 * 32], a[32 * 32], b[32 * 32];
        unsigned k, r = 7;
        int pass;
        for (pass = 0; pass < 24; pass++) {
            int w, h, bx, by, x, y, i, j;
            k = (unsigned)pass % 3;
            w = sz[k][0]; h = sz[k][1]; bx = w > 32 ? 2 : 1; by = h > 32 ? 2 : 1;
            for (i = 0; i < w * h; i++) {
                r = r * 1103515245u + 12345u;
                in[i] = (r >> 8) * 2654435761u;
                if (pass < 6) in[i] = (in[i] & 0xffffffu) | 0x80000000u;
                else if (pass < 12) in[i] &= r >> 30 ? 0x03ffffffu : 0xffffffu;
                else if (r >> 30 == 0) in[i] &= 0xffffffu;
            }
            for (y = 0; y < 32; y++)
                for (x = 0; x < 32; x++) {
                    uint32_t s[3] = { 0, 0, 0 }, p[3] = { 0, 0, 0 }, al = 0, n = (uint32_t)(bx * by);
                    for (j = 0; j < by; j++)
                        for (i = 0; i < bx; i++) {
                            uint32_t c = in[(y * by + j) * w + x * bx + i], t;
                            al += c >> 24;
                            for (t = 0; t < 3; t++) {
                                p[t] += c >> 8 * t & 255;
                                s[t] += (c >> 8 * t & 255) * (c >> 24);
                            }
                        }
                    half[y * 32 + x] = (al / n) << 24;
                    for (i = 0; i < 3; i++)
                        half[y * 32 + x] |= (al ? s[i] / al : p[i] / n) << 8 * i;
                }
            gs_pica_tex_fill(in, w, h, 32, a);
            gs_pica_tex_fill(half, 32, 32, 0, b);
            CHECK(!memcmp(a, b, sizeof a), "tex_fill %dx%d capped, pass %d", w, h, pass);
        }
    }
    /* gs_pica_tex_fill_pal: the words gs_pica_tex_fill makes of the picture */
    {
        static uint8_t ix[512 * 512];
        static uint32_t in[512 * 512], x1[512 * 512], x2[512 * 512], pal[256];
        unsigned r = 11;
        int pass;
        for (pass = 0; pass < 1200; pass++) {
            int lw, lh, w, h, pw, ph, n, cap, i, how, flat;
#define R() (r = r * 1103515245u + 12345u, r >> 8)
            lw = (int)(R() % 8); lh = (int)(R() % 8);
            if (pass < 8) lw = lh = 8;
            w = 2 << lw; h = 2 << lh;
            n = R() & 1 ? 256 : 16;
            cap = pass & 1 ? 0 : 8 << (R() % 5);
            how = (int)(R() % 5);
            flat = (int)(R() % 3);      /* runs of one index */
            for (i = 0; i < n; i++) {
                pal[i] = R() * 2654435761u;
                if (how == 0) pal[i] = (pal[i] & 0xffffffu) | 0x80000000u;
                if (how == 1 && (R() & 3) == 0) pal[i] &= 0xffffffu;
                if (how == 2) pal[i] &= 0x03ffffffu;
                if (how == 3) pal[i] = (pal[i] & 0xffffffu) | ((R() & 1) ? 0x80000000u : 0);
                if (how == 4) pal[i] |= 0x01000000u;
            }
            for (i = 0; i < w * h; i++) {
                ix[i] = i && flat && R() % 4 ? ix[i - 1] : (uint8_t)(R() % (unsigned)n);
                if (flat == 2 && i >= w && R() % 4) ix[i] = ix[i - w];
                in[i] = pal[ix[i]];
            }
            gs_pica_tex_size(w, h, cap, &pw, &ph);
            memset(x1, 0x55, sizeof x1);
            memset(x2, 0x55, sizeof x2);
            gs_pica_tex_fill(in, w, h, cap, x1);
            gs_pica_tex_fill_pal(ix, pal, n, w, h, cap, x2);
            CHECK(!memcmp(x1, x2, sizeof x1), "tex_fill_pal %dx%d of %d, cap %d, pass %d", w, h, n, cap, pass);
#undef R
        }
    }
    printf("gs_hw: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
