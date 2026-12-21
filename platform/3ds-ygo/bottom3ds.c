/*
 * bottom3ds.c -- the bottom screen: a map of the board in a battle, the
 * game's logo otherwise. The highlighted piece's panel, which the game
 * draws over the top screen's corner, is laid over either by gs_pica.c
 * ("The bottom screen"); hle_view.c takes it out of the picture.
 *
 * The map comes from the game's memory (docs/ygo/board.md): the squares are
 * painted once and again when they change (a stage's water rises), the
 * pieces and the cursor are shapes the GPU draws over them. The art is read
 * from the disc's files on the SD card; none is in the package.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bottom3ds.h"
#include "gs_pica.h"
#include "rt.h"
#include "ps2rt.h"

#define W 320
#define H 240
#define BOARD     0x005033a0u
#define CURSOR    0x004fe920u
#define HIGHLIGHT 0x004fe968u           /* s16: the highlighted piece's slot */
#define PIECES    0x004fea10u
#define PIECE_SZ  0x240u
#define NPIECES   32
#define D_SYS     3u                    /* the container's slot */
#define OFFSETS   0x00415030u           /* each slot's table of entry offsets */
#define E_LOGO    24u
#define E_WALL    69u

static u16 *s_img;                      /* logo, map, wall: W x H RGB565 each */
static char s_path[128];
static PrintConsole *s_con;
static u16 *s_con_fb, *s_con_off;

static uint32_t rd(uint32_t a)
{
    uint32_t v;
    memcpy(&v, rt.ram + a, 4);
    return v;
}

static float rdf(uint32_t a)
{
    float f;
    memcpy(&f, rt.ram + a, 4);
    return f;
}

static int ram_ok(uint32_t a, uint32_t n)
{
    return !(a & 3u) && a >= 0x100000u && a < EE_RAM_SIZE - n;
}

static u16 rgb(int r, int g, int b)
{
    r = r > 255 ? 255 : r;
    g = g > 255 ? 255 : g;
    b = b > 255 ? 255 : b;
    return (u16)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
}

/* entry e of D_SYS.BIN (malloc), NULL if it cannot be */
static uint8_t *entry(uint32_t e, size_t *len)
{
    uint32_t t = rd(OFFSETS + 4u * D_SYS);
    if (!ram_ok(t, 4u * e + 8u))
        return NULL;
    uint32_t a = rd(t + 4u * e) & 0x7fffffffu, b = rd(t + 4u * e + 4u) & 0x7fffffffu;
    if (b <= a || b - a > (2u << 20))
        return NULL;
    FILE *f = fopen(s_path, "rb");
    uint8_t *p = f ? malloc(b - a) : NULL;
    if (p && (fseek(f, (long)a, SEEK_SET) || fread(p, 1, b - a, f) != b - a)) {
        free(p);
        p = NULL;
    }
    if (f)
        fclose(f);
    *len = b - a;
    return p;
}

/* a Q_ entry's first image (tools/ygo_tex.py): its pixels and palette */
static const uint8_t *q_image(const uint8_t *e, size_t len, int *w, int *h, const uint8_t **pal)
{
    if (len < 24 || e[0] != 'Q' || e[1] != '_')
        return NULL;
    uint32_t n = (uint32_t)(e[2] | e[3] << 8), off, nc;
    memcpy(&off, e + 4, 4);
    *w = e[12] | e[13] << 8;
    *h = e[14] | e[15] << 8;
    if (4u + 16u * n + 4u > len)
        return NULL;
    memcpy(&nc, e + 4 + 16 * n, 4);
    *pal = e + 8 + 16 * n;
    if (nc != 256 || 8u + 16u * n + 512u > len || off > len ||
        (size_t)*w * (size_t)*h > len - off)
        return NULL;
    return e + off;
}

static void pal_rgb(const uint8_t *pal, int i, int c[3])
{
    int v = pal[2 * i] | pal[2 * i + 1] << 8;
    for (int k = 0; k < 3; k++)
        c[k] = (v >> (5 * k) & 31) * 255 / 31;
}

/* the wall, dimmed; the logo over it, half its size */
static void art(void)
{
    u16 *logo = s_img, *wall = s_img + 2 * W * H;
    size_t len;
    int w, h, c[3];
    const uint8_t *pal, *px;
    uint8_t *e = entry(E_WALL, &len);
    px = e ? q_image(e, len, &w, &h, &pal) : NULL;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            c[0] = 30, c[1] = 34, c[2] = 60;
            if (px && w >= W && h >= H)
                pal_rgb(pal, px[(h - H) / 2 * w + y * w + (w - W) / 2 + x], c);
            wall[y * W + x] = rgb(c[0] / 2, c[1] / 2, c[2] / 2);
        }
    if (!px)
        printf("bottom: no wall picture\n");
    free(e);
    memcpy(logo, wall, W * H * 2);
    e = entry(E_LOGO, &len);
    px = e ? q_image(e, len, &w, &h, &pal) : NULL;
    if (!px || w != 2 * W || h != 448) {
        printf("bottom: no logo\n");
        free(e);
        return;
    }
    /* its upper three quarters (below them is the copyright line) */
    const int lh = 168, top = (H - lh) / 2;
    for (int y = 0; y < lh; y++)
        for (int x = 0; x < W; x++) {
            int s[3] = { 0, 0, 0 }, n = 0;
            for (int k = 0; k < 4; k++) {
                int i = px[(2 * y + (k >> 1)) * w + 2 * x + (k & 1)];
                if (!i)
                    continue;           /* the key */
                pal_rgb(pal, i, c);
                for (int j = 0; j < 3; j++)
                    s[j] += c[j];
                n++;
            }
            u16 *d = &logo[(y + top) * W + x];
            int b[3] = { *d >> 11 << 3, (*d >> 5 & 63) << 2, (*d & 31) << 3 };
            *d = rgb((s[0] + (4 - n) * b[0]) / 4, (s[1] + (4 - n) * b[1]) / 4,
                     (s[2] + (4 - n) * b[2]) / 4);
        }
    free(e);
}

