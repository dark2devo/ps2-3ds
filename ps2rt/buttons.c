/*
 * buttons.c -- the 3DS's button letters in place of the PS2's symbols.
 *
 * The game draws its face buttons from small 4-bit pictures in D_SYS.BIN's
 * q_ sheets (docs/ygo/formats.md). With rt.buttons3ds, as the disc is read
 * (cdvd.c, rt_cd_read), each of them is redrawn with the letter of the 3DS
 * button that does that job (game3ds.c): CROSS A, CIRCLE B, TRIANGLE X,
 * SQUARE Y. The picture's disc keeps its rim; its face is painted over in
 * its own face colour and the letter drawn in the palette's lightest
 * colour, the edges in whichever of its 16 colours is nearest the blend.
 * Nothing of the disc's is in this file: the pictures are found by their
 * places (entry, sub-file of a pack, picture) and changed as they are read.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps2rt.h"
#include "rt.h"

#define D_SYS_TABLE 0x0041503cu         /* 0x415030 + 4 * slot 3: its entry offsets */

/* found by looking at every small disc-shaped picture of D_SYS */
/* (lower case: the icon is the square from column at of a picture with
 * its words, "= Map"; one picture may come twice, one per icon) */
static const struct { uint16_t entry; int8_t sub; uint8_t pic; char letter; uint8_t at; } s_icons[] = {
    { 2, 0, 26, 'A' },  { 2, 4, 41, 'A' },  { 65, 0, 50, 'A' }, { 70, 0, 24, 'A' },
    { 71, 1, 16, 'A' }, { 77, 0, 50, 'A' }, { 77, 1, 52, 'A' }, { 114, 0, 17, 'A' },
    { 1, 1, 129, 'B' }, { 2, 0, 27, 'B' },  { 2, 4, 42, 'B' },  { 14, -1, 129, 'B' },
    { 65, 0, 51, 'B' }, { 70, 0, 60, 'B' }, { 71, 1, 18, 'B' }, { 77, 0, 51, 'B' },
    { 77, 1, 53, 'B' }, { 114, 0, 24, 'B' },
    { 1, 2, 168, 'X' }, { 2, 0, 28, 'X' },  { 12, -1, 168, 'X' }, { 65, 0, 52, 'X' },
    { 70, 0, 25, 'X' }, { 71, 1, 17, 'X' }, { 77, 0, 52, 'X' }, { 77, 1, 54, 'X' },
    { 70, 0, 26, 'Y' },
    { 1, 2, 122, 'y' }, { 12, -1, 122, 'y' }, { 1, 2, 162, 'x' }, { 12, -1, 162, 'x' },
    { 1, 1, 47, 'a', 0 }, { 1, 1, 47, 'b', 128 }, { 14, -1, 47, 'a', 0 }, { 14, -1, 47, 'b', 128 },
};
#define NICONS (sizeof s_icons / sizeof s_icons[0])
#define PIC_W 256
#define PIC_H 32

/* strokes in a 1 x 1 box, y down: x0 y0 x1 y1 */
static const float s_a[] = { 0, 1, .5f, 0, .5f, 0, 1, 1, .2f, .64f, .8f, .64f };
static const float s_b[] = { .1f, 0, .1f, 1, .1f, 0, .58f, 0, .58f, 0, .8f, .12f, .8f, .12f, .8f, .36f,
                             .8f, .36f, .58f, .48f, .1f, .48f, .62f, .48f, .62f, .48f, .88f, .6f,
                             .88f, .6f, .88f, .88f, .88f, .88f, .62f, 1, .62f, 1, .1f, 1 };
static const float s_x[] = { 0, 0, 1, 1, 1, 0, 0, 1 };
static const float s_y[] = { 0, 0, .5f, .52f, 1, 0, .5f, .52f, .5f, .52f, .5f, 1 };

static struct { uint32_t off, len; uint8_t px[PIC_W * PIC_H / 2]; } s_patch[NICONS];
static int s_npatch, s_built;

static void col(uint16_t c, float o[3])
{
    for (int k = 0; k < 3; k++)
        o[k] = (float)(c >> (5 * k) & 31) * (255.0f / 31.0f);
}

static float sat(const float c[3])
{
    float hi = fmaxf(c[0], fmaxf(c[1], c[2])), lo = fminf(c[0], fminf(c[1], c[2]));
    return hi > 0.0f ? (hi - lo) / hi : 0.0f;
}

/* the square of the distance from p to the segment a..b (squares only: a
 * boot-time job on the 3DS's CPU) */
static float seg_d2(float px, float py, const float *s)
{
    const float ax = s[0], ay = s[1], dx = s[2] - ax, dy = s[3] - ay, l = dx * dx + dy * dy;
    float t = l > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / l : 0.0f;
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    const float ex = px - ax - t * dx, ey = py - ay - t * dy;
    return ex * ex + ey * ey;
}

