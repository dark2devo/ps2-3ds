#!/usr/bin/env python3
r"""Yu-Gi-Oh! CMC (SLUS-20940): Alchemy's VU microcode library, decoded.

Shared by tools/vuemu.py (the reference interpreter), tools/ygo_vu_check.py
(the differential tests) and ps2recomp/vu/vurecomp.py (the VU -> C static
recompiler). The format is documented in docs/ygo/vu-microcode.md.

    library   0x003d8780..0x003ec6c0 in SLUS_209.40, 10216 raw 64-bit pairs
              (lower word first, upper word second, little endian)
    symbols   0x003f98f0 "vu1_entry_X;off;vu1_end_X;off;..." byte offsets
    records   0x003f6d60 "NAME;stage mask;;slot word;;;;SHARED." x 172

A *module* is a named [entry, end) range. Modules that a SHARED record
groups (or whose ranges overlap) are uploaded together; the union is a
*block*, the unit that is position independent (PC-relative branches stay
inside it) and that the recompiler turns into one C function.

    python3 -I tools/ygo_vu.py              # module table and blocks
    python3 -I tools/ygo_vu.py --dis TRANS_MVP
    python3 -I tools/ygo_vu.py --stats      # opcode histogram
    python3 -I tools/ygo_vu.py --hazards    # what the code relies on
"""
import argparse
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ygo_disc   # noqa: E402

UCODE = 0x003d8780
UCODE_SIZE = 81728
UCODE_SYMS = 0x003f98f0
UCODE_MODS = 0x003f6d60
ELF_PATH = os.path.join(ygo_disc.DISC, "SLUS_209.40")

LANES = "xyzw"


# ---------------------------------------------------------------------------
# loading
# ---------------------------------------------------------------------------

class Library:
    """The raw library and its tables."""

    def __init__(self, path=ELF_PATH):
        self.elf = ygo_disc.Elf(path)
        o = self.elf.off(UCODE)
        self.code = self.elf.data[o:o + UCODE_SIZE]
        self.npairs = len(self.code) // 8
        self.symbols = self._symbols()
        self.records = self._records()
        self.modules = [(n, a, b) for n, a, b in self.symbols
                        if b is not None and n != "UCODE_BEGIN"]
        self.blocks = self._blocks()

    def pair(self, off):
        """(lower, upper) words of the pair at library byte offset `off`."""
        return struct.unpack_from("<II", self.code, off)

    def _cstr(self, va, limit):
        o = self.elf.off(va)
        raw = self.elf.data[o:o + limit]
        return raw[:raw.index(b"\0")].decode("ascii")

    def _symbols(self):
        """[(name, entry, end or None)] in symbol-string order."""
        f = self._cstr(UCODE_SYMS, 0x4000).split(";")
        ent, end, order = {}, {}, []
        for k in range(0, len(f) - 1, 2):
            name, off = f[k], int(f[k + 1])
            if name.startswith("vu1_entry_"):
                ent[name[10:]] = off
                order.append(name[10:])
            elif name.startswith("vu1_end_"):
                end[name[8:]] = off
        return [(n, ent[n], end.get(n)) for n in order]

    def _records(self):
        """{name: (stage mask, slot word, shared group or '')}."""
        out = {}
        for rec in self._cstr(UCODE_MODS, 0x2000).split("."):
            if rec:
                f = rec.split(";")
                out[f[0]] = (int(f[1]), int(f[3]), f[7] if len(f) > 7 else "")
        return out

    def _blocks(self):
        """Unions of overlapping module ranges: [(lo, hi, [names])]."""
        rs = sorted(((a, b, n) for n, a, b in self.modules),
                    key=lambda r: (r[0], -r[1]))
        out = []
        for a, b, n in rs:
            if out and a < out[-1][1]:
                lo, hi, names = out[-1]
                out[-1] = (lo, max(hi, b), names + [n])
            else:
                out.append((a, b, [n]))
        return out

    def module(self, name):
        for n, a, b in self.modules:
            if n == name:
                return a, b
        raise KeyError(name)

    def block_of(self, off):
        for lo, hi, names in self.blocks:
            if lo <= off < hi:
                return lo, hi, names
        return None


# ---------------------------------------------------------------------------
# decoding into structured instructions
# ---------------------------------------------------------------------------

