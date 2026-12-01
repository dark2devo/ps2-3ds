#!/usr/bin/env python3
r"""Differential tests: recompiled VU modules (C) vs tools/vuemu.py.

    python3 -I tools/ygo_vu_check.py                 # everything, ~2 min
    python3 -I tools/ygo_vu_check.py --trials 5      # quicker
    python3 -I tools/ygo_vu_check.py --module TRANS_MVP --trials 200 -v
    python3 -I tools/ygo_vu_check.py --float 1000000 --trials 0

Steps:
 1. vuemu's self-test (hand-written snippets: rounding, exponent 255, pair
    semantics, I bit, flag latency, E bit).
 2. The float model: random operands through every op, C (double based)
    against Python (exact integers), bit for bit, flags included.
 3. Every module (175): `--trials` random but plausible states -- vertex
    and matrix like floats, small integers for counts and pointers, some raw
    bit patterns -- with the module's block uploaded at a random micro
    address, run from the module's entry by both, every register, flag,
    in-flight result, the data memory, the stop reason/address and every
    XGKICKed packet compared bit for bit.
 4. Chains: EXECUTE_PATH -> TRANS_MVP -> VIEWPORT_KICK_END -> EXECUTE_END
    and friends uploaded together, the jump list in data memory, a vertex
    batch unpacked at TOP -- the way Alchemy drives the library.

Exit status 0 only if everything matches.
"""
import argparse
import os
import random
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import vuemu      # noqa: E402
import ygo_vu     # noqa: E402

GEN = os.path.join(ROOT, "build-ygo", "vu")
BIN = os.path.join(GEN, "vu_check")
STATE_SIZE = vuemu.STATE_SIZE


def build():
    subprocess.check_call([sys.executable, "-I", os.path.join(
        ROOT, "ps2recomp", "vu", "vurecomp.py")], stdout=subprocess.DEVNULL)
    subprocess.check_call(["make", "-s", "-C", os.path.join(
        ROOT, "ps2recomp", "vu"), "-j%d" % (os.cpu_count() or 4)])


# ---------------------------------------------------------------------------
# random values
# ---------------------------------------------------------------------------

