/*
 * Camera views nobody sees (002a9e20, the scene's draw call).
 *
 * The game draws its scene once for each of six views whose flags say so:
 * view 0 is the whole screen, the others are panels, each a convex polygon
 * cleared before its picture is drawn and holding it. The talk before a
 * fight ends with the two monsters' masters in a panel each; the panels
 * cover the screen, yet view 0 goes on being drawn under them, a third of
 * that scene's work (and the slowest scene there is). A view that the
 * panels drawn after it cover is marked off for the call.
 *
 * Also, what a view shows between its polygon's sides, less what later
 * panels cover at its sides, is often a strip of the screen. The game
 * tests its objects' boxes against the whole width (00212ec0, hle_vu0.c);
 * during the call that test asks rt_view_hides too, which knows the strip.
 *
 * A view object (views at mgr + 4 * i, mgr at 004877f0): +332 flags (1 on,
 * 4 a panel, 0x200 placed some other
 * way), +352 and +356 where its picture's middle is, from the screen's,
 * +360 and +364 its polygon's offset, +380 the polygon's
 * points (x, y in 640 x 448), +384 how many.
 */
#include "board_map.h"
#include "rt.h"
#include "rt_hook.h"
#include "hle.h"
#include "ps2rt.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define VIEW_MGR  0x004877f0u
#define VIEWS     6u
#define V_FLAGS   332u
#define VF_ON     1u
#define VF_PANEL  4u
#define VF_OTHER  0x200u
#define PTS_MAX   8u
#define SCR_W     640.0f
#define SCR_H     448

static uint32_t rd(uint32_t a)
{
    uint32_t v;
    memcpy(&v, rt.ram + a, 4);
    return v;
}

static int ram_ok(uint32_t a, uint32_t n)
{
    return !(a & 3u) && a >= 0x1000u && a < EE_RAM_SIZE - n;
}

typedef struct Panel {
    uint32_t n;
    float    p[PTS_MAX][2];
} Panel;

static int panel_get(uint32_t v, Panel *q)
{
    uint32_t p = rd(v + 380u);
    q->n = rd(v + 384u);
    if (q->n < 3 || q->n > PTS_MAX || !ram_ok(p, PTS_MAX * 8u) ||
        (rd(v + 360u) | rd(v + 364u)) << 1)
        return 0;
    memcpy(q->p, rt.ram + p, q->n * 8u);
    return 1;
}

/* the panel's span on line y; 0 if it has none */
static int panel_span(const Panel *q, float y, float *x0, float *x1)
{
    int any = 0;
    for (uint32_t i = 0; i < q->n; i++) {
        const float *a = q->p[i], *b = q->p[i + 1 < q->n ? i + 1 : 0];
        float lo = a[1] < b[1] ? a[1] : b[1], hi = a[1] < b[1] ? b[1] : a[1];
        if (!(y >= lo && y <= hi))
            continue;
        float xa = a[0], xb = b[0];
        if (hi > lo)
            xa = xb = a[0] + (b[0] - a[0]) * (y - a[1]) / (b[1] - a[1]);
        if (xb < xa) {
            float t = xa;
            xa = xb;
            xb = t;
        }
        if (!any || xa < *x0)
            *x0 = xa;
        if (!any || xb > *x1)
            *x1 = xb;
        any = 1;
    }
    return any;
}

/* the panels together cover every line of the screen (each is convex) */
static int covered(const Panel *q, uint32_t n)
{
    for (int y = 0; y < SCR_H; y++) {
        float at = 0.0f;
        int more = 1;
        while (more && at < SCR_W) {
            more = 0;
            for (uint32_t i = 0; i < n; i++) {
                float a, b;
                if (panel_span(&q[i], (float)y, &a, &b) && a <= at + 0.01f &&
                    b > at + 0.01f) {
                    at = b;
                    more = 1;
                }
            }
        }
        if (at < SCR_W)
            return 0;
    }
    return 1;
}

/* each view's strip as x / w; the view being drawn is at mgr + 24 */
int rt_view_strips;
static float strip[VIEWS][2];
static uint32_t strip_mgr;

/* a box whose corners have these clip coordinates is outside the strip of
 * the view being drawn: all of them beyond the same side of it */
int rt_view_hides(const float cv[8][4])
{
    uint16_t i;
    memcpy(&i, rt.ram + strip_mgr + 24u, 2);
    if (i >= VIEWS)
        return 0;
    float lo = strip[i][0], hi = strip[i][1];
    int l = 1, r = 1;
    for (int k = 0; k < 8; k++) {
        l &= cv[k][0] < lo * cv[k][3];
        r &= cv[k][0] > hi * cv[k][3];
    }
    return l | r;
}

/* the strip of view i (its polygon own, NULL: the screen), with the n
 * later panels q; middle: where x = 0 is on the screen */
