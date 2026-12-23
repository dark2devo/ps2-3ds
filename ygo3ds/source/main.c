// Yu-Gi-Oh! Capsule Monster Coliseum, 3DS port: the app shell.
//
// The app checks that the disc's files are on the SD card in sdmc:/YGOCMC/
// (copied from the disc's root by tools/ygo_make_card.py) and logs each one
// with its size to sdmc:/ygocmc_log.txt. With files missing it lists them
// and waits for START.
//
// Built with the recompiled game (YGO_HAVE_GAME: build-ygo/3ds/libygo.a
// from platform/3ds-ygo, docs/ygo/3ds.md) it then boots SLUS_209.40 on
// ps2rt, logging to the same file. Without it -- or with SELECT held at
// boot -- it shows the title-screen viewer: the game's own title screen
// and main menu, decoded at run time from D_SYS.BIN (ygo_ui.c), with the
// title music, D_AUDIO.BIN track 24 (music.c).

#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "music.h"
#include "ygo_disc.h"
#include "ygo_ui.h"

#ifdef YGO_HAVE_GAME
#include "ygo_game.h"

// The linear (GPU-visible) heap: framebuffers, the PICA200 back end's
// vertex arena, command buffer and decoded textures (a 24 MB budget,
// gs_pica.c). Everything else -- the 32 MB of EE RAM among it -- is the
// normal heap, which gets the rest of the 178 MB mode up to its 96 MB of
// address space (libctru's default split would cap it at 24 MB); the
// linear heap's 40 MB come out of what that leaves unallocated.
u32 __ctru_linear_heap_size = 40u << 20;
#endif

#define DATA_ROOT "sdmc:/YGOCMC/"
#define LOG_PATH  "sdmc:/ygocmc_log.txt"

#ifndef YGO_VERSION
#define YGO_VERSION "dev"
#endif

// The title music: the boot script's first music opcode starts D_AUDIO.BIN
// track 24 (docs/ygo/sound.md, "Title track"; read from the script, not yet
// confirmed in a running game).
#define TITLE_TRACK 24

// The disc's root files the port will read. MOVIE/ and IRX/ are copied too,
// but nothing checks them yet.
static const char* const kRequired[] = {
    "SLUS_209.40", "D_MOJI.BIN",   "D_MESS.BIN",   "D_SCE.BIN",
    "D_MAP.BIN",   "D_EFF.BIN",    "D_CAM.BIN",    "D_FACE.BIN",
    "D_CHAR.BIN",  "D_SYS.BIN",    "D_AUDIO.BIN",  "D_SE.BIN",
    "D_MAPUNI.BIN", "D_MODEL.BIN", "D_BTTDAT.BIN", "D_ANM.BIN",
    "D_BTTUNI.BIN", "D_BTTFAC.BIN", "VOICE.BIN",
};
#define NUM_REQUIRED (int)(sizeof kRequired / sizeof kRequired[0])

static FILE*        s_log;
static PrintConsole s_top, s_bottom;
static bool         s_topConsole;

static void logPrintf(const char* fmt, ...)
{
    va_list ap;

    if (!s_log) return;
    va_start(ap, fmt);
    vfprintf(s_log, fmt, ap);
    va_end(ap);
    fflush(s_log);
}

// The log file only with "log=1" in the config file: making it 4 MB long
// at boot (log3ds.c) took 12-18 s on the user's console, every boot.
static bool logWanted(void)
{
    char  line[128];
    bool  yes = false;
    FILE* f = fopen("sdmc:/ygocmc_config.txt", "r");

    if (!f) return false;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "log=1", 5)) yes = true;
        if (!strncmp(line, "log=0", 5)) yes = false;
    }
    fclose(f);
    return yes;
}

// The top screen as a text console, for the error screens.
static void topConsole(void)
{
    if (!s_topConsole) {
        consoleInit(GFX_TOP, &s_top);
        s_topConsole = true;
    }
    consoleSelect(&s_top);
}

static void waitForExit(void)
{
    printf("\nPress START to exit.\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
}

// Each required file: found with its size, or missing. Returns how many
// were found; the bottom screen lists the missing ones.
static int checkFiles(void)
{
    int found = 0;
    int i;

    logPrintf("data: %s\n", DATA_ROOT);
    for (i = 0; i < NUM_REQUIRED; i++) {
        char        path[256];
        struct stat st;

        snprintf(path, sizeof path, "%s%s", DATA_ROOT, kRequired[i]);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            found++;
            logPrintf("  %-13s %12lld bytes\n", kRequired[i],
                      (long long)st.st_size);
        } else {
            logPrintf("  %-13s missing\n", kRequired[i]);
            printf("missing: %s\n", kRequired[i]);
        }
    }
    logPrintf("data: %d/%d disc files found\n", found, NUM_REQUIRED);
    return found;
}

