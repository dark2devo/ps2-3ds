#!/usr/bin/env python3
r"""Decode Yu-Gi-Oh! CMC "Q_" sprite sheets to PNG (stdlib only).

The Q_ format (D_SYS, D_CHAR, D_FACE, D_BTTFAC; see docs/ygo/formats.md):

    +0x00  char[2]  "Q_"
    +0x02  u16      n, the number of images
    +0x04  n x 16   image records:
                      u32 pixel offset (from the start of the entry)
                      u32 placement word (atlas/VRAM position; not needed
                          to decode)
                      u16 width, u16 height
                      u16 a, u16 b (anchor / display hints; unknown)
    then   u32      palette colour count (256 on this disc)
           u16[]    palette, PS2 PSMCT16: bits 0-4 R, 5-9 G, 10-14 B,
                    bit 15 unused by the art (always 0 in the samples)
    then            every image's pixels, 8 bits per pixel, linear rows,
                    all images sharing the one palette

Entry 0 of every palette is the colour key: pure green 0x03e0 (or cyan
0x7fe0 in some 4-bit palettes). --key makes entry 0 transparent.

"q_" is the same layout at 4 bits per pixel (low nibble = left pixel):
the colour count is a multiple of 16, and the low byte of an image's
placement word picks its 16-colour palette.

    python3 -I tools/ygo_tex.py D_SYS.BIN 24 -o out/        # entry -> PNGs
    python3 -I tools/ygo_tex.py --file entry.bin -o out/    # an extracted entry
    python3 -I tools/ygo_tex.py D_SYS.BIN 24 --info         # records only
    python3 -I tools/ygo_tex.py D_SYS.BIN 31 --ico -o out/  # save icons
"""
import argparse
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

def parse(b):
    if b[:2] not in (b"Q_", b"q_"):
        raise ValueError("not a Q_/q_ texture")
    n, = struct.unpack_from("<H", b, 2)
    recs = []
    for i in range(n):
        off, place, w, h, a, c = struct.unpack_from("<IIHHHH", b, 4 + 16 * i)
        recs.append(dict(off=off, place=place, w=w, h=h, a=a, b=c))
    p = 4 + 16 * n
    ncol, = struct.unpack_from("<I", b, p)
    pal = list(struct.unpack_from("<%dH" % ncol, b, p + 4))
    return recs, pal


def rgba(c, clear=False):
    r = (c & 31) * 255 // 31
    g = ((c >> 5) & 31) * 255 // 31
    bl = ((c >> 10) & 31) * 255 // 31
    return bytes((r, g, bl, 0 if clear else 255))


def png(path, w, h, rows):
    """rows: bytes of RGBA, h rows of w*4."""
    raw = b"".join(b"\0" + rows[y * w * 4:(y + 1) * w * 4] for y in range(h))

    def chunk(t, d):
        c = t + d
        return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        f.write(chunk(b"IEND", b""))


def decode(b, key=False):
    """Yield (record, width, height, rgba bytes) per image."""
    recs, pal = parse(b)
    four = b[:2] == b"q_"
    per = 16 if four else 256
    lut = [rgba(c, key and i % per == 0) for i, c in enumerate(pal)]
    for r in recs:
        w, h = r["w"], r["h"]
        base = (r["place"] & 0xff) * per
        sub = lut[base:base + per]
        sub += [b"\xff\0\xff\xff"] * (per - len(sub))
        n = (w * h + 1) // 2 if four else w * h
        px = b[r["off"]:r["off"] + n]
        if len(px) < n:
            raise ValueError("image at 0x%x runs past the entry" % r["off"])
        if four:
            # low nibble is the left pixel (PSMT4)
            idx = bytearray(w * h)
            idx[0::2] = bytes(x & 15 for x in px)[:len(idx[0::2])]
            idx[1::2] = bytes(x >> 4 for x in px)[:len(idx[1::2])]
            px = idx
        yield r, w, h, b"".join(sub[i] for i in px)