static void strip_make(uint32_t i, const Panel *own, const Panel *q,
                       uint32_t n, float middle)
{
    float lo = SCR_W, hi = 0.0f;
    for (int y = 0; y < SCR_H; y++) {
        float a = 0.0f, b = SCR_W, c, d;
        if (own && !panel_span(own, (float)y, &a, &b))
            continue;
        for (uint32_t k = 0; k < n; k++) {
            if (!panel_span(&q[k], (float)y, &c, &d))
                continue;
            if (c <= a && d > a)
                a = d;
            if (d >= b && c < b)
                b = c;
        }
        if (a >= b)
            continue;
        lo = a < lo ? a : lo;
        hi = b > hi ? b : hi;
    }
    if (lo >= hi)
        return;                 /* nothing: hidden, or left as it is */
    /* two pixels more on either side */
    strip[i][0] = (lo - 2.0f - middle) / (SCR_W / 2.0f);
    strip[i][1] = (hi + 2.0f - middle) / (SCR_W / 2.0f);
}

void hle_002a9e20(EECtx *ctx)
{
    /* the last answer: the panels stay the same for seconds */
    static Panel was[VIEWS], now[VIEWS];
    static uint32_t was_n;
    static int was_covered;
    uint32_t off = 0, n = 0, first = VIEWS, v[VIEWS], at[VIEWS];
    static float mid[VIEWS];
    uint32_t mgr = rd(VIEW_MGR);
    if (!rt.draw_hidden && ram_ok(mgr, VIEWS * 4u)) {
        memset(now, 0, sizeof now);
        for (uint32_t i = 0; i < VIEWS; i++) {
            v[i] = rd(mgr + i * 4u);
            if (!ram_ok(v[i], 400u))
                v[i] = 0;
            if (v[i] && (rd(v[i] + V_FLAGS) & (VF_ON | VF_PANEL)) == (VF_ON | VF_PANEL) &&
                panel_get(v[i], &now[n])) {
                if (!n)
                    first = i;
                at[n++] = i;
            }
        }
        if (n) {
            float m[VIEWS];
            for (uint32_t i = 0; i < VIEWS; i++) {
                uint32_t x = v[i] ? rd(v[i] + 352u) : 0;
                memcpy(&m[i], &x, 4);
            }
            if (n != was_n || memcmp(now, was, sizeof was) || memcmp(m, mid, sizeof m)) {
                memcpy(was, now, sizeof was);
                memcpy(mid, m, sizeof mid);
                was_n = n;
                was_covered = covered(now, n);
                for (uint32_t i = 0, k = 0; i < VIEWS; i++) {
                    strip[i][0] = -1e30f;
                    strip[i][1] = 1e30f;
                    int own = k < n && at[k] == i;
                    if (own)
                        k++;
                    if (v[i] && !(rd(v[i] + V_FLAGS) & VF_OTHER))
                        strip_make(i, own ? &now[k - 1] : NULL, now + k, n - k,
                                   SCR_W / 2.0f + m[i]);
                }
            }
            strip_mgr = mgr;
            rt_view_strips = 1;
            /* only the views before all of the panels */
            for (uint32_t i = 0; was_covered && i < first; i++)
                if (v[i] && rd(v[i] + V_FLAGS) & VF_ON) {
                    rt.ram[v[i] + V_FLAGS] &= (uint8_t)~VF_ON;
                    off |= 1u << i;
                }
        }
    }
    orig_002a9e20(ctx);
    rt_view_strips = 0;
    for (uint32_t i = 0; off >> i; i++)
        if (off >> i & 1u) {
            rt.ram[v[i] + V_FLAGS] |= VF_ON;
            rt.views_hidden++;
        }
}

/* ---- A wider view ----
 *
 * A view object's projection (+136) is made here from its field of view
 * (+336, the width's), near and far (+340, +344) and aspect (+348, which
 * the game sets once, to 640/448) when its flag 8 says they changed: the x
 * scale is 1 / tan(fov / 2), the y scale that times the aspect. With
 * rt.wide the x scale is that much smaller and the y scale as it was: more
 * to see at the sides, and the culling follows, as it comes from the
 * matrix. The 640 pixels then hold a wider picture. */
#define V_FOV      336u
#define V_ASPECT   348u
#define VF_CHANGED 8u

void hle_002b3060(EECtx *ctx)
{
    uint32_t v = ctx->r[4].w[0];
    float fov, asp, f, a;
    if (!(rt.wide > 0.0f) || !ram_ok(v, 400u) || !(rd(v + V_FLAGS) & VF_CHANGED)) {
        orig_002b3060(ctx);
        return;
    }
    memcpy(&fov, rt.ram + v + V_FOV, 4);
    memcpy(&asp, rt.ram + v + V_ASPECT, 4);
    f = 2.0f * atanf(tanf(fov * 0.5f) * rt.wide);
    a = asp * rt.wide;
    memcpy(rt.ram + v + V_FOV, &f, 4);
    memcpy(rt.ram + v + V_ASPECT, &a, 4);
    orig_002b3060(ctx);
    memcpy(rt.ram + v + V_FOV, &fov, 4);
    memcpy(rt.ram + v + V_ASPECT, &asp, 4);
}

