/*
 * bottom3ds.c -- the bottom screen: a map of the board in a battle, the
 * game's wall picture otherwise, and a button for the Attributes' chart;
 * while Select Monster is up the highlighted monster's Capability card.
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
#include "board_map.h"
#include "bottom3ds.h"
#include "chart_btn.h"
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
#define BF_ATTACK 0x08u                 /* an attack's target is chosen */
#define HIGHLIT   0x004fe968u           /* s16: the piece the cursor is on */
#define PHASE     0x0047a8c8u           /* 5 a turn's banner */
#define PIECES    0x004fea10u
#define PIECE_SZ  0x240u
#define NPIECES   32
#define D_SYS     3u                    /* the container's slot */
#define OFFSETS   0x00415030u           /* each slot's table of entry offsets */
#define E_WALL    59u                   /* the memory card screens' wall, 640x448 */
#define E_ICONS   13u                   /* the Attributes' icons, images 1-8 */

/* shown, map, wall, chart, card, the wall without the chart's button, the
 * "Next" overlay: W x H RGB565 each */
static u16 *s_img;
static char s_path[128];
#define D_MOJI 12u                      /* the game's letters */
static char s_moji_path[128];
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

/* entry e of the container in slot (its offsets where the game keeps
 * them; malloc), NULL if it cannot be */
static uint8_t *entry_of(uint32_t slot, const char *path, uint32_t e, size_t *len)
{
    uint32_t t = rd(OFFSETS + 4u * slot);
    if (!ram_ok(t, 4u * e + 8u))
        return NULL;
    uint32_t a = rd(t + 4u * e) & 0x7fffffffu, b = rd(t + 4u * e + 4u) & 0x7fffffffu;
    if (b <= a || b - a > (2u << 20))
        return NULL;
    FILE *f = fopen(path, "rb");
    uint8_t *p = f ? malloc(b - a) : NULL;
    if (p && (fseek(f, (long)a, SEEK_SET) || fread(p, 1, b - a, f) != b - a)) {
        free(p);
        p = NULL;
    }
    if (f)
        fclose(f);
    *len = b - a;
    if (p && slot == D_SYS)             /* the 3DS's button letters, as the game has them */
        rt_buttons_patch("\\D_SYS.BIN", path, a, p, b - a);
    return p;
}

static uint8_t *entry(uint32_t e, size_t *len) { return entry_of(D_SYS, s_path, e, len); }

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
#define BTN 18                          /* the button's side, at 3, 3 (as on the card) */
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

/* the button's picture (chart_btn.h: n x n, RGB565 and alpha) over d at x, y */
static void btn_pic(u16 *d, int x, int y, int n, const uint16_t *px, const uint8_t *al)
{
    for (int v = 0; v < n; v++)
        for (int u = 0; u < n; u++) {
            const int a = al[v * n + u];
            if (!a || x + u >= W || y + v >= H)
                continue;
            const u16 p = px[v * n + u], o = d[(y + v) * W + x + u];
            const int c[3] = { p >> 11 << 3, (p >> 5 & 63) << 2, (p & 31) << 3 };
            const int b[3] = { o >> 11 << 3, (o >> 5 & 63) << 2, (o & 31) << 3 };
            d[(y + v) * W + x + u] = rgb((c[0] * a + b[0] * (255 - a)) / 255, (c[1] * a + b[1] * (255 - a)) / 255,
                                         (c[2] * a + b[2] * (255 - a)) / 255);
        }
}

/* the button into the wall (so on every screen); the chart into s_img's
 * fourth picture */
static void chart(u16 *wall)
{
    size_t len = 0;
    uint8_t *e = entry(E_ICONS, &len);
    btn_pic(wall, 3, 3, BTN, chart_btn18_rgb, chart_btn18_a);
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
            wall[y * W + x] = rgb(c[0] / 2, c[1] / 2, c[2] / 2);  /* (dim: the map and card over it) */
        }
    if (!px)
        printf("bottom: no wall picture\n");
    free(e);
    memcpy(s_img + 5 * W * H, wall, W * H * 2);     /* (the card's background) */
    chart(wall);
    memcpy(s_img, wall, W * H * 2);
}