def decode_ico(b):
    """A PS2 memory-card .ico (magic 0x00010000) -> (128, 128, rgba).

    Header u32 magic, u32 shapes, u32 texture type, f32, u32 vertex count;
    vertices of shapes*8 + 16 bytes; an animation header of 20 bytes and
    one frame per shape (u32 shape, u32 keys, keys x {f32 time, f32 value});
    then the 128x128 RGB5A1 texture, RLE-compressed when type bit 3 is set:
    u32 byte size, then u16 codes -- code & 0x8000 copies 0x10000 - code
    literal pixels, otherwise the next pixel repeats code times.
    """
    magic, shapes, ttype, _, nv = struct.unpack_from("<IIIfI", b)
    if magic != 0x00010000:
        raise ValueError("not a PS2 .ico")
    p = 20 + nv * (shapes * 8 + 16)
    _, _, _, _, frames = struct.unpack_from("<IIfII", b, p)
    p += 20
    for _ in range(frames):
        _, keys = struct.unpack_from("<II", b, p)
        p += 8 + keys * 8
    if ttype & 8:
        size, = struct.unpack_from("<I", b, p)
        p += 4
        end = p + size
        px = []
        while p < end and len(px) < 128 * 128:
            code, = struct.unpack_from("<H", b, p)
            p += 2
            if code & 0x8000:
                n = 0x10000 - code
                px.extend(struct.unpack_from("<%dH" % n, b, p))
                p += 2 * n
            else:
                v, = struct.unpack_from("<H", b, p)
                p += 2
                px.extend([v] * code)
    else:
        px = list(struct.unpack_from("<16384H", b, p))
    px = (px + [0] * 16384)[:16384]
    return 128, 128, b"".join(rgba(c) for c in px)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("container", nargs="?", help="e.g. D_SYS.BIN")
    ap.add_argument("entry", nargs="?", type=int)
    ap.add_argument("--file", help="decode an already-extracted entry file")
    ap.add_argument("-o", "--out", default="extracted-ygo/png")
    ap.add_argument("--key", action="store_true",
                    help="make the 0x03e0 colour key transparent")
    ap.add_argument("--info", action="store_true")
    ap.add_argument("--ico", action="store_true",
                    help="the entry is a pack of PS2 memory-card .ico files "
                         "(D_SYS.BIN 31): write each one's texture")
    a = ap.parse_args()
    if a.file:
        b = open(a.file, "rb").read()
        stem = os.path.splitext(os.path.basename(a.file))[0]
    elif a.container is not None and a.entry is not None:
        import ygo_disc
        b = ygo_disc.Disc().read(a.container, a.entry)
        stem = "%s_%04d" % (os.path.splitext(a.container)[0], a.entry)
    else:
        ap.error("give CONTAINER ENTRY or --file")
    if a.ico:
        import ygo_disc
        os.makedirs(a.out, exist_ok=True)
        subs = ygo_disc.unpack(b) or [(0, b)]
        for i, (_, sb) in enumerate(subs):
            w, h, px = decode_ico(sb)
            path = os.path.join(a.out, "%s_ico%d.png" % (stem, i))
            png(path, w, h, px)
            print("%s  %dx%d" % (path, w, h))
        return
    import ygo_disc
    if b[:2] in (b"Q_", b"q_"):
        sheets = [((), b)]
    else:
        # a pack: every Q_/q_ sheet inside it, named <stem>_<sub>...
        sheets = [(p, lb) for p, lb in ygo_disc.walk(b)
                  if lb[:2] in (b"Q_", b"q_")]
        if not sheets:
            sys.exit("no Q_/q_ sheet in this entry")
    os.makedirs(a.out, exist_ok=True)
    for sub, sb in sheets:
        sstem = stem + "".join("_%d" % k for k in sub)
        recs, pal = parse(sb)
        if a.info:
            print("%s: %s, %d image(s), %d colours" % (
                sstem, sb[:2].decode(), len(recs), len(pal)))
            for i, r in enumerate(recs):
                print("  %3d  off 0x%06x  %4dx%-4d  place 0x%08x  a=%d b=%d" % (
                    i, r["off"], r["w"], r["h"], r["place"], r["a"], r["b"]))
            continue
        for i, (r, w, h, px) in enumerate(decode(sb, a.key)):
            name = sstem if len(recs) == 1 else "%s_%03d" % (sstem, i)
            path = os.path.join(a.out, name + ".png")
            png(path, w, h, px)
            print("%s  %dx%d" % (path, w, h))

if __name__ == "__main__":
    main()