int bottom_init(const char *disc_dir, PrintConsole *con)
{
    s_img = malloc(3 * W * H * 2);
    s_con_off = malloc(W * H * 2);
    if (!s_img || !s_con_off) {
        free(s_img);
        free(s_con_off);
        s_img = NULL;
        return 0;
    }
    snprintf(s_path, sizeof s_path, "%s/D_SYS.BIN", disc_dir);
    s_con = con;
    s_con_fb = con->frameBuffer;
    con->frameBuffer = s_con_off;
    return 1;
}

void bottom_console(void)
{
    if (!s_img)
        return;
    s_con->frameBuffer = s_con_fb;
    memset(s_con_fb, 0, W * H * 2);
    gfxFlushBuffers();
}

/* ---- the board ---- */

typedef struct Board { int w, h; uint32_t sq; } Board;

static int board_get(Board *b)
{
    uint32_t o = rd(BOARD);
    if (!ram_ok(o, 64u) || rd(o + 36u) > 7u)
        return 0;
    uint32_t hd = rd(o + 4u + 4u * rd(o + 36u));
    b->sq = rd(o + 48u);
    if (!ram_ok(hd, 4u))
        return 0;
    b->w = rt.ram[hd];
    b->h = rt.ram[hd + 1];
    return b->w >= 4 && b->w <= 40 && b->h >= 4 && b->h <= 40 &&
           ram_ok(b->sq, (uint32_t)(b->w * b->h) * 16u);
}

static int s_cell, s_x0, s_y0;
static int s_map, s_mw, s_mh;           /* the map is up, its squares */
static int s_hide, s_hide_slot;         /* the panel was put away, whose */

static int highlight(void) { return (int)(rd(HIGHLIGHT) & 0xffffu); }

int bottom_touch(int x, int y)
{
    if (!s_img || !s_map)
        return 0;
    if (gs_pica_bottom_panel() && !s_hide) {
        s_hide = 1;
        s_hide_slot = highlight();
        return 1;
    }
    x -= s_x0;
    y -= s_y0;
    if (x < 0 || y < 0 || x >= s_cell * s_mw || y >= s_cell * s_mh)
        return 0;
    ps2rt_cursor_jump(x / s_cell, y / s_cell);
    return 1;
}

static void paint(const Board *b)
{
    u16 *map = s_img + W * H;
    const uint8_t *sq = rt.ram + b->sq;
    int lo = 127, hi = -128;
    for (int i = 0; i < b->w * b->h; i++) {
        int z = (int8_t)sq[16 * i + 12];
        if (!sq[16 * i + 1])
            continue;
        lo = z < lo ? z : lo;
        hi = z > hi ? z : hi;
    }
    int cw = (W - 8) / b->w, ch = (H - 8) / b->h;
    s_cell = cw < ch ? cw : ch;
    s_x0 = (W - s_cell * b->w) / 2;
    s_y0 = (H - s_cell * b->h) / 2;
    memcpy(map, s_img + 2 * W * H, W * H * 2);
    /* a move shown (board.md: bit 0x01 of +2 where the piece may go, 0x10
     * where it may attack; 0x10 is there around a highlighted piece
     * without a move too, so only with one) */
    int moving = 0;
    for (int i = 0; i < b->w * b->h; i++)
        moving |= sq[16 * i + 1] && (sq[16 * i + 2] & 1);
    for (int i = 0; i < b->w * b->h; i++) {
        const uint8_t *q = sq + 16 * i;
        int c[3] = { 140, 130, 104 };
        switch (q[1]) {
        case 0: continue;               /* no square */
        case 1: c[0] = 158; c[1] = 146; c[2] = 122; break;
        case 2: c[0] = 132; c[1] = 126; c[2] = 118; break;
        case 3: c[0] = 98;  c[1] = 142; c[2] = 74;  break;
        case 7: c[0] = 48;  c[1] = 108; c[2] = 168; break;
        }
        if (moving && (q[2] & 0x10)) {
            c[0] = 236; c[1] = 150; c[2] = 56;      /* attack: orange */
        } else if (moving && (q[2] & 1)) {
            c[0] = 70;  c[1] = 170; c[2] = 236;     /* move: blue */
        }
        /* the higher the lighter; blocked squares dark */
        int f = 170 + (hi > lo ? ((int8_t)q[12] - lo) * 110 / (hi - lo) : 60);
        if (q[2] & 0x20)
            f = f * 2 / 5;
        u16 in = rgb(c[0] * f / 256, c[1] * f / 256, c[2] * f / 256);
        u16 ln = rgb(c[0] * f / 420, c[1] * f / 420, c[2] * f / 420);
        u16 *d = map + (s_y0 + i / b->w * s_cell) * W + s_x0 + i % b->w * s_cell;
        for (int y = 0; y < s_cell; y++)
            for (int x = 0; x < s_cell; x++)
                d[y * W + x] = x && y ? in : ln;
    }
}

