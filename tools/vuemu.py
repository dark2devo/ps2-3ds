#!/usr/bin/env python3
r"""Reference interpreter for PS2 VU micro mode (VU0 and VU1).

This is the model the VU -> C recompiler (ps2recomp/vu/vurecomp.py and
ps2recomp/vu/vu_runtime.c) is tested against, bit for bit. The model is
specified in docs/ygo/vu-microcode.md ("Execution model" and "Float
model"); in short:

* One instruction pair per cycle; no FMAC stalls are modelled. Upper and
  lower read the state as it was before the pair, then the lower's writes
  land, then the upper's (so the upper wins when both write one register,
  and the upper of an I-bit pair reads the *old* I).
* VF/VI/ACC results are visible to the next pair (the hardware stalls, so
  that is what it computes). Q, P and the flags are not: div/sqrt/rsqrt
  write Q 7/7/13 cycles later, eleng/erleng/ercpr/eexp write P 18/24/12/44
  cycles later; MAC, status Z/S/U/O and clip results are visible to flag
  reads 4 cycles after the upper that made them. waitq/waitp and a new
  div/EFU op while one is pending stall the cycle counter to completion.
* Floats: bit patterns with exponent 0 are zero, exponent 255 is an
  ordinary number (no Inf/NaN). add/sub/mul/div/sqrt are exact results
  rounded toward zero to 24 bits; |r| >= 2^129 gives +-0x7fffffff (O),
  0 < |r| < 2^-126 gives +-0 (U). madd/msub round the product first.

Everything is integer arithmetic on raw bits, so it is exact and
independent of the host FPU. The C runtime implements the same model with
doubles and is checked against this file by tools/ygo_vu_check.py.

    python3 -I tools/vuemu.py --self-test
"""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import ygo_vu   # noqa: E402

M32 = 0xffffffff
MAXF = 0x7fffffff          # largest PS2 float magnitude, the overflow result

# lane flags returned by the float helpers
FZ, FS, FU, FO = 1, 2, 4, 8

Q_LAT = {"div": 7, "sqrt": 7, "rsqrt": 13}
P_LAT = {"eleng": 18, "erleng": 24, "ercpr": 12, "eexp": 44,
         "esadd": 11, "ersadd": 18, "esum": 12, "esqrt": 12, "ersqrt": 18,
         "esin": 29, "eatan": 54, "eatanxy": 54, "eatanxz": 54}
FLAG_LAT = 4

STOP_END, STOP_BUDGET, STOP_NOCODE, STOP_BADPC, STOP_SPLIT = 0, 1, 2, 3, 4
STOP_NAMES = ("end", "budget", "nocode", "badpc", "split")


# ---------------------------------------------------------------------------
# float model (raw uint32 bits in, raw bits + lane flags out)
# ---------------------------------------------------------------------------

def _pack(sign, mag, se):
    """mag * 2^se (mag > 0 an int) rounded toward zero to a PS2 float."""
    L = mag.bit_length()
    er = L - 1 + se + 127
    if er > 255:
        return (sign << 31) | MAXF, FO | (FS if sign else 0)
    if er < 1:
        return sign << 31, FU | FZ | (FS if sign else 0)
    m = mag >> (L - 24) if L >= 24 else mag << (24 - L)
    return (sign << 31) | (er << 23) | (m & 0x7fffff), FS if sign else 0


def _zero(sign):
    return sign << 31, FZ | (FS if sign else 0)


def _lane_flags(b):
    if b & 0x7f800000 == 0:
        return FZ | (FS if b >> 31 else 0)
    return FS if b >> 31 else 0


def fadd(a, b):
    ea, eb = (a >> 23) & 0xff, (b >> 23) & 0xff
    sa, sb = a >> 31, b >> 31
    if ea == 0 and eb == 0:
        return _zero(sa & sb)
    if ea == 0:
        return b, _lane_flags(b)
    if eb == 0:
        return a, _lane_flags(a)
    ma, mb = (a & 0x7fffff) | 0x800000, (b & 0x7fffff) | 0x800000
    emin = min(ea, eb)
    A = ma << (ea - emin)
    B = mb << (eb - emin)
    S = (-A if sa else A) + (-B if sb else B)
    if S == 0:
        return _zero(0)
    return _pack(1 if S < 0 else 0, abs(S), emin - 150)


def fsub(a, b):
    return fadd(a, b ^ 0x80000000)