def _s11(w):
    v = w & 0x7ff
    return v - 0x800 if v & 0x400 else v


def _dest(w):
    """xyzw mask as bit 0 = x .. bit 3 = w (encoding: bit 24 = x)."""
    return sum(1 << i for i in range(4) if w & (1 << (24 - i)))


def dest_str(m):
    return "".join(LANES[i] for i in range(4) if m & (1 << i)) or "none"


class Upper:
    """op: nop | add sub mul madd msub max mini | opmula opmsub | itof ftoi
    abs | clip. src: 'ft' 'bc' 'i' 'q'. acc: the target is ACC."""
    __slots__ = ("op", "dest", "fd", "fs", "ft", "bc", "src", "acc", "n")

    def __init__(self, op, dest=0, fd=0, fs=0, ft=0, bc=0, src="ft",
                 acc=False, n=0):
        self.op, self.dest, self.fd, self.fs, self.ft = op, dest, fd, fs, ft
        self.bc, self.src, self.acc, self.n = bc, src, acc, n

    def sets_mac(self):
        """FMAC arithmetic updates MAC/status; max/mini/cvt/abs/clip do not."""
        return self.op in ("add", "sub", "mul", "madd", "msub",
                           "opmula", "opmsub")

    def text(self):
        d = dest_str(self.dest)
        if self.op == "nop":
            return "nop"
        if self.op == "clip":
            return "clipw.xyz vf%02d,vf%02dw" % (self.fs, self.ft)
        if self.op in ("itof", "ftoi"):
            return "%s%d.%s vf%02d,vf%02d" % (self.op, self.n, d, self.ft,
                                             self.fs)
        if self.op == "abs":
            return "abs.%s vf%02d,vf%02d" % (d, self.ft, self.fs)
        if self.op == "opmula":
            return "opmula.xyz ACC,vf%02d,vf%02d" % (self.fs, self.ft)
        if self.op == "opmsub":
            return "opmsub.xyz vf%02d,vf%02d,vf%02d" % (self.fd, self.fs,
                                                       self.ft)
        name = self.op + ("a" if self.acc else "")
        tgt = "ACC" if self.acc else "vf%02d" % self.fd
        if self.src == "bc":
            return "%s%s.%s %s,vf%02d,vf%02d%s" % (
                name, LANES[self.bc], d, tgt, self.fs, self.ft,
                LANES[self.bc])
        if self.src in ("i", "q"):
            return "%s%s.%s %s,vf%02d,%s" % (name, self.src, d, tgt, self.fs,
                                            self.src.upper())
        return "%s.%s %s,vf%02d,vf%02d" % (name, d, tgt, self.fs, self.ft)


_ARITH = ("add", "sub", "madd", "msub", "max", "mini", "mul")


def decode_upper(w):
    w &= 0x07ffffff
    fn = w & 0x3f
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    d = _dest(w)
    if fn < 0x1c:
        return Upper(_ARITH[fn >> 2], d, fd, fs, ft, fn & 3, "bc")
    t = {0x1c: ("mul", "q"), 0x1d: ("max", "i"), 0x1e: ("mul", "i"),
         0x1f: ("mini", "i"), 0x20: ("add", "q"), 0x21: ("madd", "q"),
         0x22: ("add", "i"), 0x23: ("madd", "i"), 0x24: ("sub", "q"),
         0x25: ("msub", "q"), 0x26: ("sub", "i"), 0x27: ("msub", "i"),
         0x28: ("add", "ft"), 0x29: ("madd", "ft"), 0x2a: ("mul", "ft"),
         0x2b: ("max", "ft"), 0x2c: ("sub", "ft"), 0x2d: ("msub", "ft"),
         0x2e: ("opmsub", "ft"), 0x2f: ("mini", "ft")}
    if fn in t:
        op, src = t[fn]
        return Upper(op, d, fd, fs, ft, 0, src)
    if fn < 0x3c:
        raise ValueError("upper 0x%08x" % w)
    x = (w & 3) | ((w >> 4) & 0x7c)
    if x < 0x10:
        return Upper(("add", "sub", "madd", "msub")[x >> 2], d, 0, fs, ft,
                     x & 3, "bc", acc=True)
    if x < 0x14:
        return Upper("itof", d, 0, fs, ft, n=(0, 4, 12, 15)[x & 3])
    if x < 0x18:
        return Upper("ftoi", d, 0, fs, ft, n=(0, 4, 12, 15)[x & 3])
    if x < 0x1c:
        return Upper("mul", d, 0, fs, ft, x & 3, "bc", acc=True)
    t = {0x1c: ("mul", "q"), 0x1e: ("mul", "i"), 0x20: ("add", "q"),
         0x21: ("madd", "q"), 0x22: ("add", "i"), 0x23: ("madd", "i"),
         0x24: ("sub", "q"), 0x25: ("msub", "q"), 0x26: ("sub", "i"),
         0x27: ("msub", "i"), 0x28: ("add", "ft"), 0x29: ("madd", "ft"),
         0x2a: ("mul", "ft"), 0x2c: ("sub", "ft"), 0x2d: ("msub", "ft")}
    if x in t:
        op, src = t[x]
        return Upper(op, d, 0, fs, ft, 0, src, acc=True)
    if x == 0x1d:
        return Upper("abs", d, 0, fs, ft)
    if x == 0x1f:
        return Upper("clip", 0x7, 0, fs, ft)
    if x == 0x2e:
        return Upper("opmula", 0x7, 0, fs, ft, acc=True)
    if x == 0x2f:
        return Upper("nop")
    raise ValueError("upper 0x%08x" % w)


