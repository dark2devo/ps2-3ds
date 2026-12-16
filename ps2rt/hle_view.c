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
 * A view object (views at mgr + 4 * i, mgr at 004877f0): +332 flags (1 on,
 * 4 a panel), +360 and +364 its polygon's offset, +380 the polygon's
 * points (x, y in 640 x 448), +384 how many.
 */
#include "rt.h"
#include "rt_hook.h"
#include "hle.h"
#include <string.h>

#define VIEW_MGR  0x004877f0u
#define VIEWS     6u
#define V_FLAGS   332u
#define VF_ON     1u
#define VF_PANEL  4u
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

void hle_002a9e20(EECtx *ctx)
{
    /* the last answer: the panels stay the same for seconds */
    static Panel was[VIEWS], now[VIEWS];
    static uint32_t was_n;
    static int was_covered;
    uint32_t off = 0, n = 0, first = VIEWS, v[VIEWS];
    uint32_t mgr = rd(VIEW_MGR);
    if (!rt.draw_hidden && ram_ok(mgr, VIEWS * 4u)) {
        memset(now, 0, sizeof now);
        for (uint32_t i = 0; i < VIEWS; i++) {
            v[i] = rd(mgr + i * 4u);
            if (!ram_ok(v[i], 400u))
                v[i] = 0;
            if (v[i] && (rd(v[i] + V_FLAGS) & (VF_ON | VF_PANEL)) == (VF_ON | VF_PANEL) &&
                panel_get(v[i], &now[n])) {
                if (!n++)
                    first = i;
            }
        }
        if (n) {
            if (n != was_n || memcmp(now, was, sizeof was)) {
                memcpy(was, now, sizeof was);
                was_n = n;
                was_covered = covered(now, n);
            }
            /* only the views before all of the panels */
            for (uint32_t i = 0; was_covered && i < first; i++)
                if (v[i] && rd(v[i] + V_FLAGS) & VF_ON) {
                    rt.ram[v[i] + V_FLAGS] &= (uint8_t)~VF_ON;
                    off |= 1u << i;
                }
        }
    }
    orig_002a9e20(ctx);
    for (uint32_t i = 0; off >> i; i++)
        if (off >> i & 1u) {
            rt.ram[v[i] + V_FLAGS] |= VF_ON;
            rt.views_hidden++;
        }
}