int bottom_init(const char *disc_dir, PrintConsole *con)
{
    s_img = malloc(7 * W * H * 2);
    s_con_off = malloc(W * H * 2);
    if (!s_img || !s_con_off) {
        free(s_img);
        free(s_con_off);
        s_img = NULL;
        return 0;
    }
    snprintf(s_path, sizeof s_path, "%s/D_SYS.BIN", disc_dir);
    snprintf(s_moji_path, sizeof s_moji_path, "%s/D_MOJI.BIN", disc_dir);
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

/* ---- The Capability card (docs/ygo/monsters.md) ----
 * While Select Monster's list is up (on the top screen, as the game has
 * it) the highlighted monster's card is drawn here as the game's
 * Capability page has it. The scene's cursor, the order of the list (a
 * line's slot of the monsters owned), the slots (bit 0 owned, 5-13 the
 * monster, 16-19 its level, 20 on its EXP), the monsters' table (28 bytes
 * each) and the growth a level (signed percent, by growth curve,
 * Attribute, stat and level), as 0038c590 reads them */
#define SEL      0x004934d0u            /* +2 the cursor, +6 lines */
#define ORDER    0x004933b0u
#define SLOTS    0x00492790u
#define MONSTERS 0x00417800u
#define NMON     277
#define GROWTH   0x00421340u
#define SPAS     0x0041ab90u            /* 14 bytes a monster (monsters.md) */
#define RANGES   0x00423b10u            /* 9 rows of 9 bits a range */
#define R_ICON   0x00424280u            /* a range's icon: 8 +, 9 X, 14 square */
#define R_MOVE   0x004215d0u            /* s8: the number shown, Move's */
#define R_ATK    0x004215f0u            /* Attack's */
#define FLAGS    0x0048fde4u            /* the game's flags, a bit each */
#define SORTIE   0x0048ff7eu            /* the battle's monsters, 10 bytes each: bits 6-14 of +0 the monster */
#define POOL     0x00511c28u            /* the choices' controllers */
#define POOL_END 0x00511fa8u

static int u16at(uint32_t a) { return rt.ram[a] | rt.ram[a + 1] << 8; }

/* Select Monster's list is open: a controller of the pool open (+4 0x81,
 * +8 1, sane counts) with lines 56 high (+0x22), 3 of them shown (+0xc) */
static int select_monster(void)
{
    for (uint32_t a = POOL; a <= POOL_END; a += 0x80u) {
        const int n = u16at(a + 0xau);
        if (rt.ram[a + 4u] == 0x81u && rt.ram[a + 8u] == 1u && n >= 1 && n <= 255 &&
            rt.ram[a + 0xcu] == 3u && u16at(a + 0x22u) == 56)
            return 1;
    }
    return 0;
}

/* stat s of a monster at level lvl (0038c590): a level's growth each */
static int grow(int v, const uint8_t *m, int s, int lvl)
{
    for (int k = 0; k < lvl - 1 && k < 9; k++) {
        const int p = (int8_t)rt.ram[GROWTH + (uint32_t)(((8 * m[22] + (m[1] & 15)) * 9 + s) * 9 + k)];
        v = (v + (p < 0 ? p * v - 99 : p * v + 99) / 100) & 0xffff;
    }
    return v;
}

/* the monsters' names: 0x1f between them, the first the monster 0's
 * (D_MESS, where the game loaded it) */
static uint32_t s_names;
static const char *s_key = "Happy Lover\x1f";

static uint32_t names_at(void)
{
    const size_t k = strlen(s_key);
    if (s_names && !memcmp(rt.ram + s_names, s_key, k))
        return s_names;
    s_names = 0;
    for (uint32_t a = 0x100000u; a + k < EE_RAM_SIZE; a++) {
        const uint8_t *p = memchr(rt.ram + a, 'H', EE_RAM_SIZE - k - a);
        if (!p)
            break;
        a = (uint32_t)(p - rt.ram);
        if (!memcmp(p, s_key, k)) {
            s_names = a;
            break;
        }
    }
    return s_names;
}

static void mon_name(int id, char *o, size_t cap)
{
    uint32_t a = names_at();
    o[0] = 0;
    if (!a)
        return;
    for (int i = 0; i < id && a < EE_RAM_SIZE - 1; a++)
        i += rt.ram[a] == 0x1f;
    size_t n = 0;
    for (; a < EE_RAM_SIZE && rt.ram[a] != 0x1f && rt.ram[a] && n + 1 < cap; a++)
        if (rt.ram[a] >= 32 && rt.ram[a] < 127)
            o[n++] = (char)rt.ram[a];
    o[n] = 0;
}

/* a string in the game's memory, its address (0 none) */
static uint32_t find(const char *k, size_t n)
{
    for (uint32_t a = 0x100000u; a + n < EE_RAM_SIZE; a++) {
        const uint8_t *p = memchr(rt.ram + a, k[0], EE_RAM_SIZE - n - a);
        if (!p)
            break;
        a = (uint32_t)(p - rt.ram);
        if (!memcmp(p, k, n))
            return a;
    }
    return 0;
}

/* a message file's table: u16 a message, its string at the entry's own
 * address plus the value; the entry of the monster 0's message, found from
 * its text and checked by the monster 34's */
static uint32_t at_entry(uint32_t e, int id)
{
    const uint32_t q = e + 2u * (uint32_t)id;
    return q + (uint32_t)u16at(q);
}
static int is_entry(uint32_t e, const char *k0, const char *k34)
{
    return e && e + 600 < EE_RAM_SIZE && at_entry(e, 0) < EE_RAM_SIZE - 64 &&
           !memcmp(rt.ram + at_entry(e, 0), k0, strlen(k0)) &&
           at_entry(e, 34) < EE_RAM_SIZE - 64 &&
           !memcmp(rt.ram + at_entry(e, 34), k34, strlen(k34));
}
static uint32_t table(uint32_t *cache, const char *k0, const char *k34)
{
    if (is_entry(*cache, k0, k34))
        return *cache;
    *cache = 0;
    const uint32_t a = find(k0, strlen(k0));
    for (uint32_t e = a > 0x8000u ? a - 0x8000u : 0; a && e < a; e += 2)
        if (is_entry(e, k0, k34))
            return *cache = e;
    return 0;
}

/* the SPA's name (0) or text (1) of a monster, the game's codes made
 * ASCII: 0x91 a space, 0x1d a new line, 0x0f the numbers given in turn,
 * 0x80 an opening quote */
static void spa_text(int which, int id, const int *num, char *o, size_t cap)
{
    static uint32_t s_tab[2];
    static const char *const k0[2] = { "Heart Beam\x1f",
        "Helps\x91" "1\x91monster\x1dwithin\x91" "Effect\x91Range\x1drecover\x91\x0f\x91PP.\x1f" };
    static const char *const k34[2] = { "Perfect Block\x1f", "Neutralizes\x91" "an\x91" "enemy" };
    const uint32_t e = table(&s_tab[which], k0[which], k34[which]);
    size_t n = 0;
    int k = 0;
    o[0] = 0;
    if (!e)
        return;
    for (uint32_t a = at_entry(e, id); a < EE_RAM_SIZE && n + 8 < cap; a++) {
        const uint8_t c = rt.ram[a];
        if (c == 0x1f || !c)
            break;
        if (c == 0x0f)
            n += (size_t)snprintf(o + n, cap - n, "%d", num[k < 1 ? k++ : 1]);
        else if (c == 0x91)
            o[n++] = ' ';
        else if (c == 0x1d)
            o[n++] = '\n';
        else if (c == 0x80)
            o[n++] = '"';
        else if (c >= 32 && c < 127)
            o[n++] = (char)c;
    }
    o[n] = 0;
}

/* the console's 8 x 8 font, k times as large */
static void glyphs(u16 *d, int x, int y, int k, const char *s, u16 c)
{
    const ConsoleFont *f = &s_con->font;
    for (; *s; s++, x += 8 * k) {
        const int ch = (unsigned char)*s - f->asciiOffset;
        if (!f->gfx || ch < 0 || ch >= f->numChars)
            continue;
        const uint8_t *g = f->gfx + 8 * ch;
        for (int r = 0; r < 8 * k; r++)
            for (int q = 0; q < 8 * k; q++)
                if (g[r / k] >> (7 - q / k) & 1)
                    dot(d, x + q, y + r, c);
    }
}

/* glyphs as the game's pages letter them: a black shadow, the colour
 * from top (a) to bottom (b) */
static void gtext(u16 *d, int x, int y, int k, const char *s, const int a[3], const int b[3])
{
    const ConsoleFont *f = &s_con->font;
    for (; *s; s++, x += 8 * k) {
        const int ch = (unsigned char)*s - f->asciiOffset;
        if (!f->gfx || ch < 0 || ch >= f->numChars)
            continue;
        const uint8_t *g = f->gfx + 8 * ch;
        for (int r = 0; r < 8 * k; r++)
            for (int q = 0; q < 8 * k; q++)
                if (g[r / k] >> (7 - q / k) & 1)
                    dot(d, x + q + 1, y + r + 1, 0);
        for (int r = 0; r < 8 * k; r++) {
            const int u = r * 256 / (8 * k - 1);
            const u16 c = rgb(a[0] + (b[0] - a[0]) * u / 256, a[1] + (b[1] - a[1]) * u / 256,
                              a[2] + (b[2] - a[2]) * u / 256);
            for (int q = 0; q < 8 * k; q++)
                if (g[r / k] >> (7 - q / k) & 1)
                    dot(d, x + q, y + r, c);
        }
    }
}

static void fill(u16 *d, int x0, int y0, int x1, int y1, u16 c)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            dot(d, x, y, c);
}


static const char *const s_attr[8] = { "LIGHT", "DARK", "FIRE", "WATER", "EARTH", "WIND", "WOOD",
                                       "THUNDER" };
static const int s_attr_icon[8] = { 7, 8, 1, 5, 3, 4, 2, 6 };          /* E_ICONS' */
static const char *const s_type[21] = {
    "", "Fairy", "Fiend", "Zombie", "Spellcaster", "Warrior", "Beast-Warrior", "Dragon",
    "Sea Serpent", "Dinosaur", "Machine", "Rock", "Reptile", "Beast", "Winged Beast", "Fish",
    "Insect", "Plant", "Thunder", "Aqua", "Pyro" };

/* a range's icon (R_ICON): a yellow square with a + , an X or a square */
static void range_icon(u16 *d, int x, int y, int kind)
{
    const u16 face = rgb(246, 246, 128), ink = rgb(44, 44, 44);
    fill(d, x, y, x + 11, y + 11, face);
    for (int i = 2; i < 9; i++)
        switch (kind) {
        case 9:  dot(d, x + i, y + i, ink); dot(d, x + 10 - i, y + i, ink); break;
        case 14: dot(d, x + i, y + 2, ink); dot(d, x + i, y + 8, ink);
                 dot(d, x + 2, y + i, ink); dot(d, x + 8, y + i, ink); break;
        default: dot(d, x + 5, y + i, ink); dot(d, x + i, y + 5, ink); break;
        }
}

/* a range's grid (RANGES): n x n squares of c pixels, the middle n of the
 * 9; on_rgb where the range reaches, the middle square the monster's */
