#!/usr/bin/env python3
r"""VU microcode -> C static recompiler for Alchemy's VU library (SLUS-20940).

Reads the library out of the game's ELF (tools/ygo_vu.py), and writes one C
file with a function per *block* (a module, or a SHARED group of modules
uploaded together, see docs/ygo/vu-microcode.md):

    static int vu_blk_XXXXX(VUState *vu, uint32_t entry, uint32_t base);

`entry` is the byte offset inside the block to start at (a module entry, the
pair after an E-bit's delay slot, or the pair after a bal/jalr's delay
slot); `base` is the micro address the block was uploaded at, needed for the
link values of bal/jalr and for jr targets, which are absolute. The function
runs until the E-bit (returns VU_STOP_END), a jr/jalr or falling off the
block (VU_RET_JUMP, vu->tpc = the target), or the budget. vu_exec() in
vu_runtime.c dispatches by micro address through the upload map.

Per module there is also

    int vu1_mod_NAME(VUState *vu, uint32_t micro_addr);

which runs the module as if its block were uploaded so that the module's
entry is at micro_addr, without consulting the upload map for that first
call (later jumps go through vu_exec).

The output is derived from the game's code and is never committed:

    python3 -I ps2recomp/vu/vurecomp.py          # -> build-ygo/vu/*.c, *.h
    python3 -I ps2recomp/vu/vurecomp.py -o DIR

One file per block (vu_blk_XXXXX.c, so they compile in parallel) plus
vu_modules.c (tables, module wrappers) and vu_modules.h.
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import ygo_vu as V   # noqa: E402

OUTDIR = os.path.join(ROOT, "build-ygo", "vu")

COND = ("ibeq", "ibne", "ibltz", "ibgtz", "iblez", "ibgez")
EFU_ENUM = {"eleng": "VU_EFU_ELENG", "erleng": "VU_EFU_ERLENG",
            "ercpr": "VU_EFU_ERCPR", "eexp": "VU_EFU_EEXP",
            "esadd": "VU_EFU_ESADD", "ersadd": "VU_EFU_ERSADD",
            "esum": "VU_EFU_ESUM", "esqrt": "VU_EFU_ESQRT",
            "ersqrt": "VU_EFU_ERSQRT"}
P_LAT = {"eleng": 18, "erleng": 24, "ercpr": 12, "eexp": 44, "esadd": 11,
         "ersadd": 18, "esum": 12, "esqrt": 12, "ersqrt": 18}
Q_LAT = {"div": 7, "sqrt": 7, "rsqrt": 13}


def lanes(mask):
    return [k for k in range(4) if mask >> k & 1]


# Fast mode keeps the registers in C locals (CACHE, set by emit_block):
# VF lanes cfR_K, VI cR, ACC caK, I cI; vf00 and vi00 are constants
# (nothing writes them). See cache_block() for where they are loaded from
# and stored back to the VUState.
CACHE = False


def vf(r, k):
    if CACHE:
        if r == 0:
            return "0x3f800000u" if k == 3 else "0u"
        return "cf%d_%d" % (r, k)
    return "vu->vf[%d].u[%d]" % (r, k)


def vi(r):
    if CACHE:
        return "((uint16_t)0)" if r == 0 else "ci%d" % r
    return "vu->vi[%d]" % r


def acc(k):
    return "ca%d" % k if CACHE else "vu->acc.u[%d]" % k


def ireg():
    return "cI" if CACHE else "vu->i"


def set_vi(r, expr):
    if r == 0:
        return "(void)(%s);" % expr
    return "%s = (uint16_t)(%s);" % (vi(r), expr)


# ---------------------------------------------------------------------------
# upper: (compute, commit)
# ---------------------------------------------------------------------------

def emit_upper(u, fast=False, live=True):
    """fast: host float32 for the arithmetic whose flags no read can see
    (live = False), and nothing at all for such ops writing only vf00."""
    op = u.op
    if op == "nop":
        return [], []
    if op == "clip":
        if not live:
            return [], []
        return ["vu_clpush(vu, cyc, vu_clipbits(%s, %s, %s, %s));" % (
            vf(u.fs, 0), vf(u.fs, 1), vf(u.fs, 2), vf(u.ft, 3))], []
    if fast and not (u.sets_mac() and live):
        return emit_upper_fast(u)
    comp, commit = [], []
    if op in ("itof", "ftoi", "abs"):
        for k in lanes(u.dest):
            if op == "abs":
                e = "%s & 0x7fffffffu" % vf(u.fs, k)
            else:
                e = "vu_%s(%s, %d)" % (op, vf(u.fs, k), u.n)
            comp.append("uint32_t r%d = %s;" % (k, e))
            commit.append("%s = r%d;" % (vf(u.ft, k), k) if u.ft else
                          "(void)r%d;" % k)
        return comp, commit
    if op in ("opmula", "opmsub"):
        ks = [0, 1, 2]
        for k, (a, b) in zip(ks, ((1, 2), (2, 0), (0, 1))):
            if op == "opmula":
                comp.append("uint32_t r%d = vu_fmul(%s, %s, &f%d);" % (
                    k, vf(u.fs, a), vf(u.ft, b), k))
            else:
                comp.append("uint32_t r%d = vu_fmsub(%s, %s, %s, "
                            "&f%d);" % (k, acc(k), vf(u.fs, a), vf(u.ft, b),
                                        k))
        comp.insert(0, "unsigned f0, f1, f2;")
        comp.append("vu_flpush(vu, cyc, VU_MACL(0, f0) | VU_MACL(1, f1) | "
                    "VU_MACL(2, f2));")
        for k in ks:
            tgt = acc(k) if op == "opmula" else \
                (vf(u.fd, k) if u.fd else None)
            commit.append("%s = r%d;" % (tgt, k) if tgt else
                          "(void)r%d;" % k)
        return comp, commit
    ls = lanes(u.dest)
    if not ls:
        return [], []
    if u.src == "q":
        comp.append("vu_syncq(vu, cyc);")
    fn = {"add": "vu_fadd", "sub": "vu_fsub", "mul": "vu_fmul",
          "madd": "vu_fmadd", "msub": "vu_fmsub", "max": "vu_fmax",
          "mini": "vu_fmin"}[op]
    flags = u.sets_mac()
    if flags:
        comp.append("unsigned %s;" % ", ".join("f%d" % k for k in ls))
    for k in ls:
        b = {"bc": lambda: vf(u.ft, u.bc), "ft": lambda: vf(u.ft, k),
             "i": ireg, "q": lambda: "vu->q"}[u.src]()
        a = vf(u.fs, k)
        if op in ("madd", "msub"):
            e = "%s(%s, %s, %s, &f%d)" % (fn, acc(k), a, b, k)
        elif op in ("max", "mini"):
            e = "%s(%s, %s)" % (fn, a, b)
        else:
            e = "%s(%s, %s, &f%d)" % (fn, a, b, k)
        comp.append("uint32_t r%d = %s;" % (k, e))
    if flags:
        comp.append("vu_flpush(vu, cyc, %s);" % " | ".join(
            "VU_MACL(%d, f%d)" % (k, k) for k in ls))
    if u.acc:
        commit += ["%s = r%d;" % (acc(k), k) for k in ls]
    elif u.fd:
        commit += ["%s = r%d;" % (vf(u.fd, k), k) for k in ls]
    else:
        commit += ["(void)r%d;" % k for k in ls]
    return comp, commit


def emit_upper_fast(u):
    """An upper op without flags: float32 helpers; a result nothing can
    read (vf00) is not computed."""
    op = u.op
    comp, commit = [], []
    if op in ("opmula", "opmsub"):
        if op == "opmsub" and not u.fd:
            return [], []
        for k, (a, b) in zip((0, 1, 2), ((1, 2), (2, 0), (0, 1))):
            if op == "opmula":
                e = "vu_xmul(%s, %s)" % (vf(u.fs, a), vf(u.ft, b))
                commit.append("%s = r%d;" % (acc(k), k))
            else:
                e = "vu_xmsub(%s, %s, %s)" % (
                    acc(k), vf(u.fs, a), vf(u.ft, b))
                commit.append("%s = r%d;" % (vf(u.fd, k), k))
            comp.append("uint32_t r%d = %s;" % (k, e))
        return comp, commit
    ls = lanes(u.dest)
    if op in ("itof", "ftoi", "abs"):
        tgt = u.ft
    elif u.acc:
        tgt = "acc"
    else:
        tgt = u.fd
    if not ls or not tgt:
        return [], []
    if u.src == "q":
        comp.append("vu_syncq(vu, cyc);")
    for k in ls:
        a = vf(u.fs, k)
        if op in ("itof", "ftoi", "abs"):
            e = ("%s & 0x7fffffffu" % a if op == "abs" else
                 "vu_x%s(%s, %d)" % (op, a, u.n))
        else:
            b = {"bc": lambda: vf(u.ft, u.bc), "ft": lambda: vf(u.ft, k),
                 "i": ireg, "q": lambda: "vu->q"}[u.src]()
            if op in ("madd", "msub"):
                e = "vu_x%s(%s, %s, %s)" % (op, acc(k), a, b)
            elif op in ("max", "mini"):
                e = "%s(%s, %s)" % ({"max": "vu_fmax",
                                     "mini": "vu_fmin"}[op], a, b)
            else:
                e = "vu_x%s(%s, %s)" % (op, a, b)
        comp.append("uint32_t r%d = %s;" % (k, e))
        commit.append("%s = r%d;" % (acc(k) if tgt == "acc"
                                     else vf(tgt, k), k))
    return comp, commit


# ---------------------------------------------------------------------------
# flag liveness (fast mode)
# ---------------------------------------------------------------------------
#
# A MAC/status or clip result lands 4 cycles after its op; a flag read sees
# the newest landed one (MAC/status) or the newest few (clip: a 24-bit
# shift register of 6-bit results, a read of mask m needs the newest
# depth(m)). A write is dead on a path once enough later writes have
# landed before every read on it: a later write at least 4 *pairs* before
# the read has landed whatever the stalls (cycles >= pairs); one closer may
# not have, and counts as pending. Leaving the block (jr, E-bit, falling
# off) reads nothing: no module entry reads a MAC/status flag before
# writing it, which generate() checks. The clip flag is: TRANS_MVPN's
# `fcget` of a strip's first vertex reads the previous program's last clip
# result, so every CLIP is kept (one per vertex, cheap integer work).

FL_READ = ("fmeq", "fmand", "fmor", "fsset", "fseq", "fsand", "fsor")
CL_READ = ("fcset", "fceq", "fcand", "fcor", "fcget")


def flag_writer(ins, kind):
    u = ins.upper
    if kind == "fl":
        return u.sets_mac() and (bool(lanes(u.dest)) or
                                 u.op in ("opmula", "opmsub"))
    return u.op == "clip"


def flag_depth(ins, kind):
    """How many of the newest results a read uses (0: not a read)."""
    if ins.ibit:
        return 0
    l = ins.lower
    if kind == "fl":
        if l.op not in FL_READ:
            return 0
        if l.op == "fsand" and not l.imm & 0x3cf:
            return 0                # D/I bits only: Q's, not the FMAC's
        return 1
    if l.op not in CL_READ:
        return 0
    if l.op in ("fcset", "fceq"):
        return 4
    m = (~l.imm & 0xffffff) if l.op == "fcor" else \
        (0xfff if l.op == "fcget" else l.imm)
    return (m.bit_length() + 5) // 6


def flag_reach(code, lo, hi, starts, kind):
    """From the (pair, landed, pending) states in starts: can a flag read
    see a result from before them?"""
    stack, seen = list(starts), set()
    while stack:
        st = stack.pop()
        if st in seen:
            continue
        seen.add(st)
        q, done, pend = st
        ins = code[q]
        d = flag_depth(ins, kind)
        if d and done < d:
            return True
        if flag_writer(ins, kind):
            pend = pend + (0,)
        pend = tuple(x + 1 for x in pend)
        done += sum(1 for x in pend if x >= 4)
        pend = tuple(x for x in pend if x < 4)
        if done >= (1 if kind == "fl" else 4):
            continue
        stack += [(s, done, pend) for s in V.successors(code, lo, hi, q)]
    return False


def live_writes(code, lo, hi):
    """{pc: can a read see its flags} for every flag-writing pair."""
    out = {}
    for pc in range(lo, hi, 8):
        ins = code[pc]
        for kind in ("fl",):
            if flag_writer(ins, kind):
                out[pc] = flag_reach(
                    code, lo, hi,
                    [(s, 0, ()) for s in V.successors(code, lo, hi, pc)],
                    kind)
    return out


# ---------------------------------------------------------------------------
# lower: code (branches return their decision in bt / jt)
# ---------------------------------------------------------------------------

def emit_stall(l):
    if l.op in Q_LAT or l.op == "waitq":
        return ["cyc = vu_waitq(vu, cyc);"]
    if l.op in P_LAT or l.op == "waitp":
        return ["cyc = vu_waitp(vu, cyc);"]
    return []


def emit_lower(l, rel, fast=False):
    """rel: the pair's offset inside the block (for bal/jalr links)."""
    op = l.op
    out = []
    if op in ("nop", "waitq", "waitp"):
        return out
    if op == "loi":
        return ["%s = 0x%08xu;" % (ireg(), l.imm)]
    if op in ("iadd", "isub", "iand", "ior"):
        o = {"iadd": "+", "isub": "-", "iand": "&", "ior": "|"}[op]
        return [set_vi(l.id, "%s %s %s" % (vi(l.is_), o, vi(l.it)))]
    if op in ("iaddi", "iaddiu"):
        return [set_vi(l.it, "%s + %d" % (vi(l.is_), l.imm))]
    if op == "isubiu":
        return [set_vi(l.it, "%s - %d" % (vi(l.is_), l.imm))]
    if op in ("lq", "lqi", "lqd"):
        if op == "lq":
            out.append("uint32_t a = VU_QW(vu, (int)%s + %d);" % (vi(l.is_),
                                                                 l.imm))
        elif op == "lqi":
            out.append("uint32_t a = VU_QW(vu, %s);" % vi(l.is_))
        else:
            out.append("uint16_t n = (uint16_t)(%s - 1);" % vi(l.is_))
            out.append("uint32_t a = VU_QW(vu, n);")
            if l.is_:
                out.append("%s = n;" % vi(l.is_))
        if l.ft:
            out += ["%s = vu->mem.w[a + %d];" % (vf(l.ft, k), k)
                    for k in lanes(l.dest)]
        else:
            out.append("(void)a;")
        if op == "lqi" and l.is_:
            out.append("%s = (uint16_t)(%s + 1);" % (vi(l.is_), vi(l.is_)))
        return out
    if op in ("sq", "sqi", "sqd"):
        if op == "sq":
            out.append("uint32_t a = VU_QW(vu, (int)%s + %d);" % (vi(l.it),
                                                                 l.imm))
        elif op == "sqi":
            out.append("uint32_t a = VU_QW(vu, %s);" % vi(l.it))
            if l.it:
                out.append("%s = (uint16_t)(%s + 1);" % (vi(l.it), vi(l.it)))
        else:
            out.append("uint16_t n = (uint16_t)(%s - 1);" % vi(l.it))
            out.append("uint32_t a = VU_QW(vu, n);")
            if l.it:
                out.append("%s = n;" % vi(l.it))
        out += ["vu->mem.w[a + %d] = %s;" % (k, vf(l.fs, k))
                for k in lanes(l.dest)]
        return out
    if op in ("ilw", "ilwr"):
        imm = l.imm if op == "ilw" else 0
        lane = lanes(l.dest)[0]
        return [set_vi(l.it, "vu->mem.w[VU_QW(vu, (int)%s + %d) + %d]" % (
            vi(l.is_), imm, lane))]
    if op in ("isw", "iswr"):
        imm = l.imm if op == "isw" else 0
        out.append("uint32_t a = VU_QW(vu, (int)%s + %d);" % (vi(l.is_), imm))
        out += ["vu->mem.w[a + %d] = %s;" % (k, vi(l.it))
                for k in lanes(l.dest)]
        return out
    if op == "move":
        if l.ft:
            out += ["%s = %s;" % (vf(l.ft, k), vf(l.fs, k))
                    for k in lanes(l.dest)]
        return out
    if op == "mr32":
        if l.ft:
            src = (1, 2, 3, 0)
            out += ["uint32_t m%d = %s;" % (k, vf(l.fs, src[k]))
                    for k in lanes(l.dest)]
            out += ["%s = m%d;" % (vf(l.ft, k), k) for k in lanes(l.dest)]
        return out
    if op == "mfir":
        if l.ft:
            out.append("uint32_t v = (uint32_t)(int32_t)(int16_t)%s;" %
                       vi(l.is_))
            out += ["%s = v;" % vf(l.ft, k) for k in lanes(l.dest)]
        return out
    if op == "mtir":
        return [set_vi(l.it, vf(l.fs, l.fsf))]
    if op == "mfp":
        out.append("vu_syncp(vu, cyc);")
        if l.ft:
            out += ["%s = vu->p;" % vf(l.ft, k) for k in lanes(l.dest)]
        return out
    if op in Q_LAT:
        x = "x" if fast else ""
        if op == "div":
            e = "vu_%sdiv(%s, %s, &st)" % (x, vf(l.fs, l.fsf),
                                           vf(l.ft, l.ftf))
        elif op == "sqrt":
            e = "vu_%ssqrt(%s, &st)" % (x, vf(l.ft, l.ftf))
        else:
            e = "vu_%srsqrt(%s, %s, &st)" % (x, vf(l.fs, l.fsf),
                                             vf(l.ft, l.ftf))
        return ["uint32_t st, v = %s;" % e,
                "vu_setq(vu, cyc, %d, v, st);" % Q_LAT[op]]
    if op in P_LAT:
        if CACHE:
            src = "(const uint32_t[4]){%s}" % ", ".join(
                vf(l.fs, k) for k in range(4))
        else:
            src = "vu->vf[%d].u" % l.fs
        return ["vu_setp(vu, cyc, %d, vu_efu(%s, %s, %d));" % (
            P_LAT[op], EFU_ENUM[op], src, l.fsf)]
    if op == "xtop":
        return [set_vi(l.it, "vu->top")]
    if op == "xitop":
        return [set_vi(l.it, "vu->itop")]
    if op == "xgkick":
        return ["vu_xgkick(vu, %s);" % vi(l.is_)]
    if op == "fcset":
        return ["vu_synccl(vu, cyc);", "vu->clip = 0x%06xu;" % l.imm]
    if op in ("fceq", "fcand", "fcor", "fcget"):
        out.append("vu_synccl(vu, cyc);")
        e = {"fceq": "vu->clip == 0x%06xu" % l.imm,
             "fcand": "(vu->clip & 0x%06xu) != 0" % l.imm,
             "fcor": "((vu->clip | 0x%06xu) & 0xffffffu) == 0xffffffu" % l.imm,
             "fcget": "vu->clip & 0xfffu"}[op]
        out.append(set_vi(l.it, e))
        return out
    if op in ("fsset", "fseq", "fsand", "fsor"):
        out += ["vu_syncfl(vu, cyc);", "vu_syncq(vu, cyc);"]
        if op == "fsset":
            out.append("vu->status = (vu->status & 0x3fu) | 0x%03xu;" %
                       (l.imm & 0xfc0))
            return out
        e = {"fseq": "(vu->status & 0xfffu) == 0x%03xu" % l.imm,
             "fsand": "vu->status & 0x%03xu" % l.imm,
             "fsor": "(vu->status | 0x%03xu) & 0xfffu" % l.imm}[op]
        out.append(set_vi(l.it, e))
        return out
    if op in ("fmeq", "fmand", "fmor"):
        out.append("vu_syncfl(vu, cyc);")
        e = {"fmeq": "vu->mac == %s" % vi(l.is_),
             "fmand": "vu->mac & %s" % vi(l.is_),
             "fmor": "vu->mac | %s" % vi(l.is_)}[op]
        out.append(set_vi(l.it, e))
        return out
    if op in ("b", "bal") + COND:
        s = "(int16_t)%s" % vi(l.is_)
        cond = {"b": "1", "bal": "1",
                "ibeq": "%s == %s" % (vi(l.it), vi(l.is_)),
                "ibne": "%s != %s" % (vi(l.it), vi(l.is_)),
                "ibltz": "%s < 0" % s, "ibgtz": "%s > 0" % s,
                "iblez": "%s <= 0" % s, "ibgez": "%s >= 0" % s}[op]
        out.append("bt = %s;" % cond)
        if op == "bal":
            out.append(set_vi(l.it, "(((base + %du) & vu->micro_mask) + 16u) "
                              ">> 3" % rel))
        return out
    if op in ("jr", "jalr"):
        out.append("jt = ((uint32_t)%s * 8u) & vu->micro_mask;" % vi(l.is_))
        if op == "jalr":
            out.append(set_vi(l.it, "(((base + %du) & vu->micro_mask) + 16u) "
                              ">> 3" % rel))
        return out
    raise NotImplementedError(op)


