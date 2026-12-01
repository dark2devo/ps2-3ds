// Yu-Gi-Oh! Capsule Monster Coliseum, 3DS port: the app shell.
//
// Early work. The app checks that the disc's files are on the SD card in
// sdmc:/YGOCMC/ (copied from the disc's root by tools/ygo_make_card.py),
// logs each one with its size to sdmc:/ygocmc_log.txt, shows how many it
// found and waits for START. Nothing of the game runs yet.

#include <3ds.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>

#define DATA_ROOT "sdmc:/YGOCMC/"
#define LOG_PATH  "sdmc:/ygocmc_log.txt"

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

static FILE* s_log;

static void logPrintf(const char* fmt, ...)
{
    va_list ap;

    if (!s_log) return;
    va_start(ap, fmt);
    vfprintf(s_log, fmt, ap);
    va_end(ap);
    fflush(s_log);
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

int main(void)
{
    PrintConsole top, bottom;
    bool         isNew3DS = false;
    int          found;

    gfxInitDefault();
    consoleInit(GFX_TOP, &top);
    consoleInit(GFX_BOTTOM, &bottom);

    s_log = fopen(LOG_PATH, "w");
    logPrintf("YGO-CMC-3DS boot\n");

    // The port is for the New 3DS alone, as the NFSHP2 port is.
    consoleSelect(&top);
    if (R_SUCCEEDED(APT_CheckNew3DS(&isNew3DS)) && !isNew3DS) {
        logPrintf("console: not a New 3DS, so the port stops here\n");
        printf("\nThis port needs a New 3DS, New 3DS XL\n");
        printf("or New 2DS XL.\n");
        waitForExit();
        if (s_log) fclose(s_log);
        gfxExit();
        return 1;
    }
    logPrintf("console: New 3DS\n");
    osSetSpeedupEnable(true);

    consoleSelect(&bottom);
    found = checkFiles();

    consoleSelect(&top);
    printf("\n Yu-Gi-Oh! Capsule Monster Coliseum\n");
    printf(" 3DS port, early work\n\n");
    printf(" Disc files found: %d/%d\n", found, NUM_REQUIRED);
    printf(" in %s\n\n", DATA_ROOT);
    if (found < NUM_REQUIRED)
        printf(" Copy the disc's files there with\n"
               " tools/ygo_make_card.py.\n");
    printf(" Log: %s\n", LOG_PATH);
    waitForExit();

    logPrintf("exit\n");
    if (s_log) fclose(s_log);
    gfxExit();
    return 0;
}