class Lower:
    """op names follow the VU manual (lq, sqi, iaddiu, ibne, div, eleng...).
    Fields used per op: dest, ft/fs (VF), it/is_/id (VI), imm, fsf/ftf
    (broadcast lane of fs/ft), target (branch target, library byte offset
    relative to the same block, i.e. pc + 8 + imm * 8)."""
    __slots__ = ("op", "dest", "ft", "fs", "it", "is_", "id", "imm", "fsf",
                 "ftf", "target")

    def __init__(self, op, **kw):
        self.op = op
        self.dest = kw.get("dest", 0)
        self.ft = kw.get("ft", 0)
        self.fs = kw.get("fs", 0)
        self.it = kw.get("it", 0)
        self.is_ = kw.get("is_", 0)
        self.id = kw.get("id", 0)
        self.imm = kw.get("imm", 0)
        self.fsf = kw.get("fsf", 0)
        self.ftf = kw.get("ftf", 0)
        self.target = kw.get("target", None)

    def text(self):
        o, d = self.op, dest_str(self.dest)
        vi = lambda r: "vi%02d" % r          # noqa: E731
        vf = lambda r: "vf%02d" % r          # noqa: E731
        if o in ("nop", "waitq", "waitp"):
            return o
        if o in ("iadd", "isub", "iand", "ior"):
            return "%s %s,%s,%s" % (o, vi(self.id), vi(self.is_), vi(self.it))
        if o in ("iaddi", "iaddiu", "isubiu"):
            return "%s %s,%s,%d" % (o, vi(self.it), vi(self.is_), self.imm)
        if o in ("lq", "lqi", "lqd"):
            a = {"lq": "%d(%s)" % (self.imm, vi(self.is_)),
                 "lqi": "(%s++)" % vi(self.is_),
                 "lqd": "(--%s)" % vi(self.is_)}[o]
            return "%s.%s %s,%s" % (o, d, vf(self.ft), a)
        if o in ("sq", "sqi", "sqd"):
            a = {"sq": "%d(%s)" % (self.imm, vi(self.it)),
                 "sqi": "(%s++)" % vi(self.it),
                 "sqd": "(--%s)" % vi(self.it)}[o]
            return "%s.%s %s,%s" % (o, d, vf(self.fs), a)
        if o in ("ilw", "isw"):
            return "%s.%s %s,%d(%s)" % (o, d, vi(self.it), self.imm,
                                        vi(self.is_))
        if o in ("ilwr", "iswr"):
            return "%s.%s %s,(%s)" % (o, d, vi(self.it), vi(self.is_))
        if o in ("move", "mr32"):
            return "%s.%s %s,%s" % (o, d, vf(self.ft), vf(self.fs))
        if o == "mfir":
            return "mfir.%s %s,%s" % (d, vf(self.ft), vi(self.is_))
        if o == "mtir":
            return "mtir %s,%s%s" % (vi(self.it), vf(self.fs),
                                     LANES[self.fsf])
        if o == "mfp":
            return "mfp.%s %s,P" % (d, vf(self.ft))
        if o in ("div", "rsqrt"):
            return "%s Q,%s%s,%s%s" % (o, vf(self.fs), LANES[self.fsf],
                                       vf(self.ft), LANES[self.ftf])
        if o == "sqrt":
            return "sqrt Q,%s%s" % (vf(self.ft), LANES[self.ftf])
        if o in ("xtop", "xitop"):
            return "%s %s" % (o, vi(self.it))
        if o == "xgkick":
            return "xgkick %s" % vi(self.is_)
        if o in ("esadd", "ersadd", "eleng", "erleng", "esum",
                 "eatanxy", "eatanxz"):
            return "%s P,%s" % (o, vf(self.fs))
        if o in ("esqrt", "ersqrt", "ercpr", "esin", "eatan", "eexp"):
            return "%s P,%s%s" % (o, vf(self.fs), LANES[self.fsf])
        if o in ("fcset", "fsset"):
            return "%s 0x%x" % (o, self.imm)
        if o in ("fceq", "fcand", "fcor"):
            return "%s vi01,0x%06x" % (o, self.imm)
        if o in ("fseq", "fsand", "fsor"):
            return "%s %s,0x%03x" % (o, vi(self.it), self.imm)
        if o in ("fmeq", "fmand", "fmor"):
            return "%s %s,%s" % (o, vi(self.it), vi(self.is_))
        if o == "fcget":
            return "fcget %s" % vi(self.it)
        if o == "b":
            return "b 0x%05x" % self.target
        if o == "bal":
            return "bal %s,0x%05x" % (vi(self.it), self.target)
        if o in ("ibeq", "ibne"):
            return "%s %s,%s,0x%05x" % (o, vi(self.it), vi(self.is_),
                                        self.target)
        if o in ("ibltz", "ibgtz", "iblez", "ibgez"):
            return "%s %s,0x%05x" % (o, vi(self.is_), self.target)
        if o == "jr":
            return "jr %s" % vi(self.is_)
        if o == "jalr":
            return "jalr %s,%s" % (vi(self.it), vi(self.is_))
        if o == "loi":
            return "loi 0x%08x" % self.imm
        if o in ("rnext", "rget"):
            return "%s.%s %s,R" % (o, d, vf(self.ft))
        if o in ("rinit", "rxor"):
            return "%s R,%s%s" % (o, vf(self.fs), LANES[self.fsf])
        return o