def fmul(a, b):
    ea, eb = (a >> 23) & 0xff, (b >> 23) & 0xff
    s = (a ^ b) >> 31
    if ea == 0 or eb == 0:
        return _zero(s)
    ma, mb = (a & 0x7fffff) | 0x800000, (b & 0x7fffff) | 0x800000
    return _pack(s, ma * mb, ea + eb - 300)


def fdiv_raw(a, b):
    """a / b for nonzero a and b."""
    ea, eb = (a >> 23) & 0xff, (b >> 23) & 0xff
    ma, mb = (a & 0x7fffff) | 0x800000, (b & 0x7fffff) | 0x800000
    return _pack((a ^ b) >> 31, (ma << 30) // mb, ea - eb - 30)[0]


def fsqrt_raw(b):
    """sqrt(|b|) for nonzero b."""
    eb = (b >> 23) & 0xff
    mb = (b & 0x7fffff) | 0x800000
    k = eb - 150
    if k & 1:
        mb <<= 1
        k -= 1
    return _pack(0, math.isqrt(mb << 40), k // 2 - 20)[0]


def _isz(b):
    return b & 0x7f800000 == 0


def vdiv(a, b):
    """(Q bits, status I/D bits) of DIV."""
    s = (a ^ b) & 0x80000000
    if _isz(b):
        return s | MAXF, 0x10 if _isz(a) else 0x20
    if _isz(a):
        return s, 0
    return fdiv_raw(a, b), 0


def vsqrt(b):
    if _isz(b):
        return 0, 0
    return fsqrt_raw(b), 0x10 if b >> 31 else 0


def vrsqrt(a, b):
    if _isz(b):
        return (a & 0x80000000) | MAXF, 0x10 if _isz(a) else 0x20
    fl = 0x10 if b >> 31 else 0
    if _isz(a):
        return a & 0x80000000, fl
    return fdiv_raw(a, fsqrt_raw(b)), fl


def ftoi(b, n):
    e = (b >> 23) & 0xff
    if e == 0:
        return 0
    m = (b & 0x7fffff) | 0x800000
    sh = e - 150 + n
    mag = m << sh if sh >= 0 else m >> -sh
    if b >> 31:
        return 0x80000000 if mag >= 0x80000000 else (-mag) & M32
    return 0x7fffffff if mag > 0x7fffffff else mag


def itof(b, n):
    v = b - (1 << 32) if b & 0x80000000 else b
    if v == 0:
        return 0
    return _pack(1 if v < 0 else 0, abs(v), -n)[0]


def _key(b):
    """Order of MAX/MINI: sign-magnitude on raw bits, -0 below +0."""
    return -(b & 0x7fffffff) - 1 if b >> 31 else b


def fmax(a, b):
    return a if _key(a) >= _key(b) else b


def fmin(a, b):
    return a if _key(a) <= _key(b) else b


def clip_bits(x, y, z, w):
    def mag(v):
        return 0 if _isz(v) else v & 0x7fffffff
    wm = mag(w)
    out = 0
    for k, v in enumerate((x, y, z)):
        if mag(v) > wm:
            out |= 1 << (2 * k + (1 if v >> 31 else 0))
    return out


# EFU (P) -- approximations built from the model's own ops, see the doc
ONE = 0x3f800000
EEXP_C = [struct.unpack("<I", struct.pack("<f", c))[0] for c in (
    0.249998688697815, 0.031257584691048, 0.002591371303424,
    0.000171562001924, 0.000005430199963, 0.000000690600018)]


def _sumsq(x, y, z):
    s = fadd(fmul(x, x)[0], fmul(y, y)[0])[0]
    return fadd(s, fmul(z, z)[0])[0]


def efu(op, v, f):
    """P result of an EFU op; v is the fs vector, f the fsf lane."""
    x, y, z, w = v
    if op == "eleng":
        s = _sumsq(x, y, z)
        return 0 if _isz(s) else fsqrt_raw(s)
    if op == "erleng":
        return vrsqrt(ONE, _sumsq(x, y, z))[0]
    if op == "esadd":
        return _sumsq(x, y, z)
    if op == "ersadd":
        return vdiv(ONE, _sumsq(x, y, z))[0]
    if op == "esum":
        return fadd(fadd(fadd(x, y)[0], z)[0], w)[0]
    a = v[f]
    if op == "ercpr":
        return vdiv(ONE, a)[0]
    if op == "esqrt":
        return vsqrt(a)[0]
    if op == "ersqrt":
        return vrsqrt(ONE, a)[0]
    if op == "eexp":
        # e^-a ~ 1 / (1 + c1 a + ... + c6 a^6)^4
        p, xp = ONE, ONE
        for c in EEXP_C:
            xp = fmul(xp, a)[0]
            p = fadd(p, fmul(c, xp)[0])[0]
        p = fmul(p, p)[0]
        p = fmul(p, p)[0]
        return vdiv(ONE, p)[0]
    raise NotImplementedError(op)   # esin/eatan*: not in the library


# ---------------------------------------------------------------------------
# the machine
# ---------------------------------------------------------------------------

_DECODED = {}


class VU:
    """One VU. `unit` 1: 16 KB data and micro memory; 0: 4 KB each."""

    def __init__(self, unit=1):
        self.unit = unit
        self.data_size = 0x4000 if unit == 1 else 0x1000
        self.micro_size = 0x4000 if unit == 1 else 0x1000
        self.vf = [[0, 0, 0, 0] for _ in range(32)]
        self.vf[0] = [0, 0, 0, ONE]
        self.vi = [0] * 16
        self.acc = [0, 0, 0, 0]
        self.i = self.q = self.p = 0
        self.mac = self.status = self.clip = 0
        self.top = self.itop = 0
        self.tpc = 0
        self.cycle = 0
        self.q_next = self.q_ready = self.q_busy = self.q_flags = 0
        self.p_next = self.p_ready = self.p_busy = 0
        self.fl = []           # [(ready, mac)] in issue order
        self.cl = []           # [(ready, 6 clip bits)]
        self.budget = 1 << 30
        self.mem = bytearray(0x4000)        # VU0 uses the first 4 KB
        self.micro = bytearray(self.micro_size)
        self.umap = [0] * (self.micro_size // 8)   # library pair + 1
        self.kicks = []        # [(addr, packet bytes)]
        self.cover = None      # set(): library offsets executed (tests)
        self.steps = 0
        self.entries = None    # {library offset} of valid jump targets
        self.blocks = None     # [(lo, hi)] library blocks

    # -- memory ------------------------------------------------------------
    def rw(self, qw, lane):
        a = ((qw * 16) & (self.data_size - 1)) + 4 * lane
        return struct.unpack_from("<I", self.mem, a)[0]

    def ww(self, qw, lane, v):
        a = ((qw * 16) & (self.data_size - 1)) + 4 * lane
        struct.pack_into("<I", self.mem, a, v & M32)

    def map_code(self, micro_addr, lib, lib_off, nbytes):
        """Upload library bytes [lib_off, lib_off + nbytes) at micro_addr,
        as an MPG from the library would."""
        for k in range(0, nbytes, 8):
            ua = (micro_addr + k) & (self.micro_size - 1)
            self.micro[ua:ua + 8] = lib.code[lib_off + k:lib_off + k + 8]
            self.umap[ua // 8] = (lib_off + k) // 8 + 1

    # -- pipeline ------------------------------------------------------------
    def sync(self, t):
        """Commit every Q/P/flag result whose time has come at cycle t."""
        while self.fl and self.fl[0][0] <= t:
            _r, mac = self.fl.pop(0)
            zsuo = ((1 if mac & 0x000f else 0) | (2 if mac & 0x00f0 else 0) |
                    (4 if mac & 0x0f00 else 0) | (8 if mac & 0xf000 else 0))
            self.mac = mac
            self.status = (self.status & ~0xf) | zsuo | (zsuo << 6)
        while self.cl and self.cl[0][0] <= t:
            _r, bits = self.cl.pop(0)
            self.clip = ((self.clip << 6) | bits) & 0xffffff
        if self.q_busy and self.q_ready <= t:
            self.q = self.q_next
            self.status = ((self.status & ~0x30) | self.q_flags |
                           (self.q_flags << 6))
            self.q_busy = 0
        if self.p_busy and self.p_ready <= t:
            self.p = self.p_next
            self.p_busy = 0

    def drain(self):
        self.sync(1 << 62)

    # -- running -------------------------------------------------------------
    def decode(self, pc):
        lo, up = struct.unpack_from("<II", self.micro, pc)
        key = (pc, lo, up)
        ins = _DECODED.get(key)
        if ins is None:
            ins = _DECODED[key] = ygo_vu.Instr(pc, lo, up)
        return ins

    def lookup(self, pc):
        """None if pc may run, else a stop code (same rules and order as
        vu_exec: not uploaded, not in a block, block split, not an entry)."""
        u = self.umap[(pc & (self.micro_size - 1)) // 8]
        if not u:
            return STOP_NOCODE
        if self.entries is None:
            return None
        off = (u - 1) * 8
        blk = next(((lo, hi) for lo, hi in self.blocks if lo <= off < hi),
                   None)
        if blk is None:
            return STOP_NOCODE
        base = pc - (off - blk[0])
        for k in range(0, blk[1] - blk[0], 8):
            if self.umap[((base + k) & (self.micro_size - 1)) // 8] != \
                    (blk[0] + k) // 8 + 1:
                return STOP_SPLIT
        if off not in self.entries:
            return STOP_BADPC
        return None

    def run(self, pc, max_steps=1 << 30):
        """Run from micro address pc until the E-bit, a dispatch failure or
        the budget. Returns a STOP_* code; tpc is where it stopped."""
        t = self.cycle
        pc &= self.micro_size - 1
        stop = self._dispatch(pc)
        if stop is not None:
            self.tpc = pc
            return stop
        branch = None            # target taken after the delay slot
        jump = False             # that target came from jr/jalr
        ending = False
        steps = 0
        while True:
            ins = self.decode(pc)
            t = self._step(ins, t)
            steps += 1
            nb = self._branch
            nxt = (pc + 8) & (self.micro_size - 1)
            if ending:
                self.cycle = t
                self.tpc = nxt
                self.drain()
                return STOP_END
            if ins.ebit:
                ending = True
            if branch is not None:
                tgt, jump_, back = branch
                branch = None
                if back and not jump_:
                    self.budget -= 1
                    if self.budget < 0:
                        self.cycle = t
                        self.tpc = tgt
                        return STOP_BUDGET
                if jump_ or not self._same_block(pc, tgt):
                    stop = self._dispatch(tgt)
                    if stop is not None:
                        self.cycle = t
                        self.tpc = tgt
                        return stop
                pc = tgt
            else:
                # falling off the end of a block is a dispatch too
                if (self.entries is not None and
                        not self._same_block(pc, nxt)):
                    stop = self._dispatch(nxt)
                    if stop is not None:
                        self.cycle = t
                        self.tpc = nxt
                        return stop
                pc = nxt
            if nb is not None:
                branch = nb
            if steps > max_steps:
                raise RuntimeError("step limit")

    def _dispatch(self, pc):
        if self.entries is None:
            return None
        self.budget -= 1
        if self.budget < 0:
            return STOP_BUDGET
        return self.lookup(pc)

    def _same_block(self, pc, tgt):
        """Both micro addresses inside one uploaded library block, at the
        offsets the block was uploaded with."""
        if self.entries is None:
            return True
        a = self.umap[pc // 8]
        b = self.umap[(tgt & (self.micro_size - 1)) // 8]
        if not a or not b:
            return False
        oa, ob = (a - 1) * 8, (b - 1) * 8
        blk = next((lo, hi) for lo, hi in self.blocks if lo <= oa < hi)
        return blk[0] <= ob < blk[1] and ob - oa == tgt - pc

    # -- one pair --------------------------------------------------------------
    def _step(self, ins, t):
        self._branch = None
        self.steps += 1
        if self.cover is not None:
            u = self.umap[ins.pc // 8]
            if u:
                self.cover.add((u - 1) * 8)
        lo = ins.lower
        # stalls
        if lo.op in Q_LAT or lo.op == "waitq":
            if self.q_busy and self.q_ready > t:
                t = self.q_ready
        if lo.op in P_LAT or lo.op == "waitp":
            if self.p_busy and self.p_ready > t:
                t = self.p_ready
        self.sync(t)
        commit = self._upper(ins.upper, t)
        if ins.ibit:
            self.i = ins.lo
        else:
            self._lower(lo, ins.pc, t)
        if commit:
            commit()
        self.vf[0] = [0, 0, 0, ONE]
        self.vi[0] = 0
        return t + 1

    def _upper(self, u, t):
        op = u.op
        if op == "nop":
            return None
        fs = self.vf[u.fs]
        ft = self.vf[u.ft]
        d = u.dest
        if op == "clip":
            self.cl.append((t + FLAG_LAT, clip_bits(fs[0], fs[1], fs[2],
                                                    ft[3])))
            return None
        if op in ("itof", "ftoi", "abs"):
            f = {"itof": lambda b: itof(b, u.n), "ftoi": lambda b: ftoi(b, u.n),
                 "abs": lambda b: b & 0x7fffffff}[op]
            res = [f(fs[k]) if d >> k & 1 else None for k in range(4)]
            return self._commit_vf(u.ft, res)
        mac = 0
        res = [None] * 4
        if op in ("opmula", "opmsub"):
            # x: fs.y*ft.z, y: fs.z*ft.x, z: fs.x*ft.y
            for k, (a, b) in enumerate(((1, 2), (2, 0), (0, 1))):
                r, fl = fmul(fs[a], ft[b])
                if op == "opmsub":
                    r, fl = fsub(self.acc[k], r)
                res[k] = r
                mac |= self._mac_bits(k, fl)
        else:
            for k in range(4):
                if not d >> k & 1:
                    continue
                if u.src == "bc":
                    b = ft[u.bc]
                elif u.src == "ft":
                    b = ft[k]
                elif u.src == "i":
                    b = self.i
                else:
                    b = self.q
                a = fs[k]
                if op == "add":
                    r, fl = fadd(a, b)
                elif op == "sub":
                    r, fl = fsub(a, b)
                elif op == "mul":
                    r, fl = fmul(a, b)
                elif op == "madd":
                    r, fl = fadd(self.acc[k], fmul(a, b)[0])
                elif op == "msub":
                    r, fl = fsub(self.acc[k], fmul(a, b)[0])
                elif op == "max":
                    r, fl = fmax(a, b), 0
                elif op == "mini":
                    r, fl = fmin(a, b), 0
                else:
                    raise NotImplementedError(op)
                res[k] = r
                mac |= self._mac_bits(k, fl)
        if u.sets_mac():
            self.fl.append((t + FLAG_LAT, mac))
        if u.acc:
            def c():
                for k in range(4):
                    if res[k] is not None:
                        self.acc[k] = res[k]
            return c
        return self._commit_vf(u.fd, res)

    @staticmethod
    def _mac_bits(k, fl):
        s = 3 - k
        return (((fl & FZ) and 1 << s) | ((fl & FS) and 1 << (4 + s)) |
                ((fl & FU) and 1 << (8 + s)) | ((fl & FO) and 1 << (12 + s)))

    def _commit_vf(self, reg, res):
        def c():
            if reg:
                for k in range(4):
                    if res[k] is not None:
                        self.vf[reg][k] = res[k]
        return c

    def _setvf(self, reg, dest, vals):
        if reg:
            for k in range(4):
                if dest >> k & 1:
                    self.vf[reg][k] = vals[k] & M32

    def _setvi(self, reg, v):
        if reg:
            self.vi[reg] = v & 0xffff

    def _lower(self, l, pc, t):
        op = l.op
        vi, vf = self.vi, self.vf
        if op in ("nop", "waitq", "waitp"):
            return
        if op == "iadd":
            self._setvi(l.id, vi[l.is_] + vi[l.it])
        elif op == "isub":
            self._setvi(l.id, vi[l.is_] - vi[l.it])
        elif op == "iand":
            self._setvi(l.id, vi[l.is_] & vi[l.it])
        elif op == "ior":
            self._setvi(l.id, vi[l.is_] | vi[l.it])
        elif op in ("iaddi", "iaddiu"):
            self._setvi(l.it, vi[l.is_] + l.imm)
        elif op == "isubiu":
            self._setvi(l.it, vi[l.is_] - l.imm)
        elif op == "lq":
            a = vi[l.is_] + l.imm
            self._setvf(l.ft, l.dest, [self.rw(a, k) for k in range(4)])
        elif op == "lqi":
            a = vi[l.is_]
            self._setvf(l.ft, l.dest, [self.rw(a, k) for k in range(4)])
            self._setvi(l.is_, a + 1)
        elif op == "lqd":
            a = (vi[l.is_] - 1) & 0xffff
            self._setvi(l.is_, a)
            self._setvf(l.ft, l.dest, [self.rw(a, k) for k in range(4)])
        elif op in ("sq", "sqi", "sqd"):
            v = list(vf[l.fs])
            if op == "sq":
                a = vi[l.it] + l.imm
            elif op == "sqi":
                a = vi[l.it]
                self._setvi(l.it, a + 1)
            else:
                a = (vi[l.it] - 1) & 0xffff
                self._setvi(l.it, a)
            for k in range(4):
                if l.dest >> k & 1:
                    self.ww(a, k, v[k])
        elif op in ("ilw", "ilwr"):
            a = vi[l.is_] + (l.imm if op == "ilw" else 0)
            lane = next(k for k in range(4) if l.dest >> k & 1)
            self._setvi(l.it, self.rw(a, lane))
        elif op in ("isw", "iswr"):
            a = vi[l.is_] + (l.imm if op == "isw" else 0)
            for k in range(4):
                if l.dest >> k & 1:
                    self.ww(a, k, vi[l.it])
        elif op == "move":
            self._setvf(l.ft, l.dest, list(vf[l.fs]))
        elif op == "mr32":
            s = vf[l.fs]
            self._setvf(l.ft, l.dest, [s[1], s[2], s[3], s[0]])
        elif op == "mfir":
            v = vi[l.is_]
            v = v | 0xffff0000 if v & 0x8000 else v
            self._setvf(l.ft, l.dest, [v] * 4)
        elif op == "mtir":
            self._setvi(l.it, vf[l.fs][l.fsf])
        elif op == "mfp":
            self._setvf(l.ft, l.dest, [self.p] * 4)
        elif op in Q_LAT:
            a, b = vf[l.fs][l.fsf], vf[l.ft][l.ftf]
            r = {"div": lambda: vdiv(a, b), "sqrt": lambda: vsqrt(b),
                 "rsqrt": lambda: vrsqrt(a, b)}[op]()
            self.q_next, self.q_flags = r
            self.q_ready = t + Q_LAT[op]
            self.q_busy = 1
        elif op in P_LAT:
            self.p_next = efu(op, list(vf[l.fs]), l.fsf)
            self.p_ready = t + P_LAT[op]
            self.p_busy = 1
        elif op == "xtop":
            self._setvi(l.it, self.top)
        elif op == "xitop":
            self._setvi(l.it, self.itop)
        elif op == "xgkick":
            self.kick(vi[l.is_])
        elif op == "fcset":
            self.clip = l.imm & 0xffffff
        elif op == "fceq":
            self._setvi(1, 1 if self.clip == l.imm else 0)
        elif op == "fcand":
            self._setvi(1, 1 if self.clip & l.imm else 0)
        elif op == "fcor":
            self._setvi(1, 1 if (self.clip | l.imm) & 0xffffff == 0xffffff
                        else 0)
        elif op == "fcget":
            self._setvi(l.it, self.clip & 0xfff)
        elif op == "fsset":
            self.status = (self.status & 0x3f) | (l.imm & 0xfc0)
        elif op == "fseq":
            self._setvi(l.it, 1 if self.status & 0xfff == l.imm else 0)
        elif op == "fsand":
            self._setvi(l.it, self.status & l.imm)
        elif op == "fsor":
            self._setvi(l.it, (self.status | l.imm) & 0xfff)
        elif op == "fmeq":
            self._setvi(l.it, 1 if self.mac == vi[l.is_] else 0)
        elif op == "fmand":
            self._setvi(l.it, self.mac & vi[l.is_])
        elif op == "fmor":
            self._setvi(l.it, self.mac | vi[l.is_])
        elif op in ("b", "bal", "ibeq", "ibne", "ibltz", "ibgtz", "iblez",
                    "ibgez"):
            s = vi[l.is_] - 0x10000 if vi[l.is_] & 0x8000 else vi[l.is_]
            take = {"b": True, "bal": True,
                    "ibeq": vi[l.it] == vi[l.is_],
                    "ibne": vi[l.it] != vi[l.is_],
                    "ibltz": s < 0, "ibgtz": s > 0, "iblez": s <= 0,
                    "ibgez": s >= 0}[op]
            if op == "bal":
                self._setvi(l.it, (pc + 16) // 8)
            if take:
                tgt = (l.target) & (self.micro_size - 1)
                self._branch = (tgt, False, tgt <= pc)
        elif op in ("jr", "jalr"):
            tgt = (vi[l.is_] * 8) & (self.micro_size - 1)
            if op == "jalr":
                self._setvi(l.it, (pc + 16) // 8)
            self._branch = (tgt, True, False)
        else:
            raise NotImplementedError(op)

    def kick(self, addr):
        """Record the GIF packet at addr: tags until EOP (PATH1)."""
        out = bytearray()
        a = addr & 0x3ff
        for _ in range(64):
            tag_lo = self.rw(a, 0) | self.rw(a, 1) << 32
            nloop = tag_lo & 0x7fff
            eop = tag_lo >> 15 & 1
            flg = tag_lo >> 58 & 3
            nreg = tag_lo >> 60 or 16
            if flg == 0:
                n = nloop * nreg
            elif flg == 1:
                n = (nloop * nreg + 1) // 2
            else:
                n = nloop
            n = min(n, 1024)
            for k in range(n + 1):
                q = (a + k) & 0x3ff
                out += self.mem[q * 16:q * 16 + 16]
            a = (a + n + 1) & 0x3ff
            if eop:
                break
        self.kicks.append((addr & 0xffff, bytes(out)))

    # -- state (de)serialisation, the layout vu_state_save/load use ----------
    def save(self):
        o = bytearray()
        p = lambda fmt, *v: o.extend(struct.pack("<" + fmt, *v))  # noqa: E731
        for r in self.vf:
            p("4I", *r)
        p("16H", *self.vi)
        p("4I", *self.acc)
        p("6I", self.i, self.q, self.p, self.mac, self.status, self.clip)
        p("4I", self.top, self.itop, self.tpc, self.cycle & M32)
        p("4I", self.q_next, self.q_ready & M32, self.q_busy, self.q_flags)
        p("3I", self.p_next, self.p_ready & M32, self.p_busy)
        fl = self.fl + [(0, 0)] * (4 - len(self.fl))
        p("I", len(self.fl))
        for r, m in fl:
            p("2I", r & M32, m)
        cl = self.cl + [(0, 0)] * (4 - len(self.cl))
        p("I", len(self.cl))
        for r, m in cl:
            p("2I", r & M32, m)
        p("i", self.budget)
        o += self.mem
        return bytes(o)

    def load(self, b):
        off = [0]

        def g(fmt):
            v = struct.unpack_from("<" + fmt, b, off[0])
            off[0] += struct.calcsize("<" + fmt)
            return v
        for r in range(32):
            self.vf[r] = list(g("4I"))
        self.vi = list(g("16H"))
        self.acc = list(g("4I"))
        (self.i, self.q, self.p, self.mac, self.status,
         self.clip) = g("6I")
        self.top, self.itop, self.tpc, self.cycle = g("4I")
        self.q_next, self.q_ready, self.q_busy, self.q_flags = g("4I")
        self.p_next, self.p_ready, self.p_busy = g("3I")
        n, = g("I")
        fl = [g("2I") for _ in range(4)]
        self.fl = [tuple(x) for x in fl[:n]]
        n, = g("I")
        cl = [g("2I") for _ in range(4)]
        self.cl = [tuple(x) for x in cl[:n]]
        self.budget, = g("i")
        self.mem[:] = b[off[0]:off[0] + 0x4000]


STATE_SIZE = len(VU().save())


# ---------------------------------------------------------------------------
# self test: hand-written snippets for the semantics that matter
# ---------------------------------------------------------------------------

def f2b(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def b2f(b):
    return struct.unpack("<f", struct.pack("<I", b))[0]


def _asm_pair(upper, lower):
    return struct.pack("<II", lower, upper)


def self_test():
    bad = 0

    def eq(name, got, want):
        nonlocal bad
        if got != want:
            print("FAIL %s: got %r want %r" % (name, got, want))
            bad += 1

    # rounding toward zero, exponent 255 as a number, overflow, underflow
    eq("1+2", fadd(f2b(1.0), f2b(2.0))[0], f2b(3.0))
    eq("rz add", fadd(f2b(1.0), f2b(2 ** -24 * 1.5))[0], f2b(1.0))
    eq("rz sub", fsub(f2b(1.0), f2b(2 ** -30))[0], 0x3f7fffff)
    eq("exp255 passthrough", fadd(0, 0xfffffffe)[0], 0xfffffffe)
    eq("exp255 mul", fmul(0x7f800000, f2b(0.5))[0], 0x7f000000)
    eq("overflow", fmul(0x7f800000, f2b(4.0)), (MAXF, FO))
    eq("underflow", fmul(f2b(2 ** -100), f2b(2 ** -100)), (0, FU | FZ))
    eq("denormal in", fadd(0x00000001, f2b(1.0))[0], f2b(1.0))
    eq("x-x", fsub(f2b(5.0), f2b(5.0)), (0, FZ))
    eq("-0+-0", fadd(0x80000000, 0x80000000), (0x80000000, FZ | FS))
    eq("rz mul", fmul(0x3eaaaaaa, f2b(3.0))[0], 0x3f7fffff)
    eq("div", vdiv(f2b(1.0), f2b(3.0))[0], 0x3eaaaaaa)
    eq("div0", vdiv(f2b(1.0), 0), (MAXF, 0x20))
    eq("0/0", vdiv(0, 0x80000000), (0x80000000 | MAXF, 0x10))
    eq("sqrt2", vsqrt(f2b(2.0))[0], 0x3fb504f3)
    eq("sqrt-", vsqrt(f2b(-4.0)), (f2b(2.0), 0x10))
    eq("rsqrt", vrsqrt(f2b(1.0), f2b(4.0))[0], f2b(0.5))
    eq("ftoi4", ftoi(f2b(1.5), 4), 24)
    eq("ftoi-", ftoi(f2b(-2.75), 0), (-2) & M32)
    eq("ftoi sat", ftoi(f2b(3e9), 0), 0x7fffffff)
    eq("ftoi sat-", ftoi(f2b(-3e9), 0), 0x80000000)
    eq("itof", itof(0xffffffff, 0), f2b(-1.0))
    eq("itof4", itof(24, 4), f2b(1.5))
    eq("itof rz", itof(0x7fffffff, 0), 0x4effffff)
    eq("max -0", fmax(0x80000000, 0), 0)
    eq("clip", clip_bits(f2b(2.0), f2b(-2.0), f2b(0.5), f2b(-1.0)), 0b001001)
    for x in (0.3, 1.0, 2.0, 10.0):
        got = b2f(efu("eexp", [f2b(x)] * 4, 0))
        if abs(got - math.exp(-x)) > 2e-3 * max(1.0, math.exp(-x)):
            print("FAIL eexp(%g) = %g" % (x, got))
            bad += 1

    # pipeline: pair semantics, I bit, flag and Q latency, E bit
    NOP_U = 0x000002ff
    NOP_L = 0x8000033c

    def run(prog, setup=None):
        vu = VU(1)
        for k, (u, lw) in enumerate(prog):
            vu.micro[k * 8:k * 8 + 8] = _asm_pair(u, lw)
        for k in range(len(prog)):
            vu.umap[k] = k + 1
        if setup:
            setup(vu)
        vu.run(0)
        return vu
    # addx.xyzw vf1,vf2,vf3x | move.xyzw vf2,vf1 ; E
    add_x = (0xf << 21) | (3 << 16) | (2 << 11) | (1 << 6) | 0x00
    move = (0x40 << 25) | (0xf << 21) | (2 << 16) | (1 << 11) | 0x33c
    prog = [(add_x, move), (NOP_U | 1 << 30, NOP_L), (NOP_U, NOP_L)]

    def s1(vu):
        vu.vf[1] = [f2b(9.0)] * 4
        vu.vf[2] = [f2b(1.0)] * 4
        vu.vf[3] = [f2b(2.0)] * 4
    vu = run(prog, s1)
    eq("pair: lower reads old vf1", vu.vf[2], [f2b(9.0)] * 4)
    eq("pair: upper result", vu.vf[1], [f2b(3.0)] * 4)
    eq("E-bit: tpc after delay slot", vu.tpc, 0x18)
    # I bit: addi.x vf1,vf0,I with loi 2.0, then addi.y vf1,vf0,I
    addi = lambda dest, fd: (dest << 21) | (0 << 16) | (0 << 11) | (fd << 6) | 0x22  # noqa: E731
    prog = [(addi(8, 1) | 1 << 31, f2b(2.0)), (addi(4, 1), NOP_L),
            (NOP_U | 1 << 30, NOP_L), (NOP_U, NOP_L)]
    vu = run(prog, lambda v: setattr(v, "i", f2b(7.0)))
    eq("I-bit: upper reads old I", vu.vf[1][:2], [f2b(7.0), f2b(2.0)])
    # MAC flag latency: sub.w vf0,vf0,vf0w (Zw, Sx..) then fmand at +1 and +4
    subw_w = (1 << 21) | (0 << 16) | (0 << 11) | (0 << 6) | 0x07  # subw.w
    iaddiu1 = (0x08 << 25) | (2 << 16) | (0 << 11) | 1      # vi02 = 1
    fmand = lambda it: (0x1a << 25) | (it << 16) | (2 << 11)  # noqa: E731
    prog = [(NOP_U, iaddiu1), (subw_w, NOP_L), (NOP_U, fmand(3)),
            (NOP_U, NOP_L), (NOP_U, NOP_L), (NOP_U, fmand(4)),
            (NOP_U | 1 << 30, NOP_L), (NOP_U, NOP_L)]
    vu = run(prog)
    eq("MAC +1 not yet visible", vu.vi[3], 0)
    eq("MAC +4 visible", vu.vi[4], 1)
    eq("status Z and ZS", vu.status & 0x41, 0x41)
    print("vuemu self-test: %s" % ("FAILED %d" % bad if bad else "ok"))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--self-test" in sys.argv:
        sys.exit(self_test())
    print(__doc__)