def emit_pair(ins, rel, ind="    ", fast=False, live=True):
    """C for one pair: stall, upper compute, lower, upper commit, cyc++."""
    lines = ["/* %s */" % ins.text().replace("*/", "* /")]
    body = emit_stall(ins.lower)
    comp, commit = emit_upper(ins.upper, fast, live)
    low = [] if ins.ibit else emit_lower(ins.lower, rel, fast)
    if ins.ibit:
        low = ["%s = 0x%08xu;" % (ireg(), ins.lo)]
    inner = comp + (["{"] + ["    " + x for x in low] + ["}"] if low else [])
    inner += commit
    body += ["{"] + ["    " + x for x in inner] + ["}"] if inner else []
    body.append("cyc++;")
    return [ind + x for x in lines + body]


# ---------------------------------------------------------------------------
# blocks
# ---------------------------------------------------------------------------

def cname(s):
    return "".join(c if c.isalnum() else "_" for c in s)


CACHED = re.compile(r"\b(cf\d+_[0-3]|ci\d+|ca[0-3]|cI)\b")
CACHED_SET = re.compile(r"^\s*(cf\d+_[0-3]|ci\d+|ca[0-3]|cI)\s*=(?!=)")


def cache_home(name):
    """The VUState field a cached register lives in."""
    if name == "cI":
        return "vu->i"
    if name.startswith("ca"):
        return "vu->acc.u[%s]" % name[2]
    if name.startswith("ci"):
        return "vu->vi[%s]" % name[2:]
    r, k = name[2:].split("_")
    return "vu->vf[%s].u[%s]" % (r, k)