def f2b(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def rand_float(r):
    k = r.random()
    if k < 0.40:
        return f2b(r.uniform(-2.0, 2.0))
    if k < 0.60:
        return f2b(r.uniform(-1000.0, 1000.0))
    if k < 0.70:
        return f2b(float(r.randint(-300, 300)))
    if k < 0.80:
        return r.randint(0, 255)                  # raw small int
    if k < 0.90:
        return r.getrandbits(32)                  # anything, exp 0/255 too
    return r.choice([0, 0x80000000, 0x3f800000, 0xbf800000, 0x7fffffff,
                     0x00000001, 0x7f800000, 0xfffffffe])


def rand_vec(r):
    k = r.random()
    if k < 0.55:
        return [rand_float(r) for _ in range(4)]
    if k < 0.85:
        return [r.randint(0, 64) if r.random() < 0.7 else r.randint(0, 1023)
                for _ in range(4)]
    return [r.getrandbits(32) for _ in range(4)]


def rand_state(r, unit):
    vu = vuemu.VU(unit)
    for k in range(1, 32):
        vu.vf[k] = rand_vec(r)
    for k in range(1, 16):
        vu.vi[k] = r.randint(0, 1023) if r.random() < 0.8 else \
            r.getrandbits(16)
    vu.acc = [rand_float(r) for _ in range(4)]
    vu.i, vu.q, vu.p = rand_float(r), rand_float(r), rand_float(r)
    vu.mac = r.getrandbits(16)
    vu.status = r.getrandbits(12)
    vu.clip = r.getrandbits(24)
    vu.top, vu.itop = r.randint(0, 1023), r.randint(0, 1023)
    vu.cycle = r.randint(0, 100000)
    vu.budget = r.choice([40, 200, 1000])
    words = vu.data_size // 16
    for q in range(words):
        v = rand_vec(r)
        struct.pack_into("<4I", vu.mem, q * 16, *v)
    return vu


# ---------------------------------------------------------------------------
# running both sides
# ---------------------------------------------------------------------------

class Case:
    __slots__ = ("name", "unit", "pc", "maps", "state", "py")

    def __init__(self, name, unit, pc, maps, state):
        self.name, self.unit, self.pc, self.maps = name, unit, pc, maps
        self.state = state
        self.py = None


def run_py(lib, case, entries, blocks, cover=None, stats=None):
    vu = vuemu.VU(case.unit)
    vu.entries, vu.blocks = entries, blocks
    vu.cover = cover
    for ua, lo, nb in case.maps:
        vu.map_code(ua, lib, lo, nb)
    vu.load(case.state)
    stop = vu.run(case.pc)
    out = bytearray(struct.pack("<I", stop))
    out += vu.save()
    out += struct.pack("<I", len(vu.kicks))
    for addr, data in vu.kicks:
        out += struct.pack("<II", addr, len(data)) + data
    if stats is not None:
        stats["pairs run"] = stats.get("pairs run", 0) + vu.steps
        stats["xgkicks"] = stats.get("xgkicks", 0) + len(vu.kicks)
    return bytes(out)


def run_c(cases):
    with tempfile.TemporaryDirectory() as d:
        fi, fo = os.path.join(d, "in"), os.path.join(d, "out")
        with open(fi, "wb") as f:
            f.write(b"VUC1" + struct.pack("<I", len(cases)))
            for c in cases:
                f.write(struct.pack("<III", c.unit, c.pc, len(c.maps)))
                for m in c.maps:
                    f.write(struct.pack("<III", *m))
                f.write(c.state)
        subprocess.check_call([BIN, "cases", fi, fo])
        with open(fo, "rb") as f:
            data = f.read()
    out, p = [], 0
    for _c in cases:
        q = p + 4 + STATE_SIZE
        nk, = struct.unpack_from("<I", data, q)
        q += 4
        for _ in range(nk):
            _a, n = struct.unpack_from("<II", data, q)
            q += 8 + n
        out.append(data[p:q])
        p = q
    return out


FIELDS = ("vf", "vi", "acc", "i", "q", "p", "mac", "status", "clip", "top",
          "itop", "tpc", "cycle", "q_next", "q_ready", "q_busy", "q_flags",
          "p_next", "p_ready", "p_busy", "fl", "cl", "budget", "mem")


def explain(a, b):
    """First differences between two result records."""
    if a[:4] != b[:4]:
        return "stop %s vs %s" % (vuemu.STOP_NAMES[struct.unpack_from(
            "<I", a)[0]], vuemu.STOP_NAMES[struct.unpack_from("<I", b)[0]])
    va, vb = vuemu.VU(1), vuemu.VU(1)
    va.load(a[4:4 + STATE_SIZE])
    vb.load(b[4:4 + STATE_SIZE])
    out = []
    for f in FIELDS:
        x, y = getattr(va, f), getattr(vb, f)
        if x == y:
            continue
        if f == "vf":
            for k in range(32):
                if x[k] != y[k]:
                    out.append("vf%02d %s vs %s" % (
                        k, " ".join("%08x" % v for v in x[k]),
                        " ".join("%08x" % v for v in y[k])))
        elif f == "mem":
            for q in range(0, len(x), 16):
                if x[q:q + 16] != y[q:q + 16]:
                    out.append("mem[%d] %s vs %s" % (q // 16, x[q:q + 16].hex(),
                                                     y[q:q + 16].hex()))
                    break
        else:
            out.append("%s %r vs %r" % (f, x, y))
    if not out:
        out.append("kicks differ")
    return "; ".join(out[:4])


# ---------------------------------------------------------------------------
# 2. float model
# ---------------------------------------------------------------------------

EFU_NAMES = ["eleng", "erleng", "ercpr", "eexp", "esadd", "ersadd", "esum",
             "esqrt", "ersqrt"]


def float_operand(r, other=None):
    k = r.random()
    if other is not None and k < 0.35:
        # near the other operand: cancellation and exponent gaps 0..40
        e = ((other >> 23) & 0xff) - r.randint(-3, 40)
        e = max(0, min(255, e))
        m = (other & 0x7fffff) ^ (r.getrandbits(r.randint(0, 23)))
        return (r.getrandbits(1) << 31) | (e << 23) | m
    if k < 0.55:
        return r.getrandbits(32)
    if k < 0.75:
        return f2b(r.uniform(-4, 4))
    if k < 0.90:
        e = r.choice([0, 1, 2, 3, 125, 126, 127, 128, 252, 253, 254, 255])
        return (r.getrandbits(1) << 31) | (e << 23) | r.getrandbits(23)
    return r.choice([0, 0x80000000, 0x7fffffff, 0xffffffff, 0x3f800000,
                     0x00800000, 0x00800001, 0x007fffff, 0x7f800000])


def py_float(op, a, b, c):
    if op == 0:
        return vuemu.fadd(a, b)
    if op == 1:
        return vuemu.fsub(a, b)
    if op == 2:
        return vuemu.fmul(a, b)
    if op == 3:
        return vuemu.fadd(c, vuemu.fmul(a, b)[0])
    if op == 4:
        return vuemu.vdiv(a, b)
    if op == 5:
        return vuemu.vsqrt(b)
    if op == 6:
        return vuemu.vrsqrt(a, b)
    if op == 7:
        return vuemu.ftoi(a, b), 0
    if op == 8:
        return vuemu.itof(a, b), 0
    if op == 9:
        return vuemu.fmax(a, b), 0
    if op == 10:
        return vuemu.fmin(a, b), 0
    if op == 11:
        return vuemu.clip_bits(a, b, c, a ^ b), 0
    return vuemu.efu(EFU_NAMES[op - 12], [a, b, c, a ^ c], b & 3), 0


def float_test(n, seed):
    r = random.Random(seed)
    recs = []
    for _ in range(n):
        op = r.randint(0, 11 + len(EFU_NAMES))
        a = float_operand(r)
        b = float_operand(r, a)
        c = float_operand(r, a)
        if op in (7, 8):
            b = r.choice([0, 4, 12, 15])
        recs.append((op, a, b, c))
    with tempfile.TemporaryDirectory() as d:
        fi, fo = os.path.join(d, "in"), os.path.join(d, "out")
        with open(fi, "wb") as f:
            f.write(b"VUF1" + struct.pack("<I", len(recs)))
            for x in recs:
                f.write(struct.pack("<4I", *x))
        subprocess.check_call([BIN, "float", fi, fo])
        with open(fo, "rb") as f:
            got = f.read()
    bad = 0
    names = ["add", "sub", "mul", "madd", "div", "sqrt", "rsqrt", "ftoi",
             "itof", "max", "mini", "clip"] + EFU_NAMES
    per = {}
    for k, (op, a, b, c) in enumerate(recs):
        want = py_float(op, a, b, c)
        have = struct.unpack_from("<II", got, 8 * k)
        per.setdefault(names[op], [0, 0])[0] += 1
        if tuple(want) != have:
            per[names[op]][1] += 1
            if bad < 10:
                print("  float %s(%08x, %08x, %08x): python %08x/%x, C %08x/%x"
                      % (names[op], a, b, c, want[0], want[1], have[0],
                         have[1]))
            bad += 1
    print("float model: %d ops, %d mismatches (%s)" % (
        n, bad, ", ".join("%s %d" % (k, v[0]) for k, v in sorted(per.items()))))
    return bad


# ---------------------------------------------------------------------------
# 3. modules, 4. chains
# ---------------------------------------------------------------------------

def module_cases(lib, name, trials, r):
    entry, _end = lib.module(name)
    lo, hi, _names = lib.block_of(entry)
    unit = 0 if name.startswith("BLEND_") else 1
    msize = 0x4000 if unit else 0x1000
    out = []
    for _ in range(trials):
        base = r.randrange(0, msize - (hi - lo) + 1, 8)
        vu = rand_state(r, unit)
        out.append(Case(name, unit, base + entry - lo,
                        [(base, lo, hi - lo)], vu.save()))
    return out


CHAINS = [
    ["EXECUTE_PATH", "TRANS_MVP", "VIEWPORT_KICK_END", "EXECUTE_END"],
    ["EXECUTE_PATH", "TRANS_MVPS", "LIGHT_INFINITE_4", "VIEWPORT_KICK_END",
     "EXECUTE_END"],
    ["EXECUTE_PATH", "TRANS_MVP", "CLIP_TRIVIAL_REJECT", "CLIP_TRIANGLESTRIP",
     "VIEWPORT_KICK_END_CLIP", "EXECUTE_END"],
    ["EXECUTE_PATH", "TRANS_SPRITE", "VIEWPORT_KICK_END_SPRITE",
     "EXECUTE_END"],
    ["EXECUTE_PATH", "TRANS_MVPS_TEXTURE", "FOG_LINEAR",
     "VIEWPORT_KICK_END", "EXECUTE_END"],
]


def chain_cases(lib, trials, r):
    """The modules of a render path uploaded one after another from micro
    address 0x10 (with the SHARED blocks they need), the jump list the
    EXECUTE_* modules walk at data qword 78/79.., and a batch at TOP: count,
    pointers, vertices as UNPACK V4-32 would leave them."""
    out = []
    for chain in CHAINS:
        for _ in range(trials):
            vu = rand_state(r, 1)
            ua, maps, addr = 0x10, [], {}
            for name in chain:
                e, _x = lib.module(name)
                lo, hi, _n = lib.block_of(e)
                if lo not in [m[1] for m in maps]:
                    maps.append((ua, lo, hi - lo))
                    blk_ua = ua
                    ua += hi - lo
                else:
                    blk_ua = next(m[0] for m in maps if m[1] == lo)
                addr[name] = blk_ua + e - lo
            # jump list: [78].x = first stage after EXECUTE_PATH, then 79..
            stages = chain[1:]
            vu.ww(78, 0, addr[stages[0]] // 8)
            for k, name in enumerate(stages[1:]):
                vu.ww(79 + k, 0, addr[name] // 8)
            # batch header at TOP: count, then the pointers EXECUTE_PATH
            # relocates (data qword 74 holds them relative to TOP)
            top = r.choice([0x100, 0x180, 0x200])
            vu.top = top
            nv = r.randint(1, 12)
            vu.ww(top, 0, nv)
            for k in range(4):
                vu.ww(74, k, 8 + 40 * k)
            for q in range(top + 8, top + 8 + 4 * 40):
                v = [f2b(r.uniform(-50, 50)) for _ in range(3)] + \
                    [f2b(1.0)]
                struct.pack_into("<4I", vu.mem, q * 16, *v)
            # a perspective-ish matrix at qwords 4..7 (TRANS_MVP's vi05=4)
            for k in range(4):
                row = [f2b(r.uniform(-1, 1)) for _ in range(4)]
                struct.pack_into("<4I", vu.mem, (4 + k) * 16, *row)
            vu.budget = 5000
            out.append(Case("chain:" + ">".join(chain), 1, addr[chain[0]],
                            maps, vu.save()))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trials", type=int, default=20)
    ap.add_argument("--chains", type=int, default=20)
    ap.add_argument("--float", type=int, default=300000)
    ap.add_argument("--module")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    t0 = time.time()
    if not a.no_build:
        build()
    fails = vuemu.self_test()
    lib = ygo_vu.Library()
    code = ygo_vu.decode_all(lib)
    entries = ygo_vu.all_entries(lib, code)
    blocks = [(lo, hi) for lo, hi, _n in lib.blocks]
    if a.float:
        fails += float_test(a.float, a.seed)
    r = random.Random(a.seed)
    cases = []
    names = [a.module] if a.module else [n for n, _e, _b in lib.modules]
    for n in names:
        cases += module_cases(lib, n, a.trials, r)
    if not a.module:
        cases += chain_cases(lib, a.chains, r)
    if not cases:
        return 1 if fails else 0
    cres = run_c(cases)
    per = {}
    stops = {}
    stats = {}
    cover = set()
    for c, cr in zip(cases, cres):
        pr = run_py(lib, c, entries, blocks, cover, stats)
        ok = pr == cr
        s = per.setdefault(c.name, [0, 0, None])
        s[0] += 1
        st = vuemu.STOP_NAMES[struct.unpack_from("<I", pr)[0]]
        stops[st] = stops.get(st, 0) + 1
        if not ok:
            s[1] += 1
            if s[2] is None:
                s[2] = explain(pr, cr)
    npass = sum(1 for s in per.values() if s[1] == 0)
    for n, (tot, bad, why) in per.items():
        if bad or a.verbose:
            print("%-48s %3d/%3d %s%s" % (n, tot - bad, tot,
                                          "PASS" if not bad else "FAIL",
                                          "" if not why else ": " + why))
    print("modules/chains: %d/%d pass; %d cases, %d mismatching; stops: %s"
          % (npass, len(per), len(cases), sum(s[1] for s in per.values()),
             ", ".join("%s %d" % kv for kv in sorted(stops.items()))))
    inmod = set()
    for _n, e, b in lib.modules:
        inmod |= set(range(e, b, 8))
    print("%d pairs run, %d XGKICKs; library coverage %d/%d pairs (%.1f%%)"
          % (stats.get("pairs run", 0), stats.get("xgkicks", 0),
             len(cover & inmod), len(inmod),
             100.0 * len(cover & inmod) / len(inmod)))
    if a.verbose:
        for n, e, b in lib.modules:
            got = len(cover & set(range(e, b, 8)))
            print("  cover %-44s %3d/%3d" % (n, got, (b - e) // 8))
    fails += sum(s[1] for s in per.values())
    print("%.1f s" % (time.time() - t0))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
