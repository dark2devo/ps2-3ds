#!/usr/bin/env python3
r"""Yu-Gi-Oh! Capsule Monster Coliseum (SLUS-20940): the D_*.BIN containers.

The containers carry no header of their own. Their tables of contents live
in the ELF's .data, next to the file-name table the loader opens them with:

    0x00414fb0  char *name[32]     "D_MAP.BIN", "D_MAPUNI.BIN", ... "VOICE.BIN"
                                    ("" for unused slots; the loader builds
                                    "\NAME;1" from it at 0x002b14a0)
    0x00415030  u32  *offsets[32]  per-container offset table, or -1
    0x004150b0  u32  *aux[32]      second per-container table, or -1; zero
                                    on disc (filled at run time)

An offset table is u32 byte offsets, one per entry, closed by a sentinel
equal to the container's exact file size; entry i is [off[i], off[i+1]).
Equal neighbours are empty slots. The read-size helper at 0x002b16c0
masks bit 31 off both words and rounds the difference up to 2048; no
offset on this disc has bit 31 set.

Containers whose slot points nowhere (VOICE.BIN, and the unused names
D_BTUNIT/D_RBG/D_BITM/D_EVENT/D_MOVIE/D_BGM, which are not on the disc)
have no table here.

This module is imported by ygo_extract.py, ygo_tex.py and ygo_audio.py.
"""
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))


def _find_disc():
    """$YGO_DISC, else the first "PS2 Files/YGO-CMC" above tools/ (a git
    worktree under .claude/worktrees/ finds the main checkout's copy)."""
    env = os.environ.get("YGO_DISC")
    if env:
        return env
    d = os.path.dirname(HERE)
    while True:
        cand = os.path.join(d, "PS2 Files", "YGO-CMC")
        if os.path.isdir(cand):
            return cand
        up = os.path.dirname(d)
        if up == d:
            return os.path.join(os.path.dirname(HERE), "PS2 Files", "YGO-CMC")
        d = up


DISC = _find_disc()

NAME_TABLE = 0x00414fb0
OFFSET_TABLE = 0x00415030
AUX_TABLE = 0x004150b0
SLOTS = 32


class Elf:
    """The one PT_LOAD segment of SLUS_209.40, addressed by vaddr."""

    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        if self.data[:4] != b"\x7fELF":
            raise ValueError("%s is not an ELF" % path)
        phoff, = struct.unpack_from("<I", self.data, 0x1c)
        phnum, = struct.unpack_from("<H", self.data, 0x2c)
        self.segs = []
        for i in range(phnum):
            _, off, va, _, fsz, _, _, _ = struct.unpack_from(
                "<8I", self.data, phoff + 32 * i)
            if fsz:
                self.segs.append((va, off, fsz))

    def off(self, va):
        for sva, soff, sz in self.segs:
            if sva <= va < sva + sz:
                return soff + va - sva
        raise ValueError("vaddr 0x%08x not in a file-backed segment" % va)

    def u32(self, va):
        return struct.unpack_from("<I", self.data, self.off(va))[0]

    def cstr(self, va):
        o = self.off(va)
        return self.data[o:self.data.index(b"\0", o)].decode("latin-1")


class Disc:
    def __init__(self, root=DISC):
        self.root = root
        self.elf = Elf(os.path.join(root, "SLUS_209.40"))
        self.slots = []
        for i in range(SLOTS):
            name = self.elf.cstr(self.elf.u32(NAME_TABLE + 4 * i))
            tbl = self.elf.u32(OFFSET_TABLE + 4 * i)
            self.slots.append((name, None if tbl == 0xffffffff else tbl))

    def containers(self):
        """Names of containers that exist on disc and have a table."""
        seen = []
        for name, tbl in self.slots:
            if tbl is not None and name not in seen and \
                    os.path.exists(os.path.join(self.root, name)):
                seen.append(name)
        return seen

    def offsets(self, name):
        path = os.path.join(self.root, name)
        size = os.path.getsize(path)
        for n, tbl in self.slots:
            if n == name and tbl is not None:
                offs = []
                while True:
                    v = self.elf.u32(tbl + 4 * len(offs)) & 0x7fffffff
                    offs.append(v)
                    if v == size:
                        return offs
                    if v > size or len(offs) > 100000:
                        raise ValueError("%s: table runs past the file" % name)
        raise KeyError("%s has no offset table in the ELF" % name)

    def entries(self, name):
        """[(index, offset, size)] including empty slots."""
        offs = self.offsets(name)
        return [(i, offs[i], offs[i + 1] - offs[i]) for i in range(len(offs) - 1)]

    def read(self, name, index):
        offs = self.offsets(name)
        with open(os.path.join(self.root, name), "rb") as f:
            f.seek(offs[index])
            return f.read(offs[index + 1] - offs[index])


def guess_type(b):
    """A short type tag for an entry's bytes."""
    if not b:
        return "empty"
    if b[:2] == b"Q_":
        return "qtex8"
    if b[:2] == b"q_":
        return "qtex4"
    if b[:4] == b"TIM2":
        return "tim2"
    if b[:4] == b"VAGp":
        return "vag"
    if len(b) >= 0x30 and struct.unpack_from("<I", b, 0x28)[0] == 0xfada:
        return "igb"
    # A small word-aligned wrapper ahead of an IGB (D_MAP, D_ANM, D_SYS...).
    for at in range(4, min(len(b) - 0x30, 0x100), 4):
        if struct.unpack_from("<I", b, at + 0x28)[0] == 0xfada:
            return "igb@0x%x" % at
    if b[8:16] == b"IECSsreV" or b[0x20:0x28] == b"IECSsreV":
        return "sony-hd"
    if b[:4] == b"\x00\x00\x01\x00":
        return "ps2-ico"
    if not any(b[:4096]):
        return "zeros"
    if not any(b[:16]) and len(b) >= 64 and all(
            b[i + 1] in (0, 2, 3, 6) and (b[i] >> 4) <= 4
            for i in range(16, min(len(b) - 15, 16 * 64), 16)):
        return "ps-adpcm"
    return "unknown"


def unpack(b):
    """Split a "pack" entry into its sub-files, or return None.

    A pack starts with a table of u32 words, each a *self-relative* offset:
    word k at byte 4k points at 4k + word[k]. Word 0 therefore is the
    table's own size, the first sub-file's offset. The table runs to that
    size or to the first zero word; the last target is the end of the last
    sub-file, so sub-file i spans [abs[i], abs[i+1]) (equal targets are
    empty slots, as in D_MAP). Packs nest: a D_ANM entry is a one-file pack
    around a one-file pack around an IGB.
    """
    if len(b) < 8:
        return None
    hdr, = struct.unpack_from("<I", b)
    if hdr < 8 or hdr > 0x400 or hdr % 4 or hdr >= len(b):
        return None
    words = struct.unpack_from("<%dI" % (hdr // 4), b)
    offs = [hdr]
    for k in range(1, len(words)):
        if words[k] == 0:
            break
        a = words[k] + 4 * k
        if a < offs[-1] or a > len(b):
            return None
        offs.append(a)
    if len(offs) < 2:
        return None
    return [(offs[i], b[offs[i]:offs[i + 1]]) for i in range(len(offs) - 1)]


def walk(b, path=()):
    """Yield (path, bytes) for every leaf, descending into packs."""
    subs = None if b[:2] in (b"Q_", b"q_") or guess_type(b) == "igb" \
        else unpack(b)
    if not subs:
        yield path, b
        return
    for i, (_, sb) in enumerate(subs):
        for leaf in walk(sb, path + (i,)):
            yield leaf
