/*
 * bottom3ds.c -- the bottom screen: a map of the board in a battle, the
 * game's wall picture otherwise, and a button for the Attributes' chart.
 * Everything else (menus, messages, the info panel) stays on the top
 * screen, where the game draws it.
 *
 * The map comes from the game's memory (docs/ygo/board.md): the squares are
 * painted once and again when they change (a stage's water rises), the
 * pieces and the cursor are shapes the GPU draws over them. The art is read
 * from the disc's files on the SD card; none is in the package.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "bottom3ds.h"
#include "gs_pica.h"
#include "rt.h"
#include "ps2rt.h"

#define W 320
#define H 240
#define BOARD     0x005033a0u
#define CURSOR    0x004fe920u
#define BF_MOVE   0x04u                 /* the board's +0: a move is chosen */
#define BF_PLACE  0x40u                 /* pieces are placed */
#define BF_SPA    0x80u                 /* an SPA's target is chosen */
#define PIECES    0x004fea10u
#define PIECE_SZ  0x240u
#define NPIECES   32
#define D_SYS     3u                    /* the container's slot */
#define OFFSETS   0x00415030u           /* each slot's table of entry offsets */
#define E_WALL    59u                   /* the memory card screens' wall, 640x448 */
#define E_ICONS   13u                   /* the Attributes' icons, images 1-8 */

static u16 *s_img;                      /* shown, map, wall, chart: W x H RGB565 each */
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

/* image i of a Q_ entry (tools/ygo_tex.py): its pixels and palette */
static const uint8_t *q_image_n(const uint8_t *e, size_t len, uint32_t i, int *w, int *h,
                                const uint8_t **pal)
{
    if (len < 24 || e[0] != 'Q' || e[1] != '_')
        return NULL;
    uint32_t n = (uint32_t)(e[2] | e[3] << 8), off, nc;
    if (i >= n || 4u + 16u * n + 4u > len)
        return NULL;
    memcpy(&off, e + 4 + 16 * i, 4);
    *w = e[12 + 16 * i] | e[13 + 16 * i] << 8;
    *h = e[14 + 16 * i] | e[15 + 16 * i] << 8;
    memcpy(&nc, e + 4 + 16 * n, 4);
    *pal = e + 8 + 16 * n;
    if (nc != 256 || 8u + 16u * n + 512u > len || off > len ||
        (size_t)*w * (size_t)*h > len - off)
        return NULL;
    return e + off;
}

static const uint8_t *q_image(const uint8_t *e, size_t len, int *w, int *h, const uint8_t **pal)
{
    return q_image_n(e, len, 0, w, h, pal);
}

static void pal_rgb(const uint8_t *pal, int i, int c[3])
{
    int v = pal[2 * i] | pal[2 * i + 1] << 8;
    for (int k = 0; k < 3; k++)
        c[k] = (v >> (5 * k) & 31) * 255 / 31;
}

/* ---- The Attributes' chart ----
 * A button at the top left of the bottom screen; a tap shows which
 * Attribute is strong against which, as Grandpa tells it in the game
 * (D_MESS): Light > Dark > Earth > Thunder > Light and Water > Fire >
 * Wood > Wind > Water. The icons are D_SYS's, the letters this file's. */
#define BTN 28                          /* the button's side, at 3, 3 */
static int s_chart;                     /* the chart is up */

/* 5 x 7 capitals, a row a byte (bit 4 the left) */
static const struct { char c; uint8_t r[7]; } s_font[] = {
    { 'A', { 14, 17, 17, 31, 17, 17, 17 } }, { 'C', { 14, 17, 16, 16, 16, 17, 14 } },
    { 'D', { 30, 17, 17, 17, 17, 17, 30 } }, { 'E', { 31, 16, 16, 30, 16, 16, 31 } },
    { 'F', { 31, 16, 16, 30, 16, 16, 16 } }, { 'G', { 14, 17, 16, 23, 17, 17, 15 } },
    { 'H', { 17, 17, 17, 31, 17, 17, 17 } }, { 'I', { 14, 4, 4, 4, 4, 4, 14 } },
    { 'K', { 17, 18, 20, 24, 20, 18, 17 } }, { 'L', { 16, 16, 16, 16, 16, 16, 31 } },
    { 'N', { 17, 25, 21, 19, 17, 17, 17 } }, { 'O', { 14, 17, 17, 17, 17, 17, 14 } },
    { 'P', { 30, 17, 17, 30, 16, 16, 16 } }, { 'R', { 30, 17, 17, 30, 20, 18, 17 } },
    { 'S', { 15, 16, 16, 14, 1, 1, 30 } },   { 'T', { 31, 4, 4, 4, 4, 4, 4 } },
    { 'U', { 17, 17, 17, 17, 17, 17, 14 } }, { 'W', { 17, 17, 17, 21, 21, 21, 10 } },
    { 'B', { 30, 17, 17, 30, 17, 17, 30 } }, { 'Y', { 17, 17, 10, 4, 4, 4, 4 } },
};

