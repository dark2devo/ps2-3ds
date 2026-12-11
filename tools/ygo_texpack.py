#!/usr/bin/env python3
"""Build a texture pack from ygo_pc captures.

  tools/ygo_texpack.py OUT.bin CAPTURE [CAPTURE...]

Each CAPTURE is a file ygo_pc --tex-capture wrote: the texture transfers
of a run, each with the 256-byte VRAM blocks it left (gs/gs_texpack.c has
both layouts). Transfers are merged by key (the hash of their bytes); a
key seen twice with different blocks is dropped and reported. OUT is what
the 3DS loads as sdmc:/ygocmc_texpack.bin (docs/ygo/gs.md, "Prepared
textures"). The pack is game-derived: never committed.
"""
import struct
import sys

MAGIC_C = b"YTC1"
MAGIC_P = b"YTP1"


def read_captures(paths):
    found = {}
    bad = set()
    for path in paths:
        with open(path, "rb") as f:
            data = f.read()
        pos = 0
        while pos < len(data):
            if data[pos:pos + 4] != MAGIC_C:
                sys.exit(f"{path}: bad record at {pos}")
            key_lo, key_hi, a, b, n = struct.unpack_from("<5I", data, pos + 4)
            pos += 24
            offs = data[pos:pos + 2 * n]
            pos += 2 * n + (2 if n & 1 else 0)
            blocks = data[pos:pos + 256 * n]
            pos += 256 * n
            if len(blocks) != 256 * n:
                sys.exit(f"{path}: truncated")
            key = key_hi << 32 | key_lo
            psm, bw, w, h = a & 0xffff, a >> 16, b & 0xffff, b >> 16
            ent = (psm, bw, w, h, offs, blocks)
            if key in found and found[key] != ent:
                bad.add(key)
            found.setdefault(key, ent)
    for key in bad:
        print(f"key {key:016x}: two different contents, dropped")
        del found[key]
    return found


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    found = read_captures(sys.argv[2:])
    keys = sorted(found)
    n = len(keys)
    pos = 16 + 32 * n
    index = []
    blobs = []
    for key in keys:
        psm, bw, w, h, offs, blocks = found[key]
        nblk = len(offs) // 2
        offs_at = pos
        pad = b"\0\0" if nblk & 1 else b""
        pos += len(offs) + len(pad)
        data_at = pos
        pos += len(blocks)
        index.append(struct.pack("<IIHHHHIIII", key & 0xffffffff, key >> 32,
                                 psm, bw, w, h, nblk, offs_at, data_at, 0))
        blobs += [offs, pad, blocks]
    out = MAGIC_P + struct.pack("<III", n, 0, 0) + b"".join(index) + b"".join(blobs)
    assert len(out) == pos
    with open(sys.argv[1], "wb") as f:
        f.write(out)
    print(f"{sys.argv[1]}: {n} textures, {len(out) >> 10} KB")


if __name__ == "__main__":
    main()
