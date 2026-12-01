// Yu-Gi-Oh! CMC: the title screen and main menu, drawn in software.
//
// Everything is decoded from the disc files at load time (D_SYS.BIN 24 the
// logo, 25 "Push the START button", 59 the menu's background, 112 the
// menu buttons) and resampled once to the top screen's 400x240. Each frame
// is then composited into a plain row-major RGB8 buffer; main.c copies it
// to the framebuffer. Plain C, so tools/ygo_c_check.py can render the same
// frames on the PC.
#ifndef YGO_UI_H
#define YGO_UI_H

#include <stdint.h>

#include "ygo_disc.h"

#define UI_W 400
#define UI_H 240
#define UI_MENU_ITEMS 8

// A resampled image, premultiplied RGBA8.
typedef struct {
    int      w, h;
    uint8_t* px;
} UiImage;

typedef struct {
    uint8_t* titleBg;  // UI_W * UI_H * 3: gradient with the logo on it
    uint8_t* menuBg;   // the same for the menu
    UiImage  start;    // "Push the START button"
    int      startX, startY;
    UiImage  button[UI_MENU_ITEMS][2];  // [item][0 normal, 1 highlighted]
    int      buttonX[UI_MENU_ITEMS], buttonY[UI_MENU_ITEMS];
} YgoUi;

extern const char* const kUiMenuNames[UI_MENU_ITEMS];

// Decodes and lays out everything. Returns 0 on success; on failure err
// (errSize bytes) says what went wrong.
int  ygoUiLoad(YgoUi* ui, const YgoDisc* d, char* err, int errSize);
void ygoUiFree(YgoUi* ui);

// frame: UI_W * UI_H * 3 bytes, RGB, row-major. tick counts frames.
void ygoUiDrawTitle(const YgoUi* ui, uint8_t* frame, unsigned tick);
// flash > 0 darkens the selected button (an item that does nothing yet).
void ygoUiDrawMenu(const YgoUi* ui, uint8_t* frame, int sel, unsigned tick,
                   int flash);

#endif