static void dot(u16 *d, int x, int y, u16 c)
{
    if (x >= 0 && x < W && y >= 0 && y < H)
        d[y * W + x] = c;
}

static void text(u16 *d, int x, int y, int k, const char *s, u16 c)
{
    for (; *s; s++, x += 6 * k)
        for (size_t f = 0; f < sizeof s_font / sizeof s_font[0]; f++)
            if (s_font[f].c == *s)
                for (int r = 0; r < 7 * k; r++)
                    for (int q = 0; q < 5 * k; q++)
                        if (s_font[f].r[r / k] >> (4 - q / k) & 1)
                            dot(d, x + q, y + r, c);
}

static int text_w(const char *s, int k) { return (int)strlen(s) * 6 * k - k; }

static void disc(u16 *d, float x, float y, float r, u16 c)
{
    for (int v = (int)(y - r); v <= (int)(y + r) + 1; v++)
        for (int u = (int)(x - r); u <= (int)(x + r) + 1; u++)
            if ((u - x) * (u - x) + (v - y) * (v - y) <= r * r)
                dot(d, u, v, c);
}

/* an arrow from a to b, its head at b */
static void arrow(u16 *d, float ax, float ay, float bx, float by, u16 c)
{
    float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
    if (l < 1.0f)
        return;
    dx /= l;
    dy /= l;
    for (float t = 0.0f; t <= l - 8.0f; t += 0.5f)
        disc(d, ax + dx * t, ay + dy * t, 1.6f, c);
    for (float t = 0.0f; t <= 11.0f; t += 0.5f) {
        const float w = t * 0.6f, cx = bx - dx * t, cy = by - dy * t;
        for (float s = -w; s <= w; s += 0.5f)
            dot(d, (int)(cx - dy * s + 0.5f), (int)(cy + dx * s + 0.5f), c);
    }
}

/* icon i (1-8) of E_ICONS, its middle at x, y; scale 1 or (small) 1/2 */
static void icon(u16 *d, const uint8_t *e, size_t len, int i, int x, int y, int half)
{
    int w, h, c[3];
    const uint8_t *pal, *px = e ? q_image_n(e, len, (uint32_t)i, &w, &h, &pal) : NULL;
    if (!px || w > 64 || h > 64)
        return;
    const int k = half ? 2 : 1;
    for (int v = 0; v < h / k; v++)
        for (int u = 0; u < w / k; u++) {
            const int p = px[v * k * w + u * k];
            if (!p)
                continue;               /* the key */
            pal_rgb(pal, p, c);
            dot(d, x - w / k / 2 + u, y - h / k / 2 + v, rgb(c[0], c[1], c[2]));
        }
}

/* the button into the wall (so on every screen); the chart into s_img's
 * fourth picture */
static void chart(u16 *wall)
{
    size_t len = 0;
    uint8_t *e = entry(E_ICONS, &len);
    const u16 rim = rgb(220, 200, 140), face = rgb(40, 36, 70);
    for (int y = 3; y < 3 + BTN; y++)
        for (int x = 3; x < 3 + BTN; x++)
            wall[y * W + x] = x == 3 || y == 3 || x == 2 + BTN || y == 2 + BTN ? rim : face;
    icon(wall, e, len, 7, 3 + BTN / 2 - 5, 3 + BTN / 2 - 4, 1);    /* Light */
    icon(wall, e, len, 8, 3 + BTN / 2 + 5, 3 + BTN / 2 + 4, 1);    /* Dark */
    u16 *d = s_img + 3 * W * H;
    for (int i = 0; i < W * H; i++)
        d[i] = (u16)((wall[i] >> 1) & 0x7bef);          /* the wall, darker */
    const u16 ink = rgb(250, 236, 180), arr = rgb(250, 200, 70);
    const char *title = "STRONG AGAINST";
    text(d, (W - text_w(title, 2)) / 2, 10, 2, title, ink);
    arrow(d, W / 2 - 30, 36, W / 2 + 30, 36, arr);
    /* two rings of four, each strong against the next (clockwise from the
     * top): Light Dark Earth Thunder, Water Fire Wood Wind */
    static const struct { int icon; const char *name; } ring[2][4] = {
        { { 7, "LIGHT" }, { 8, "DARK" }, { 3, "EARTH" }, { 6, "THUNDER" } },
        { { 5, "WATER" }, { 1, "FIRE" }, { 2, "WOOD" }, { 4, "WIND" } },
    };
    static const int at[4][2] = { { 0, -50 }, { 54, 0 }, { 0, 50 }, { -54, 0 } };
    for (int r = 0; r < 2; r++) {
        const int cx = r ? 236 : 84, cy = 136;
        for (int k = 0; k < 4; k++) {
            const int *a = at[k], *b = at[(k + 1) & 3];
            float ax = (float)(cx + a[0]), ay = (float)(cy + a[1]);
            float bx = (float)(cx + b[0]), by = (float)(cy + b[1]);
            float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
            arrow(d, ax + dx / l * 22.0f, ay + dy / l * 22.0f, bx - dx / l * 24.0f,
                  by - dy / l * 24.0f, arr);
        }
        for (int k = 0; k < 4; k++) {
            const int x = cx + at[k][0], y = cy + at[k][1];
            icon(d, e, len, ring[r][k].icon, x, y, 0);
            text(d, x - text_w(ring[r][k].name, 1) / 2, y + 18, 1, ring[r][k].name, ink);
        }
    }
    const char *close = "TAP TO CLOSE";
    text(d, (W - text_w(close, 1)) / 2, H - 12, 1, close, rgb(170, 160, 140));
    free(e);
}