/* ---- The info panel ----
 *
 * 0031c6e0 makes a 2D sprite's four corners (+76, x y z w each) when the
 * sprite or its window changed. The windows of the highlighted piece's
 * panel are known by their kinds (docs/ygo/board.md): 1 the Advantage
 * boxes, 3 the player's main box (at 8), 4 the opponent's (at 320). On a
 * wider screen (2D drawn 4:3 in its middle, gs_pica.c) the panel goes to
 * its edges: the player's 80 to the left, the opponent's 80 to the right. */
#define S_WINDOW  52u
#define S_CORNERS 76u

/* a battle is on: the board is one, a piece is on it, and the battle's
 * loop has run since the front end last saw the game leave battles
 * (rt.battle_vsync: 002c81e0 called, the cursor's, or a piece placed or
 * moved; the 3DS clears it at Select Area's sky). The board stays in memory
 * after the battle, through Select Stage, Select Area, the Entrance Hall and
 * the next battle's loading and talk, and so do the pieces but for the flag
 * bm_on asks, which the game clears; 002c81e0 is not called for up to half a minute in a
 * battle (the opponent's turns, a turn's banner) */
static int in_battle(void)
{
    const uint32_t b = rd(0x005033a0u);
    if (!ram_ok(b, 64u) || rd(b + 36u) > 7u)
        return 0;
    /* the pieces placed and their squares (+0x94): a change, with a piece
     * on the board, is a battle's start too -- the Symbols are placed
     * before 002c81e0 first runs (it waits for the cursor to move); the
     * pieces a battle left behind do not change */
    static uint32_t sig_was;
    uint32_t sig = 2166136261u, any = 0;
    for (uint32_t i = 0; i < 32u; i++) {
        const uint32_t p = 0x004fea10u + 0x240u * i;
        const uint32_t on = (uint32_t)bm_on(rt.ram, (int)i);
        any |= on;
        sig = (sig ^ (on ? 0x10000u | (uint32_t)rt.ram[p + 0x94u] << 8 | rt.ram[p + 0x95u] : 0u)) * 16777619u;
    }
    if (sig != sig_was) {
        if (sig_was && any && !rt.battle_vsync)
            rt.battle_vsync = rt.vsync_count | 1u;
        sig_was = sig;
    }
    /* a Symbol killed after both stood: decided, though the pieces keep
     * their flags through the closing talk */
    static int both;
    if (!any)
        both = 0;
    else if (bm_on(rt.ram, 0) && bm_on(rt.ram, 16))
        both = 1;
    else if (both)
        return 0;
    return rt.battle_vsync && any;
}

/* sprites of the windows a battle's choice may have (any but the panels,
 * from x 120 on: the message bars start at the left edge), as they are
 * made: ps2rt_menu_labels names a choice's lines from them */
#define NSEEN 96u
static struct { uint32_t o, n, vsync; } s_seen[NSEEN];
static unsigned s_seen_next;

static void seen(uint32_t o, uint32_t n)
{
    unsigned k = 0;
    while (k < NSEEN && s_seen[k].o != o)
        k++;
    if (k == NSEEN)
        k = s_seen_next++ % NSEEN;
    s_seen[k].o = o;
    s_seen[k].n = n;
    s_seen[k].vsync = rt.vsync_count;
}

/* ---- The lists of monsters (docs/ygo/board.md) ----
 * The windows that show one, by kind, and the windows seen: the record is
 * cleared, or another kind's, when the list is closed. */
enum { CARD_STOCK, CARD_DECK, CARD_COLL, CARD_SHOP, CARD_ENEMY, NCARD };
static const uint32_t s_card_win[NCARD] = { 0xe9u, 0xefu, 0xf4u, 0xd5u, 0x9au };
static uint32_t s_card_node[NCARD];
static int s_selling;                   /* the shop's list is Sell's, not Buy's */

/* the shop's panel right of the list, Buy's and Sell's (as a line is
 * chosen): the two lists share their windows */
void hle_00352c20(EECtx *ctx)
{
    s_selling = 0;
    orig_00352c20(ctx);
}

void hle_00353810(EECtx *ctx)
{
    s_selling = 1;
    orig_00353810(ctx);
}

static int card_up(int k)
{
    const uint32_t n = s_card_node[k];
    return n && ram_ok(n - 64u, 64u) && (rd(n - 4u) & 0xffffffu) == s_card_win[k] &&
           (rd(n - 8u) & 0xffu) == 1u;
}

static uint32_t rd16(uint32_t a)
{
    return a < EE_RAM_SIZE - 2u ? rt.ram[a] | (uint32_t)rt.ram[a + 1u] << 8 : 0xffffu;
}

static uint32_t card_word(uint32_t id, uint32_t lvl, uint32_t exp)
{
    return id < 277u && lvl >= 1u && lvl <= 10u ? 1u | id << 5 | lvl << 16 | exp << 20 : 0u;
}

/* the monster under the cursor in Build Unit (deck and stock), Monster
 * Collection, the Shop and Select Enemy (a battle won), as a slot's word
 * (bit 0 set, 5-13 the monster, 16-19 its level, 20 on its EXP); 0 none.
 * Read as the game's Capability page does (00345820). */