_LSPEC = {
    0x30: "move", 0x31: "mr32", 0x34: "lqi", 0x35: "sqi", 0x36: "lqd",
    0x37: "sqd", 0x38: "div", 0x39: "sqrt", 0x3a: "rsqrt", 0x3b: "waitq",
    0x3c: "mtir", 0x3d: "mfir", 0x3e: "ilwr", 0x3f: "iswr", 0x40: "rnext",
    0x41: "rget", 0x42: "rinit", 0x43: "rxor", 0x64: "mfp", 0x68: "xtop",
    0x69: "xitop", 0x6c: "xgkick", 0x70: "esadd", 0x71: "ersadd",
    0x72: "eleng", 0x73: "erleng", 0x74: "eatanxy", 0x75: "eatanxz",
    0x76: "esum", 0x78: "esqrt", 0x79: "ersqrt", 0x7a: "ercpr",
    0x7b: "waitp", 0x7c: "esin", 0x7d: "eatan", 0x7e: "eexp",
}
_BR = {0x20: "b", 0x21: "bal", 0x28: "ibeq", 0x29: "ibne", 0x2c: "ibltz",
       0x2d: "ibgtz", 0x2e: "iblez", 0x2f: "ibgez"}


def decode_lower(w, pc):
    op = w >> 25
    it, is_, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    d = _dest(w)
    fsf, ftf = (w >> 21) & 3, (w >> 23) & 3
    if op == 0x40:
        fn = w & 0x3f
        if fn in (0x30, 0x31, 0x34, 0x35):
            return Lower({0x30: "iadd", 0x31: "isub", 0x34: "iand",
                          0x35: "ior"}[fn], id=fd & 15, is_=is_ & 15,
                         it=it & 15)
        if fn == 0x32:
            return Lower("iaddi", it=it & 15, is_=is_ & 15,
                         imm=fd - 32 if fd & 0x10 else fd)
        if fn < 0x3c:
            raise ValueError("lower 0x%08x" % w)
        name = _LSPEC.get((w & 3) | ((w >> 4) & 0x7c))
        if name is None:
            raise ValueError("lower 0x%08x" % w)
        if name == "move" and d == 0:
            return Lower("nop")
        if name in ("move", "mr32"):
            return Lower(name, dest=d, ft=it, fs=is_)
        if name in ("lqi", "lqd"):
            return Lower(name, dest=d, ft=it, is_=is_ & 15)
        if name in ("sqi", "sqd"):
            return Lower(name, dest=d, fs=is_, it=it & 15)
        if name in ("div", "rsqrt", "sqrt"):
            return Lower(name, fs=is_, ft=it, fsf=fsf, ftf=ftf)
        if name == "mtir":
            return Lower(name, it=it & 15, fs=is_, fsf=fsf)
        if name == "mfir":
            return Lower(name, dest=d, ft=it, is_=is_ & 15)
        if name in ("ilwr", "iswr"):
            return Lower(name, dest=d, it=it & 15, is_=is_ & 15)
        if name == "mfp":
            return Lower(name, dest=d, ft=it)
        if name in ("xtop", "xitop"):
            return Lower(name, it=it & 15)
        if name == "xgkick":
            return Lower(name, is_=is_ & 15)
        if name in ("waitq", "waitp"):
            return Lower(name)
        if name in ("rnext", "rget"):
            return Lower(name, dest=d, ft=it)
        if name in ("rinit", "rxor"):
            return Lower(name, fs=is_, fsf=fsf)
        return Lower(name, fs=is_, fsf=fsf)        # EFU ops
    if op in (0x00, 0x01, 0x04, 0x05):
        name = {0: "lq", 1: "sq", 4: "ilw", 5: "isw"}[op]
        if op == 0x00:
            return Lower(name, dest=d, ft=it, is_=is_ & 15, imm=_s11(w))
        if op == 0x01:
            return Lower(name, dest=d, fs=is_, it=it & 15, imm=_s11(w))
        return Lower(name, dest=d, it=it & 15, is_=is_ & 15, imm=_s11(w))
    if op in (0x08, 0x09):
        return Lower("iaddiu" if op == 0x08 else "isubiu", it=it & 15,
                     is_=is_ & 15, imm=((w >> 10) & 0x7800) | (w & 0x7ff))
    if 0x10 <= op <= 0x13:
        return Lower(("fceq", "fcset", "fcand", "fcor")[op - 0x10],
                     it=1, imm=w & 0xffffff)
    if 0x14 <= op <= 0x17:
        return Lower(("fseq", "fsset", "fsand", "fsor")[op - 0x14],
                     it=it & 15, imm=((w >> 10) & 0x800) | (w & 0x7ff))
    if op in (0x18, 0x1a, 0x1b):
        return Lower({0x18: "fmeq", 0x1a: "fmand", 0x1b: "fmor"}[op],
                     it=it & 15, is_=is_ & 15)
    if op == 0x1c:
        return Lower("fcget", it=it & 15)
    if op in _BR:
        return Lower(_BR[op], it=it & 15, is_=is_ & 15,
                     target=pc + 8 + _s11(w) * 8)
    if op == 0x24:
        return Lower("jr", is_=is_ & 15)
    if op == 0x25:
        return Lower("jalr", it=it & 15, is_=is_ & 15)
    raise ValueError("lower 0x%08x" % w)