def cache_block(code, lo, hi, labels, pairs):
    """Fast mode: where the cached registers are loaded and stored.

    The flow graph over the block's pairs is a superset of the generated
    code's (a delay slot leads wherever its branch can go and, if entered
    on its own, to the next pair). A register is stored back at an exit if
    some path from an entry to it may have written it; it is loaded at an
    entry if it is live there, an exit's stores counting as reads. So every
    stored local holds the register's value on every real path.

    pairs: {pc: the pair's C}. Returns (loads {entry pc: names},
    stores {pc: names stored on leaving the block after that pair},
    all names)."""
    pcs = list(range(lo, hi, 8))
    rd, wr = {}, {}
    names = set()
    for pc in pcs:
        r, w = set(), set()
        for line in pairs[pc]:
            if line.lstrip().startswith("/*"):
                continue
            m = CACHED_SET.match(line)
            toks = CACHED.findall(line)
            if m:
                if "?" in line or line.lstrip().startswith("if"):
                    raise SystemExit("conditional register write at %05x"
                                     % pc)
                w.add(m.group(1))
                toks = CACHED.findall(line[m.end():])
            r.update(toks)
        rd[pc], wr[pc] = r, w
        names |= r | w
    succ = {pc: set() for pc in pcs}
    exits = set()
    for pc in pcs:
        ins = code[pc]
        l = ins.lower
        if ins.ebit or (not ins.ibit and l.op in V.BRANCHES):
            ds = pc + 8
            succ[pc].add(ds)
            nxt = pc + 16
            if ins.ebit or l.op in ("jr", "jalr"):
                exits.add(ds)
            else:
                succ[ds].add(l.target)
                if l.target <= pc:
                    exits.add(ds)           # the budget
                if l.op not in ("b", "bal"):
                    if nxt < hi:
                        succ[ds].add(nxt)
                    else:
                        exits.add(ds)
            if ds in labels:
                if nxt < hi:
                    succ[ds].add(nxt)
                else:
                    exits.add(ds)
        elif pc + 8 < hi and not (pc - 8 >= lo and is_branch(code[pc - 8])):
            succ[pc].add(pc + 8)
        elif pc + 8 >= hi and not (pc - 8 >= lo and is_branch(code[pc - 8])):
            exits.add(pc)
    exits.add(hi - 8)                   # falling off the end
    preds = {pc: set() for pc in pcs}
    for pc in pcs:
        for t in succ[pc]:
            preds[t].add(pc)
    # forward: may have been written (from any entry)
    mw_out = {pc: frozenset() for pc in pcs}
    changed = True
    while changed:
        changed = False
        for pc in pcs:
            inn = set()
            for q in preds[pc]:
                inn |= mw_out[q]
            out = frozenset(inn | wr[pc])
            if out != mw_out[pc]:
                mw_out[pc] = out
                changed = True
    stores = {pc: sorted(mw_out[pc]) for pc in exits}
    # backward: live (an exit reads what it stores)
    live_in = {pc: frozenset() for pc in pcs}
    changed = True
    while changed:
        changed = False
        for pc in reversed(pcs):
            out = set(mw_out[pc]) if pc in exits else set()
            for t in succ[pc]:
                out |= live_in[t]
            inn = frozenset((out - wr[pc]) | rd[pc])
            if inn != live_in[pc]:
                live_in[pc] = inn
                changed = True
    return live_in, stores, names