uint32_t ps2rt_card_word(void)
{
    const uint32_t line = rd16(0x004934d2u), list = rd(0x004934b8u);
    if (card_up(CARD_ENEMY)) {
        const uint32_t i = line < 64u ? rt.ram[0x004933b0u + line] : 255u;
        const uint32_t r = i < 32u ? rd(0x004feb60u + 0x240u * i) : 0u;
        return r && ram_ok(r, 40u) ? card_word(rd16(r + 2u), rt.ram[r + 5u], rt.ram[r + 6u]) : 0u;
    }
    const int shop = card_up(CARD_SHOP);
    if (shop && !s_selling) {
        const uint32_t i = line < 256u ? rt.ram[0x004933b0u + line] : 0u;
        return card_word(rd16(rd(0x004934b0u) + 6u * i), 1u, 0u);
    }
    if (shop || card_up(CARD_STOCK)) {
        /* (5 of a kind at most, 2 bytes each: bit 0 owned, 1-7 EXP; level) */
        const uint32_t e = rd16(list + 2u * line), b = 0x00490ce8u + 2u * e;
        return e < 5u * 277u ? card_word(e / 5u, rt.ram[b + 1u] & 15u, rt.ram[b] >> 1) : 0u;
    }
    if (card_up(CARD_DECK)) {
        const uint32_t i = rt.ram[0x004934e7u] + 10u * rt.ram[0x004934e6u];
        const uint32_t w = i < 50u ? rd(0x004900b8u + 4u * i) : 0u;
        return w & 1u ? card_word(w >> 5 & 0x1ffu, w >> 16 & 15u, w >> 20 & 0x7fu) : 0u;
    }
    if (card_up(CARD_COLL))
        return card_word(rd16(list + 2u * line), 1u, 0u);
    return 0;
}

void hle_0031c6e0(EECtx *ctx)
{
    uint32_t o = ctx->r[4].w[0];
    orig_0031c6e0(ctx);
    if (!ram_ok(o, 256u))
        return;
    uint32_t n = rd(o + S_WINDOW);
    if (!ram_ok(n, 4u))
        return;
    /* the top byte counts the windows as they open */
    uint32_t id = rd(n - 4u) & 0xffffffu;
    const int adv = id == 1u;
    float w[2];
    memcpy(w, rt.ram + n - 64u, sizeof w);
    for (unsigned k = 0; k < NCARD; k++)
        if (id == s_card_win[k])
            s_card_node[k] = n;         /* a list of monsters (ps2rt_card_word) */
    if (id == 0u && !in_battle() && w[0] == 8.0f && w[1] == 320.0f)
        rt.scene_dlg_node = n;          /* a scene's dialog (ps2rt_dialog_up) */
    if (w[0] == 80.0f && w[1] == 100.0f && id > 4u)
        rt.msg_node = n;                /* a battle's blue message (ps2rt_dialog_up) */
    else if (w[0] == 96.0f && w[1] == 168.0f && id > 4u)
        rt.sortie_node = n;             /* Select Monster's ("Select monsters for the sortie.") */
    if (id >= 0x100u && id < 0x200u) {
        /* a message box (kinds 0x100 on): up while its window is on the
         * screen, slid below it (y 448) when closed (ps2rt_dialog_up) */
        unsigned k = 0;
        while (k < 4u && rt.dialog_node[k] != n)
            k++;
        if (k == 4u) {
            static unsigned next;
            rt.dialog_node[next++ & 3u] = n;
        }
        return;
    }
    if (!rd(0x005033a0u))
        return;                         /* (no board: not in a battle) */
    const int bar = id == 0x28u || id == 0x29u;     /* the names' bars at the top */
    /* the first battle's tutorial: what Yugi speaks of glows (0x274 "AP"
     * and "+125" ...), copies in a window of their own at the panel's place */
    const int glow = id >= 0x200u && id < 0x280u && in_battle() &&
                     ((w[0] == 0.0f && w[1] == 16.0f) ||
                      (w[1] == 248.0f && (w[0] == 8.0f || w[0] == 320.0f)));
    if (!adv && !bar && !glow && id != 3u && id != 4u) {
        /* (2: the turn's menu, End Turn ...; 0x13: a Yes/No's, OK?; the
         * panels are 1, 3, 4) */
        if ((id == 2u || id == 0x13u || (id > 4u && w[0] >= 120.0f)) && in_battle())
            seen(o, n);
        return;
    }
    if (!(rt.wide > 1.01f))
        return;
    /* to the screen's edges: the player's panel and name's bar left, the
     * opponent's right (the Advantage window with its panel) */
    const float dx = id == 3u || id == 0x28u || (adv && w[0] > 200.0f) || (glow && w[0] < 200.0f)
                         ? -80.0f : 80.0f;
    static struct { uint32_t o; float x; } was[64];
    static unsigned next;
    float c[4][4];
    memcpy(c, rt.ram + o + S_CORNERS, sizeof c);
    unsigned k = 0;
    while (k < 64u && was[k].o != o)
        k++;
    if (k < 64u && was[k].x == c[0][0])
        return;                         /* (moved already, not made anew) */
    for (int i = 0; i < 4; i++)
        c[i][0] += dx;
    memcpy(rt.ram + o + S_CORNERS, c, sizeof c);
    if (k == 64u)
        k = next++ & 63u;
    was[k].o = o;
    was[k].x = c[0][0];
}