/* idx (w x h, 0 clear) redrawn with the letter, in its columns lo to hi;
 * pal its 16 colours */
static void redraw(int w, int h, int lo, int hi, uint8_t *idx, const uint16_t *pal, char letter)
{
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int k = 0; k < w * h; k++)
        if (idx[k] && k % w >= lo && k % w < hi) {
            int x = k % w, y = k / w;
            x0 = x < x0 ? x : x0; x1 = x > x1 ? x : x1;
            y0 = y < y0 ? y : y0; y1 = y > y1 ? y : y1;
        }
    if (x1 < 0)
        return;
    const float cx = (float)(x0 + x1 + 1) / 2.0f, cy = (float)(y0 + y1 + 1) / 2.0f;
    const float r = fminf((float)(x1 - x0 + 1), (float)(y1 - y0 + 1)) / 2.0f;
    float c[16][3], cnt[16] = { 0 };
    for (int i = 0; i < 16; i++)
        col(pal[i], c[i]);
    /* the face: the commonest colour inside, the saturated (the symbol)
     * counted little; the letter: the lightest */
    for (int k = 0; k < w * h; k++) {
        const float u = (float)(k % w) + 0.5f - cx, v = (float)(k / w) + 0.5f - cy;
        if (idx[k] && k % w >= lo && k % w < hi && u * u + v * v < 0.49f * r * r)
            cnt[idx[k]] += sat(c[idx[k]]) < 0.45f ? 1.0f : 0.2f;
    }
    int face = 1, white = 1;
    for (int i = 1; i < 16; i++) {
        if (cnt[i] > cnt[face])
            face = i;
        if (0.3f * c[i][0] + 0.59f * c[i][1] + 0.11f * c[i][2] >
            0.3f * c[white][0] + 0.59f * c[white][1] + 0.11f * c[white][2])
            white = i;
    }
    const float *g;
    int ns;
    switch (letter) {
    case 'A': g = s_a; ns = sizeof s_a / sizeof s_a[0] / 4; break;
    case 'B': g = s_b; ns = sizeof s_b / sizeof s_b[0] / 4; break;
    case 'X': g = s_x; ns = sizeof s_x / sizeof s_x[0] / 4; break;
    default:  g = s_y; ns = sizeof s_y / sizeof s_y[0] / 4; break;
    }
    const float gh = 1.05f * r, gw = 0.8f * gh, sw = 0.2f * gh, lim = sw * sw / 4.0f;
    const float lx = cx - gw / 2.0f, ly = cy - gh / 2.0f - 0.03f * r;
    float seg[10][4];
    for (int j = 0; j < ns && j < 10; j++)
        for (int q = 0; q < 4; q++)
            seg[j][q] = g[4 * j + q] * (q & 1 ? gh : gw);
    for (int k = 0; k < w * h; k++) {
        if (!idx[k] || k % w < lo || k % w >= hi)
            continue;
        const int x = k % w, y = k / w;
        const float u = (float)x + 0.5f - cx, v = (float)y + 0.5f - cy, d2 = u * u + v * v;
        if (d2 >= 0.5476f * r * r) {
            if (d2 < 0.81f * r * r && sat(c[idx[k]]) >= 0.45f)
                idx[k] = (uint8_t)face;  /* what the symbol left on the rim */
            continue;
        }
        int cov = 0;
        for (int s = 0; s < 16; s++) {
            const float px = (float)x + ((float)(s & 3) + 0.5f) / 4.0f - lx;
            const float py = (float)y + ((float)(s >> 2) + 0.5f) / 4.0f - ly;
            for (int j = 0; j < ns && j < 10; j++)
                if (seg_d2(px, py, seg[j]) <= lim) {
                    cov++;
                    break;
                }
        }
        float want[3], best = 1e18f;
        for (int j = 0; j < 3; j++)
            want[j] = c[face][j] + (c[white][j] - c[face][j]) * (float)cov / 16.0f;
        for (int i = 1; i < 16; i++) {
            float e = 0.0f;
            for (int j = 0; j < 3; j++)
                e += (c[i][j] - want[j]) * (c[i][j] - want[j]);
            if (e < best) {
                best = e;
                idx[k] = (uint8_t)i;
            }
        }
    }
}

static uint32_t u32at(const uint8_t *b) { uint32_t v; memcpy(&v, b, 4); return v; }

static int at(FILE *f, uint32_t off, void *d, uint32_t n)
{
    return !fseek(f, (long)off, SEEK_SET) && fread(d, 1, n, f) == n;
}

