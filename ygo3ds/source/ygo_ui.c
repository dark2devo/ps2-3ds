// Yu-Gi-Oh! CMC: the title screen and main menu; see ygo_ui.h.

#include "ygo_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ygo_tex.h"

// The PS2 shows its 640x448 frame at 4:3, so one of its pixels is
// (4/3) / (640/448) as wide as it is tall. The 3DS's pixels are square.
#define PS2_PAR (448.0f * 4.0f / (640.0f * 3.0f))
// The PS2's 448 lines to the top screen's 240.
#define PS2_TO_TOP (240.0f / 448.0f)

#define SYS_LOGO    24
#define SYS_START   25
#define SYS_MENU_BG 59
#define SYS_BUTTONS 112

// The order the menu lists its items in, and where each one's art is in
// D_SYS 112: item k's normal button is images 2k (top strip) and 2k+1
// (bottom strip), the highlighted one images 16+2k and 17+2k.
const char* const kUiMenuNames[UI_MENU_ITEMS] = {
    "New Game", "Continue", "Load", "Campaign Mode",
    "Free Battle Mode", "Versus Mode", "Sound Mode", "Options",
};
static const int kMenuArt[UI_MENU_ITEMS] = {6, 7, 5, 0, 1, 2, 3, 4};

// One decoded sheet image, straight RGBA.
typedef struct {
    int      w, h;
    uint8_t* px;
} Rgba;

static int decodeImage(const uint8_t* b, uint32_t len, int i, Rgba* out)
{
    YgoTexImage r;

    if (ygoTexImage(b, len, i, &r)) return -1;
    out->w = r.w;
    out->h = r.h;
    out->px = malloc((size_t)r.w * r.h * 4 + 1);
    if (!out->px) return -1;
    if (ygoTexDecode(b, len, i, 1, out->px)) {
        free(out->px);
        out->px = NULL;
        return -1;
    }
    return 0;
}

// Box-filter resample of the (cx, cy, cw, ch) part of src to dw x dh,
// premultiplied. Fractional source spans are weighted by their coverage.
static int resample(const Rgba* src, int cx, int cy, int cw, int ch, int dw,
                    int dh, UiImage* out)
{
    float* tmp = malloc((size_t)cw * dh * 4 * sizeof(float));
    float  sy = (float)ch / dh, sx = (float)cw / dw;
    int    x, y;

    out->w = dw;
    out->h = dh;
    out->px = malloc((size_t)dw * dh * 4);
    if (!tmp || !out->px) {
        free(tmp);
        free(out->px);
        out->px = NULL;
        return -1;
    }
    // Vertical: premultiply and average each column's span of rows.
    for (y = 0; y < dh; y++) {
        float a = y * sy, b = (y + 1) * sy;
        int   i0 = (int)a, i1 = (int)ceilf(b);

        if (i1 > ch) i1 = ch;
        for (x = 0; x < cw; x++) {
            float acc[4] = {0, 0, 0, 0};
            int   i;

            for (i = i0; i < i1; i++) {
                const uint8_t* p = src->px + 4 * ((size_t)(cy + i) * src->w + cx + x);
                float lo = a > i ? a : (float)i;
                float hi = b < i + 1 ? b : (float)(i + 1);
                float w = (hi - lo) * p[3] / 255.0f;

                acc[0] += w * p[0];
                acc[1] += w * p[1];
                acc[2] += w * p[2];
                acc[3] += (hi - lo) * p[3];
            }
            for (i = 0; i < 4; i++)
                tmp[4 * ((size_t)y * cw + x) + i] = acc[i] / sy;
        }
    }
    // Horizontal.
    for (x = 0; x < dw; x++) {
        float a = x * sx, b = (x + 1) * sx;
        int   i0 = (int)a, i1 = (int)ceilf(b);

        if (i1 > cw) i1 = cw;
        for (y = 0; y < dh; y++) {
            float    acc[4] = {0, 0, 0, 0};
            uint8_t* o = out->px + 4 * ((size_t)y * dw + x);
            int      i;

            for (i = i0; i < i1; i++) {
                const float* p = tmp + 4 * ((size_t)y * cw + i);
                float lo = a > i ? a : (float)i;
                float hi = b < i + 1 ? b : (float)(i + 1);
                int   k;

                for (k = 0; k < 4; k++) acc[k] += (hi - lo) * p[k];
            }
            for (i = 0; i < 4; i++) {
                float v = acc[i] / sx + 0.5f;
                o[i] = v >= 255.0f ? 255 : (uint8_t)v;
            }
        }
    }
    free(tmp);
    return 0;
}