/* a message box or a scene's dialog is up: a tap moves it on */
int ps2rt_dialog_up(void)
{
    const uint32_t d = rt.scene_dlg_node;
    if (d && ram_ok(d - 64u, 64u) && !in_battle() && (rd(d - 4u) & 0xffffffu) == 0u &&
        rd(d - 8u) == 1u && rd(d - 64u) == 0x41000000u && rd(d - 60u) == 0x43a00000u)
        return 1;                       /* (a scene's dialog: 8, 320, shown) */
    for (int k = 0; k < 4; k++) {
        const uint32_t n = rt.dialog_node[k];
        float y;
        if (!n || !ram_ok(n - 64u, 64u) || (rd(n - 4u) & 0xffff00u) != 0x100u)
            continue;
        memcpy(&y, rt.ram + n - 60u, 4);
        if (y > 200.0f && y < 440.0f)   /* (at 320; 448 closed; the node */
            return 1;                   /* reused by others, at the top) */
    }
    /* a battle's blue message ("Select monsters for the sortie." 0x142,
     * "Select a spot to place your Symbol." 0x143, "Select a method of
     * monster placement." 0x5c with Manual / Random place, its A the line
     * the cursor is on ...): its window at 80, 100 and shown; waiting for
     * A: the cursor not read, no choice open */
    const uint32_t m = rt.msg_node, so = rt.sortie_node;
    if (so && ram_ok(so - 64u, 64u) && (rd(so - 4u) & 0xffffffu) > 4u && (rd(so - 8u) & 0xffu) == 1u &&
        rd(so - 64u) == 0x42c00000u && rd(so - 60u) == 0x43280000u)
        return 1;                       /* (Select Monster's, at 96, 168: 0x19 the sortie's, ...) */
    if (m && ram_ok(m - 64u, 64u) && (rd(m - 4u) & 0xffffffu) > 4u && (rd(m - 8u) & 0xffu) == 1u &&
        rd(m - 64u) == 0x42a00000u && rd(m - 60u) == 0x42c80000u && !ps2rt_cursor_live() && !ps2rt_choice())
        return 1;
    return 0;
}

/* the turn's banner ("Player Turn", "Enemy Turn"): the battle's phase
 * (0x47a8c8) is 5 while it is up (2 when the player moves) */
int ps2rt_banner_up(void)
{
    return rd(0x005033a0u) && rd(0x0047a8c8u) == 5u && rt.battle_vsync;  /* (in_battle) */
}

/* ---- A battle's choice ----
 * The game takes a choice's controller from a pool (docs/ygo/board.md):
 * open, +4 0x81, +8 1, sane counts; +0xa the lines, +0xc the rows shown,
 * +0x12 the cursor's line, +0x14 its row, +0x16 the top line, +0x22 the
 * lines' height (56 Select Monster's list, 32 Config, 8-31 menus and
 * Yes/No) */
#define POOL      0x00511c28u
#define POOL_END  0x00511fa8u
static unsigned line_h(uint32_t a) { return rt.ram[a + 0x22u] | rt.ram[a + 0x23u] << 8u; }
static int open8(uint32_t a)
{
    const unsigned n = rt.ram[a + 0xau] | rt.ram[a + 0xbu] << 8u;
    return rt.ram[a + 4u] == 0x81u && rt.ram[a + 8u] == 1u && n >= 1u && n <= 255u &&
           rt.ram[a + 0xcu] >= 1u && rt.ram[a + 0xcu] <= 12u;
}

uint32_t ps2rt_choice(void)
{
    if (!in_battle())
        return 0;
    for (uint32_t a = POOL_END; a >= POOL; a -= 0x80u)
        if (open8(a) && line_h(a) >= 8u && line_h(a) < 32u)
            return a;
    return 0;
}

/* the battle's Select Monster list (Manual place: which monster goes
 * first): a controller open with lines 56 high, as the Select Monster
 * before the battle has them (that one is not in the battle) */
uint32_t ps2rt_place_list(void)
{
    if (!in_battle())
        return 0;
    for (uint32_t a = POOL_END; a >= POOL; a -= 0x80u) {
        const int n = rt.ram[a + 0xau] | rt.ram[a + 0xbu] << 8;
        if (open8(a) && line_h(a) == 56u && n >= 1 && n <= 12 && rt.ram[a + 0xcu] >= 1u)
            return a;
    }
    return 0;
}

/* the cursor put on a line by hand (a tap): the line, its row and the top
 * line, the top moved only as far as the line needs */
