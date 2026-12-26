#!/usr/bin/env python3
"""Reads the files of a PS2 disc image (.iso, ISO 9660), without bsdtar.

ygo_builder.py takes the disc's files from it. Only what PS2 discs use is
read: the primary volume, 2048-byte sectors, files in one piece.

    python3 -I tools/ygo_iso.py game.iso            list the files
    python3 -I tools/ygo_iso.py game.iso -o DIR     copy them out

Python 3.8+, standard library only.
"""
import argparse
import calendar
import os
import struct
import sys

SECTOR = 2048
CHUNK = 4 << 20


class IsoError(Exception):
    pass


def _mtime(b):
    """A directory record's 7-byte date as seconds since 1970 (or None)."""
    y, mo, d, h, mi, s, tz = struct.unpack("<6Bb", b)
    if not (1 <= mo <= 12 and 1 <= d <= 31):
        return None
    return calendar.timegm((1900 + y, mo, d, h, mi, s)) - tz * 15 * 60


class Iso:
    """files: [(path with /, first sector, size, mtime)], sorted by sector."""

    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = os.path.getsize(path)
        try:
            self.files = self._read_all()
        except BaseException:
            self.f.close()
            raise

    def close(self):
        self.f.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _at(self, sector, size):
        if sector * SECTOR + size > self.size:
            raise IsoError("the image is cut short (its copy didn't finish?)")
        self.f.seek(sector * SECTOR)
        return self.f.read(size)

    def _read_all(self):
        if self.size < 17 * SECTOR:
            raise IsoError("this file is not a disc image")
        pvd = self._at(16, SECTOR)
        if pvd[:6] != b"\x01CD001":
            raise IsoError("this file is not a plain .iso disc image")
        lba, = struct.unpack_from("<I", pvd, 156 + 2)
        size, = struct.unpack_from("<I", pvd, 156 + 10)
        out, seen, todo = [], set(), [("", lba, size)]
        while todo:
            prefix, lba, size = todo.pop()
            if lba in seen:
                continue
            seen.add(lba)
            for name, is_dir, at, n, when in self._dir(lba, size):
                if is_dir:
                    todo.append((prefix + name + "/", at, n))
                else:
                    if at * SECTOR + n > self.size:
                        raise IsoError("the image is cut short: %s lies past "
                                       "its end" % (prefix + name))
                    out.append((prefix + name, at, n, when))
        out.sort(key=lambda e: (e[1], e[0]))
        return out

    def _dir(self, lba, size):
        data = self._at(lba, size)
        p = 0
        while p < len(data):
            n = data[p]
            if n == 0:                  # records don't cross sectors
                p = (p // SECTOR + 1) * SECTOR
                continue
            rec = data[p:p + n]
            p += n
            if len(rec) < 34 or len(rec) < 33 + rec[32]:
                raise IsoError("a damaged folder in the image")
            raw = rec[33:33 + rec[32]]
            if raw in (b"\x00", b"\x01"):
                continue
            name = raw.decode("latin-1").split(";")[0]
            if name.endswith("."):
                name = name[:-1]
            if not name or name in (".", "..") or \
                    any(c in '/\\:*?"<>|' or c < " " for c in name):
                raise IsoError("a file name in the image can't be used: %r"
                               % name)
            at, = struct.unpack_from("<I", rec, 2)
            length, = struct.unpack_from("<I", rec, 10)
            yield name, bool(rec[25] & 2), at, length, _mtime(rec[18:25])

    def chunks(self, entry):
        _, at, left, _ = entry
        self.f.seek(at * SECTOR)
        while left:
            b = self.f.read(min(CHUNK, left))
            if not b:
                raise IsoError("the image ended early")
            left -= len(b)
            yield b


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("iso")
    ap.add_argument("-o", "--out", help="copy the files into this folder")
    a = ap.parse_args(argv)
    try:
        with Iso(a.iso) as iso:
            for e in iso.files:
                print("%10d  %s" % (e[2], e[0]))
                if not a.out:
                    continue
                dst = os.path.join(a.out, *e[0].split("/"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                with open(dst, "wb") as f:
                    for b in iso.chunks(e):
                        f.write(b)
                if e[3]:
                    os.utime(dst, (e[3], e[3]))
    except (OSError, IsoError) as e:
        sys.exit("error: %s" % e)
    return 0


if __name__ == "__main__":
    sys.exit(main())