static void range_grid(u16 *d, int x, int y, int code, int n, int c, u16 on, int lit)
{
    const int o = (9 - n) / 2;
    for (int r = 0; r < n; r++) {
        const int bits = code < 0 ? 0 : u16at(RANGES + 18u * (uint32_t)code + 2u * (uint32_t)(r + o));
        for (int q = 0; q < n; q++) {
            /* (the game's: light lines, dark squares) */
            const u16 sq = lit && bits >> (q + o) & 1 ? on : lit ? rgb(64, 64, 64) : rgb(40, 40, 40);
            fill(d, x + q * c, y + r * c, x + (q + 1) * c + 1, y + (r + 1) * c + 1,
                 lit ? rgb(220, 220, 220) : rgb(110, 110, 110));
            fill(d, x + q * c + 1, y + r * c + 1, x + (q + 1) * c, y + (r + 1) * c, sq);
        }
    }
}

#define CARD_BTN 18                     /* the chart's button on the card, at 3, 1 */

/* the card of a slot's monster into s_img's fifth picture */
static void card(uint32_t w)
{
    u16 *d = s_img + 4 * W * H;
    const int id = (int)(w >> 5 & 0x1ffu), lvl = (int)(w >> 16 & 15u), exp = (int)(w >> 20);
    const uint8_t *m = rt.ram + MONSTERS + 28u * (uint32_t)(id < NMON ? id : 0);
    const uint8_t *sp = rt.ram + SPAS + 14u * (uint32_t)(id < NMON ? id : 0);
    const uint8_t *cap = rt.ram + MONSTERS + 28u * (278u + (m[17] & 15u));
    const int pp = grow(m[4] | m[5] << 8, m, 2, lvl), at = grow(m[6] | m[7] << 8, m, 0, lvl);
    const int df = grow(m[8] | m[9] << 8, m, 1, lvl), ap = grow(m[10] | m[11] << 8, m, 3, lvl);
    const int pap = grow(m[12] | m[13] << 8, m, 4, lvl), mp = grow(m[14] | m[15] << 8, m, 5, lvl);
    const int e = m[1] & 7, mv = m[2] & 0x1f, ak = m[3] & 0x1f;
    const int spa_ap = sp[8] | sp[9] << 8, uses = sp[10], sc = sp[6] & 0x1f;
    /* the SPA there (00391510): from the level in the code's top 4 bits,
     * or with the game's flag 1124 */
    const int spa = spa_ap && (lvl >= sp[11] >> 4 || (rt.ram[FLAGS + 1124 / 8] >> (1124 % 8) & 1));
    /* the colours of the game's page (its 0..197 brightened to 0..246) */
    static const int white[3] = { 250, 250, 246 }, grey[3] = { 200, 200, 196 };
    static const int ytop[3] = { 250, 250, 240 }, ybot[3] = { 246, 246, 48 };
    static const int gtop[3] = { 236, 246, 240 }, gbot[3] = { 95, 240, 95 };
    static const int otop[3] = { 255, 236, 140 }, obot[3] = { 240, 130, 12 };
    static const int dim[3] = { 150, 146, 136 };
    const u16 ink = rgb(250, 250, 246);
    char s[256];
    memcpy(d, s_img + 5 * W * H, W * H * 2);    /* the bottom screen's wall */
    /* the chart's button, smaller, at the top left (CARD_BTN); the title
     * right of it */
    btn_pic(d, 3, 1, CARD_BTN, chart_btn18_rgb, chart_btn18_a);
    gtext(d, 30, 2, 2, "Capability", otop, obot);
    fill(d, 0, 19, W, 21, rgb(28, 46, 37));
    /* the name in its black bar, the Attribute, the type */
    mon_name(id, s, sizeof s);
    const int big = (int)strlen(s) * 16 <= 180;
    fill(d, 4, 23, 190, 41, 0);
    gtext(d, 8, big ? 24 : 28, big ? 2 : 1, s, white, white);
    size_t len = 0;
    uint8_t *ic = entry(E_ICONS, &len);
    icon(d, ic, len, s_attr_icon[e], 18, 52, 1);
    free(ic);
    gtext(d, 34, 46, 1, s_attr[e], white, grey);
    gtext(d, 106, 46, 1, m[0] < 21 ? s_type[m[0]] : "", white, grey);
    /* the level, the numbers (at this level, before cards and Symbols) */
    gtext(d, 8, 60, 1, "Level", ytop, ybot);
    snprintf(s, sizeof s, "%d", lvl);
    gtext(d, 50, 56, 2, s, ytop, ybot);
    gtext(d, 74, 60, 1, "EXP", ytop, ybot);
    snprintf(s, sizeof s, "%d", exp);
    gtext(d, 102, 60, 1, s, white, white);
    gtext(d, 128, 60, 1, "Next", ytop, ybot);
    snprintf(s, sizeof s, "%d", 100 - exp > 0 ? 100 - exp : 0);
    gtext(d, 166, 60, 1, s, white, white);
    static const int stc[6][3] = { { 240, 95, 95 },  { 246, 220, 60 }, { 246, 220, 60 },
                                   { 102, 246, 111 }, { 128, 135, 246 }, { 102, 246, 111 } };
    const struct { const char *k; int v, x, y, c; } st[6] = {
        { "AP", ap, 8, 74, 3 }, { "+AP", pap, 64, 74, 5 }, { "MP", mp, 130, 74, 4 },
        { "PP", pp, 8, 88, 0 }, { "AT", at, 72, 88, 1 }, { "DF", df, 130, 88, 2 } };
    for (int i = 0; i < 6; i++) {
        gtext(d, st[i].x, st[i].y, 1, st[i].k, white, stc[st[i].c]);
        snprintf(s, sizeof s, "%d", st[i].v);
        gtext(d, st[i].x + 8 * (int)strlen(st[i].k) + 4, st[i].y, 1, s, white, white);
    }
    /* the capsule (the rank's record after the monsters): navy, a light
     * and a darker grey-green line round it */
    fill(d, 196, 23, W - 6, 98, rgb(166, 199, 166));
    fill(d, 198, 25, W - 8, 96, rgb(111, 151, 128));
    fill(d, 199, 26, W - 9, 95, rgb(23, 35, 103));
    gtext(d, 210, 29, 1, "Capsule info", white, white);
    static const char rank[] = "SABCD";
    gtext(d, 206, 49, 1, "Rank", white, grey);
    snprintf(s, sizeof s, "%c", rank[(m[17] & 15) < 5 ? m[17] & 15 : 4]);
    gtext(d, 252, 42, 2, s, white, grey);
    gtext(d, 206, 66, 1, "PP", white, stc[0]);
    snprintf(s, sizeof s, "%d", cap[4] | cap[5] << 8);
    gtext(d, 230, 66, 1, s, white, white);
    gtext(d, 206, 80, 1, "DF", white, stc[2]);
    snprintf(s, sizeof s, "%d", cap[8] | cap[9] << 8);
    gtext(d, 230, 80, 1, s, white, white);
    fill(d, 4, 101, W - 4, 103, rgb(28, 46, 37));
    /* Move, Attack, SPA: the icon and number, the grid (00348850) */
    gtext(d, 8, 106, 1, "Move", ytop, ybot);
    range_icon(d, 44, 104, rt.ram[R_ICON + mv]);
    snprintf(s, sizeof s, "%d", (int8_t)rt.ram[R_MOVE + mv]);
    gtext(d, 58, 106, 1, s, white, white);
    range_grid(d, 8, 118, mv, 9, 6, rgb(95, 95, 191), 1);
    gtext(d, 76, 106, 1, "Attack", ytop, ybot);
    range_icon(d, 126, 104, rt.ram[R_ICON + ak]);
    snprintf(s, sizeof s, "%d", (int8_t)rt.ram[R_ATK + ak]);
    gtext(d, 140, 106, 1, s, white, white);
    range_grid(d, 76, 118, ak, 7, 7, rgb(191, 95, 95), 1);
    gtext(d, 160, 106, 1, "SPA", spa ? ytop : dim, spa ? ybot : dim);
    range_grid(d, 160, 118, spa ? sc : -1, 7, 7, rgb(95, 191, 119), spa);
    gtext(d, 218, 120, 1, "SPA Uses", spa ? gtop : dim, spa ? gbot : dim);
    gtext(d, 218, 140, 1, "SPA AP", spa ? gtop : dim, spa ? gbot : dim);
    if (spa) {
        snprintf(s, sizeof s, "%d/%d", uses, uses);
        gtext(d, W - 10 - 8 * (int)strlen(s), 130, 1, s, white, white);
        snprintf(s, sizeof s, "%d", spa_ap);
        gtext(d, W - 10 - 8 * (int)strlen(s), 150, 1, s, white, white);
    } else {
        gtext(d, W - 18, 130, 1, "-", dim, dim);
        gtext(d, W - 18, 150, 1, "-", dim, dim);
    }
    /* the SPA's name and text in the game's black box: the amount (+4) and
     * the turns (the code's low 4 bits) in its blanks, the other way round
     * for 201 (003471f0) */
    fill(d, 4, 176, W - 4, H - 3, 0);
    if (spa) {
        int num[2] = { sp[4] | sp[5] << 8, sp[11] & 15 };
        if (id == 201) {
            const int x = num[0];
            num[0] = num[1];
            num[1] = x;
        }
        spa_text(0, id, num, s, sizeof s);
        glyphs(d, 12, 181, 1, s, ink);
        spa_text(1, id, num, s, sizeof s);
        int y = 193, x = 12;            /* (4 lines at most) */
        for (const char *c = s; *c && y < H - 12; c++) {
            if (*c == '\n' || x > W - 20) {
                y += 11;
                x = 12;
                if (*c == '\n')
                    continue;
            }
            const char g[2] = { *c, 0 };
            glyphs(d, x, y, 1, g, ink);
            x += 8;
        }
    } else
        glyphs(d, 12, 181, 1, spa_ap ? "SPA: not yet at this level" : "No SPA",
               rgb(dim[0], dim[1], dim[2]));
}