def is_branch(ins):
    return ins.ebit or (not ins.ibit and ins.lower.op in V.BRANCHES)


def emit_block(lib, code, lo, hi, names, fast=False):
    global CACHE
    ents = sorted(V.block_entries(lib, code, lo, hi))
    lw = live_writes(code, lo, hi) if fast else {}
    CACHE = fast

    def pair(i, rel):
        return emit_pair(i, rel, fast=fast, live=lw.get(i.pc, True))

    labels = set(ents)
    for pc in range(lo, hi, 8):
        t = code[pc].lower.target
        if t is not None and code[pc].lower.op in ("b", "bal") + COND:
            if not lo <= t < hi:
                raise SystemExit("branch leaves block: %s" % code[pc].text())
            labels.add(t)
    for pc in range(lo, hi, 8):
        i = code[pc]
        if (i.ebit or (not i.ibit and i.lower.op in V.BRANCHES)) and \
                pc + 8 in labels and pc + 16 < hi:
            labels.add(pc + 16)
    fn = "vu_blk_%05x" % lo
    live_in, stores = {}, {}
    if CACHE:
        live_in, stores, cnames = cache_block(
            code, lo, hi, labels,
            {pc: pair(code[pc], pc - lo) for pc in range(lo, hi, 8)})

    def save(pc):
        """the stores on leaving the block after the pair at pc"""
        return "".join("%s = %s; " % (cache_home(n), n)
                       for n in stores.get(pc, ()))

    o = []
    o.append("/* %s */" % " ".join(names))
    o.append("int %s(VUState *vu, uint32_t entry, uint32_t base);" % fn)
    o.append("int %s(VUState *vu, uint32_t entry, uint32_t base)"
             % fn)
    o.append("{")
    o.append("    uint32_t cyc = vu->cycle;")
    o.append("    uint32_t jt = 0;")
    o.append("    int bt = 0;")
    o.append("    (void)jt; (void)bt;")
    if CACHE:
        for n in sorted(cnames):
            t = "uint16_t" if n.startswith("ci") else "uint32_t"
            o.append("    %s %s = 0;" % (t, n))
    o.append("    switch (entry) {")
    for e in ents:
        ld = "".join("%s = %s; " % (n, cache_home(n))
                     for n in sorted(live_in.get(e, ())))
        o.append("    case 0x%x: %sgoto L_%05x;" % (e - lo, ld, e))
    o.append("    default:")
    o.append("        vu->tpc = (base + entry) & vu->micro_mask;")
    o.append("        return VU_STOP_BADPC;")
    o.append("    }")
    exit_ = ("vu->cycle = cyc; vu_sync(vu, cyc - 1u);")
    pc = lo
    while pc < hi:
        ins = code[pc]
        if pc in labels:
            o.append("L_%05x:" % pc)
        o += pair(ins, pc - lo)
        l = ins.lower
        if ins.ebit or (not ins.ibit and l.op in V.BRANCHES):
            if pc + 8 >= hi:
                raise SystemExit("delay slot outside block at %05x" % pc)
            ds = code[pc + 8]
            if ds.ebit or (not ds.ibit and ds.lower.op in V.BRANCHES):
                raise SystemExit("branch/E-bit in a delay slot at %05x" % pc)
            o += pair(ds, pc + 8 - lo)
            if ins.ebit:
                if l.op in V.BRANCHES and not ins.ibit:
                    raise SystemExit("E-bit on a branch at %05x" % pc)
                o.append("    %svu->tpc = (base + %du) & vu->micro_mask;" %
                         (save(pc + 8), pc + 16 - lo))
                o.append("    vu->cycle = cyc; vu_drain(vu);")
                o.append("    return VU_STOP_END;")
            elif l.op in ("jr", "jalr"):
                o.append("    %svu->tpc = jt; %s" % (save(pc + 8), exit_))
                o.append("    return VU_RET_JUMP;")
            else:
                t = l.target
                cond = "" if l.op in ("b", "bal") else "if (bt) "
                o.append("    %s{" % cond)
                if t <= pc:
                    o.append("        if (--vu->budget < 0) {")
                    o.append("            %svu->tpc = (base + %du) & "
                             "vu->micro_mask; %s" % (save(pc + 8), t - lo,
                                                     exit_))
                    o.append("            return VU_STOP_BUDGET;")
                    o.append("        }")
                o.append("        goto L_%05x;" % t)
                o.append("    }")
            # the delay slot as a standalone pair, if something enters it
            if pc + 8 in labels:
                if pc + 16 < hi:
                    o.append("    goto L_%05x;" % (pc + 16))
                else:
                    o.append("    %svu->tpc = (base + %du) & "
                             "vu->micro_mask; %s"
                             % (save(pc + 8), pc + 16 - lo, exit_))
                    o.append("    return VU_RET_JUMP;")
                o.append("L_%05x:" % (pc + 8))
                o += pair(ds, pc + 8 - lo)
                if pc + 16 >= hi:
                    o.append("    %svu->tpc = (base + %du) & "
                             "vu->micro_mask; %s"
                             % (save(pc + 8), pc + 16 - lo, exit_))
                    o.append("    return VU_RET_JUMP;")
            pc += 16
            continue
        pc += 8
    o.append("    %svu->tpc = (base + %du) & vu->micro_mask; %s" % (
        save(hi - 8), hi - lo, exit_))
    o.append("    return VU_RET_JUMP;")
    o.append("}")
    CACHE = False
    o.append("")
    return fn, o