/* the wall, dimmed: the background of the map and of the screen when
 * there is nothing to show; the chart's button on it */
static void art(void)
{
    u16 *wall = s_img + 2 * W * H;
    size_t len;
    int w, h, c[3];
    const uint8_t *pal, *px;
    uint8_t *e = entry(E_WALL, &len);
    px = e ? q_image(e, len, &w, &h, &pal) : NULL;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            c[0] = 30, c[1] = 34, c[2] = 60;
            if (px && w >= W && h >= H)  /* (all of it, scaled) */
                pal_rgb(pal, px[(y * h / H) * w + x * w / W], c);
            wall[y * W + x] = rgb(c[0] * 3 / 4, c[1] * 3 / 4, c[2] * 3 / 4);
        }
    if (!px)
        printf("bottom: no wall picture\n");
    free(e);
    chart(wall);
    memcpy(s_img, wall, W * H * 2);
}

int bottom_init(const char *disc_dir, PrintConsole *con)
{
    s_img = malloc(4 * W * H * 2);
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

typedef struct Board { int w, h; uint32_t sq, flags; } Board;

static int board_get(Board *b)
{
    uint32_t o = rd(BOARD);
    if (!ram_ok(o, 64u) || rd(o + 36u) > 7u)
        return 0;
    uint32_t hd = rd(o + 4u + 4u * rd(o + 36u));
    b->sq = rd(o + 48u);
    b->flags = rt.ram[o];
    if (!ram_ok(hd, 4u))
        return 0;
    b->w = rt.ram[hd];
    b->h = rt.ram[hd + 1];
    return b->w >= 4 && b->w <= 40 && b->h >= 4 && b->h <= 40 &&
           ram_ok(b->sq, (uint32_t)(b->w * b->h) * 16u);
}

static int s_cell, s_x0, s_y0;
static int s_map, s_mw, s_mh;           /* the map is up, its squares */

int bottom_touch(int x, int y)
{
    if (!s_img)
        return 0;
    if (s_chart) {                      /* anywhere: the chart away */
        s_chart = 0;
        return 1;
    }
    if (x < 3 + BTN + 4 && y < 3 + BTN + 4) {
        s_chart = 1;
        return 1;
    }
    if (!s_map)
        return 0;
    x -= s_x0;
    y -= s_y0;
    if (x < 0 || y < 0 || x >= s_cell * s_mw || y >= s_cell * s_mh)
        return 0;
    /* the cursor's own square: CROSS, while the game listens to the cursor
     * (no menu over the board) */
    const uint32_t c = rd(CURSOR);
    if ((int16_t)(c & 0xffffu) == x / s_cell && (int16_t)(c >> 16) == y / s_cell)
        return ps2rt_cursor_live() ? 2 : 1;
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
    /* squares shown (board.md): while a move is chosen or pieces are
     * placed, bit 0x01 of +2 where the piece may go, 0x10 where it may
     * attack; the bits stay behind afterwards. While an SPA's target is
     * chosen, bit 0x40: its range */
    const int moving = (b->flags & (BF_MOVE | BF_PLACE)) != 0;
    const int spa = (b->flags & BF_SPA) != 0;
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
        if (spa && (q[2] & 0x40)) {
            c[0] = 196; c[1] = 96;  c[2] = 236;     /* SPA: violet */
        } else if (moving && (q[2] & 0x10)) {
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
    h = (h ^ (b->flags & (BF_MOVE | BF_PLACE | BF_SPA))) * 16777619u;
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
    static int chart_was;
    if (s_chart != chart_was) {         /* the chart, or the wall again */
        chart_was = s_chart;
        memcpy(s_img, s_img + (s_chart ? 3 : 2) * W * H, W * H * 2);
        send_image(0);
        was.n = -1;
    }
    memset(&now, 0, sizeof now);
    Board b;
    if (!s_chart && board_get(&b)) {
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
