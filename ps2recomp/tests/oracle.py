"""The test oracle: tools/mipsemu.py's interpreter, completed to the parts of
the R5900 the recompiler handles and mipsemu does not.

mipsemu was written to check NFSHP2 asset code and implements a subset; its
model also differs from the hardware's in two places this subclass fixes:

  * HI1/LO1 are the upper 64 bits of 128-bit HI/LO (pmfhi reads them);
    mipsemu keeps them as separate registers.
  * Non-MMI instructions write only the low 64 bits of a GPR and keep the
    upper 64; mipsemu clears them (and its movz/movn test all 128 bits).
  * The EE has no infinities: every float result that overflows is
    +/-FLT_MAX (mipsemu does this for products only).

Everything else -- the whole MMI set, mtsah/mfsa/mtsa, the COP1 ACC forms,
rsqrt.s, cfc1/ctc1, and cfc2/ctc2 of any VU0 register -- is implemented here
from the EE manuals, independently of the C in include/ee_ops.h, so the two
check each other. Float semantics are mipsemu's with ieee, eediv, eesqrt and
eemul on: IEEE single, one rounding per operation, the EE's +/-FLT_MAX for a
zero divisor or an overflowing product, roots of magnitudes.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools")
sys.path.insert(0, TOOLS)

import mipsemu                                    # noqa: E402
from mipsemu import (Emu, MipsError, M32, M64, M128, s32, s16,  # noqa: E402
                     fbits_to, ieee_sqrt, ee_div_zero)


# The EE has no infinities: an overflowing result is +/-FLT_MAX. mipsemu
# applies that to products only (eemul); the oracle applies it to every
# rounded float result, as include/ee_ops.h does with EE_FPU_CLAMP.
_ieee_f_to_bits = mipsemu.f_to_bits


def _ee_f_to_bits(v):
    b = _ieee_f_to_bits(v)
    if b & 0x7F800000 == 0x7F800000:
        return (b & 0x80000000) | 0x7F7FFFFF
    return b


mipsemu.f_to_bits = _ee_f_to_bits
f_to_bits = _ee_f_to_bits


def lanes(v, bits, signed=False):
    n = 128 // bits
    m = (1 << bits) - 1
    out = [(v >> (bits * i)) & m for i in range(n)]
    if signed:
        out = [x - (1 << bits) if x >> (bits - 1) else x for x in out]
    return out


def pack(vals, bits):
    m = (1 << bits) - 1
    out = 0
    for i, x in enumerate(vals):
        out |= (x & m) << (bits * i)
    return out


def sat(x, bits, signed=True):
    if signed:
        lo, hi = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
    else:
        lo, hi = 0, (1 << bits) - 1
    return max(lo, min(hi, x))


def sext(x, bits):
    x &= (1 << bits) - 1
    return x - (1 << bits) if x >> (bits - 1) else x


def tdiv(a, b):
    """C-style truncating division and remainder."""
    q = abs(a) // abs(b)
    if (a < 0) != (b < 0):
        q = -q
    return q, a - q * b


def ee_sdiv(a, b):
    if b == 0:
        return (1 if a < 0 else -1), a
    if a == -0x80000000 and b == -1:
        return -0x80000000, 0
    return tdiv(a, b)


def ee_udiv(a, b):
    if b == 0:
        return 0xFFFFFFFF, a
    return a // b, a % b


class Oracle(Emu):
    def __init__(self, path):
        self._hi = 0
        self._lo = 0
        super(Oracle, self).__init__(path, ieee=True, eediv=True,
                                     eesqrt=True, eemul=True)
        self.facc = 0
        self.vi = [0] * 32

    # 128-bit HI/LO; scalar code writes their low halves only
    @property
    def hi(self):
        return self._hi

    @hi.setter
    def hi(self, v):
        self._hi = (self._hi & ~M64 & M128) | (v & M64)

    @property
    def lo(self):
        return self._lo

    @lo.setter
    def lo(self, v):
        self._lo = (self._lo & ~M64 & M128) | (v & M64)

    @property
    def hi1(self):
        return self._hi >> 64

    @hi1.setter
    def hi1(self, v):
        self._hi = (self._hi & M64) | ((v & M64) << 64)

    @property
    def lo1(self):
        return self._lo >> 64

    @lo1.setter
    def lo1(self, v):
        self._lo = (self._lo & M64) | ((v & M64) << 64)

    def _set_lo_hi(self, p, lo, hi):
        if p == 0:
            self.lo, self.hi = lo & M64, hi & M64
        else:
            self.lo1, self.hi1 = lo & M64, hi & M64

    # ---- one instruction -------------------------------------------------

    def _step(self, w, pc):
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        if op == 1 and rt == 0x19:                      # mtsah
            self.sa = ((self.reg[rs] ^ w) & 7) * 2 * 8
            return None
        if op == 0x1c:                                   # MMI: full width
            self._mmi(w, rs, rt, (w >> 11) & 31, (w >> 6) & 31, w & 63, pc)
            self.reg[0] = 0
            return None
        if op == 0x26:                                   # lwr, R5900 style
            a = s32(self.reg[rs]) + (w & 0xFFFF) - (0x10000 if w & 0x8000 else 0)
            sh = a & 3
            m = self.u32(a & ~3)
            old = self.reg[rt]
            if sh == 0:
                v = s32(m) & M64
            else:
                v = (old & 0xFFFFFFFF00000000) | (
                    (old & M32 & ~(M32 >> (8 * sh))) | (m >> (8 * sh)))
            if rt:
                self.reg[rt] = (old & ~M64 & M128) | v
            return None
        full = op in (0x1e,) or (op == 0x12 and not (w >> 25) & 1 and
                                 rs == 1)        # lq, qmfc2 write 128 bits
        old = list(self.reg)
        r = super(Oracle, self)._step(w, pc)
        if not full:
            for i in range(1, 32):
                if self.reg[i] != old[i]:
                    self.reg[i] = (old[i] & ~M64 & M128) | (self.reg[i] & M64)
        return r

    def _special(self, w, fn, rs, rt, rd, sa, pc):
        if fn == 0x28:                                   # mfsa (SA in bytes)
            self.reg[rd] = self.sa // 8
            return None
        if fn == 0x29:                                   # mtsa
            self.sa = (self.reg[rs] & 15) * 8
            return None
        if fn == 0x0c:                                   # syscall: a no-op
            return None
        if fn in (0x0a, 0x0b):                           # movz / movn
            # test the low 64 bits only (mipsemu compares all 128)
            if ((self.reg[rt] & M64) == 0) == (fn == 0x0a) and rd:
                self.reg[rd] = (self.reg[rd] & ~M64 & M128) | \
                    (self.reg[rs] & M64)
            return None
        return super(Oracle, self)._special(w, fn, rs, rt, rd, sa, pc)

    # ---- COP1 additions ---------------------------------------------------

    def _cop1(self, w, rs, rt, rd, sa, fn, pc, simm):
        f = lambda i: fbits_to(self.fpr[i])
        if rs == 0x02:                                   # cfc1
            v = (1 << 23) if self.fcc else 0
            self.reg[rt] = s32(v if rd == 31 else 0x2E30) & M64
            return None
        if rs == 0x06:                                   # ctc1
            if rd == 31:
                self.fcc = bool(self.reg[rt] & (1 << 23))
            return None
        if rs == 0x10 and fn in (0x16, 0x18, 0x19, 0x1a, 0x1c, 0x1d, 0x1e,
                                 0x1f):
            fs, ft, fd = rd, rt, sa
            if fn == 0x16:                               # rsqrt.s fd,fs,ft
                b = f_to_bits(ieee_sqrt(abs(f(ft))))
                if not b & 0x7F800000:
                    self.fpr[fd] = ee_div_zero(self.fpr[fs], self.fpr[ft])
                else:
                    self.fpr[fd] = f_to_bits(f(fs) / fbits_to(b))
                return None
            prod = f_to_bits(f(fs) * f(ft))
            if prod & 0x7FFFFFFF == 0x7F800000:
                prod = (prod & 0x80000000) | 0x7F7FFFFF
            acc = fbits_to(self.facc)
            if fn == 0x18:
                self.facc = f_to_bits(f(fs) + f(ft))
            elif fn == 0x19:
                self.facc = f_to_bits(f(fs) - f(ft))
            elif fn == 0x1a:
                self.facc = prod
            elif fn == 0x1c:
                self.fpr[fd] = f_to_bits(acc + fbits_to(prod))
            elif fn == 0x1d:
                self.fpr[fd] = f_to_bits(acc - fbits_to(prod))
            elif fn == 0x1e:
                self.facc = f_to_bits(acc + fbits_to(prod))
            else:
                self.facc = f_to_bits(acc - fbits_to(prod))
            return None
        return super(Oracle, self)._cop1(w, rs, rt, rd, sa, fn, pc, simm)

    # ---- COP2 additions ---------------------------------------------------

    def _vi_get(self, n):
        if n == 18:
            return self.clip
        if n == 21:
            return self.i
        if n == 22:
            return self.q
        return self.vi[n]

    def _cop2(self, w, rs, rt, rd, sa, fn, pc):
        if not (w >> 25) & 1 and rs in (2, 6):
            fs = rd
            if rs == 2:
                self.reg[rt] = s32(self._vi_get(fs) if fs else 0) & M64
            elif fs:
                v = self.reg[rt] & M32
                if fs < 16:
                    self.vi[fs] = v & 0xFFFF
                elif fs == 18:
                    self.clip = v & 0xFFFFFF
                elif fs == 21:
                    self.i = v
                elif fs == 22:
                    self.q = v
                else:
                    self.vi[fs] = v
            return
        return super(Oracle, self)._cop2(w, rs, rt, rd, sa, fn, pc)

    # ---- MMI, all of it ---------------------------------------------------

    def _mmi(self, w, rs, rt, rd, sa, fn, pc):
        reg = self.reg
        S, T = reg[rs] & M128, reg[rt] & M128
        out = None                     # a new full 128-bit rd value
        low = None                     # a new low 64-bit rd value

        def W(v, signed=False):
            return lanes(v, 32, signed)

        def H(v, signed=False):
            return lanes(v, 16, signed)

        def B(v, signed=False):
            return lanes(v, 8, signed)

        if fn in (0x00, 0x01, 0x20, 0x21):               # madd(u)(1)
            p = 1 if fn >= 0x20 else 0
            hi = self.hi1 if p else self.hi & M64
            lo = self.lo1 if p else self.lo & M64
            acc = ((hi & M32) << 32) | (lo & M32)
            if fn in (0x00, 0x20):
                acc += s32(reg[rs]) * s32(reg[rt])
            else:
                acc += (reg[rs] & M32) * (reg[rt] & M32)
            acc &= M64
            self._set_lo_hi(p, s32(acc) & M64, s32(acc >> 32) & M64)
            low = s32(acc) & M64
        elif fn in (0x18, 0x19):                         # mult1 / multu1
            if fn == 0x18:
                v = s32(reg[rs]) * s32(reg[rt])
            else:
                v = (reg[rs] & M32) * (reg[rt] & M32)
            self._set_lo_hi(1, s32(v) & M64, s32(v >> 32) & M64)
            low = s32(v) & M64
        elif fn in (0x1a, 0x1b):                         # div1 / divu1
            if fn == 0x1a:
                q, r = ee_sdiv(s32(reg[rs]), s32(reg[rt]))
            else:
                q, r = ee_udiv(reg[rs] & M32, reg[rt] & M32)
            self._set_lo_hi(1, s32(q) & M64, s32(r) & M64)
            rd = 0
        elif fn == 0x10:
            low = self.hi1
        elif fn == 0x12:
            low = self.lo1
        elif fn == 0x11:
            self.hi1 = reg[rs]
            rd = 0
        elif fn == 0x13:
            self.lo1 = reg[rs]
            rd = 0
        elif fn == 0x04:                                 # plzcw
            res = []
            for x in W(S)[:2]:
                if x & 0x80000000:
                    x = ~x & M32
                n = 32 if x == 0 else 32 - x.bit_length()
                res.append(n - 1)
            low = pack(res, 32)
        elif fn in (0x34, 0x36, 0x37, 0x3c, 0x3e, 0x3f):  # immediate shifts
            if fn < 0x3c:
                sh = sa & 15
                if fn == 0x34:
                    out = pack([x << sh for x in H(T)], 16)
                elif fn == 0x36:
                    out = pack([x >> sh for x in H(T)], 16)
                else:
                    out = pack([x >> sh for x in H(T, True)], 16)
            else:
                sh = sa & 31
                if fn == 0x3c:
                    out = pack([x << sh for x in W(T)], 32)
                elif fn == 0x3e:
                    out = pack([x >> sh for x in W(T)], 32)
                else:
                    out = pack([x >> sh for x in W(T, True)], 32)
        elif fn == 0x30:                                 # pmfhl
            hi, lo = self._hi, self._lo
            if sa == 0:
                out = pack([W(lo)[0], W(hi)[0], W(lo)[2], W(hi)[2]], 32)
            elif sa == 1:
                out = pack([W(lo)[1], W(hi)[1], W(lo)[3], W(hi)[3]], 32)
            elif sa == 2:
                v = []
                for k in (0, 2):
                    x = sext((W(hi)[k] << 32) | W(lo)[k], 64)
                    v.append(sat(x, 32))
                out = pack(v, 64)
            elif sa == 3:
                lh, hh = H(lo), H(hi)
                out = pack([lh[0], lh[2], hh[0], hh[2], lh[4], lh[6], hh[4],
                            hh[6]], 16)
            elif sa == 4:
                lw, hw = W(lo, True), W(hi, True)
                out = pack([sat(lw[0], 16), sat(lw[1], 16), sat(hw[0], 16),
                            sat(hw[1], 16), sat(lw[2], 16), sat(lw[3], 16),
                            sat(hw[2], 16), sat(hw[3], 16)], 16)
            else:
                raise MipsError("pmfhl sa=%d" % sa)
        elif fn == 0x31:                                 # pmthl.lw
            s = W(S)
            lo, hi = W(self._lo), W(self._hi)
            lo[0], hi[0], lo[2], hi[2] = s[0], s[1], s[2], s[3]
            self._lo, self._hi = pack(lo, 32), pack(hi, 32)
            rd = 0
        elif fn in (0x08, 0x28, 0x09, 0x29):
            out = self._mmi_sub(fn, sa, S, T, pc)
            if out is None:
                rd = 0
        else:
            raise MipsError("mmi fn=0x%02x at 0x%08x" % (fn, pc))
        if rd:
            if out is not None:
                reg[rd] = out & M128
            elif low is not None:
                reg[rd] = (reg[rd] & ~M64 & M128) | (low & M64)

    def _mmi_sub(self, fn, sa, S, T, pc):
        W = lambda v, s=False: lanes(v, 32, s)
        H = lambda v, s=False: lanes(v, 16, s)
        B = lambda v, s=False: lanes(v, 8, s)
        key = (fn, sa)
        ws, wt = W(S), W(T)
        sws, swt = W(S, True), W(T, True)
        hs, ht = H(S), H(T)
        shs, sht = H(S, True), H(T, True)
        bs, bt = B(S), B(T)
        sbs, sbt = B(S, True), B(T, True)
        ones = lambda c, bits: ((1 << bits) - 1) if c else 0
        ops = {
            (0x08, 0x00): lambda: pack([a + b for a, b in zip(ws, wt)], 32),
            (0x08, 0x01): lambda: pack([a - b for a, b in zip(ws, wt)], 32),
            (0x08, 0x02): lambda: pack([ones(a > b, 32) for a, b in zip(sws, swt)], 32),
            (0x08, 0x03): lambda: pack([max(a, b) for a, b in zip(sws, swt)], 32),
            (0x08, 0x04): lambda: pack([a + b for a, b in zip(hs, ht)], 16),
            (0x08, 0x05): lambda: pack([a - b for a, b in zip(hs, ht)], 16),
            (0x08, 0x06): lambda: pack([ones(a > b, 16) for a, b in zip(shs, sht)], 16),
            (0x08, 0x07): lambda: pack([max(a, b) for a, b in zip(shs, sht)], 16),
            (0x08, 0x08): lambda: pack([a + b for a, b in zip(bs, bt)], 8),
            (0x08, 0x09): lambda: pack([a - b for a, b in zip(bs, bt)], 8),
            (0x08, 0x0a): lambda: pack([ones(a > b, 8) for a, b in zip(sbs, sbt)], 8),
            (0x08, 0x10): lambda: pack([sat(a + b, 32) for a, b in zip(sws, swt)], 32),
            (0x08, 0x11): lambda: pack([sat(a - b, 32) for a, b in zip(sws, swt)], 32),
            (0x08, 0x12): lambda: pack([wt[0], ws[0], wt[1], ws[1]], 32),
            (0x08, 0x13): lambda: pack([wt[0], wt[2], ws[0], ws[2]], 32),
            (0x08, 0x14): lambda: pack([sat(a + b, 16) for a, b in zip(shs, sht)], 16),
            (0x08, 0x15): lambda: pack([sat(a - b, 16) for a, b in zip(shs, sht)], 16),
            (0x08, 0x16): lambda: pack([x for i in range(4) for x in (ht[i], hs[i])], 16),
            (0x08, 0x17): lambda: pack(ht[0::2] + hs[0::2], 16),
            (0x08, 0x18): lambda: pack([sat(a + b, 8) for a, b in zip(sbs, sbt)], 8),
            (0x08, 0x19): lambda: pack([sat(a - b, 8) for a, b in zip(sbs, sbt)], 8),
            (0x08, 0x1a): lambda: pack([x for i in range(8) for x in (bt[i], bs[i])], 8),
            (0x08, 0x1b): lambda: pack(bt[0::2] + bs[0::2], 8),
            (0x08, 0x1e): lambda: pack([((x & 0x1F) << 3) | (((x >> 5) & 0x1F) << 11)
                                        | (((x >> 10) & 0x1F) << 19) | (((x >> 15) & 1) << 31)
                                        for x in wt], 32),
            (0x08, 0x1f): lambda: pack([((x >> 3) & 0x1F) | (((x >> 11) & 0x1F) << 5)
                                        | (((x >> 19) & 0x1F) << 10) | (((x >> 31) & 1) << 15)
                                        for x in wt], 32),
            (0x28, 0x01): lambda: pack([min(abs(x), 0x7FFFFFFF) for x in swt], 32),
            (0x28, 0x02): lambda: pack([ones(a == b, 32) for a, b in zip(ws, wt)], 32),
            (0x28, 0x03): lambda: pack([min(a, b) for a, b in zip(sws, swt)], 32),
            (0x28, 0x04): lambda: pack([a - b for a, b in zip(hs[:4], ht[:4])]
                                       + [a + b for a, b in zip(hs[4:], ht[4:])], 16),
            (0x28, 0x05): lambda: pack([min(abs(x), 0x7FFF) for x in sht], 16),
            (0x28, 0x06): lambda: pack([ones(a == b, 16) for a, b in zip(hs, ht)], 16),
            (0x28, 0x07): lambda: pack([min(a, b) for a, b in zip(shs, sht)], 16),
            (0x28, 0x0a): lambda: pack([ones(a == b, 8) for a, b in zip(bs, bt)], 8),
            (0x28, 0x10): lambda: pack([sat(a + b, 32, False) for a, b in zip(ws, wt)], 32),
            (0x28, 0x11): lambda: pack([sat(a - b, 32, False) for a, b in zip(ws, wt)], 32),
            (0x28, 0x12): lambda: pack([wt[2], ws[2], wt[3], ws[3]], 32),
            (0x28, 0x14): lambda: pack([sat(a + b, 16, False) for a, b in zip(hs, ht)], 16),
            (0x28, 0x15): lambda: pack([sat(a - b, 16, False) for a, b in zip(hs, ht)], 16),
            (0x28, 0x16): lambda: pack([x for i in range(4, 8) for x in (ht[i], hs[i])], 16),
            (0x28, 0x18): lambda: pack([sat(a + b, 8, False) for a, b in zip(bs, bt)], 8),
            (0x28, 0x19): lambda: pack([sat(a - b, 8, False) for a, b in zip(bs, bt)], 8),
            (0x28, 0x1a): lambda: pack([x for i in range(8, 16) for x in (bt[i], bs[i])], 8),
            (0x28, 0x1b): lambda: ((S << 128 | T) >> (self.sa)) & M128,
            (0x09, 0x02): lambda: pack([sext(wt[0] << (ws[0] & 31), 32),
                                        sext(wt[2] << (ws[2] & 31), 32)], 64),
            (0x09, 0x03): lambda: pack([sext(wt[0] >> (ws[0] & 31), 32),
                                        sext(wt[2] >> (ws[2] & 31), 32)], 64),
            (0x29, 0x03): lambda: pack([swt[0] >> (ws[0] & 31),
                                        swt[2] >> (ws[2] & 31)], 64),
            (0x09, 0x08): lambda: self._hi,
            (0x09, 0x09): lambda: self._lo,
            (0x09, 0x0a): lambda: pack([x for i in range(4) for x in (ht[i], hs[4 + i])], 16),
            (0x09, 0x0e): lambda: (S & M64) << 64 | (T & M64),
            (0x09, 0x12): lambda: S & T,
            (0x09, 0x13): lambda: S ^ T,
            (0x09, 0x1a): lambda: pack([ht[2], ht[1], ht[0], ht[3], ht[6], ht[5], ht[4], ht[7]], 16),
            (0x09, 0x1b): lambda: pack(ht[3::-1] + ht[7:3:-1], 16),
            (0x09, 0x1e): lambda: pack([wt[2], wt[1], wt[0], wt[3]], 32),
            (0x09, 0x1f): lambda: pack([wt[1], wt[2], wt[0], wt[3]], 32),
            (0x29, 0x0a): lambda: pack([x for i in range(4) for x in (ht[2 * i], hs[2 * i])], 16),
            (0x29, 0x0e): lambda: (T >> 64) << 64 | (S >> 64),
            (0x29, 0x12): lambda: S | T,
            (0x29, 0x13): lambda: ~(S | T) & M128,
            (0x29, 0x1a): lambda: pack([ht[0], ht[2], ht[1], ht[3], ht[4], ht[6], ht[5], ht[7]], 16),
            (0x29, 0x1b): lambda: pack([ht[0]] * 4 + [ht[4]] * 4, 16),
            (0x29, 0x1e): lambda: pack([wt[0], wt[2], wt[1], wt[3]], 32),
        }
        f = ops.get(key)
        if f is not None:
            return f() & M128
        # HI/LO users
        if key in ((0x09, 0x1c), (0x09, 0x10), (0x09, 0x14)):   # pmulth/pmaddh/pmsubh
            p = [a * b for a, b in zip(shs, sht)]
            lo, hi = W(self._lo), W(self._hi)
            slot = [(lo, 0), (lo, 1), (hi, 0), (hi, 1), (lo, 2), (lo, 3), (hi, 2), (hi, 3)]
            for i, (arr, k) in enumerate(slot):
                if key == (0x09, 0x1c):
                    arr[k] = p[i] & M32
                elif key == (0x09, 0x10):
                    arr[k] = (arr[k] + p[i]) & M32
                else:
                    arr[k] = (arr[k] - p[i]) & M32
            self._lo, self._hi = pack(lo, 32), pack(hi, 32)
            return pack([lo[0], hi[0], lo[2], hi[2]], 32)
        if key in ((0x09, 0x11), (0x09, 0x15)):                 # phmadh/phmsbh
            lo, hi = W(self._lo), W(self._hi)
            for k in range(4):
                hp = shs[2 * k + 1] * sht[2 * k + 1]
                lp = shs[2 * k] * sht[2 * k]
                v = hp + lp if key == (0x09, 0x11) else hp - lp
                arr = hi if k & 1 else lo
                wi = (k >> 1) * 2
                arr[wi] = v & M32
                arr[wi + 1] = (hp if key == (0x09, 0x11) else ~hp) & M32
            self._lo, self._hi = pack(lo, 32), pack(hi, 32)
            return pack([lo[0], hi[0], lo[2], hi[2]], 32)
        if key in ((0x09, 0x0c), (0x09, 0x00), (0x09, 0x04), (0x29, 0x0c),
                   (0x29, 0x00)):                               # pmult/madd/msub(u)w
            uns = key[0] == 0x29
            res = []
            for n in range(2):
                acc = (W(self._hi)[2 * n] << 32) | W(self._lo)[2 * n]
                p = ws[2 * n] * wt[2 * n] if uns else sws[2 * n] * swt[2 * n]
                v = p if key[1] == 0x0c else acc + p if key[1] == 0x00 else acc - p
                v &= M64
                self._set_lo_hi(n, s32(v) & M64, s32(v >> 32) & M64)
                res.append(v)
            return pack(res, 64)
        if key in ((0x09, 0x0d), (0x29, 0x0d)):                 # pdivw / pdivuw
            for n in range(2):
                if key[0] == 0x09:
                    q, r = ee_sdiv(sws[2 * n], swt[2 * n])
                else:
                    q, r = ee_udiv(ws[2 * n], wt[2 * n])
                self._set_lo_hi(n, s32(q) & M64, s32(r) & M64)
            return None
        if key == (0x09, 0x1d):                                 # pdivbw
            b = sht[0]
            lo, hi = [], []
            for a in sws:
                q, r = ee_sdiv(a, b)
                lo.append(q)
                hi.append(sext(r, 16))
            self._lo, self._hi = pack(lo, 32), pack(hi, 32)
            return None
        if key == (0x29, 0x08):
            self._hi = S
            return None
        if key == (0x29, 0x09):
            self._lo = S
            return None
        raise MipsError("mmi fn=0x%02x sa=0x%02x at 0x%08x" % (fn, sa, pc))


def write_elf(path, base, image, entry):
    """A minimal ELF32 LE MIPS: one PT_LOAD and one PROGBITS section."""
    ehsz, phsz, shsz = 52, 32, 40
    off = 0x100
    shoff = off + len(image)
    shoff = (shoff + 3) & ~3
    hdr = bytearray(b"\x7fELF\x01\x01\x01" + b"\0" * 9)
    hdr += struct.pack("<HHIIIIIHHHHHH", 2, 8, 1, entry, ehsz, shoff, 0,
                       ehsz, phsz, 1, shsz, 2, 0)
    ph = struct.pack("<8I", 1, off, base, base, len(image), len(image), 7,
                     0x10)
    data = bytearray(hdr + ph)
    data += b"\0" * (off - len(data))
    data += image
    data += b"\0" * (shoff - len(data))
    data += b"\0" * shsz
    data += struct.pack("<10I", 0, 1, 7, base, off, len(image), 0, 0, 16, 0)
    with open(path, "wb") as f:
        f.write(bytes(data))