void ps2rt_choice_goto(uint32_t c, int line)
{
    if (!c || !open8(c))
        return;
    const int n = rt.ram[c + 0xau] | rt.ram[c + 0xbu] << 8, rows = rt.ram[c + 0xcu];
    line = line < 0 ? 0 : line >= n ? n - 1 : line;
    int top = rt.ram[c + 0x16u] | rt.ram[c + 0x17u] << 8;
    if (line < top)
        top = line;
    if (line >= top + rows)
        top = line - rows + 1;
    rt.ram[c + 0x12u] = (uint8_t)line;
    rt.ram[c + 0x13u] = (uint8_t)(line >> 8);
    rt.ram[c + 0x14u] = (uint8_t)(line - top);
    rt.ram[c + 0x15u] = 0;
    rt.ram[c + 0x16u] = (uint8_t)top;
    rt.ram[c + 0x17u] = (uint8_t)(top >> 8);
}

/* Its lines are pictures: the battle's sheet of words (D_SYS.BIN 12), a
 * sprite a line whose +0xbe is the picture's number; it is taken for one
 * of these when the sprite is the picture's size as well. Manual / Random
 * (window kind 0xb6) are pictures of another sheet; a Yes / No's question
 * and answers are text, the game's messages' buffer, each piece after
 * 0x11, x, y (16 bits each) */
static const struct { uint16_t pic, w, h; const char *s; } s_words[] = {
    { 0x13, 88, 16, "Summon" },    { 0x14, 104, 16, "Move" },      { 0x15, 112, 16, "Attack" },
    { 0x16, 48, 16, "SPA" },       { 0x17, 104, 16, "Capability" }, { 0x18, 104, 16, "Land Form" },
    { 0x19, 168, 16, "MAP Info" }, { 0x1a, 96, 16, "End Turn" },
    { 0x1b, 168, 16, "Play Interrupted" }, { 0x1c, 48, 16, "Status" },
    { 0x1d, 56, 16, "Config" },    { 0x61, 48, 16, "End" },        { 0x66, 40, 16, "OK?" },
    { 0x67, 40, 16, "Yes" },       { 0x68, 40, 16, "No" },         { 0xa0, 112, 16, "Unit List" },
    { 0xa1, 112, 16, "Surrender" }, { 0xa5, 64, 16, "Fusion" },    { 0xa6, 112, 16, "Evolve" },
    { 0xa9, 96, 16, "Land Form" }, { 0xaa, 96, 16, "Map" },
    { 0xae, 112, 16, "Attribute Chart" },
};

/* The OK? box (an attack's: "Attack OK?", YES, NO; window kind 0x13, its
 * cursor no choice's controller): up, its cursor's line (0 YES, 1 NO) by
 * the ▼ sprite's row (picture 0x4b), the question its first row's words */
int ps2rt_okbox(int *cur, char *q, int qcap)
{
    if (!in_battle())
        return 0;
    float yok = -1e9f, yyes = -1e9f, yno = -1e9f, ycur = -1e9f;
    char pre[PS2RT_LABEL] = "";
    uint32_t pre_o = 0;
    float pre_y = 0.0f;
    for (unsigned k = 0; k < NSEEN; k++) {
        const uint32_t o = s_seen[k].o, w = s_seen[k].n;
        if (!o || !ram_ok(o, 200u) || !ram_ok(w - 64u, 64u) || rd(o + S_WINDOW) != w ||
            (rd(w - 4u) & 0xffffffu) != 0x13u || (rd(w - 8u) & 0xffu) != 1u)
            continue;
        float cn[4][4];
        memcpy(cn, rt.ram + o + S_CORNERS, sizeof cn);
        const int p = (int)(rd(o + 188u) >> 16), sw = (int)(cn[3][0] - cn[0][0] + 0.5f);
        if (p == 0x66 && sw == 40)
            yok = cn[0][1];
        else if (p == 0x67 && sw == 40)
            yyes = cn[0][1];
        else if (p == 0x68 && sw == 40)
            yno = cn[0][1];
        else if (p == 0x4b && sw == 20)
            ycur = cn[0][1];
        else
            for (unsigned i = 0; i < sizeof s_words / sizeof *s_words; i++)
                if (s_words[i].pic == p && s_words[i].w == sw) {
                    snprintf(pre, sizeof pre, "%s", s_words[i].s);
                    pre_o = o;
                    pre_y = cn[0][1];
                    break;
                }
    }
    if (yok < -1e8f || yyes < -1e8f || yno < -1e8f)
        return 0;
    *cur = ycur > -1e8f && fabsf(ycur - yno) < fabsf(ycur - yyes);
    snprintf(q, (size_t)qcap, "%s%sOK?", pre_o && fabsf(pre_y - yok) < 2.0f ? pre : "",
             pre_o && fabsf(pre_y - yok) < 2.0f ? " " : "");
    return 1;
}

/* the text's pieces: their y and text */
static int text_pieces(int *py, char (*t)[PS2RT_LABEL], int max)
{
    const uint32_t m = rd(0x004fdfd0u);
    if (!ram_ok(m, 0x400u))
        return 0;
    int np = -1, k = 0;
    for (uint32_t a = m + 0x260u; a < m + 0x3f8u; a++) {
        const uint8_t c = rt.ram[a];
        if (c == 0x1fu || c == 0)
            break;
        if (c == 0x11u) {
            if (np + 1 >= max)
                break;
            np++;
            py[np] = rt.ram[a + 3u] | rt.ram[a + 4u] << 8;
            t[np][0] = 0;
            k = 0;
            a += 4u;
            continue;
        }
        if (np < 0 || k >= PS2RT_LABEL - 1)
            continue;
        t[np][k++] = c == 0x91u ? ' ' : c >= 0x20u && c < 0x7fu ? (char)c : ' ';
        t[np][k] = 0;
    }
    return np + 1;
}