class Instr:
    __slots__ = ("pc", "lo", "up", "upper", "lower", "ibit", "ebit",
                 "mbit", "dbit", "tbit")

    def __init__(self, pc, lo, up):
        self.pc, self.lo, self.up = pc, lo, up
        self.ibit = bool(up >> 31 & 1)
        self.ebit = bool(up >> 30 & 1)
        self.mbit = bool(up >> 29 & 1)
        self.dbit = bool(up >> 28 & 1)
        self.tbit = bool(up >> 27 & 1)
        self.upper = decode_upper(up)
        if self.ibit:
            self.lower = Lower("loi", imm=lo)
        else:
            self.lower = decode_lower(lo, pc)

    def flags(self):
        return "".join(c for c, b in zip("IEMDT", (
            self.ibit, self.ebit, self.mbit, self.dbit, self.tbit)) if b)

    def text(self):
        return "%05x %-3s %-34s %s" % (self.pc, self.flags(),
                                       self.upper.text(), self.lower.text())


BRANCHES = ("b", "bal", "ibeq", "ibne", "ibltz", "ibgtz", "iblez", "ibgez",
            "jr", "jalr")


def decode_all(lib):
    """{library byte offset: Instr} for every pair."""
    return {off: Instr(off, *lib.pair(off))
            for off in range(0, lib.npairs * 8, 8)}