// The composited RGB frame to the top framebuffer: BGR8, stored in
// columns of 240 pixels from the bottom of the screen up.
static void presentTop(const uint8_t* frame)
{
    u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    int x, y;

    for (x = 0; x < UI_W; x++) {
        u8*            col = fb + x * UI_H * 3;
        const uint8_t* src = frame + 3 * x;

        for (y = UI_H - 1; y >= 0; y--) {
            const uint8_t* p = src + 3 * UI_W * y;
            u8*            d = col + 3 * (UI_H - 1 - y);

            d[0] = p[2];
            d[1] = p[1];
            d[2] = p[0];
        }
    }
}

// The bottom screen: a dark panel with the port's name and the controls.
// The status line (row 20) is where "Not ported yet" goes.
static void drawPanel(void)
{
    consoleSelect(&s_bottom);
    consoleClear();
    printf("\x1b[2;2H\x1b[33mYu-Gi-Oh!\x1b[0m");
    printf("\x1b[3;2HCapsule Monster Coliseum");
    printf("\x1b[5;2H3DS port v%s, early work", YGO_VERSION);
    printf("\x1b[8;2H\x1b[36mTitle\x1b[0m  START/A  main menu");
    printf("\x1b[10;2H\x1b[36mMenu\x1b[0m   Up/Down  choose");
    printf("\x1b[11;9HA        select");
    printf("\x1b[12;9HB        back to the title");
    printf("\x1b[14;2HSTART+SELECT or HOME exits.");
    printf("\x1b[27;2HArt and music are read from");
    printf("\x1b[28;2H%s", DATA_ROOT);
}

static void setStatus(const char* text)
{
    consoleSelect(&s_bottom);
    printf("\x1b[20;1H\x1b[2K");
    if (text && *text) printf("\x1b[20;2H\x1b[31m%s\x1b[0m", text);
}

typedef enum { SCENE_TITLE, SCENE_MENU } Scene;

static void runUi(const YgoUi* ui)
{
    static uint8_t frame[UI_W * UI_H * 3];
    Scene          scene = SCENE_TITLE;
    unsigned       tick = 0;
    int            sel = 0, flash = 0, status = 0;

    gfxSetDoubleBuffering(GFX_TOP, true);
    hidSetRepeatParameters(20, 8);
    drawPanel();
    logPrintf("ui: title\n");
    while (aptMainLoop()) {
        u32 down, held;

        hidScanInput();
        down = hidKeysDown();
        held = hidKeysHeld();
        if ((held & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT) &&
            (down & (KEY_START | KEY_SELECT)))
            break;

        if (scene == SCENE_TITLE) {
            if ((down & (KEY_START | KEY_A)) && !(held & KEY_SELECT)) {
                scene = SCENE_MENU;
                tick = 0;
                logPrintf("ui: main menu\n");
            }
        } else {
            u32 rep = hidKeysDownRepeat();

            if (rep & KEY_UP) sel = (sel + UI_MENU_ITEMS - 1) % UI_MENU_ITEMS;
            if (rep & KEY_DOWN) sel = (sel + 1) % UI_MENU_ITEMS;
            if (down & KEY_B) {
                scene = SCENE_TITLE;
                tick = 0;
                flash = 0;
                if (status) {
                    setStatus(NULL);
                    status = 0;
                }
                logPrintf("ui: title\n");
            } else if (down & KEY_A) {
                char msg[48];

                snprintf(msg, sizeof msg, "%s: not ported yet",
                         kUiMenuNames[sel]);
                setStatus(msg);
                logPrintf("ui: %s chosen, not ported yet\n",
                          kUiMenuNames[sel]);
                flash = 30;
                status = 120;
            }
        }
        if (status && !--status) setStatus(NULL);

        if (scene == SCENE_TITLE)
            ygoUiDrawTitle(ui, frame, tick);
        else
            ygoUiDrawMenu(ui, frame, sel, tick, flash);
        if (flash) flash--;
        tick++;

        presentTop(frame);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
        musicUpdate();
    }
}