int ps2rt_menu_labels(uint32_t since, char (*lab)[PS2RT_LABEL], uint8_t *dim, uint16_t *pic, int max,
                      char *q, int qcap)
{
    q[0] = 0;
    const uint32_t c = ps2rt_choice();
    if (!c)
        return 0;
    const int n = rt.ram[c + 0xau] | rt.ram[c + 0xbu] << 8, rows = rt.ram[c + 0xcu];
    if (n < 1 || n > max || rows != n || n > 12)
        return 0;
    /* the word sprites of the windows on the screen, made lately */
    struct { float y; int i; uint32_t v; uint8_t dim; } got[12];
    int ng = 0, b6 = 0, extra = 0;
    float ok_y = -1e9f;                 /* the "OK?" sprite's row */
    for (unsigned k = 0; k < NSEEN; k++) {
        const uint32_t o = s_seen[k].o, w = s_seen[k].n;
        /* (made as it opened or later: an earlier menu's sprites may
         * still be in the reused window) */
        if (!o || (int32_t)(s_seen[k].vsync - since) < -120 || !ram_ok(o, 200u) ||
            !ram_ok(w - 64u, 64u) || rd(o + S_WINDOW) != w || (rd(w - 8u) & 0xffu) != 1u)
            continue;
        b6 |= (rd(w - 4u) & 0xffffffu) == 0xb6u;
        float cn[4][4];
        memcpy(cn, rt.ram + o + S_CORNERS, sizeof cn);
        if (cn[0][0] < -100.0f || cn[0][0] > 700.0f || cn[0][1] < -100.0f || cn[0][1] > 500.0f)
            continue;                   /* (off the screen) */
        const int p = (int)(rd(o + 188u) >> 16), sw = (int)(cn[3][0] - cn[0][0] + 0.5f),
                  sh = (int)(cn[3][1] - cn[0][1] + 0.5f);
        for (unsigned i = 0; i < sizeof s_words / sizeof *s_words; i++)
            if (s_words[i].pic == p && s_words[i].w == sw && s_words[i].h == sh) {
                if (s_words[i].pic == 0x66) {   /* "OK?": the question */
                    snprintf(q, (size_t)qcap, "%s", s_words[i].s);
                    ok_y = cn[0][1];
                    break;
                }
                /* once a line: the newer sprite (an earlier menu's may
                 * still be in the reused window, at the same place) */
                int again = -1;
                for (int j = 0; j < ng; j++)
                    if (fabsf(got[j].y - cn[0][1]) < 2.0f)
                        again = j;
                if (again >= 0) {
                    if ((int32_t)(s_seen[k].vsync - got[again].v) > 0) {
                        const uint32_t col = rd(o + 140u);
                        got[again].i = (int)i;
                        got[again].v = s_seen[k].vsync;
                        got[again].dim = ((col & 0xffu) + (col >> 8 & 0xffu)) < 0x140u;
                    }
                    break;
                }
                if (ng == 12) {
                    extra = 1;
                    break;
                }
                const uint32_t col = rd(o + 140u);
                got[ng].y = cn[0][1];
                got[ng].i = (int)i;
                got[ng].v = s_seen[k].vsync;
                got[ng].dim = ((col & 0xffu) + (col >> 8 & 0xffu)) < 0x140u;
                ng++;
                break;
            }
    }
    if (ok_y > -1e8f) {
        /* a word on the OK?'s row is its question too ("Attack OK?") */
        for (int j = 0; j < ng; j++)
            if (fabsf(got[j].y - ok_y) < 2.0f) {
                char was_q[64];
                snprintf(was_q, sizeof was_q, "%s", q);
                snprintf(q, (size_t)qcap, "%s %s", s_words[got[j].i].s, was_q);
                got[j--] = got[--ng];
            }
    }
    if (ng == n && !extra) {
        for (int i = 0; i < ng; i++)            /* (by y) */
            for (int j = i + 1; j < ng; j++)
                if (got[j].y < got[i].y) {
                    const float y = got[i].y; const int t = got[i].i; const uint8_t d = got[i].dim;
                    const uint32_t gv = got[i].v;
                    got[i] = got[j];
                    got[j].y = y; got[j].i = t; got[j].dim = d; got[j].v = gv;
                }
        for (int i = 0; i < n; i++) {
            snprintf(lab[i], PS2RT_LABEL, "%s", s_words[got[i].i].s);
            dim[i] = got[i].dim;
            pic[i] = s_words[got[i].i].pic;
        }
        return n;
    }
    if (b6 && n == 2) {
        snprintf(lab[0], PS2RT_LABEL, "Manual place");
        snprintf(lab[1], PS2RT_LABEL, "Random place");
        dim[0] = dim[1] = 0;
        pic[0] = pic[1] = 0;
        return 2;
    }
    /* text: its last n pieces the lines, a line height apart; the rest
     * the question */
    int py[16];
    char t[16][PS2RT_LABEL];
    const int np = text_pieces(py, t, 16), h = rt.ram[c + 0x22u];
    if (np < n || np > 15)
        return 0;
    for (int i = np - n + 1; i < np; i++)
        if (py[i] - py[i - 1] != h)
            return 0;
    int qk = 0;
    for (int i = 0; i < np - n && qk < qcap - 1; i++)
        qk += snprintf(q + qk, (size_t)(qcap - qk), "%s%s", qk ? " " : "", t[i]);
    for (int i = 0; i < n; i++) {
        snprintf(lab[i], PS2RT_LABEL, "%s", t[np - n + i]);
        dim[i] = 0;
        pic[i] = 0;
    }
    return n;
}