static uint32_t board_hash(const Board *b)
{
    uint32_t h = 2166136261u ^ (uint32_t)(b->w << 8 | b->h);
    for (int i = 0; i < b->w * b->h; i++) {
        const uint8_t *q = rt.ram + b->sq + 16 * i;
        h = (h ^ (uint32_t)(q[1] | q[2] << 8 | q[12] << 16)) * 16777619u;
    }
    return h;
}

/* on the GS thread, in order with the pictures */
static void img_call(void *p) { gs_pica_bottom_image(*(int *)p, s_img + *(int *)p * W * H); }
static void set_call(void *p) { gs_pica_bottom_set(p); }

static void send_image(int k)
{
    ps2rt_gs_call(img_call, &k, sizeof k);
}

static void add(GSPicaBottom *o, int kind, float x, float y, float r, uint32_t rgba)
{
    if (o->n < GSPICA_SHAPES)
        o->s[o->n++] = (GSPicaShape){ kind, x, y, r, r, rgba };
}

void bottom_frame(void)
{
    static GSPicaBottom was, now;
    static int up;
    static uint32_t hash;
    if (!s_img)
        return;
    if (!up) {
        if (!rd(OFFSETS + 4u * D_SYS))
            return;                     /* the game is not loaded yet */
        up = 1;
        art();
        send_image(0);
        was.n = -1;
    }
    memset(&now, 0, sizeof now);
    Board b;
    if (board_get(&b)) {
        int any = 0;
        for (int i = 0; i < NPIECES; i++) {
            uint32_t p = PIECES + PIECE_SZ * (uint32_t)i;
            any |= rt.ram[p + 0x157u] && (int8_t)rt.ram[p + 0x95u] >= 0;
        }
        if (any) {
            uint32_t h = board_hash(&b);
            if (h != hash || was.image != 1) {
                paint(&b);
                /* the GS thread reads the picture when its turn comes */
                send_image(1);
                static int wh;
                if ((b.w << 8 | b.h) != wh)
                    printf("bottom: board %dx%d\n", b.w, b.h);
                wh = b.w << 8 | b.h;
                hash = h;
            }
            now.image = 1;
        }
    }
    s_map = now.image;
    if (!s_map || highlight() != s_hide_slot)
        s_hide = 0;
    now.hide = s_hide;
    if (now.image) {
        s_mw = b.w;
        s_mh = b.h;
        const float c = (float)s_cell;
        /* one piece a square: the game keeps a stand-in in the last slot
         * (31) on a square of another (a summon, a piece it looks at), and
         * it would be drawn as the opponent's */
        uint8_t taken[40 * 40 / 8] = { 0 };
        for (int i = 0; i < NPIECES; i++) {
            uint32_t p = PIECES + PIECE_SZ * (uint32_t)i;
            if (!rt.ram[p + 0x157u] || (int8_t)rt.ram[p + 0x95u] < 0)
                continue;
            float x = rdf(p + 0x20u) * 0.1f, z = rdf(p + 0x28u) * 0.1f;
            if (!(x > 0.0f && x < (float)b.w && z > 0.0f && z < (float)b.h))
                continue;
            const int at = (int)z * b.w + (int)x;
            if (taken[at >> 3] & (1 << (at & 7)))
                continue;
            taken[at >> 3] |= (uint8_t)(1 << (at & 7));
            x = (float)s_x0 + x * c;
            z = (float)s_y0 + z * c;
            /* the Symbol a diamond, the monsters discs */
            int k = i % 16 ? GSPICA_DISC : GSPICA_DIAMOND;
            float r = c * (i % 16 ? 0.40f : 0.60f);
            add(&now, k, x, z, r, 0x80ffffffu);
            add(&now, k, x, z, r - 1.6f, i < 16 ? 0x80ff8c30u : 0x803038f0u);
        }
        int cx = (int16_t)(rd(CURSOR) & 0xffffu), cy = (int16_t)(rd(CURSOR) >> 16);
        if (cx >= 0 && cx < b.w && cy >= 0 && cy < b.h)
            add(&now, GSPICA_FRAME, (float)s_x0 + ((float)cx + 0.5f) * c,
                (float)s_y0 + ((float)cy + 0.5f) * c, c * 0.5f + 1.0f, 0x8000f0ffu);
    }
    if (memcmp(&now, &was, sizeof now)) {
        was = now;
        ps2rt_gs_call(set_call, &now, sizeof now);
    }
}