/* ---- A battle's choice, drawn here when a tap opened it ----
 * The game's menu stays on the top screen; when the choice opened just
 * after a tap (the cursor's square, or a line of a choice drawn here) it
 * is drawn here too, over the map darkened, as the game draws it: its
 * lines named by ps2rt_menu_labels, the battle's words its own pictures,
 * text in the game's letters. A tap on a line puts the game's cursor
 * there (ps2rt_choice_goto) and presses A; beside it, B */
static char s_lab[12][PS2RT_LABEL], s_q[160];
static int s_ok;                        /* the lines are the OK? box's (no controller) */
static uint8_t s_dim[12];
static uint16_t s_pic[12];             /* a line's word picture (D_SYS.BIN 12), 0 text */
static int s_nlab, s_mcur, s_my0, s_mx0, s_mx1;
static uint32_t s_mctl;                 /* the lines' controller (0 the OK? box) */
static int s_mb_h = 17;                 /* a line: the game's, at the top screen's size */
#define MB_H s_mb_h
#define MB_GAP 0

/* the game's own letters (D_MOJI.BIN: 12 x 26 glyphs, 4 bits a pixel, the
 * left pixel in the high nibble, a glyph a character code); the game shows
 * them twice as wide, so here a glyph's pixel across is a pixel and its two
 * rows one: 13 rows, the letters' tops 4 rows down */
#define M_GLYPH 156u
static uint8_t *s_moji;
static size_t s_mojilen;
static uint8_t s_mw_of[128];

static const uint8_t *moji_glyph(unsigned c)
{
    if (!s_moji && s_moji_path[0]) {
        s_moji = entry_of(D_MOJI, s_moji_path, 0, &s_mojilen);
        if (!s_moji)
            s_moji_path[0] = 0;
    }
    if (!s_moji || c < 32 || c >= 128 || (c + 1) * M_GLYPH > s_mojilen)
        return NULL;
    return s_moji + c * M_GLYPH;
}

/* a letter's advance: its last column with ink, and a column between */
static int moji_adv(unsigned c)
{
    const uint8_t *g = moji_glyph(c);
    if (!g)
        return 8;
    if (!s_mw_of[c]) {
        int last = -1;
        for (int i = 0; i < 12 * 26; i++)
            if ((i & 1 ? g[i >> 1] & 15 : g[i >> 1] >> 4) && i % 12 > last)
                last = i % 12;
        s_mw_of[c] = (uint8_t)(last < 0 ? 3 : last + 1);
    }
    return s_mw_of[c];
}

static int mtext_w(const char *s)
{
    int w = 0;
    for (; *s; s++)
        w += moji_adv((unsigned char)*s);
    return w;
}

/* s in the game's letters from x, its letters' tops at y: a dark shadow,
 * then the colour from top (a) to bottom (b), each pixel as much as its
 * ink; the console's letters when the font is not there */
static void gtext(u16 *d, int x, int y, int k, const char *s, const int a[3], const int b[3]);
static void mtext(u16 *d, int x, int y, const char *s, const int a[3], const int b[3])
{
    if (!moji_glyph('A')) {
        gtext(d, x, y, 1, s, a, b);
        return;
    }
    for (; *s; x += moji_adv((unsigned char)*s), s++) {
        const uint8_t *g = moji_glyph((unsigned char)*s);
        if (!g)
            continue;
        for (int pass = 0; pass < 2; pass++)
            for (int r = 0; r < 13; r++) {
                const int u = r * 256 / 12;
                const int col[3] = { a[0] + (b[0] - a[0]) * u / 256, a[1] + (b[1] - a[1]) * u / 256,
                                     a[2] + (b[2] - a[2]) * u / 256 };
                for (int q = 0; q < 12; q++) {
                    int v = 0;
                    for (int h = 0; h < 2; h++) {
                        const int i = (2 * r + h) * 12 + q;
                        const int t = i & 1 ? g[i >> 1] & 15 : g[i >> 1] >> 4;
                        /* (the values are a palette's steps: their bits
                         * the ink, 1 faint, 5 a stroke, 15 full) */
                        const int ink = __builtin_popcount((unsigned)t) * 6;
                        v = ink > v ? (ink > 15 ? 15 : ink) : v;
                    }
                    const int X = x + q + !pass, Y = y + r - 4 + !pass;   /* (the shadow 1 down and right) */
                    if (!v || X < 0 || X >= W || Y < 0 || Y >= H)
                        continue;
                    const u16 o = d[Y * W + X];
                    const int ob[3] = { (o >> 11) << 3, ((o >> 5) & 63) << 2, (o & 31) << 3 };
                    int c[3];
                    for (int j = 0; j < 3; j++) {
                        const int fg = pass ? col[j] : ob[j] / 4;
                        c[j] = (fg * v + ob[j] * (15 - v)) / 15;
                    }
                    d[Y * W + X] = rgb(c[0], c[1], c[2]);
                }
            }
    }
}

/* p broken at spaces into lines of at most px pixels (the game's letters) */
static int wrap(const char *p, char (*o)[64], int px)
{
    int nl = 0;
    while (*p && nl < 3) {
        int len = (int)strlen(p), cut = 0, w = 0;
        while (cut < len && cut < 63 && w + moji_adv((unsigned char)p[cut]) <= px)
            w += moji_adv((unsigned char)p[cut++]);
        if (cut < len) {
            int sp = cut;
            while (sp > 0 && p[sp] != ' ')
                sp--;
            if (sp)
                cut = sp;
        }
        memcpy(o[nl], p, (size_t)cut);
        o[nl++][cut] = 0;
        p += cut;
        while (*p == ' ')
            p++;
    }
    return nl;
}