int main(void)
{
    bool     isNew3DS = false, wantLog;
    int      found, rc;
    YgoDisc  disc;
    YgoUi    ui;
    uint8_t* track = NULL;
    uint32_t trackLen = 0;
    char     err[128];

    gfxInitDefault();
    consoleInit(GFX_BOTTOM, &s_bottom);

    wantLog = logWanted();
    s_log = wantLog ? fopen(LOG_PATH, "w") : NULL;
    logPrintf("YGO-CMC-3DS v%s boot\n", YGO_VERSION);

    // The port is for the New 3DS alone, as the NFSHP2 port is.
    if (R_SUCCEEDED(APT_CheckNew3DS(&isNew3DS)) && !isNew3DS) {
        logPrintf("console: not a New 3DS, so the port stops here\n");
        topConsole();
        printf("\nThis port needs a New 3DS, New 3DS XL\n");
        printf("or New 2DS XL.\n");
        waitForExit();
        if (s_log) fclose(s_log);
        gfxExit();
        return 1;
    }
    logPrintf("console: New 3DS\n");
    osSetSpeedupEnable(true);

    consoleSelect(&s_bottom);
    found = checkFiles();
    if (found < NUM_REQUIRED) {
        topConsole();
        printf("\n Yu-Gi-Oh! Capsule Monster Coliseum\n");
        printf(" 3DS port v%s, early work\n\n", YGO_VERSION);
        printf(" Disc files found: %d/%d\n", found, NUM_REQUIRED);
        printf(" in %s\n\n", DATA_ROOT);
        printf(" Copy the disc's files there with\n"
               " tools/ygo_make_card.py.\n");
        printf(" Log: %s\n", LOG_PATH);
        waitForExit();
        logPrintf("exit\n");
        if (s_log) fclose(s_log);
        gfxExit();
        return 1;
    }

#ifdef YGO_HAVE_GAME
    hidScanInput();
    if (!(hidKeysHeld() & KEY_SELECT)) {
        // stdout becomes the log (ps2rt logs there); the bottom console
        // keeps stderr
        logPrintf("game: booting the recompiled SLUS_209.40\n");
        if (s_log) fclose(s_log);
        s_log = NULL;
        if (ygo_log_open(wantLog ? LOG_PATH : NULL)) {
            topConsole();
            printf("\n Cannot write %s\n", LOG_PATH);
            waitForExit();
            gfxExit();
            return 1;
        }
        rc = ygo_game_run("sdmc:/YGOCMC", &s_bottom);
        printf("exit (%d)\n", rc);
        fflush(stdout);
        if (rc) {
            fprintf(stderr, "\x1b[16;1H\x1b[31mThe game stopped (code %d)."
                    "\nSee %s.\nPress START to exit.\x1b[0m", rc, LOG_PATH);
            while (aptMainLoop()) {
                hidScanInput();
                if (hidKeysDown() & KEY_START) break;
                gspWaitForVBlank();
            }
        }
        ygo_log_close();
        gfxExit();
        return rc;
    }
    logPrintf("game: SELECT held, the title-screen viewer instead\n");
#endif

    printf("\nLoading the title screen...\n");
    gfxFlushBuffers();
    gfxSwapBuffers();
    rc = ygoDiscOpen(&disc, DATA_ROOT);
    if (rc) {
        snprintf(err, sizeof err, "cannot read %sSLUS_209.40", DATA_ROOT);
    } else {
        u64 t0 = osGetTime();

        rc = ygoUiLoad(&ui, &disc, err, sizeof err);
        if (!rc)
            logPrintf("ui: title and menu art decoded in %llu ms\n",
                      (unsigned long long)(osGetTime() - t0));
    }
    if (rc) {
        logPrintf("ui: %s\n", err);
        topConsole();
        printf("\n The title screen could not be loaded:\n %s\n", err);
        printf(" Log: %s\n", LOG_PATH);
        waitForExit();
        ygoDiscClose(&disc);  // safe after a failed open too
        if (s_log) fclose(s_log);
        gfxExit();
        return 1;
    }

    track = ygoDiscRead(&disc, "D_AUDIO.BIN", TITLE_TRACK, &trackLen);
    ygoDiscClose(&disc);
    if (!track) {
        logPrintf("Sound: D_AUDIO.BIN track %d unreadable, running silent\n",
                  TITLE_TRACK);
    } else {
        rc = musicStart(track, trackLen);
        if (rc == -1)
            logPrintf("Sound: ndsp unavailable, running silent\n");
        else if (rc)
            logPrintf("Sound: D_AUDIO.BIN track %d could not start, "
                      "running silent\n", TITLE_TRACK);
        else
            logPrintf("Sound: D_AUDIO.BIN track %d, %lu bytes\n", TITLE_TRACK,
                      (unsigned long)trackLen);
    }

    runUi(&ui);

    musicStop();
    free(track);
    ygoUiFree(&ui);
    logPrintf("exit\n");
    if (s_log) fclose(s_log);
    gfxExit();
    return 0;
}
