#!/usr/bin/env python3
r"""Import a PS3-format PS2 save (.PSV) into a host memory card directory,
the layout ps2rt/memcard.c serves (see docs/ygo/bringup.md, "Memory card").

PSV layout (PS2 saves, type 2), all little endian:

    0x00  "\0VSP", u32 0, 20-byte HMAC signature, ...
    0x38  u32 0x2c, u32 type (2 = PS2)
    0x40  u32 sys_pos, sys_size, icon1..3 pos/size (unused here)
    0x64  u32 file count
    0x68  directory entry: u8 created[8], u8 modified[8], u32 entry count
          (files + "." and ".."), u32 attr, char name[32]
    0xa0  file count x { u8 created[8], u8 modified[8], u32 size,
                         u32 attr, char name[32], u32 data offset }

Each file goes to <card>/<dir>/<name>, and its attributes and dates to
the sidecar <card>/<dir>/.mcmeta; the directory's own to <card>/.mcmeta.

    python3 -I tools/ygo_psv.py "PS2 Files/BASLUS-20940.PSV" save/mc0
"""
import argparse
import os
import struct
import sys


def cstr(b):
    return b.split(b"\0", 1)[0].decode("ascii")


def meta_merge(path, name, attr, create, modify):
    lines = []
    if os.path.exists(path):
        with open(path) as f:
            lines = [l for l in f.read().splitlines()
                     if l.split("\t", 1)[0] != name]
    lines.append("%s\t%04x\t%s\t%s" % (name, attr & 0xffff, create.hex(),
                                       modify.hex()))
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("psv")
    ap.add_argument("card", help="host memory card directory, e.g. save/mc0")
    ap.add_argument("--force", action="store_true",
                    help="replace a save directory that already exists")
    a = ap.parse_args()
    b = open(a.psv, "rb").read()
    if b[:4] != b"\0VSP":
        sys.exit("ygo_psv: %s is not a PSV" % a.psv)
    if struct.unpack_from("<I", b, 0x3c)[0] != 2:
        sys.exit("ygo_psv: not a PS2 save (type %d)" %
                 struct.unpack_from("<I", b, 0x3c)[0])
    nfiles, = struct.unpack_from("<I", b, 0x64)
    dcreate, dmodify = b[0x68:0x70], b[0x70:0x78]
    dattr, = struct.unpack_from("<I", b, 0x7c)
    dname = cstr(b[0x80:0xa0])
    out = os.path.join(a.card, dname)
    if os.path.exists(out) and not a.force:
        sys.exit("ygo_psv: %s exists; use --force to replace it" % out)
    os.makedirs(out, exist_ok=True)
    for i in range(nfiles):
        p = 0xa0 + 0x3c * i
        create, modify = b[p:p + 8], b[p + 8:p + 16]
        size, attr = struct.unpack_from("<II", b, p + 16)
        name = cstr(b[p + 24:p + 56])
        off, = struct.unpack_from("<I", b, p + 56)
        if off + size > len(b):
            sys.exit("ygo_psv: %s runs past the file" % name)
        with open(os.path.join(out, name), "wb") as f:
            f.write(b[off:off + size])
        meta_merge(os.path.join(out, ".mcmeta"), name, attr, create, modify)
        print("%-16s %7d bytes  attr %04x" % (name, size, attr & 0xffff))
    meta_merge(os.path.join(a.card, ".mcmeta"), dname, dattr, dcreate, dmodify)
    print("wrote %d files into %s" % (nfiles, out))


if __name__ == "__main__":
    main()