/* the battle's sheet of words (D_SYS.BIN 12: 4-bit pictures, greys from
 * white to black, colour 0 the key), read once */
#define E_WORDS 12u
static uint8_t *s_wsheet;
static size_t s_wlen;

/* picture i of a q_ sheet (4 bits a pixel), as q_image_n */
static const uint8_t *q4_image(const uint8_t *e, size_t len, uint32_t i, int *w, int *h,
                               const uint8_t **pal)
{
    if (len < 24 || e[0] != 'q' || e[1] != '_')
        return NULL;
    uint32_t n = (uint32_t)(e[2] | e[3] << 8), off, nc;
    if (i >= n || 4u + 16u * n + 4u > len)
        return NULL;
    memcpy(&off, e + 4 + 16 * i, 4);
    *w = e[12 + 16 * i] | e[13 + 16 * i] << 8;
    *h = e[14 + 16 * i] | e[15 + 16 * i] << 8;
    memcpy(&nc, e + 4 + 16 * n, 4);
    const uint32_t bank = 16u * e[8 + 16 * i];      /* (the picture's 16 colours) */
    *pal = e + 8 + 16 * n + 2 * bank;
    if (nc < 16 || nc > 256 || bank + 16u > nc || 8u + 16u * n + 2u * nc > len || off > len ||
        ((size_t)*w * (size_t)*h + 1) / 2 > len - off)
        return NULL;
    return e + off;
}

static int word_w(int pic)
{
    int w = 0, h = 0;
    const uint8_t *pal;
    if (!s_wsheet)
        s_wsheet = entry(E_WORDS, &s_wlen);
    if (!s_wsheet || pic <= 0 || !q4_image(s_wsheet, s_wlen, (uint32_t)pic, &w, &h, &pal))
        return 0;
    return w / 2;
}

/* a word at half its size, as the top screen shows it (640 x 448 in 320 x
 * 240): 2 x 2 of its pixels a pixel, over d, its greys times tint/256 */
static void word_draw(u16 *d, int x, int y, int pic, const int tint[3])
{
    int w = 0, h = 0;
    const uint8_t *pal, *px;
    if (!s_wsheet || !(px = q4_image(s_wsheet, s_wlen, (uint32_t)pic, &w, &h, &pal)))
        return;
    for (int v = 0; v + 1 < h; v += 2)
        for (int u = 0; u + 1 < w; u += 2) {
            int n = 0, c[3], sum[3] = { 0, 0, 0 };
            for (int k = 0; k < 4; k++) {
                const int i = (v + (k >> 1)) * w + u + (k & 1);
                const int p = i & 1 ? px[i >> 1] >> 4 : px[i >> 1] & 15;
                if (!p || p >= 12)
                    continue;           /* the key */
                pal_rgb(pal, p, c);
                for (int j = 0; j < 3; j++)
                    sum[j] += c[j];
                n++;
            }
            if (!n)
                continue;
            const int X = x + u / 2, Y = y + v / 2;
            if (X < 0 || X >= W || Y < 0 || Y >= H)
                continue;
            const u16 o = d[Y * W + X];
            const int ob[3] = { (o >> 11) << 3, ((o >> 5) & 63) << 2, (o & 31) << 3 };
            int rgbv[3];
            for (int j = 0; j < 3; j++) {
                const int fg = sum[j] / n * tint[j] / 256;
                rgbv[j] = (fg * n + ob[j] * (4 - n)) / 4;
            }
            d[Y * W + X] = rgb(rgbv[0] > 255 ? 255 : rgbv[0], rgbv[1] > 255 ? 255 : rgbv[1],
                               rgbv[2] > 255 ? 255 : rgbv[2]);
        }
}

/* a label's width at the top screen's size: the word's picture, else 8
 * pixels a letter */
static int label_w(int i)
{
    const int w = s_pic[i] ? word_w(s_pic[i]) : 0;
    return w ? w : mtext_w(s_lab[i]);
}


static void menu_layout(void)
{
    char ql[3][64];
    const int nq = s_q[0] ? wrap(s_q, ql, W - 40) : 0;
    int wmax = 0;
    for (int i = 0; i < s_nlab; i++)
        wmax = label_w(i) > wmax ? label_w(i) : wmax;
    for (int i = 0; i < nq; i++)
        wmax = mtext_w(ql[i]) > wmax ? mtext_w(ql[i]) : wmax;
    /* the line as high as on the top screen: the choice's (+0x22, of the
     * game's 448 lines) at 240 / 448 */
    const uint32_t c = s_mctl;
    const int gh = c ? u16at(c + 0x22u) : 0;
    s_mb_h = gh ? gh * 240 / 448 : 17;
    s_mb_h = s_mb_h < 15 ? 15 : s_mb_h > 22 ? 22 : s_mb_h;
    int bw = wmax + 48;
    bw = bw < 120 ? 120 : bw > W - 16 ? W - 16 : bw;
    s_mx0 = (W - bw) / 2;
    s_mx1 = s_mx0 + bw;
    /* in the middle of the screen, as the game's on the top one */
    const int h = 8 + (nq ? nq * 12 + 8 : 0) + s_nlab * (MB_H + MB_GAP) + 6;
    s_my0 = (H - h) / 2;
    if (s_my0 < 4)
        s_my0 = 4;
}

/* the line at y on the buttons, -1 none; the button's top */
static int menu_button_y(int i)
{
    char ql[3][64];
    const int nq = s_q[0] ? wrap(s_q, ql, W - 40) : 0;
    return s_my0 + 8 + (nq ? nq * 12 + 8 : 0) + i * (MB_H + MB_GAP);
}

/* the game's cursor: a gold arrow pointing down and right */
static void cursor_arrow(u16 *d, int x, int y)
{
    for (int r = 0; r < 9; r++)
        for (int q = 0; q <= 8 - r; q++) {
            const int edge = q == 0 || q == 8 - r || r == 0;
            dot(d, x + q + r / 2, y + r, edge ? rgb(70, 44, 6) : rgb(236 - r * 8, 196 - r * 12, 90 - r * 8));
        }
}

/* as the game draws a choice (on the top screen at its size): an opaque
 * dark brown box in a dull gold border with a thin grey line inside, the
 * letters silver over a dark shadow, the cursor's line a brown-gold band
 * fading to the right */