PROLOGUE = ["/* Generated by ps2recomp/vu/vurecomp.py from SLUS_209.40's VU",
            " * microcode library. Derived from the game: do not commit. */",
            "#include \"vu_state.h\"",
            "#include \"vu_float.h\"",
            ""]


def generate(lib, code, fast=False):
    """{file name: source}: one file per block (so they compile in
    parallel) and vu_modules.c with the tables and the module wrappers."""
    files = {}
    fns = []
    if fast:
        for lo, hi, _names in lib.blocks:
            for e in V.block_entries(lib, code, lo, hi):
                for kind in ("fl",):
                    if flag_reach(code, lo, hi, [(e, 0, ())], kind):
                        raise SystemExit("--fast: entry %05x reads a %s "
                                         "flag set before it" % (e, kind))
    for lo, hi, names in lib.blocks:
        fn, body = emit_block(lib, code, lo, hi, names, fast)
        fns.append((lo, hi, fn, names[0]))
        files["%s.c" % fn] = "\n".join(PROLOGUE + body)
    o = list(PROLOGUE)
    for _lo, _hi, fn, _n in fns:
        o.append("int %s(VUState *vu, uint32_t entry, uint32_t base);" % fn)
    o.append("const VUBlock vu_blocks[] = {")
    for lo, hi, fn, n in fns:
        o.append("    { 0x%05xu, 0x%05xu, %s, \"%s\" }," % (lo, hi, fn, n))
    o.append("};")
    o.append("const uint32_t vu_nblocks = %d;" % len(fns))
    o.append("const VUModule vu_modules[] = {")
    for n, a, b in lib.modules:
        o.append("    { \"%s\", 0x%05xu, 0x%05xu }," % (n, a, b))
    o.append("};")
    o.append("const uint32_t vu_nmodules = %d;" % len(lib.modules))
    pb = [0xffff] * lib.npairs
    for k, (lo, hi, _f, _n) in enumerate(fns):
        for p in range(lo // 8, hi // 8):
            pb[p] = k
    o.append("const uint16_t vu_pair_block[%d] = {" % lib.npairs)
    for k in range(0, len(pb), 16):
        o.append("    " + ", ".join("%d" % x for x in pb[k:k + 16]) + ",")
    o.append("};")
    o.append("const uint32_t vu_lib_npairs = %d;" % lib.npairs)
    o.append("")
    o.append("#include \"vu_modules.h\"")
    for n, a, _b in lib.modules:
        k = next(i for i, (lo, hi, _f, _n) in enumerate(fns) if lo <= a < hi)
        lo, _hi, fn, _ = fns[k]
        o.append("int vu1_mod_%s(VUState *vu, uint32_t micro_addr)" %
                 cname(n))
        o.append("{")
        o.append("    int r = %s(vu, 0x%xu, micro_addr - 0x%xu);" % (
            fn, a - lo, a - lo))
        o.append("    return r == VU_RET_JUMP ? vu_exec(vu, vu->tpc) : r;")
        o.append("}")
    o.append("")
    files["vu_modules.c"] = "\n".join(o)
    files["vu_modules.h"] = header(lib)
    return files


def header(lib):
    o = ["/* Generated by ps2recomp/vu/vurecomp.py. Do not commit. */",
         "#ifndef VU_MODULES_H", "#define VU_MODULES_H",
         "#include \"vu_state.h\""]
    for n, _a, _b in lib.modules:
        o.append("int vu1_mod_%s(VUState *vu, uint32_t micro_addr);" %
                 cname(n))
    o.append("#endif")
    return "\n".join(o) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--outdir", default=OUTDIR)
    ap.add_argument("--fast", action="store_true",
                    help="float32 arithmetic, flags only where a read can "
                    "see them (default: the exact PS2 float model)")
    a = ap.parse_args()
    lib = V.Library()
    code = V.decode_all(lib)
    os.makedirs(a.outdir, exist_ok=True)
    files = generate(lib, code, a.fast)
    n = changed = 0
    for name, src in files.items():
        path = os.path.join(a.outdir, name)
        old = None
        if os.path.exists(path):
            with open(path) as f:
                old = f.read()
        if old != src:                  # keep mtimes for make
            with open(path, "w") as f:
                f.write(src)
            changed += 1
        n += src.count("\n")
    if changed:
        # the makefiles rebuild from vu_modules.c's time: newer than any
        # block file just written
        os.utime(os.path.join(a.outdir, "vu_modules.c"))
    print("%s: %d blocks, %d modules, %d files, %d lines" % (
        a.outdir, len(lib.blocks), len(lib.modules), len(files), n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