// Premultiplied src over the RGB frame at (x, y), scaled by alpha/256.
static void blend(uint8_t* frame, const UiImage* img, int x0, int y0,
                  int alpha)
{
    int x, y;

    for (y = 0; y < img->h; y++) {
        int fy = y0 + y;

        if (fy < 0 || fy >= UI_H) continue;
        for (x = 0; x < img->w; x++) {
            const uint8_t* s = img->px + 4 * ((size_t)y * img->w + x);
            uint8_t*       d;
            int            fx = x0 + x, a, k;

            if (fx < 0 || fx >= UI_W || !s[3]) continue;
            d = frame + 3 * (fy * UI_W + fx);
            a = s[3] * alpha >> 8;
            for (k = 0; k < 3; k++) {
                int v = (s[k] * alpha >> 8) + d[k] * (255 - a) / 255;

                d[k] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
    }
}

static void gradient(uint8_t* frame, const uint8_t top[3],
                     const uint8_t bottom[3])
{
    int x, y, k;

    for (y = 0; y < UI_H; y++) {
        uint8_t c[3];

        for (k = 0; k < 3; k++)
            c[k] = (uint8_t)(top[k] + (bottom[k] - top[k]) * y / (UI_H - 1));
        for (x = 0; x < UI_W; x++)
            memcpy(frame + 3 * (y * UI_W + x), c, 3);
    }
}

// The smallest rectangle holding every pixel with alpha.
static void alphaBox(const Rgba* r, int* x0, int* y0, int* x1, int* y1)
{
    int x, y;

    *x0 = r->w;
    *y0 = r->h;
    *x1 = *y1 = 0;
    for (y = 0; y < r->h; y++)
        for (x = 0; x < r->w; x++)
            if (r->px[4 * ((size_t)y * r->w + x) + 3]) {
                if (x < *x0) *x0 = x;
                if (y < *y0) *y0 = y;
                if (x + 1 > *x1) *x1 = x + 1;
                if (y + 1 > *y1) *y1 = y + 1;
            }
    if (*x1 <= *x0 || *y1 <= *y0) {
        *x0 = *y0 = 0;
        *x1 = r->w;
        *y1 = r->h;
    }
}

static int iround(float v)
{
    return (int)(v + 0.5f);
}

static uint8_t* readSheet(const YgoDisc* d, int entry, uint32_t* len,
                          char* err, int errSize)
{
    uint8_t* b = ygoDiscRead(d, "D_SYS.BIN", entry, len);

    if (!b)
        snprintf(err, errSize, "D_SYS.BIN entry %d: read failed", entry);
    else if (ygoTexCount(b, *len) < 1) {
        snprintf(err, errSize, "D_SYS.BIN entry %d: not a Q_/q_ sheet", entry);
        free(b);
        b = NULL;
    }
    return b;
}

// Title: the logo (cropped to its art) fitted above the START line, on a
// dark gradient; the START line itself is drawn each frame.
static int loadTitle(YgoUi* ui, const YgoDisc* d, char* err, int errSize)
{
    static const uint8_t top[3] = {4, 6, 18}, bottom[3] = {26, 10, 36};
    const int boxW = UI_W - 8, boxH = 198, boxY = 6;
    uint8_t*  b;
    uint32_t  len;
    Rgba      logo, start;
    UiImage   img;
    int       x0, y0, x1, y1, dw, dh, rc;
    float     s, w;

    b = readSheet(d, SYS_LOGO, &len, err, errSize);
    if (!b) return -1;
    rc = decodeImage(b, len, 0, &logo);
    free(b);
    if (rc) {
        snprintf(err, errSize, "D_SYS.BIN entry %d: decode failed", SYS_LOGO);
        return -1;
    }
    alphaBox(&logo, &x0, &y0, &x1, &y1);
    w = (x1 - x0) * PS2_PAR;
    s = (float)boxH / (y1 - y0);
    if (w * s > boxW) s = boxW / w;
    dw = iround(w * s);
    dh = iround((y1 - y0) * s);
    rc = resample(&logo, x0, y0, x1 - x0, y1 - y0, dw, dh, &img);
    free(logo.px);
    ui->titleBg = malloc(UI_W * UI_H * 3);
    if (rc || !ui->titleBg) {
        free(img.px);
        snprintf(err, errSize, "out of memory (title)");
        return -1;
    }
    gradient(ui->titleBg, top, bottom);
    blend(ui->titleBg, &img, (UI_W - dw) / 2, boxY + (boxH - dh) / 2, 256);
    free(img.px);

    b = readSheet(d, SYS_START, &len, err, errSize);
    if (!b) return -1;
    rc = decodeImage(b, len, 0, &start);
    free(b);
    if (rc) {
        snprintf(err, errSize, "D_SYS.BIN entry %d: decode failed", SYS_START);
        return -1;
    }
    rc = resample(&start, 0, 0, start.w, start.h,
                  iround(start.w * PS2_PAR * PS2_TO_TOP),
                  iround(start.h * PS2_TO_TOP), &ui->start);
    free(start.px);
    if (rc) {
        snprintf(err, errSize, "out of memory (START)");
        return -1;
    }
    ui->startX = (UI_W - ui->start.w) / 2;
    ui->startY = UI_H - 6 - ui->start.h;
    return 0;
}

// Menu: D_SYS 59 (a hieroglyph wall) darkened, and the buttons of D_SYS
// 112, each two 16-line strips put back together, in a centred column.
static int loadMenu(YgoUi* ui, const YgoDisc* d, char* err, int errSize)
{
    const float scale = 0.75f;
    const int   gap = 3;
    uint8_t*    b;
    uint32_t    len;
    Rgba        bg;
    UiImage     img;
    int         i, k, rc, y;

    b = readSheet(d, SYS_MENU_BG, &len, err, errSize);
    if (!b) return -1;
    rc = decodeImage(b, len, 0, &bg);
    free(b);
    if (rc) {
        snprintf(err, errSize, "D_SYS.BIN entry %d: decode failed",
                 SYS_MENU_BG);
        return -1;
    }
    rc = resample(&bg, 0, 0, bg.w, bg.h, UI_W, UI_H, &img);
    free(bg.px);
    ui->menuBg = calloc(UI_W * UI_H, 3);
    if (rc || !ui->menuBg) {
        free(img.px);
        snprintf(err, errSize, "out of memory (menu)");
        return -1;
    }
    blend(ui->menuBg, &img, 0, 0, 150);  // over black: 60% brightness
    free(img.px);

    b = readSheet(d, SYS_BUTTONS, &len, err, errSize);
    if (!b) return -1;
    if (ygoTexCount(b, len) < 32) {
        free(b);
        snprintf(err, errSize, "D_SYS.BIN entry %d: too few images",
                 SYS_BUTTONS);
        return -1;
    }
    y = 0;
    for (i = 0; i < UI_MENU_ITEMS; i++) {
        for (k = 0; k < 2; k++) {
            int  first = 16 * k + 2 * kMenuArt[i];
            Rgba top, bot, both;

            if (decodeImage(b, len, first, &top)) goto fail;
            if (decodeImage(b, len, first + 1, &bot) || bot.w != top.w) {
                free(top.px);
                goto fail;
            }
            both.w = top.w;
            both.h = top.h + bot.h;
            both.px = malloc((size_t)both.w * both.h * 4);
            if (!both.px) {
                free(top.px);
                free(bot.px);
                goto fail;
            }
            memcpy(both.px, top.px, (size_t)top.w * top.h * 4);
            memcpy(both.px + (size_t)top.w * top.h * 4, bot.px,
                   (size_t)bot.w * bot.h * 4);
            free(top.px);
            free(bot.px);
            rc = resample(&both, 0, 0, both.w, both.h,
                          iround(both.w * PS2_PAR * scale),
                          iround(both.h * scale), &ui->button[i][k]);
            free(both.px);
            if (rc) goto fail;
        }
        ui->buttonX[i] = (UI_W - ui->button[i][0].w) / 2;
        ui->buttonY[i] = y;
        y += ui->button[i][0].h + gap;
    }
    y -= gap;
    for (i = 0; i < UI_MENU_ITEMS; i++) ui->buttonY[i] += (UI_H - y) / 2;
    free(b);
    return 0;

fail:
    free(b);
    snprintf(err, errSize, "D_SYS.BIN entry %d: button art failed",
             SYS_BUTTONS);
    return -1;
}

int ygoUiLoad(YgoUi* ui, const YgoDisc* d, char* err, int errSize)
{
    memset(ui, 0, sizeof *ui);
    if (loadTitle(ui, d, err, errSize) || loadMenu(ui, d, err, errSize)) {
        ygoUiFree(ui);
        return -1;
    }
    return 0;
}

void ygoUiFree(YgoUi* ui)
{
    int i;

    free(ui->titleBg);
    free(ui->menuBg);
    free(ui->start.px);
    for (i = 0; i < UI_MENU_ITEMS; i++) {
        free(ui->button[i][0].px);
        free(ui->button[i][1].px);
    }
    memset(ui, 0, sizeof *ui);
}

void ygoUiDrawTitle(const YgoUi* ui, uint8_t* frame, unsigned tick)
{
    memcpy(frame, ui->titleBg, UI_W * UI_H * 3);
    // Blinks: shown for 40 frames of every 60.
    if (tick % 60 < 40) blend(frame, &ui->start, ui->startX, ui->startY, 256);
}

void ygoUiDrawMenu(const YgoUi* ui, uint8_t* frame, int sel, unsigned tick,
                   int flash)
{
    int i;

    memcpy(frame, ui->menuBg, UI_W * UI_H * 3);
    for (i = 0; i < UI_MENU_ITEMS; i++) {
        int x = ui->buttonX[i], y = ui->buttonY[i];

        if (i != sel) {
            blend(frame, &ui->button[i][0], x, y, 200);
            continue;
        }
        // The selected item: its highlighted art (a wider, brighter
        // plate) pulsing over the normal one; dimmed while flash runs.
        blend(frame, &ui->button[i][0], x, y, flash ? 128 : 256);
        if (!flash) {
            unsigned t = tick % 64;
            int      a = 128 + 4 * (t < 32 ? t : 63 - t);

            blend(frame, &ui->button[i][1], x, y, a);
        }
    }
}