static void menu_draw(u16 *d)
{
    static const int sil_a[3] = { 236, 236, 230 }, sil_b[3] = { 150, 146, 138 };
    static const int dim_a[3] = { 128, 118, 104 }, dim_b[3] = { 96, 88, 76 };
    static const int t_lit[3] = { 255, 250, 236 }, t_nrm[3] = { 226, 222, 212 }, t_dim[3] = { 120, 112, 100 };
    char ql[3][64];
    const int nq = s_q[0] ? wrap(s_q, ql, W - 40) : 0;
    const int x0 = s_mx0, x1 = s_mx1, y0 = s_my0, y1 = menu_button_y(s_nlab) + 6;
    fill(d, x0, y0, x1, y1, rgb(16, 10, 2));                        /* the edge */
    fill(d, x0 + 1, y0 + 1, x1 - 1, y1 - 1, rgb(88, 66, 24));       /* the border */
    fill(d, x0 + 1, y0 + 1, x1 - 1, y0 + 2, rgb(116, 92, 40));
    fill(d, x0 + 1, y1 - 2, x1 - 1, y1 - 1, rgb(62, 44, 12));
    fill(d, x0 + 4, y0 + 4, x1 - 4, y1 - 4, rgb(140, 134, 112));    /* the grey line */
    fill(d, x0 + 5, y0 + 5, x1 - 5, y1 - 5, rgb(30, 16, 0));
    fill(d, x0 + 6, y0 + 6, x1 - 6, y1 - 6, rgb(58, 32, 0));        /* the inside */
    for (int i = 0; i < nq; i++)
        mtext(d, (x0 + x1) / 2 - mtext_w(ql[i]) / 2, y0 + 10 + i * 12, ql[i], sil_a, sil_b);
    for (int i = 0; i < s_nlab; i++) {
        const int y = menu_button_y(i), on = i == s_mcur;
        if (on) {
            for (int x = x0 + 6; x < x1 - 6; x++) {
                const int t = (x - x0 - 6) * 256 / (x1 - x0 - 12);
                const int a = 256 - t;
                for (int v = y + 1; v < y + MB_H - 1 && v < y1 - 6; v++)
                    d[v * W + x] = rgb((58 * (256 - a) + 132 * a) / 256, (32 * (256 - a) + 88 * a) / 256,
                                       (0 * (256 - a) + 18 * a) / 256);
            }
            cursor_arrow(d, x0 + 9, y + MB_H / 2 - 4);
        }
        const int tx = x0 + 24, ty = y + MB_H / 2 - 4;
        if (s_pic[i] && word_w(s_pic[i]))
            word_draw(d, tx, ty, s_pic[i], s_dim[i] ? t_dim : on ? t_lit : t_nrm);
        else
            mtext(d, tx, ty, s_lab[i], s_dim[i] ? dim_a : sil_a, s_dim[i] ? dim_b : sil_b);
    }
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
static int s_map, s_mw, s_mh;           /* the map is up, its squares (as shown) */
static int s_quarter;                   /* it is turned as the view is (bm_quarter) */
static int s_foe;                       /* the opponent's piece whose reach it shows, 0 none */
static uint8_t s_reach[40 * 40];        /* that: BM_MOVE, BM_ATTACK */
static int s_card;                      /* the Capability card is up */
static uint32_t s_tap_v;                /* a tap's press of A, its vsync | 1 */
static int s_next;                      /* a dialog is up: "Next", a tap anywhere is A */

int bottom_touch(int x, int y)
{
    if (!s_img)
        return 0;
    if (s_next) {                       /* a dialog: on with it */
        s_tap_v = rt.vsync_count | 1u;
        return 2;
    }
    if (s_chart) {                      /* anywhere: the chart away */
        s_chart = 0;
        return 1;
    }
    /* the map's squares win over the button's finger room: a 16x10 board
     * (Area 2's third stage) starts at y 25, under the room's edge */
    const int on_map = s_map && !s_card && !s_nlab && x >= s_x0 && y >= s_y0 &&
                       x < s_x0 + s_cell * s_mw && y < s_y0 + s_cell * s_mh &&
                       (x >= 3 + BTN + 2 || y >= 3 + BTN + 2);
    if (s_card ? x < 3 + CARD_BTN + 16 && y < 1 + CARD_BTN + 3
               : !on_map && x < 3 + BTN + 10 && y < 3 + BTN + 10) {   /* (a finger's room) */
        s_chart = 1;
        return 1;
    }
    if (!s_map)
        return 0;
    if (s_nlab && s_ok) {
        /* the OK? box: the line under its cursor A; the other, the cursor
         * up or down to it and A (BOTTOM_UP_A, BOTTOM_DOWN_A); beside, B */
        for (int i = 0; i < 2; i++) {
            const int y0 = menu_button_y(i);
            if (x >= s_mx0 && x < s_mx1 && y >= y0 && y < y0 + MB_H) {
                s_tap_v = rt.vsync_count | 1u;
                return i == s_mcur ? 2 : i < s_mcur ? BOTTOM_UP_A : BOTTOM_DOWN_A;
            }
        }
        if (x >= s_mx0 && x < s_mx1 && y >= s_my0 && y < menu_button_y(2) + 6)
            return 1;
        s_tap_v = rt.vsync_count | 1u;
        return 6;
    }
    if (s_nlab) {
        /* the choice drawn here: a line, the cursor there and A; beside
         * it, B */
        const uint32_t c = s_mctl;
        for (int i = 0; c && i < s_nlab; i++) {
            const int y0 = menu_button_y(i);
            if (x >= s_mx0 && x < s_mx1 && y >= y0 && y < y0 + MB_H) {
                ps2rt_choice_goto(c, (rt.ram[c + 0x16u] | rt.ram[c + 0x17u] << 8) + i);
                s_tap_v = rt.vsync_count | 1u;
                return 2;
            }
        }
        if (x >= s_mx0 && x < s_mx1 && y >= s_my0 && y < menu_button_y(s_nlab) + 6)
            return 1;                   /* (the box, its question) */
        s_tap_v = rt.vsync_count | 1u;
        return 6;
    }
    x -= s_x0;
    y -= s_y0;
    if (x < 0 || y < 0 || x >= s_cell * s_mw || y >= s_cell * s_mh)
        return 0;
    /* the board's square there */
    const int odd = s_quarter & 1;
    float fc = (float)(x / s_cell) + 0.5f, fr = (float)(y / s_cell) + 0.5f;
    bm_turn_back(s_quarter, (float)(odd ? s_mh : s_mw), (float)(odd ? s_mw : s_mh), &fc, &fr);
    const int col = (int)fc, row = (int)fr;
    /* the cursor's own square: CROSS, while the game listens to the cursor
     * (no menu over the board) */
    const uint32_t c = rd(CURSOR);
    if ((int16_t)(c & 0xffffu) == col && (int16_t)(c >> 16) == row) {
        if (!ps2rt_cursor_live())
            return 1;
        s_tap_v = rt.vsync_count | 1u;
        return 2;
    }
    ps2rt_cursor_jump(col, row);
    return 1;
}

/* the quarter the 3D view is turned by, for the map to follow: while the
 * game listens to the cursor, and for a second after, in which the view may
 * be turning (it does not listen then); an attack's scene, the opponent's
 * turn have views of their own */
static void quarter_update(void)
{
    static uint32_t live, phase;
    if (ps2rt_cursor_live()) {
        live = rt.vsync_count;
        phase = rd(PHASE);
    } else if (rt.vsync_count - live > 60u || rd(PHASE) != phase || rt.ram[rd(BOARD) + 69u] == 5) {
        return;
    }
    const int q = bm_quarter(rt.ram);
    if (q >= 0)
        s_quarter = q;
}

/* the cursor on a summoned monster of the opponent's, and nothing of the
 * game's own marked: where it can go and attack (s_foe, s_reach) */
static void foe_update(const Board *b)
{
    const int i = (int16_t)(rd(HIGHLIT) & 0xffffu);
    const int cx = (int16_t)(rd(CURSOR) & 0xffffu), cy = (int16_t)(rd(CURSOR) >> 16);
    int c, r;
    s_foe = 0;
    if (i <= 16 || i >= NPIECES || (b->flags & (BF_MOVE | BF_PLACE | BF_SPA | BF_ATTACK)) ||
        !bm_on(rt.ram, i) || !bm_summoned(rt.ram, i) ||
        !bm_at(rt.ram, i, b->w, b->h, &c, &r) || c != cx || r != cy)
        return;                         /* (kept highlighted on an empty square) */
    s_foe = i;
    memset(s_reach, 0, (size_t)(b->w * b->h));
    bm_range(rt.ram, rt.ram + b->sq, b->w, b->h, i, BM_MOVE, s_reach);
    bm_range(rt.ram, rt.ram + b->sq, b->w, b->h, i, BM_ATTACK, s_reach);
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
    const int mw = s_quarter & 1 ? b->h : b->w, mh = s_quarter & 1 ? b->w : b->h;
    int cw = (W - 8) / mw, ch = (H - 8) / mh;
    s_cell = cw < ch ? cw : ch;
    s_x0 = (W - s_cell * mw) / 2;
    s_y0 = (H - s_cell * mh) / 2;
    /* a wide one (13x17 turned by a quarter): beside the chart's button */
    if (s_x0 < 3 + BTN + 2 && s_y0 < 3 + BTN + 2)
        s_x0 = 3 + BTN + 2 < W - 4 - s_cell * mw ? 3 + BTN + 2 : W - 4 - s_cell * mw;
    memcpy(map, s_img + 2 * W * H, W * H * 2);
    /* squares shown (board.md): while a move is chosen or pieces are
     * placed, bit 0x01 of +2 where the piece may go, 0x10 where it may
     * attack; the bits stay behind afterwards. While an SPA's target is
     * chosen, bit 0x40: its range */
    const int moving = (b->flags & (BF_MOVE | BF_PLACE)) != 0;
    const int spa = (b->flags & BF_SPA) != 0;
    /* an attack's target chosen: its squares only (bit 0x10; the move's
     * bits are left from before) */
    const int attack = !spa && (b->flags & BF_ATTACK) != 0;
    /* layered as the 3D board shows them: the square (its terrain, or the
     * start area's blue while pieces are placed: +3 bit 0x02), a move's
     * square a little smaller on it, an attack's smaller still, so the
     * move's shows round it */
    const int place = (b->flags & BF_PLACE) != 0;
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
        if (place && (q[3] & 2)) {      /* the start area: the terrain tinted blue-violet */
            c[0] = (c[0] + 130) / 2;
            c[1] = (c[1] + 90) / 2;
            c[2] = (c[2] + 250) / 2;
        }
        /* the higher the lighter; blocked squares dark */
        int f = 170 + (hi > lo ? ((int8_t)q[12] - lo) * 110 / (hi - lo) : 60);
        if (q[2] & 0x20)
            f = f * 2 / 5;
        float mx = (float)(i % b->w) + 0.5f, my = (float)(i / b->w) + 0.5f;
        bm_turn(s_quarter, (float)b->w, (float)b->h, &mx, &my);
        u16 *d = map + (s_y0 + (int)my * s_cell) * W + s_x0 + (int)mx * s_cell;
        const u16 in = rgb(c[0] * f / 256, c[1] * f / 256, c[2] * f / 256);
        const u16 ln = rgb(c[0] * f / 420, c[1] * f / 420, c[2] * f / 420);
        for (int y = 0; y < s_cell; y++)
            for (int x = 0; x < s_cell; x++)
                d[y * W + x] = x && y ? in : ln;
        /* the marks over it, each inset (k1 the move's, k2 the attack's) */
        const int k1 = s_cell >= 10 ? 2 : 1, k2 = s_cell >= 10 ? s_cell / 4 + 1 : 2;
        static const int mv[3] = { 70, 170, 236 }, ak[3] = { 236, 150, 56 }, sp[3] = { 196, 96, 236 };
        const int *mark[2] = { NULL, NULL };
        int k_at = k2;
        if (spa && (q[2] & 0x40))
            mark[1] = sp;                           /* SPA: violet */
        else if (attack) {
            if (q[2] & 0x10)
                mark[1] = ak, k_at = k1;            /* attack: orange, alone */
        } else {
            if (moving && (q[2] & 1))
                mark[0] = mv;                       /* move: blue */
            if (moving && (q[2] & 0x10))
                mark[1] = ak;                       /* attack: orange */
            if (s_foe && (s_reach[i] & BM_MOVE))
                mark[0] = mv;                       /* the opponent's, the same */
            if (s_foe && (s_reach[i] & BM_ATTACK))
                mark[1] = ak;
        }
        for (int m = 0; m < 2; m++) {
            const int *mc = mark[m];
            const int k = m ? k_at : k1;
            if (!mc)
                continue;
            const u16 mi = rgb(mc[0] * f / 256, mc[1] * f / 256, mc[2] * f / 256);
            const u16 ml = rgb(mc[0] * f / 380, mc[1] * f / 380, mc[2] * f / 380);
            for (int y = k; y <= s_cell - k; y++)
                for (int x = k; x <= s_cell - k; x++)
                    d[y * W + x] = x == k || y == k || x == s_cell - k || y == s_cell - k ? ml : mi;
        }
    }
    if (s_nlab) {                       /* a choice over it */
        for (int i = 0; i < W * H; i++)
            map[i] = (u16)((map[i] >> 1) & 0x7bef);
        menu_layout();
        menu_draw(map);
    }
}

