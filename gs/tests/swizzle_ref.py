#!/usr/bin/env python3
"""Independent model of the GS local-memory layouts, checked against the C
implementation (gs/tests/gs_addr_dump).

The C side derives the in-column order from one rule (gs_mem.c's header).
This side writes the block-level tables out literally, as the GS manual
draws them (the same pictures GSdx/PCSX2 encode as blockTable*/
columnTable*): a block's pixel -> unit offset inside the 256-byte block.
Columns 2 and 3 repeat columns 0 and 1 one half-block further on.

    python3 -I gs/tests/swizzle_ref.py gs/build/gs_addr_dump
"""
import subprocess
import sys

BT32 = [[0, 1, 4, 5, 16, 17, 20, 21],
        [2, 3, 6, 7, 18, 19, 22, 23],
        [8, 9, 12, 13, 24, 25, 28, 29],
        [10, 11, 14, 15, 26, 27, 30, 31]]
BT16 = [[0, 2, 8, 10], [1, 3, 9, 11], [4, 6, 12, 14], [5, 7, 13, 15],
        [16, 18, 24, 26], [17, 19, 25, 27], [20, 22, 28, 30], [21, 23, 29, 31]]
BT16S = [[0, 2, 16, 18], [1, 3, 17, 19], [8, 10, 24, 26], [9, 11, 25, 27],
         [4, 6, 20, 22], [5, 7, 21, 23], [12, 14, 28, 30], [13, 15, 29, 31]]
BTZ32 = [[24, 25, 28, 29, 8, 9, 12, 13],
         [26, 27, 30, 31, 10, 11, 14, 15],
         [16, 17, 20, 21, 0, 1, 4, 5],
         [18, 19, 22, 23, 2, 3, 6, 7]]
BTZ16 = [[24, 26, 16, 18], [25, 27, 17, 19], [28, 30, 20, 22], [29, 31, 21, 23],
         [8, 10, 0, 2], [9, 11, 1, 3], [12, 14, 4, 6], [13, 15, 5, 7]]
BTZ16S = [[24, 26, 8, 10], [25, 27, 9, 11], [16, 18, 0, 2], [17, 19, 1, 3],
          [28, 30, 12, 14], [29, 31, 13, 15], [20, 22, 4, 6], [21, 23, 5, 7]]

# word offset of a pixel in an 8x8 CT32 block
COL32 = [[0, 1, 4, 5, 8, 9, 12, 13],
         [2, 3, 6, 7, 10, 11, 14, 15]]
COL32 = [[v + 16 * (r // 2) for v in COL32[r % 2]] for r in range(8)]

# halfword offset in a 16x8 CT16 block
COL16_2 = [[0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27],
           [4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31]]
COL16 = [[v + 32 * (r // 2) for v in COL16_2[r % 2]] for r in range(8)]

# byte offset in a 16x16 T8 block: columns 0 and 1 (8 rows) literally
COL8_01 = [
    [0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54],
    [8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62],
    [33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23],
    [41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31],
    [96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86],
    [104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94],
    [65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119],
    [73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127],
]
COL8 = COL8_01 + [[v + 128 for v in r] for r in COL8_01]

# nibble offset in a 32x16 T4 block: columns 0 and 1 literally
COL4_01 = [
    [0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106,
     4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110],
    [16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122,
     20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126],
    [65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43,
     69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47],
    [81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59,
     85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63],
    [192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170,
     196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174],
    [208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186,
     212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190],
    [129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235,
     133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239],
    [145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251,
     149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255],
]
COL4 = COL4_01 + [[v + 256 for v in r] for r in COL4_01]

# psm: (page w, page h, block w, block h, block table, column table,
#       units per block, pages-per-row divisor)
FMT = {
    0x00: (64, 32, 8, 8, BT32, COL32, 64, 1),
    0x01: (64, 32, 8, 8, BT32, COL32, 64, 1),
    0x1b: (64, 32, 8, 8, BT32, COL32, 64, 1),
    0x24: (64, 32, 8, 8, BT32, COL32, 64, 1),
    0x2c: (64, 32, 8, 8, BT32, COL32, 64, 1),
    0x30: (64, 32, 8, 8, BTZ32, COL32, 64, 1),
    0x31: (64, 32, 8, 8, BTZ32, COL32, 64, 1),
    0x02: (64, 64, 16, 8, BT16, COL16, 128, 1),
    0x0a: (64, 64, 16, 8, BT16S, COL16, 128, 1),
    0x32: (64, 64, 16, 8, BTZ16, COL16, 128, 1),
    0x3a: (64, 64, 16, 8, BTZ16S, COL16, 128, 1),
    0x13: (128, 64, 16, 16, BT32, COL8, 256, 2),
    0x14: (128, 128, 32, 16, BT16, COL4, 512, 2),
}
# (GS_VRAM_SIZE, gs.h: 8 MB, twice the GS's)
SIZE = {64: 1 << 21, 128: 1 << 22, 256: 1 << 23, 512: 1 << 24}


def addr(psm, bp, bw, x, y):
    pw, ph, bkw, bkh, bt, col, upb, div = FMT[psm]
    page = (y // ph) * (bw // div) + x // pw
    blk = bp + page * 32 + bt[(y % ph) // bkh][(x % pw) // bkw]
    return (blk * upb + col[y % bkh][x % bkw]) % SIZE[upb]


def main():
    tool = sys.argv[1] if len(sys.argv) > 1 else "gs/build/gs_addr_dump"
    bad = 0
    # every PSM: an unaligned BP, two buffer widths, a 2x2-page region; over
    # the GS's own 4 MB and round the end
    layouts = 0
    for psm, f in sorted(FMT.items()):
        for bp, bw in ((0, f[7]), (0x25, 4), (0x3fe0, 2 * f[7]), (0x7fe0, 2 * f[7])):
            layouts += 1
            w, h = 2 * f[0], 2 * f[1]
            out = subprocess.run([tool, hex(psm), hex(bp), str(bw), str(w), str(h)],
                                 capture_output=True, text=True, check=True).stdout.split()
            n = 0
            for y in range(h):
                for x in range(w):
                    want = addr(psm, bp, bw, x, y)
                    got = int(out[y * w + x])
                    if got != want:
                        if n < 3:
                            print("psm 0x%02x bp 0x%x bw %d (%d,%d): C %d, ref %d"
                                  % (psm, bp, bw, x, y, got, want))
                        n += 1
            bad += n
    print("swizzle_ref: %s (%d PSMs, %d layouts)" %
          ("ok" if not bad else "%d mismatches" % bad, len(FMT), layouts))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