/* ---- The battle's cursor ----
 *
 * 002c81e0 moves it: from the buttons and the stick it makes a direction
 * (DIR_X), moves the position and glides to the nearest square's middle.
 * ps2rt_cursor_jump puts it on a square at once. Only where the game would
 * have listened to the stick: it clears the direction there, and leaves the
 * function before that when a menu is open, a piece moves or it is the
 * opponent's turn. */
#define BOARD     0x005033a0u
#define CUR_X     0x004fe940u           /* f32; z at +8 */
#define CUR_GLIDE 0x004fe96bu           /* u8: 1 gliding */
#define CUR_FROM  0x004fe926u           /* s16 column, row of the glide's start; */
#define CUR_TO    0x004fe92cu           /* and its end */
#define DIR_X     0x00493638u
#define MARK_BITS 0x7fc0d1e5u           /* no direction the game makes */

int ps2rt_in_battle(void)
{
    return in_battle();
}

int ps2rt_cursor_live(void)
{
    return rt.cursor_vsync && rt.vsync_count - rt.cursor_vsync < 8u;
}

void ps2rt_cursor_jump(int col, int row)
{
    rt.jump = 0x10000u | (uint32_t)(row & 255) << 8 | (uint32_t)(col & 255);
    rt.jump_vsync = rt.vsync_count;
}

/* may the cursor stand there (0036a670: the kind of the square's ground) */
static int can_stand(uint32_t col, uint32_t row)
{
    uint32_t b = rd(BOARD);
    if (!ram_ok(b, 80u) || rd(b + 36u) > 7u)
        return 0;
    uint32_t h = rd(b + 4u + 4u * rd(b + 36u)), sq = rd(b + 48u);
    if (!ram_ok(h, 4u) || col >= rt.ram[h] || row >= rt.ram[h + 1u])
        return 0;
    sq += (row * rt.ram[h] + col) * 16u;
    if (!ram_ok(sq, 16u) || !rt.ram[sq + 1u])
        return 0;
    uint32_t k = 0x00421610u + 2u * rt.ram[sq + 1u];
    k = (uint32_t)(rt.ram[k] | rt.ram[k + 1u] << 8) + rt.ram[sq];
    return rt.ram[0x00421630u + 4u * k] & 15;
}

void hle_002c81e0(EECtx *ctx)
{
    uint32_t j = rt.jump, was = rd(DIR_X), b;
    const uint32_t mark = MARK_BITS;
    rt.battle_vsync = rt.vsync_count | 1u;
    memcpy(rt.ram + DIR_X, &mark, 4);
    orig_002c81e0(ctx);
    if (rd(DIR_X) != mark)
        rt.cursor_vsync = rt.vsync_count | 1u;  /* (ps2rt_cursor_live) */
    if (!j) {
        if (rd(DIR_X) == mark)
            memcpy(rt.ram + DIR_X, &was, 4);
        return;
    }
    b = rd(BOARD);
    if (rd(DIR_X) == mark || !ram_ok(b, 80u) || rt.ram[b + 69u] == 13) {
        if (rd(DIR_X) == mark)
            memcpy(rt.ram + DIR_X, &was, 4);
        if (rt.vsync_count - rt.jump_vsync > 15u)
            rt.jump = 0;                /* not now */
        return;
    }
    rt.jump = 0;
    if (!can_stand(j & 255u, j >> 8 & 255u))
        return;
    const float x = (float)(j & 255u) * 10.0f + 5.0f, z = (float)(j >> 8 & 255u) * 10.0f + 5.0f;
    memcpy(rt.ram + CUR_X, &x, 4);
    memcpy(rt.ram + CUR_X + 8u, &z, 4);
    /* a glide at its end: the game's next call updates the height, the ring
     * and what is highlighted, as after any other */
    const int16_t to[2] = { (int16_t)(j & 255u), (int16_t)(j >> 8 & 255u) };
    memcpy(rt.ram + CUR_FROM, to, 4);
    memcpy(rt.ram + CUR_TO, to, 4);
    rt.ram[CUR_GLIDE] = 1;
}
