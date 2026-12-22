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
#include "rt.h"
#include "rt_hook.h"
#include "hle.h"
#include <math.h>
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

void hle_0031c6e0(EECtx *ctx)
{
    uint32_t o = ctx->r[4].w[0];
    orig_0031c6e0(ctx);
    if (!(rt.wide > 1.01f) || !ram_ok(o, 256u))
        return;
    uint32_t n = rd(o + S_WINDOW);
    if (!ram_ok(n, 4u))
        return;
    /* the top byte counts the windows as they open */
    uint32_t id = rd(n - 4u) & 0xffffffu;
    const int adv = id == 1u;
    if ((!adv && id != 3u && id != 4u) || !rd(0x005033a0u))
        return;                         /* (no board: not in a battle) */
    float w[2];
    memcpy(w, rt.ram + n - 64u, sizeof w);
    const float dx = id == 3u || (adv && w[0] > 200.0f) ? -80.0f : 80.0f;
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