# ---------------------------------------------------------------------------
# register use, for the analyses and the recompiler
# ---------------------------------------------------------------------------

def upper_reads_vf(u):
    """[(vf, lane mask)] the upper reads."""
    if u.op == "nop":
        return []
    if u.op == "clip":
        return [(u.fs, 0x7), (u.ft, 0x8)]
    if u.op in ("itof", "ftoi", "abs"):
        return [(u.fs, u.dest)]
    if u.op in ("opmula", "opmsub"):
        return [(u.fs, 0x7), (u.ft, 0x7)]
    r = [(u.fs, u.dest)]
    if u.src == "bc":
        r.append((u.ft, 1 << u.bc))
    elif u.src == "ft":
        r.append((u.ft, u.dest))
    return r


def upper_writes_vf(u):
    if u.op in ("nop", "clip") or u.acc:
        return None
    if u.op in ("itof", "ftoi", "abs"):
        return u.ft
    return u.fd


def lower_vi_reads(l):
    o = l.op
    if o in ("iadd", "isub", "iand", "ior"):
        return {l.is_, l.it}
    if o in ("iaddi", "iaddiu", "isubiu", "lq", "lqi", "lqd", "ilw",
             "ilwr", "mfir", "xgkick", "jr", "jalr", "ibltz", "ibgtz",
             "iblez", "ibgez", "fmeq", "fmand", "fmor"):
        return {l.is_}
    if o in ("sq", "sqi", "sqd"):
        return {l.it}
    if o in ("isw", "iswr", "ibeq", "ibne"):
        return {l.is_, l.it}
    return set()


def lower_vi_writes(l):
    o = l.op
    if o in ("iadd", "isub", "iand", "ior"):
        return {l.id}
    if o in ("iaddi", "iaddiu", "isubiu", "ilw", "ilwr", "mtir", "xtop",
             "xitop", "fseq", "fsand", "fsor", "fmeq", "fmand", "fmor",
             "fcget", "bal", "jalr"):
        return {l.it}
    if o in ("lqi", "lqd"):
        return {l.is_}
    if o in ("sqi", "sqd"):
        return {l.it}
    if o in ("fceq", "fcand", "fcor"):
        return {1}
    return set()


def lower_vf_reads(l):
    o = l.op
    if o in ("sq", "sqi", "sqd", "move", "mr32", "mtir") or o in EFU_OPS:
        return {l.fs} - {0}
    if o in ("div", "rsqrt"):
        return {l.fs, l.ft} - {0}
    if o == "sqrt":
        return {l.ft} - {0}
    return set()


def lower_vf_write(l):
    if l.op in ("lq", "lqi", "lqd", "move", "mr32", "mfir", "mfp") and l.ft:
        return l.ft
    return None


EFU_OPS = ("eleng", "erleng", "ercpr", "eexp", "esadd", "ersadd", "esum",
           "esqrt", "ersqrt", "esin", "eatan", "eatanxy", "eatanxz")


# ---------------------------------------------------------------------------
# control flow inside a block
# ---------------------------------------------------------------------------

def block_entries(lib, code, lo, hi):
    """Library offsets inside [lo, hi) that vu_exec may be asked to start
    at: module entries, the pair after an E-bit's delay slot (where MSCNT
    continues) and the pair after a bal/jalr's delay slot (where a jr
    returns)."""
    ents = {a for _n, a, _b in lib.modules if lo <= a < hi}
    for pc in range(lo, hi, 8):
        i = code[pc]
        if (i.ebit or i.lower.op in ("bal", "jalr")) and pc + 16 < hi:
            ents.add(pc + 16)
    return ents


def all_entries(lib, code):
    out = set()
    for lo, hi, _n in lib.blocks:
        out |= block_entries(lib, code, lo, hi)
    return out


