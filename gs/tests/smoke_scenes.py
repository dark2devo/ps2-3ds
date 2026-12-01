#!/usr/bin/env python3
"""End-to-end smoke scenes for the GS model, from the game's own art.

Writes GS stream dumps (gs/gs_dump.h format) and renders them with
gs/build/gsdump_render:

  title.gsd   D_SYS.BIN entry 24 (the 640x448 title logo, a Q_ sheet:
              8-bit indices + a 256-colour PSMCT16 palette) uploaded as
              PSMT8 + a CSM1 CLUT (16x16 PSMCT16, index bits 3/4 swapped),
              drawn with one SPRITE in an NTSC 640x448 interlaced display.
  scene3d.gsd the logo as a bilinear-filtered, alpha-blended background,
              a Z-tested Gouraud triangle pair intersecting in depth
              (Z24), a translucent tristrip on top and a PSMT4 sprite.

    python3 -I gs/tests/smoke_scenes.py [OUTDIR]   (default /tmp/claude-1000/gs-check)

The disc is found like the other ygo tools ($YGO_DISC or "PS2 Files/YGO-CMC"
above the checkout).
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import ygo_disc  # noqa: E402
import ygo_tex   # noqa: E402

sys.path.insert(0, HERE)
import swizzle_ref  # noqa: E402

# registers
PRIM, RGBAQ, ST, UV, XYZF2, XYZ2, TEX0_1 = 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06
CLAMP_1, TEX1_1, XYOFFSET_1, PRMODECONT = 0x08, 0x14, 0x18, 0x1a
TEXA, SCISSOR_1, ALPHA_1, COLCLAMP, TEST_1 = 0x3b, 0x40, 0x42, 0x46, 0x47
FRAME_1, ZBUF_1, BITBLTBUF, TRXPOS, TRXREG, TRXDIR = 0x4c, 0x4e, 0x50, 0x51, 0x52, 0x53
TEXFLUSH, FINISH = 0x3f, 0x61
PMODE, SMODE2, DISPFB1, DISPLAY1, BGCOLOR = 0x00, 0x20, 0x70, 0x80, 0xe0
CT32, CT16, T8, T4, Z24 = 0x00, 0x02, 0x13, 0x14, 0x31

OFX = OFY = 2048 - 320   # a game-like window offset (centre at 2048)


class Dump:
    def __init__(self, path):
        self.f = open(path, "wb")
        self.f.write(b"PS2GSDMP" + struct.pack("<II", 1, 0))
        self.ad_regs = []

    def rec(self, typ, path, payload):
        self.f.write(struct.pack("<BBHI", typ, path, 0, len(payload)) + payload)

    def priv(self, reg, v):
        self.rec(0, 0, struct.pack("<IIQ", reg, 0, v))

    def vsync(self):
        self.rec(2, 0, struct.pack("<I", 0))

    @staticmethod
    def tag(nloop, eop, flg, nreg, regs, pre=0, prim=0):
        lo = nloop | eop << 15 | pre << 46 | prim << 47 | flg << 58 | nreg << 60
        return struct.pack("<QQ", lo, regs)

    def ad(self, reg, v):
        self.ad_regs.append((reg, v))

    def flush(self, path=3):
        if not self.ad_regs:
            return
        q = self.tag(len(self.ad_regs), 1, 0, 1, 0xe)
        q += b"".join(struct.pack("<QQ", v & (2**64 - 1), r) for r, v in self.ad_regs)
        self.rec(1, path, q)
        self.ad_regs = []

    def upload(self, psm, bp, bw, x, y, w, h, data):
        self.ad(BITBLTBUF, bp << 32 | bw << 48 | psm << 56)
        self.ad(TRXPOS, x << 32 | y << 48)
        self.ad(TRXREG, w | h << 32)
        self.ad(TRXDIR, 0)
        self.flush()
        data += b"\0" * (-len(data) % 16)
        # IMAGE packets of at most 32767 qwords, as a game's DMA would
        for o in range(0, len(data), 16 * 32767):
            chunk = data[o:o + 16 * 32767]
            self.rec(1, 3, self.tag(len(chunk) // 16, 1, 2, 0, 0) + chunk)

    def close(self):
        self.f.close()


def xyz(x, y, z=0):
    """pixel coordinates (float) -> XYZ2 with the window offset"""
    return (int(round((x + OFX) * 16)) & 0xffff) | (int(round((y + OFY) * 16)) & 0xffff) << 16 | z << 32


def rgbaq(r, g, b, a, q=1.0):
    return r | g << 8 | b << 16 | a << 24 | struct.unpack("<I", struct.pack("<f", q))[0] << 32


def display_setup(d):
    # NTSC 640x448 interlaced FIELD mode, circuit 1 only, like sceGsResetGraph(0,1,2,0)
    d.priv(PMODE, 1 | 1 << 5 | 0xff << 8)
    d.priv(SMODE2, 1)
    d.priv(DISPFB1, 0 | 10 << 9 | CT32 << 15)
    d.priv(DISPLAY1, 652 | 50 << 12 | 3 << 23 | 2559 << 32 | 447 << 44)
    d.priv(BGCOLOR, 0)


def context_setup(d, zbuf=False):
    d.ad(FRAME_1, 0 | 10 << 16 | CT32 << 24)
    # Z24 after the frame (640x448x4 = 140 pages)
    d.ad(ZBUF_1, 140 | (Z24 & 15) << 24 | (0 if zbuf else 1) << 32)
    d.ad(XYOFFSET_1, (OFX * 16) | (OFY * 16) << 32)
    d.ad(SCISSOR_1, 639 << 16 | 447 << 48)
    d.ad(PRMODECONT, 1)
    d.ad(COLCLAMP, 1)
    d.ad(TEST_1, 1 << 16 | 1 << 17)          # ZTE, ALWAYS
    d.ad(TEXA, 0x80 | 0x80 << 32)
    d.flush()


TBP = 280 * 32
CBP = TBP + 35 * 32            # 640x448 T8 = 5x7 pages


def upload_logo(d):
    raw = ygo_disc.Disc().read("D_SYS.BIN", 24)
    recs, pal = ygo_tex.parse(raw)
    r = recs[0]
    w, h = r["w"], r["h"]
    idx = raw[r["off"]:r["off"] + w * h]
    d.upload(T8, TBP, 10, 0, 0, w, h, idx)
    # CSM1: entry i at the 16x16 position with index bits 3 and 4 swapped
    clut = [0] * 256
    for i, c in enumerate(pal[:256]):
        p = (i & 0xe7) | ((i & 8) << 1) | ((i & 16) >> 1)
        clut[p] = c
    d.upload(CT16, CBP, 1, 0, 0, 16, 16, struct.pack("<256H", *clut))
    return w, h


def tex0_logo(tfx=1, tcc=0):
    # T8, TBW 10, 1024x512, TCC, TFX, CBP, CPSM CT16, CSM1, CSA 0, CLD 1
    return (TBP | 10 << 14 | T8 << 20 | 10 << 26 | 9 << 30 | tcc << 34 | tfx << 35 |
            CBP << 37 | CT16 << 51 | 0 << 55 | 1 << 61)


def clear(d, r=0, g=0, b=0, z=0):
    d.ad(PRIM, 6)
    d.ad(RGBAQ, rgbaq(r, g, b, 0x80))
    d.ad(XYZ2, xyz(0, 0, z))
    d.ad(XYZ2, xyz(640, 448, z))
    d.flush()


def scene_title(path):
    d = Dump(path)
    display_setup(d)
    context_setup(d)
    clear(d, 0, 0, 64)
    w, h = upload_logo(d)
    d.ad(TEX0_1, tex0_logo())
    d.ad(TEX1_1, 0)                    # nearest
    d.ad(TEXFLUSH, 0)
    # SPRITE, TME, FST (UV) -- a PACKED packet with UV/XYZ2, like a game's
    d.flush()
    q = d.tag(1, 1, 0, 5, 0x53531, pre=1, prim=6 | 1 << 4 | 1 << 8)
    q += struct.pack("<IIII", 0x80, 0x80, 0x80, 0x80)               # RGBAQ
    q += struct.pack("<IIII", 8, 8, 0, 0)                           # UV (0.5, 0.5)
    v = xyz(0, 0)
    q += struct.pack("<IIII", v & 0xffff, (v >> 16) & 0xffff, 0, 0)  # XYZ2
    q += struct.pack("<IIII", w * 16 + 8, h * 16 + 8, 0, 0)         # UV
    v = xyz(w, h)
    q += struct.pack("<IIII", v & 0xffff, (v >> 16) & 0xffff, 0, 0)
    d.rec(1, 3, q)
    d.ad(FINISH, 0)
    d.flush()
    d.vsync()
    d.close()


def scene_3d(path):
    d = Dump(path)
    display_setup(d)
    context_setup(d, zbuf=True)
    clear(d, 20, 20, 40, 0)
    w, h = upload_logo(d)
    # 1. the logo, bilinear, shrunk to 2/3 and centred, MODULATE by 0x80 (1.0)
    #    and alpha-blended (Cs-Cd)*As+Cd over the clear colour with As 0x60
    d.ad(TEX0_1, tex0_logo(tfx=0, tcc=0))
    d.ad(TEX1_1, 1 << 5 | 1 << 6)
    d.ad(CLAMP_1, 1 | 1 << 2)
    d.ad(ALPHA_1, 0 | 1 << 2 | 0 << 4 | 1 << 6)
    d.ad(PRIM, 6 | 1 << 4 | 1 << 6 | 1 << 8)
    d.ad(RGBAQ, rgbaq(0x80, 0x80, 0x80, 0x60))
    d.ad(UV, 0)
    d.ad(XYZ2, xyz(107, 75, 0))
    d.ad(UV, (w * 16) | (h * 16) << 16)
    d.ad(XYZ2, xyz(533, 373, 0))
    d.flush()
    # 2. two Gouraud triangles crossing in depth, Z test GEQUAL, Z written
    d.ad(TEST_1, 1 << 16 | 2 << 17)
    d.ad(PRIM, 3 | 1 << 3)
    for (x, y, z, c) in ((80, 60, 0x100000, (255, 0, 0)), (560, 120, 0x900000, (0, 255, 0)),
                         (200, 420, 0x500000, (0, 0, 255))):
        d.ad(RGBAQ, rgbaq(*c, 0x80))
        d.ad(XYZ2, xyz(x, y, z))
    for (x, y, z, c) in ((600, 400, 0x100000, (255, 255, 0)), (60, 300, 0x900000, (0, 255, 255)),
                         (420, 40, 0x500000, (255, 0, 255))):
        d.ad(RGBAQ, rgbaq(*c, 0x80))
        d.ad(XYZ2, xyz(x, y, z))
    d.flush()
    # 3. a translucent white tristrip band on top, Z always, no Z write
    d.ad(TEST_1, 1 << 16 | 1 << 17)
    d.ad(ZBUF_1, 140 | (Z24 & 15) << 24 | 1 << 32)
    d.ad(ALPHA_1, 0 | 1 << 2 | 0 << 4 | 1 << 6)
    d.ad(PRIM, 4 | 1 << 3 | 1 << 6)
    for i in range(9):
        x = i * 80
        d.ad(RGBAQ, rgbaq(255, 255, 255, 0x10 + i * 12))
        d.ad(XYZ2, xyz(x, 200 + (i % 2) * 40, 0))
    d.flush()
    # 4. a PSMT4 checker (4-bit texture, CT32 CLUT of 16 at CSA 1) as a sprite
    t4 = bytes(((((x // 4) ^ (y // 4)) & 1) * 3 + 1) | (((((x + 1) // 4) ^ (y // 4)) & 1) * 3 + 1) << 4
               for y in range(32) for x in range(0, 32, 2))
    t4bp = CBP + 32
    cl4bp = t4bp + 32
    d.upload(T4, t4bp, 2, 0, 0, 32, 32, t4)
    pal = [0x80000000 | (i * 0x10) << 8 for i in range(16)]
    pal[1] = 0x800000ff
    pal[4] = 0x80ffffff
    d.upload(CT32, cl4bp, 1, 0, 0, 8, 2, struct.pack("<16I", *pal) + struct.pack("<16I", *pal))
    d.ad(TEX0_1, t4bp | 2 << 14 | T4 << 20 | 5 << 26 | 5 << 30 | 1 << 34 | 1 << 35 |
         cl4bp << 37 | CT32 << 51 | 0 << 56 | 1 << 61)
    d.ad(TEX1_1, 0)
    d.ad(CLAMP_1, 0)
    d.ad(PRIM, 6 | 1 << 4 | 1 << 8)
    d.ad(UV, 0)
    d.ad(XYZ2, xyz(560, 360))
    d.ad(UV, (64 * 16) | (64 * 16) << 16)
    d.ad(XYZ2, xyz(624, 424))
    d.flush()
    d.vsync()
    d.close()


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/claude-1000/gs-check"
    os.makedirs(out, exist_ok=True)
    tool = os.path.join(ROOT, "gs", "build", "gsdump_render")
    for name, fn in (("title", scene_title), ("scene3d", scene_3d)):
        dump = os.path.join(out, name + ".gsd")
        fn(dump)
        odir = os.path.join(out, name)
        os.makedirs(odir, exist_ok=True)
        subprocess.run([tool, dump, odir, "--vram", os.path.join(odir, "vram.bin")], check=True)
    return check_title(os.path.join(out, "title", "vram.bin"))


def check_title(vram_path):
    """The title frame buffer (PSMCT32, FBP 0, FBW 10), read through the
    independent Python swizzle model, must equal the Q_ sheet decoded on
    the CPU: palette[index] with 5-bit channels expanded by << 3."""
    vram = open(vram_path, "rb").read()
    raw = ygo_disc.Disc().read("D_SYS.BIN", 24)
    recs, pal = ygo_tex.parse(raw)
    r = recs[0]
    idx = raw[r["off"]:r["off"] + r["w"] * r["h"]]
    bad = 0
    for y in range(r["h"]):
        for x in range(r["w"]):
            a = swizzle_ref.addr(0x00, 0, 10, x, y) * 4
            got = vram[a] | vram[a + 1] << 8 | vram[a + 2] << 16
            c = pal[idx[y * r["w"] + x]]
            want = (c & 31) << 3 | ((c >> 5) & 31) << 11 | ((c >> 10) & 31) << 19
            bad += got != want
    print("title: %s" % ("pixel-exact vs ygo_tex" if not bad else "%d pixels differ" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