/* the patches, from the host file: each picture's pixels as redrawn */
static void build(const char *host)
{
    s_built = 1;
    const uint64_t t0 = rt_io_begin();
    uint32_t tab = u32at(rt.ram + D_SYS_TABLE);
    if (tab < 0x100000u || tab >= EE_RAM_SIZE - 4096u)
        return;
    FILE *f = fopen(host, "rb");
    if (!f)
        return;
    for (size_t n = 0; n < NICONS; n++) {
        /* small reads only: some entries are megabytes */
        const uint32_t a = u32at(rt.ram + tab + 4u * s_icons[n].entry) & 0x7fffffffu;
        const uint32_t b = u32at(rt.ram + tab + 4u * s_icons[n].entry + 4u) & 0x7fffffffu;
        if (b <= a || b - a > (64u << 20))
            continue;
        const uint32_t len = b - a;
        /* the pack's sub-file (ygo_disc.unpack): self-relative offsets */
        uint32_t s0 = 0, s1 = len;
        uint8_t hd[16];
        if (s_icons[n].sub >= 0) {
            const uint32_t k = (uint32_t)s_icons[n].sub;
            if (!at(f, a, hd, 4))
                continue;
            const uint32_t hdr = u32at(hd);
            if (hdr < 8u || hdr > 0x400u || (k + 1u) * 4u >= hdr || !at(f, a + 4u * k, hd, 8))
                continue;
            s0 = k ? u32at(hd) + 4u * k : hdr;
            s1 = u32at(hd + 4) + 4u * k + 4u;
            if (s1 > len || s1 <= s0)
                continue;
        }
        const uint32_t q = a + s0, ql = s1 - s0, pi = s_icons[n].pic;
        if (ql < 8u || !at(f, q, hd, 4) || hd[0] != 'q' || hd[1] != '_')
            continue;
        const uint32_t np = (uint32_t)(hd[2] | hd[3] << 8);
        uint8_t rec[16];
        if (pi >= np || 8u + 16u * np > ql || !at(f, q + 4u + 16u * pi, rec, 16) ||
            !at(f, q + 4u + 16u * np, hd, 4))
            continue;
        const uint32_t off = u32at(rec), base = (rec[4] & 255u) * 16u;
        const int w = rec[8] | rec[9] << 8, h = rec[10] | rec[11] << 8;
        const uint32_t ncol = u32at(hd), bytes = (uint32_t)(w * h + 1) / 2u;
        if (w < 8 || h < 8 || w > PIC_W || h > PIC_H || base + 16u > ncol ||
            8u + 16u * np + 2u * ncol > ql || off + bytes > ql)
            continue;
        uint16_t pal[16];
        static uint8_t px[PIC_W * PIC_H / 2];
        if (!at(f, q + 8u + 16u * np + 2u * base, pal, sizeof pal) || !at(f, q + off, px, bytes))
            continue;
        /* the second icon of a picture: on top of the first */
        const int again = s_npatch && s_patch[s_npatch - 1].off == q + off;
        const uint8_t *from = again ? s_patch[s_npatch - 1].px : px;
        uint8_t idx[PIC_W * PIC_H + 1];
        for (uint32_t i = 0; i < bytes; i++) {
            idx[2 * i] = from[i] & 15u;
            idx[2 * i + 1] = from[i] >> 4;
        }
        const char l = s_icons[n].letter;
        if (l >= 'a') {
            /* the icon: the opaque columns from the left up to the first
             * clear one past its middle */
            const int x0 = s_icons[n].at;
            int x1 = x0 + h;
            while (x1 < w && x1 < x0 + h + 4) {
                int any = 0;
                for (int y = 0; y < h; y++)
                    any |= idx[y * w + x1];
                if (!any)
                    break;
                x1++;
            }
            redraw(w, h, x0, x1, idx, pal, (char)(l - 'a' + 'A'));
        } else {
            redraw(w, h, 0, w, idx, pal, l);
        }
        if (again)
            s_npatch--;
        s_patch[s_npatch].off = q + off;
        s_patch[s_npatch].len = bytes;
        for (uint32_t i = 0; i < bytes; i++)
            s_patch[s_npatch].px[i] = (uint8_t)(idx[2 * i] | idx[2 * i + 1] << 4);
        s_npatch++;
    }
    fclose(f);
    rt_io_end(RT_IO_DISC, t0, 0, "buttons: the pictures redrawn");
    rt_log("buttons: %d of %u pictures redrawn\n", s_npatch, (unsigned)NICONS);
}

void rt_buttons_build(void)
{
    char host[512];
    if (rt.buttons3ds && !s_built && !rt_cd_host_path("\\D_SYS.BIN", host, sizeof host))
        build(host);
}

void rt_buttons_patch(const char *name, const char *host, uint32_t off, uint8_t *dst, uint32_t len)
{
    if (!rt.buttons3ds || strcmp(name, "\\D_SYS.BIN"))
        return;
    if (!s_built)
        build(host);
    for (int i = 0; i < s_npatch; i++) {
        const uint32_t a = s_patch[i].off, b = a + s_patch[i].len;
        if (b <= off || a >= off + len)
            continue;
        const uint32_t from = a > off ? a : off, to = b < off + len ? b : off + len;
        memcpy(dst + (from - off), s_patch[i].px + (from - a), to - from);
    }
}