def successors(code, lo, hi, pc):
    """Pairs that can run after pc inside the block (delay slots honoured;
    leaving the block -- jr, falling off, the E-bit stop -- is not listed)."""
    i = code[pc]
    prev = code.get(pc - 8) if pc - 8 >= lo else None
    if prev is not None and prev.ebit:
        return []
    if prev is not None and prev.lower.op in BRANCHES:
        pl = prev.lower
        if pl.op in ("jr", "jalr"):
            succ = []
        elif pl.op in ("b", "bal"):
            succ = [pl.target]
        else:
            succ = [pl.target, pc + 8]
    else:
        succ = [pc + 8]
    if i.ebit:
        succ = [pc + 8]
    return [s for s in succ if lo <= s < hi]


def predecessors(lib, code):
    preds = {}
    for lo, hi, _n in lib.blocks:
        for pc in range(lo, hi, 8):
            for s in successors(code, lo, hi, pc):
                preds.setdefault(s, set()).add(pc)
    return preds


# ---------------------------------------------------------------------------
# hazard survey (docs/ygo/vu-microcode.md, "What the library relies on")
# ---------------------------------------------------------------------------

Q_LAT = {"div": 7, "sqrt": 7, "rsqrt": 13}
P_LAT = {"eleng": 18, "erleng": 24, "ercpr": 12, "eexp": 44}
FLAG_READ_MAC = ("fmand", "fmeq", "fmor", "fsand", "fseq", "fsor")
FLAG_READ_CLIP = ("fcand", "fceq", "fcor", "fcget")


def _paths(preds, pc, depth):
    out = []

    def rec(p, acc, d):
        if d == depth or not preds.get(p):
            out.append(list(reversed(acc)))
            return
        for q in sorted(preds[p]):
            rec(q, acc + [q], d + 1)
    rec(pc, [], 0)
    return out


def _vf_reads_all(i):
    return ({r for r, _m in upper_reads_vf(i.upper)} | lower_vf_reads(i.lower)) - {0}


def _vf_writes_all(i):
    w = {upper_writes_vf(i.upper), lower_vf_write(i.lower)}
    return w - {None, 0}


def _issue_cycles(code, seq):
    """Issue cycles of a straight path with FMAC (4), Q and P stalls."""
    ready, qdone, pdone, t, out = {}, -1, -1, 0, []
    for pc in seq:
        i = code[pc]
        need = max([t] + [ready.get(r, 0) for r in _vf_reads_all(i)])
        if i.lower.op in Q_LAT or i.lower.op == "waitq":
            need = max(need, qdone)
        if i.lower.op in P_LAT or i.lower.op == "waitp":
            need = max(need, pdone)
        t = need
        out.append(t)
        for w in _vf_writes_all(i):
            ready[w] = t + 4
        if i.lower.op in Q_LAT:
            qdone = t + Q_LAT[i.lower.op]
        if i.lower.op in P_LAT:
            pdone = t + P_LAT[i.lower.op]
        t += 1
    return out


