/* Host driver for tools/ygo_c_check.py: runs the 3DS app's C readers
 * (ygo3ds/source/ygo_disc.c, ygo_tex.c, ygo_adpcm.c) on the PC so their
 * output can be compared with the Python tools'.
 *
 *   ygo_c_check ROOT/ offsets CONTAINER          one offset per line
 *   ygo_c_check ROOT/ unpack CONTAINER ENTRY     "offset size" per sub-file
 *   ygo_c_check ROOT/ tex CONTAINER ENTRY KEY OUT/
 *                                                OUT/NNN.rgba per image,
 *                                                "i w h" per line
 *   ygo_c_check ROOT/ audio ENTRY FRAMES OUT.raw  s16 L R, no looping;
 *                                                prints "loop end blocks"
 *   ygo_c_check ROOT/ ui OUT/                    the title and menu as the
 *                                                app draws them, OUT/NAME.rgb
 *                                                (400x240 RGB8), one NAME
 *                                                per line
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ygo_adpcm.h"
#include "ygo_disc.h"
#include "ygo_tex.h"
#include "ygo_ui.h"

static int writeFrame(const char* dir, const char* name, const uint8_t* rgb)
{
    char  path[512];
    FILE* f;

    snprintf(path, sizeof path, "%s/%s.rgb", dir, name);
    f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(rgb, 3, UI_W * UI_H, f);
    fclose(f);
    printf("%s\n", name);
    return 0;
}

static int die(const char* msg)
{
    fprintf(stderr, "ygo_c_check: %s\n", msg);
    return 1;
}

int main(int argc, char** argv)
{
    YgoDisc  d;
    uint8_t* b;
    uint32_t len;

    if (argc < 4) return die("usage: ROOT/ offsets|unpack|tex|audio ...");
    if (ygoDiscOpen(&d, argv[1])) return die("cannot open the ELF");

    if (!strcmp(argv[2], "offsets")) {
        int       n, i;
        uint32_t* o = ygoDiscOffsets(&d, argv[3], &n);

        if (!o) return die("no offset table");
        for (i = 0; i <= n; i++) printf("%u\n", o[i]);
        free(o);
    } else if (!strcmp(argv[2], "unpack") && argc >= 5) {
        YgoSub subs[256];
        int    n, i;

        b = ygoDiscRead(&d, argv[3], atoi(argv[4]), &len);
        if (!b) return die("read failed");
        n = ygoUnpack(b, len, subs, 256);
        for (i = 0; i < n && i < 256; i++)
            printf("%u %u\n", subs[i].offset, subs[i].size);
        free(b);
    } else if (!strcmp(argv[2], "tex") && argc >= 7) {
        int n, i;

        b = ygoDiscRead(&d, argv[3], atoi(argv[4]), &len);
        if (!b) return die("read failed");
        n = ygoTexCount(b, len);
        if (n < 0) return die("not a Q_/q_ sheet");
        for (i = 0; i < n; i++) {
            YgoTexImage r;
            uint8_t*    px;
            char        path[512];
            FILE*       f;

            ygoTexImage(b, len, i, &r);
            px = malloc((size_t)r.w * r.h * 4 + 1);
            if (!px || ygoTexDecode(b, len, i, atoi(argv[5]), px))
                return die("decode failed");
            snprintf(path, sizeof path, "%s/%03d.rgba", argv[6], i);
            f = fopen(path, "wb");
            if (!f) return die("cannot write");
            fwrite(px, 4, (size_t)r.w * r.h, f);
            fclose(f);
            free(px);
            printf("%d %u %u\n", i, r.w, r.h);
        }
        free(b);
    } else if (!strcmp(argv[2], "audio") && argc >= 6) {
        YgoAdpcm s;
        uint32_t want = (uint32_t)strtoul(argv[4], NULL, 0), got;
        int16_t* pcm;
        FILE*    f;

        b = ygoDiscRead(&d, "D_AUDIO.BIN", atoi(argv[3]), &len);
        if (!b) return die("read failed");
        if (ygoAdpcmInit(&s, b, len)) return die("no audio data");
        pcm = malloc((size_t)want * 4 + 4);
        if (!pcm) return die("out of memory");
        got = ygoAdpcmDecode(&s, pcm, want, 0);
        f = fopen(argv[5], "wb");
        if (!f) return die("cannot write");
        fwrite(pcm, 4, got, f);
        fclose(f);
        printf("%u %u %u %d\n", s.loopBlock, s.endBlock, s.blocks, s.hasLoop);
        free(pcm);
        free(b);
    } else if (!strcmp(argv[2], "ui")) {
        static uint8_t frame[UI_W * UI_H * 3];
        YgoUi          ui;
        char           err[128];

        if (ygoUiLoad(&ui, &d, err, sizeof err)) return die(err);
        ygoUiDrawTitle(&ui, frame, 0);
        writeFrame(argv[3], "title", frame);
        ygoUiDrawTitle(&ui, frame, 50);
        writeFrame(argv[3], "title_blink", frame);
        ygoUiDrawMenu(&ui, frame, 0, 0, 0);
        writeFrame(argv[3], "menu_0", frame);
        ygoUiDrawMenu(&ui, frame, 4, 32, 0);
        writeFrame(argv[3], "menu_4", frame);
        ygoUiDrawMenu(&ui, frame, 7, 0, 30);
        writeFrame(argv[3], "menu_7_flash", frame);
        ygoUiFree(&ui);
    } else
        return die("unknown command");
    ygoDiscClose(&d);
    return 0;
}
