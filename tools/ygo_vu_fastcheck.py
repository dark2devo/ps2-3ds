#!/usr/bin/env python3
r"""The VU fast mode against the exact mode, on VU programs recorded in a
real run of the game (docs/ygo/vu-microcode.md, "Fast mode").

    YGO_VU_REC=/tmp/vu.rec,1400,1420 build-ygo/pc/ygo_pc --disc ... \
        --vsyncs 1420 ...                   # record (the PC runner)
    python3 -I tools/ygo_vu_fastcheck.py /tmp/vu.rec [more.rec ...]

Builds build-ygo/vu/vu_check (exact) and build-ygo/vu-fast/vu_check (fast)
if needed, runs every recorded program on both, and reports per module
(the module the program entered first; a program usually runs a chain):
programs whose whole result is bit-identical, programs whose control flow
differs (stop reason, TPC, VI registers, number of XGKICKs -- must be 0),
and the differences in the XGKICKed GIF packets: words that differ, the
largest difference of the integer words (XYZ in 12.4 fixed point, colours,
fog) and the largest relative difference of the float words (ST, Q).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import vuemu      # noqa: E402
import ygo_vu     # noqa: E402

STATE_SIZE = vuemu.STATE_SIZE
VI_OFF = 32 * 16                      # vu_state_save: vf, then vi (8 words)
CTRL = (VI_OFF, VI_OFF + 32)


def build(mode):
    gen = os.path.join(ROOT, "build-ygo", "vu" if mode == "exact" else
                       "vu-fast")
    args = [] if mode == "exact" else ["--fast"]
    subprocess.check_call([sys.executable, "-I", os.path.join(
        ROOT, "ps2recomp", "vu", "vurecomp.py")] + args + ["-o", gen],
        stdout=subprocess.DEVNULL)
    subprocess.check_call(["make", "-s", "-C", os.path.join(
        ROOT, "ps2recomp", "vu"), "-j16", "GEN=" + gen],
        stdout=subprocess.DEVNULL)
    return os.path.join(gen, "vu_check")


def read_cases(path):
    """[(entry library offset, raw case bytes)]"""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"VUC1":
        raise SystemExit("%s: not a VUC1 file" % path)
    n, = struct.unpack_from("<I", data, 4)
    p, out = 8, []
    for _ in range(n):
        q = p
        _unit, pc, nm = struct.unpack_from("<III", data, q)
        q += 12
        lib = None
        for _k in range(nm):
            ua, lo, nb = struct.unpack_from("<III", data, q)
            q += 12
            if ua <= pc < ua + nb:
                lib = lo + pc - ua
        q += STATE_SIZE
        out.append((lib, data[p:q]))
        p = q
    return out


def run(binary, cases):
    with tempfile.TemporaryDirectory() as d:
        fi, fo = os.path.join(d, "in"), os.path.join(d, "out")
        with open(fi, "wb") as f:
            f.write(b"VUC1" + struct.pack("<I", len(cases)))
            for _lib, raw in cases:
                f.write(raw)
        subprocess.check_call([binary, "cases", fi, fo])
        with open(fo, "rb") as f:
            data = f.read()
    out, p = [], 0
    for _c in cases:
        why, = struct.unpack_from("<I", data, p)
        st = data[p + 4:p + 4 + STATE_SIZE]
        q = p + 4 + STATE_SIZE
        nk, = struct.unpack_from("<I", data, q)
        q += 4
        kicks = []
        for _ in range(nk):
            _a, n = struct.unpack_from("<II", data, q)
            kicks.append(data[q + 8:q + 8 + n])
            q += 8 + n
        out.append((why, st, kicks, data[p:q]))
        p = q
    return out


DIFF = {}     # state words that differ, by kind, over all programs


def floaty(w):
    e = (w >> 23) & 0xff
    return 64 <= e <= 190


def compare(lib, cases, ex, fa):
    names = {}
    for n, a, b in lib.modules:
        for off in range(a, b, 8):
            names.setdefault(off, n)
    rows = {}
    tot = dict(n=0, same=0, ctrl=0, kw=0, kdiff=0, imax=0, fmax=0.0)
    for (off, _raw), e, f in zip(cases, ex, fa):
        r = rows.setdefault(names.get(off, "?%05x" % (off or 0)),
                            dict(n=0, same=0, ctrl=0, kw=0, kdiff=0,
                                 imax=0, fmax=0.0))
        for t in (r, tot):
            t["n"] += 1
        if e[3] == f[3]:
            for t in (r, tot):
                t["same"] += 1
            continue
        tpc = 4 * (32 * 4 + 8 + 4 + 8)          # tpc's offset in the state
        if (e[0] != f[0] or e[1][CTRL[0]:CTRL[1]] != f[1][CTRL[0]:CTRL[1]]
                or e[1][tpc:tpc + 4] != f[1][tpc:tpc + 4]
                or len(e[2]) != len(f[2])
                or any(len(a) != len(b) for a, b in zip(e[2], f[2]))):
            for t in (r, tot):
                t["ctrl"] += 1
            continue
        for k in range(0, len(e[1]), 4):
            if e[1][k:k + 4] != f[1][k:k + 4]:
                fld = ("vf" if k < VI_OFF else "acc" if 140 * 4 > k >= 136 * 4
                       else "mem" if k >= STATE_SIZE - 0x4000 else "other")
                DIFF[fld] = DIFF.get(fld, 0) + 1
        for a, b in zip(e[2], f[2]):
            wa = struct.unpack("<%dI" % (len(a) // 4), a)
            wb = struct.unpack("<%dI" % (len(b) // 4), b)
            for x, y in zip(wa, wb):
                for t in (r, tot):
                    t["kw"] += 1
                if x == y:
                    continue
                for t in (r, tot):
                    t["kdiff"] += 1
                if floaty(x) and floaty(y):
                    fx = struct.unpack("<f", struct.pack("<I", x))[0]
                    fy = struct.unpack("<f", struct.pack("<I", y))[0]
                    rel = abs(fx - fy) / max(abs(fx), abs(fy), 1e-30)
                    for t in (r, tot):
                        t["fmax"] = max(t["fmax"], rel)
                else:
                    d = abs(struct.unpack("<i", struct.pack("<I", x))[0] -
                            struct.unpack("<i", struct.pack("<I", y))[0])
                    for t in (r, tot):
                        t["imax"] = max(t["imax"], d)
    return rows, tot


def show(name, t):
    print("%-34s %6d %6d %4d %9d %7d %8d %9.2e" % (
        name, t["n"], t["same"], t["ctrl"], t["kw"], t["kdiff"], t["imax"],
        t["fmax"]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("rec", nargs="+", help="YGO_VU_REC files")
    a = ap.parse_args()
    exact, fast = build("exact"), build("fast")
    lib = ygo_vu.Library()
    cases = []
    for path in a.rec:
        cases += read_cases(path)
    ex, fa = run(exact, cases), run(fast, cases)
    rows, tot = compare(lib, cases, ex, fa)
    print("%-34s %6s %6s %4s %9s %7s %8s %9s" % (
        "first module", "runs", "exact", "ctrl", "GIF words", "differ",
        "max int", "max rel"))
    for name in sorted(rows, key=lambda k: -rows[k]["n"]):
        show(name, rows[name])
    show("all", tot)
    print("final state words that differ: %s" % ", ".join(
        "%s %d" % kv for kv in sorted(DIFF.items())) or "none")
    return 1 if tot["ctrl"] else 0


if __name__ == "__main__":
    sys.exit(main())