static uint32_t board_hash(const Board *b)
{
    uint32_t h = 2166136261u ^ (uint32_t)(b->w << 8 | b->h);
    for (int i = 0; i < b->w * b->h; i++) {
        const uint8_t *q = rt.ram + b->sq + 16 * i;
        h = (h ^ (uint32_t)(q[1] | q[2] << 8 | q[12] << 16 | (q[3] & 2u) << 24)) * 16777619u;
    }
    h = (h ^ (b->flags & (BF_MOVE | BF_PLACE | BF_SPA | BF_ATTACK))) * 16777619u;
    h = (h ^ (uint32_t)(s_quarter << 8 | s_foe)) * 16777619u;
    for (int i = 0; s_foe && i < b->w * b->h; i++)
        h = (h ^ s_reach[i]) * 16777619u;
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
    /* Select Area's sky: the game is out of battles, whatever the board
     * and the pieces in memory say (ps2rt_in_battle) */
    static unsigned skies;
    if (gs_pica_skies() != skies) {
        skies = gs_pica_skies();
        rt.battle_vsync = 0;
    }
    /* a list of monsters: the highlighted one's card, drawn again when it
     * changes */
    static uint32_t card_w;
    int fresh = 0;
    s_card = 0;
    if (!s_chart) {
        uint32_t w;
        if (select_monster()) {
            const int line = u16at(SEL + 2u), slot = rt.ram[ORDER + (uint32_t)line];
            w = slot < 64 ? rd(SLOTS + 4u * (uint32_t)slot) : 0;
        } else {
            w = ps2rt_card_word();      /* Build Unit, Collection, Shop, Select Enemy */
        }
        if (w & 1u) {
            s_card = 1;
            if (w != card_w) {
                card_w = w;
                card(w);
                fresh = 1;
            }
        }
    }
    /* a dialog: what is shown, half dark, "Next" in the middle */
    const int next = ps2rt_dialog_up() || ps2rt_banner_up();
    if (next && !s_next) {
        const u16 *from = s_img + (s_map ? 1 : s_chart ? 3 : s_card ? 4 : 2) * W * H;
        u16 *d = s_img + 6 * W * H;
        for (int i = 0; i < W * H; i++)
            d[i] = (u16)((from[i] >> 1) & 0x7bef);
        static const int sil_a[3] = { 255, 250, 236 }, sil_b[3] = { 196, 180, 140 };
        const int bw = 96, bh = 30, x0 = (W - bw) / 2, y0 = (H - bh) / 2;
        fill(d, x0, y0, x0 + bw, y0 + bh, rgb(16, 10, 2));             /* as the menus */
        fill(d, x0 + 1, y0 + 1, x0 + bw - 1, y0 + bh - 1, rgb(88, 66, 24));
        fill(d, x0 + 4, y0 + 4, x0 + bw - 4, y0 + bh - 4, rgb(140, 134, 112));
        fill(d, x0 + 5, y0 + 5, x0 + bw - 5, y0 + bh - 5, rgb(58, 32, 0));
        mtext(d, x0 + (bw - mtext_w("Next")) / 2, y0 + bh / 2 - 3, "Next", sil_a, sil_b);
    }
    s_next = next;
    /* the picture: the "Next" overlay, the chart, the card or the wall */
    static int shown = 2;
    const int want = s_next ? 6 : s_chart ? 3 : s_card ? 4 : 2;
    if (want != shown || (fresh && want == 4)) {
        shown = want;
        memcpy(s_img, s_img + want * W * H, W * H * 2);
        send_image(0);
        was.n = -1;
    }
    /* a battle's choice: drawn here when it opened just after a tap here
     * (its A, or B), until it closes; Manual / Random place, and the
     * question that comes by itself when none of the player's pieces can do
     * more ("No more of your pieces ..."), whenever they are open */
    static uint32_t ch_c, ch_v;
    static int mirror;
    const uint32_t ch = s_card ? 0 : ps2rt_choice();
    if (ch != ch_c) {
        ch_c = ch;
        ch_v = rt.vsync_count;
        mirror = ch && s_tap_v && rt.vsync_count - s_tap_v < 240u;
    }
    s_nlab = 0;
    s_mctl = 0;
    if (ch && !mirror && ps2rt_menu_labels(ch_v, s_lab, s_dim, s_pic, 12, s_q, sizeof s_q) == 2 &&
        (!strcmp(s_lab[0], "Manual place") || strstr(s_q, "No more of your pieces")))
        mirror = 1;
    if (mirror) {
        s_nlab = ps2rt_menu_labels(ch_v, s_lab, s_dim, s_pic, 12, s_q, sizeof s_q);
        s_mcur = s_nlab ? (rt.ram[ch + 0x14u]) : 0;
        s_mctl = s_nlab ? ch : 0;
    }
    /* the battle's Select Monster (Manual place: which monster goes
     * first): its lines here, the monsters' names (a line's slot,
     * ORDER, of the battle's monsters, SORTIE, as 002bd450 reads it;
     * slot 0 the Symbol), dim once on the board (the slot's piece, the
     * same number) */
    const uint32_t pl = s_nlab || s_card ? 0 : ps2rt_place_list();
    if (pl) {
        const int n = u16at(pl + 0xau), rows = rt.ram[pl + 0xcu], top = u16at(pl + 0x16u);
        for (int i = 0; i < rows && top + i < n && s_nlab < 12; i++) {
            const int slot = rt.ram[ORDER + (uint32_t)(top + i)];
            if (slot == 0)
                snprintf(s_lab[s_nlab], PS2RT_LABEL, "Symbol");
            else
                mon_name(u16at(SORTIE + 10u * (uint32_t)(slot & 31)) >> 6 & 0x1ff, s_lab[s_nlab], PS2RT_LABEL);
            const uint32_t pc = PIECES + PIECE_SZ * (uint32_t)(slot & 15);
            s_dim[s_nlab] = slot < 16 && rt.ram[pc + 0x157u] && (int8_t)rt.ram[pc + 0x95u] >= 0;
            s_pic[s_nlab] = 0;
            s_nlab++;
        }
        snprintf(s_q, sizeof s_q, "Select Monster");
        s_mcur = rt.ram[pl + 0x14u];
        s_mctl = s_nlab ? pl : 0;
    }
    /* the OK? box (an attack's, with no choice's controller: its cursor
     * the ▼ sprite's row, ps2rt_okbox): drawn here as a choice too when it
     * opened just after a tap's A here */
    static int ok_was, ok_m;
    int okcur = 0;
    char okq[64];
    const int okup = !ch && !s_card && ps2rt_okbox(&okcur, okq, sizeof okq);
    if (okup && !ok_was)
        ok_m = s_tap_v && rt.vsync_count - s_tap_v < 240u;
    ok_was = okup;
    s_ok = okup && ok_m;
    if (s_ok) {
        s_nlab = 2;
        snprintf(s_lab[0], PS2RT_LABEL, "Yes");
        snprintf(s_lab[1], PS2RT_LABEL, "No");
        s_dim[0] = s_dim[1] = 0;
        s_pic[0] = 0x67, s_pic[1] = 0x68;
        snprintf(s_q, sizeof s_q, "%s", okq);
        s_mcur = okcur;
    }
    uint32_t mk = (uint32_t)(s_nlab << 8 | s_mcur) * 2654435761u;
    for (int i = 0; i < s_nlab; i++)
        mk = (mk ^ (uint32_t)(s_pic[i] << 1 | s_dim[i]) ^ (uint32_t)(uint8_t)s_lab[i][0] << 20) * 16777619u;
    mk ^= (uint32_t)(uint8_t)s_q[0] << 24;
    memset(&now, 0, sizeof now);
    Board b;
    if (!s_next && !s_chart && !s_card && board_get(&b)) {
        /* (a battle on: the board and pieces stay after one) */
        if (ps2rt_in_battle()) {
            quarter_update();
            foe_update(&b);
            uint32_t h = board_hash(&b) ^ mk;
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
        } else {
            s_quarter = 0;              /* (the next battle's view) */
        }
    }
    s_map = now.image;
    if (now.image) {
        s_mw = s_quarter & 1 ? b.h : b.w;
        s_mh = s_quarter & 1 ? b.w : b.h;
    }
    if (now.image && !s_nlab) {         /* (under a choice: the map alone) */
        const float c = (float)s_cell;
        /* one piece a square: the game keeps a stand-in in the last slot
         * (31) on a square of another (a summon, a piece it looks at), and
         * it would be drawn as the opponent's */
        uint8_t taken[40 * 40 / 8] = { 0 };
        for (int i = 0; i < NPIECES; i++) {
            uint32_t p = PIECES + PIECE_SZ * (uint32_t)i;
            if (!bm_on(rt.ram, i))      /* (nor one that was killed) */
                continue;
            float x = rdf(p + 0x20u) * 0.1f, z = rdf(p + 0x28u) * 0.1f;
            if (!(x > 0.0f && x < (float)b.w && z > 0.0f && z < (float)b.h))
                continue;
            const int at = (int)z * b.w + (int)x;
            if (taken[at >> 3] & (1 << (at & 7)))
                continue;
            taken[at >> 3] |= (uint8_t)(1 << (at & 7));
            bm_turn(s_quarter, (float)b.w, (float)b.h, &x, &z);
            x = (float)s_x0 + x * c;
            z = (float)s_y0 + z * c;
            /* the Symbol a diamond, the monsters discs */
            int k = i % 16 ? GSPICA_DISC : GSPICA_DIAMOND;
            float r = c * (i % 16 ? 0.40f : 0.60f);
            /* the player's that can do no more this turn: darker */
            const int spent = !(b.flags & BF_PLACE) && bm_spent(rt.ram, i);
            add(&now, k, x, z, r, spent ? 0x80989898u : 0x80ffffffu);
            add(&now, k, x, z, r - 1.6f, i >= 16 ? 0x803038f0u : spent ? 0x808a4c1cu : 0x80ff8c30u);
        }
        int cx = (int16_t)(rd(CURSOR) & 0xffffu), cy = (int16_t)(rd(CURSOR) >> 16);
        if (cx >= 0 && cx < b.w && cy >= 0 && cy < b.h) {
            float x = (float)cx + 0.5f, y = (float)cy + 0.5f;
            bm_turn(s_quarter, (float)b.w, (float)b.h, &x, &y);
            add(&now, GSPICA_FRAME, (float)s_x0 + x * c, (float)s_y0 + y * c, c * 0.5f + 1.0f, 0x8000f0ffu);
        }
    }
    if (memcmp(&now, &was, sizeof now)) {
        was = now;
        ps2rt_gs_call(set_call, &now, sizeof now);
    }
}