def hazards(lib, code, out=sys.stdout):
    """Print the survey; returns a dict of counts."""
    from collections import Counter
    c = Counter()
    preds = predecessors(lib, code)
    w = out.write
    for pc, i in sorted(code.items()):
        b = lib.block_of(pc)
        if b is None:
            continue
        l = i.lower
        if l.target is not None and not b[0] <= l.target < b[1]:
            c["branch leaves block"] += 1
            w("branch leaves its block: %s\n" % i.text())
        n = code.get(pc + 8)
        if (l.op in BRANCHES or i.ebit) and n and (
                n.lower.op in BRANCHES or n.ebit):
            c["branch/E-bit in a delay slot"] += 1
            w("branch or E-bit in a delay slot: %s\n" % i.text())
        if i.ibit and i.upper.op != "nop" and i.upper.src == "i":
            c["I-bit pair whose upper reads I (old I)"] += 1
        uw = upper_writes_vf(i.upper)
        if uw and uw in lower_vf_reads(l):
            c["lower reads the VF its upper writes (old value)"] += 1
        lw = lower_vf_write(l)
        if lw and lw in {r for r, _m in upper_reads_vf(i.upper)}:
            c["upper reads the VF its lower writes (old value)"] += 1
        if uw and uw == lw:
            c["upper and lower write one VF (upper wins)"] += 1
            w("upper and lower write one VF: %s\n" % i.text())
        # Q / P reads closer than the latency
        if i.upper.op != "nop" and i.upper.src == "q" or l.op == "mfp":
            lat = Q_LAT if l.op != "mfp" else P_LAT
            wait = "waitq" if l.op != "mfp" else "waitp"
            for p in _paths(preds, pc, 50 if l.op == "mfp" else 14):
                for k in range(len(p) - 1, -1, -1):
                    op = code[p[k]].lower.op
                    if op == wait:
                        break
                    if op in lat:
                        d = len(p) - k
                        c["min distance Q/P read after its op %s" % op] = min(
                            c.get("min distance Q/P read after its op %s" %
                                  op, 99), d)
                        if d < lat[op]:
                            c["Q/P read before the result"] += 1
                            w("Q/P read before the result: %s\n" % i.text())
                        break
        # flag reads: which writer is visible
        if l.op in FLAG_READ_MAC + FLAG_READ_CLIP:
            mac = l.op in FLAG_READ_MAC
            c["flag reads (%s)" % ("MAC/status" if mac else "clip")] += 1
            lat_dep = stall_dep = False
            for p in _paths(preds, pc, 14):
                seq = p + [pc]
                cyc = _issue_cycles(code, seq)
                n_ = len(seq) - 1
                ws = [k for k in range(n_) if (
                    code[seq[k]].upper.sets_mac() if mac else
                    code[seq[k]].upper.op == "clip" or
                    code[seq[k]].lower.op == "fcset")]
                by_idx = max([k for k in ws if k + 4 <= n_], default=None)
                by_cyc = max([k for k in ws if cyc[k] + 4 <= cyc[n_]],
                             default=None)
                if by_idx != max(ws, default=None):
                    lat_dep = True
                if by_idx != by_cyc:
                    stall_dep = True
            if lat_dep:
                c["flag reads that need the 4-cycle delay"] += 1
                w("flag read needs the 4-cycle delay: %s\n" % i.text())
            if stall_dep:
                c["flag reads whose writer depends on stalls"] += 1
                w("flag read depends on stalls: %s\n" % i.text())
        if l.op in ("ibeq", "ibne", "ibltz", "ibgtz", "iblez", "ibgez",
                    "jr", "jalr"):
            for p in preds.get(pc, ()):
                pl = code[p].lower
                if lower_vi_writes(pl) & lower_vi_reads(l) - {0}:
                    c["VI written right before the branch reading it (%s)"
                      % pl.op] += 1
    w("\n")
    for k in sorted(c):
        w("  %-60s %d\n" % (k, c[k]))
    return c


# ---------------------------------------------------------------------------
# command line
# ---------------------------------------------------------------------------

def _stats(lib, code):
    from collections import Counter
    up, lo = Counter(), Counter()
    for ins in code.values():
        up[ins.upper.op + ("a" if ins.upper.acc else "") +
           ("/" + ins.upper.src if ins.upper.op in _ARITH else "")] += 1
        lo[ins.lower.op] += 1
    print("upper ops:", ", ".join("%s %d" % kv for kv in up.most_common()))
    print("lower ops:", ", ".join("%s %d" % kv for kv in lo.most_common()))
    print("bits: I %d E %d M %d D %d T %d" % tuple(
        sum(getattr(i, b) for i in code.values())
        for b in ("ibit", "ebit", "mbit", "dbit", "tbit")))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dis", help="module name or library offset")
    ap.add_argument("--stats", action="store_true")
    ap.add_argument("--hazards", action="store_true")
    a = ap.parse_args()
    lib = Library()
    code = decode_all(lib)
    if a.dis:
        try:
            lo, hi = lib.module(a.dis)
        except KeyError:
            lo = int(a.dis, 0)
            hi = lib.block_of(lo)[1]
        for off in range(lo, hi, 8):
            for n, s, _e in lib.symbols:
                if s == off:
                    print("%s:" % n)
            print("  " + code[off].text())
        return 0
    if a.stats:
        _stats(lib, code)
        return 0
    if a.hazards:
        hazards(lib, code)
        return 0
    print("library %08x..%08x: %d pairs, %d symbols, %d modules, %d blocks"
          % (UCODE, UCODE + len(lib.code), lib.npairs, len(lib.symbols),
             len(lib.modules), len(lib.blocks)))
    for lo, hi, names in lib.blocks:
        print("  block %5d..%5d %4d instr: %s" % (lo, hi, (hi - lo) // 8,
                                                  " ".join(names)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
