/* gs_display.c -- the PCRTC: what the TV shows.
 *
 * Each enabled read circuit (PMODE.EN1/EN2) reads a DW/(MAGH+1) x
 * DH/(MAGV+1) window of its frame buffer (DISPFB: FBP, FBW, PSM, DBX,
 * DBY). The two are placed relative to each other by DISPLAY.DX/DY and
 * merged: circuit 1 over circuit 2 (or BGCOLOR when PMODE.SLBG=1 or
 * circuit 2 is off) with alpha = circuit 1's pixel alpha (MMOD=0, 0x80 =
 * 1.0) or PMODE.ALP (MMOD=1, 0xff = 1.0).
 *
 * Vertical: DH counts frame lines. Interlaced FRAME mode (SMODE2.INT=1,
 * FFMD=1) reads every line per field, so the buffer is half the height
 * (e.g. 640x224 for 448 lines): line-doubled, or woven field by field
 * (gs_set_deinterlace(1), using CSR.FIELD). Interlaced FIELD mode (FFMD=0)
 * reads alternate lines of a full-height buffer per field: the whole frame
 * is the buffer. Progressive modes (224/240 lines) are line-doubled. The
 * result is scaled (nearest) to GS_OUT_W x GS_OUT_H.
 */
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"

static u8 *weave_buf;

typedef struct Circuit {
    int on, psm;
    u32 fbp, fbw;
    int dbx, dby;
    int ox, oy;      /* offset on the canvas */
    int w, lines;    /* size on the canvas (pixels, frame lines) */
    int half;        /* buffer row = line / 2 */
} Circuit;

static inline u32 read_rgba(const Circuit *c, int x, int y)
{
    u32 v;
    if (c->psm == GS_PSMCT32)
        return gs_mem.w[gs_a32(gs_tab32, c->fbp, c->fbw, (u32)(x + c->dbx), (u32)(y + c->dby))];
    v = gs_mem_read(c->psm == GS_PSMCT24 ? GS_PSMCT32 : c->psm, c->fbp, c->fbw,
                        (x + c->dbx) & 2047, (y + c->dby) & 2047);
    switch (c->psm) {
    case GS_PSMCT16: case GS_PSMCT16S:
        return ((v & 0x1f) << 3) | (((v >> 5) & 0x1f) << 11) |
               (((v >> 10) & 0x1f) << 19) | ((v & 0x8000) ? 0x80000000u : 0);
    case GS_PSMCT24: return (v & 0xffffff) | 0x80000000u;
    default: return v;
    }
}

static int readback(uint8_t *rgba, int ow, int oh, int *w, int *h);

int gs_readback_display(uint8_t *rgba, int *w, int *h)
{
    return readback(rgba, GS_OUT_W, GS_OUT_H, w, h);
}

int gs_readback_display_scaled(uint8_t *rgba, int ow, int oh)
{
    int w, h;
    if (ow < 1 || oh < 1 || ow > GS_OUT_W || oh > GS_OUT_H) return -1;
    return readback(rgba, ow, oh, &w, &h);
}

