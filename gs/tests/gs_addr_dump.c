/* gs_addr_dump.c -- print gs_mem_addr() over a region, for
 * tests/swizzle_ref.py to compare with its own table-based model.
 *   gs_addr_dump PSM BP BW W H   -> W*H addresses, one per line, row-major */
#include <stdio.h>
#include <stdlib.h>

#include "../gs.h"

int main(int argc, char **argv)
{
    int psm, w, h, x, y;
    unsigned bp, bw;
    if (argc != 6) { fprintf(stderr, "usage: gs_addr_dump PSM BP BW W H\n"); return 2; }
    psm = (int)strtol(argv[1], NULL, 0);
    bp = (unsigned)strtoul(argv[2], NULL, 0);
    bw = (unsigned)strtoul(argv[3], NULL, 0);
    w = atoi(argv[4]);
    h = atoi(argv[5]);
    gs_init();
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) printf("%u\n", gs_mem_addr(psm, bp, bw, x, y));
    return 0;
}
