/*
 * ygo_board_check -- ps2rt/board_map.h against states of the game: each
 * STATE.ram (32 MB, from ygo_pc --explore) is read as the 3DS's bottom
 * screen reads the running game. While the player chooses a move the game's
 * own marks are on the squares, and the reach worked out must be the same.
 *
 *     cc -O2 -Ips2rt -o /tmp/bc tools/ygo_board_check.c && /tmp/bc A.ram ...
 */
#include <stdio.h>
#include <stdlib.h>
#include "board_map.h"

int main(int argc, char **argv)
{
    static uint8_t ram[BM_RAM], out[40 * 40];
    int bad = 0;
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f || fread(ram, 1, BM_RAM, f) != BM_RAM) {
            fprintf(stderr, "%s: not a state\n", argv[a]);
            return 2;
        }
        fclose(f);
        const uint32_t o = bm_u32(ram, 0x5033a0u), hd = bm_u32(ram, o + 4u + 4u * (bm_u32(ram, o + 36u) & 7u));
        const int w = ram[hd & (BM_RAM - 1u)], h = ram[(hd + 1u) & (BM_RAM - 1u)];
        const uint8_t *sq = ram + (bm_u32(ram, o + 48u) & (BM_RAM - 1u));
        const int hl = (int16_t)bm_u32(ram, 0x4fe968u);
        printf("%s: board %dx%d flags %02x cursor %d,%d on %d, quarter %d\n", argv[a], w, h, ram[o & (BM_RAM - 1u)],
               (int16_t)bm_u32(ram, 0x4fe920u), (int16_t)(bm_u32(ram, 0x4fe920u) >> 16), hl,
               bm_quarter(ram));
        for (int i = 0; i < BM_N; i++) {
            const uint32_t p = BM_PIECES + BM_SIZE * (uint32_t)i;
            int c = -1, r = -1;
            bm_at(ram, i, w, h, &c, &r);
            if (ram[p + 0x157u])
                printf("  piece %2d %2d,%2d %s%s PP %d/%d flags %x\n", i, c, r, bm_on(ram, i) ? "on" : "OFF",
                       bm_summoned(ram, i) ? " summoned" : "", (int16_t)bm_u32(ram, p + 0x158u),
                       (int16_t)bm_u32(ram, p + 0x180u), bm_u32(ram, p + 0x98u));
        }
        if (w > 40 || h > 40 || hl < 0 || hl >= BM_N)
            continue;
        memset(out, 0, sizeof out);
        bm_range(ram, sq, w, h, hl, BM_MOVE, out);
        if (hl % 16)                                        /* (a Symbol does not attack) */
            bm_range(ram, sq, w, h, hl, BM_ATTACK, out);
        const int own = ram[o & (BM_RAM - 1u)] & 4;         /* the game's marks are shown */
        int diff = 0;
        for (int r = 0; r < h; r++) {
            printf("    ");
            for (int c = 0; c < w; c++) {
                const uint8_t *q = sq + 16 * (r * w + c);
                const int g = q[2] & (BM_MOVE | BM_ATTACK), m = out[r * w + c];
                diff += g != m;
                putchar(!q[1] ? ' ' : m == 0 ? '.' : m == 1 ? 'm' : m == 16 ? 'a' : '*');
            }
            for (int c = 0; own && c < w; c++) {            /* the game's beside it */
                const uint8_t *q = sq + 16 * (r * w + c);
                const int g = q[2] & (BM_MOVE | BM_ATTACK);
                if (!c)
                    printf("   |   ");
                putchar(!q[1] ? ' ' : g == 0 ? '.' : g == 1 ? 'm' : g == 16 ? 'a' : '*');
            }
            putchar('\n');
        }
        if (own) {
            printf("  the game's marks: %s (%d squares differ)\n", diff ? "DIFFERENT" : "the same", diff);
            bad += diff != 0;
        }
    }
    return bad != 0;
}