/* the canvas sampled (nearest) at ow x oh; weaving only at full size */
static int readback(uint8_t *rgba, int ow, int oh, int *w, int *h)
{
    Circuit c[2];
    int i, mindx = 1 << 30, mindy = 1 << 30, cw = 0, ch = 0, ox, oy;
    int interlaced = (int)(gs.smode2 & 1), ffmd = (int)(gs.smode2 >> 1) & 1;
    int field = (gs.csr & GS_CSR_FIELD) ? 1 : 0;
    int mmod = (int)(gs.pmode >> 5) & 1, slbg = (int)(gs.pmode >> 7) & 1;
    int alp = (int)(gs.pmode >> 8) & 255;
    u32 bg = (u32)(gs.bgcolor & 0xffffff);
    int weave;

    gs_lazy_sync();
    *w = ow;
    *h = oh;
    for (i = 0; i < 2; i++) {
        u64 fb = gs.dispfb[i], d = gs.display[i];
        int magh = GS_BITS(d, 23, 4) + 1, magv = GS_BITS(d, 27, 2) + 1;
        c[i].on = (int)(gs.pmode >> i) & 1;
        c[i].fbp = GS_BITS(fb, 0, 9) * 32;
        c[i].fbw = GS_BITS(fb, 9, 6);
        c[i].psm = GS_BITS(fb, 15, 5);
        c[i].dbx = GS_BITS(fb, 32, 11);
        c[i].dby = GS_BITS(fb, 43, 11);
        c[i].w = (GS_BITS(d, 32, 12) + 1) / magh;
        c[i].lines = (GS_BITS(d, 44, 11) + 1) / magv;
        c[i].half = interlaced && ffmd;
        c[i].ox = GS_BITS(d, 0, 12) / magh;
        c[i].oy = GS_BITS(d, 12, 11);
        if (c[i].on) {
            if (c[i].ox < mindx) mindx = c[i].ox;
            if (c[i].oy < mindy) mindy = c[i].oy;
        }
    }
    if (!c[0].on && !c[1].on) {
        for (i = 0; i < ow * oh; i++) {
            rgba[i * 4] = (u8)bg; rgba[i * 4 + 1] = (u8)(bg >> 8);
            rgba[i * 4 + 2] = (u8)(bg >> 16); rgba[i * 4 + 3] = 255;
        }
        return 0;
    }
    for (i = 0; i < 2; i++) {
        if (!c[i].on) continue;
        c[i].ox -= mindx;
        c[i].oy -= mindy;
        if (c[i].ox + c[i].w > cw) cw = c[i].ox + c[i].w;
        if (c[i].oy + c[i].lines > ch) ch = c[i].oy + c[i].lines;
    }
    if (cw <= 0) cw = 1;
    if (ch <= 0) ch = 1;
    weave = gs.weave && interlaced && ffmd && ow == GS_OUT_W && oh == GS_OUT_H;
    if (weave && !weave_buf) weave_buf = (u8 *)calloc(GS_OUT_W * GS_OUT_H, 4);
    if (!weave_buf) weave = 0;

    {
        static int colmap[GS_OUT_W];
        for (ox = 0; ox < ow; ox++) colmap[ox] = ox * cw / ow;
    for (oy = 0; oy < oh; oy++) {
        int cy = oy * ch / oh;
        u8 *row = rgba + (size_t)oy * ow * 4;
        if (weave && (cy & 1) != field) {
            memcpy(row, weave_buf + (size_t)oy * GS_OUT_W * 4, GS_OUT_W * 4);
            continue;
        }
        for (ox = 0; ox < ow; ox++) {
            int cx = colmap[ox];
            u32 px[2] = { 0, 0 };
            int has[2] = { 0, 0 };
            u32 out, under;
            for (i = 0; i < 2; i++) {
                int x = cx - c[i].ox, y = cy - c[i].oy;
                if (!c[i].on || x < 0 || y < 0 || x >= c[i].w || y >= c[i].lines) continue;
                px[i] = read_rgba(&c[i], x, c[i].half ? y >> 1 : y);
                has[i] = 1;
            }
            under = (has[1] && !slbg) ? px[1] : bg;
            if (has[0]) {
                int a = mmod ? alp : ((px[0] >> 24) * 2 > 255 ? 255 : (int)(px[0] >> 24) * 2);
                if (a == 255) out = px[0];
                else if (a == 0) out = under;
                else {
                    int k;
                    out = 0;
                    for (k = 0; k < 24; k += 8) {
                        int s = (int)(px[0] >> k) & 255, d = (int)(under >> k) & 255;
                        out |= (u32)((s * a + d * (255 - a) + 127) / 255) << k;
                    }
                }
            } else {
                out = under;
            }
            row[ox * 4] = (u8)out;
            row[ox * 4 + 1] = (u8)(out >> 8);
            row[ox * 4 + 2] = (u8)(out >> 16);
            row[ox * 4 + 3] = 255;
        }
        if (weave) memcpy(weave_buf + (size_t)oy * GS_OUT_W * 4, row, GS_OUT_W * 4);
    }
    }
    return 1;
}
