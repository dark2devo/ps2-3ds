"""Function discovery for a symbol-less EE executable.

Sources of function entries, in decreasing order of confidence:

  entry     the ELF entry point
  extra     addresses given on the command line / in an entries file
  call      targets of jal (and bal/bgezal) seen in traced code
  tail      targets of j that land on a known entry (found as a side effect)
  dataptr   words anywhere outside traced code that point into .text at an
            address that passes `plausible_start`
  codeptr   lui/addiu (or lui/ori) pairs in traced code that build such an
            address (callbacks, thread entry points)
  gap       untraced stretches of .text that decode cleanly from a
            plausible start (stack-frame prologue, or right after the end of
            a previous function)

A function's body is everything reachable from its entry by branches, `j`
to non-entries and resolved jump tables, stopping at `jr ra`, at a tail call
and at other entries (falling into the next function is a tail call). Bodies
may overlap -- shared tails are simply duplicated in the C.
"""
import bisect

from decoder import (decode, branch_target, jump_target, simm16,
                     is_unconditional_branch, K_NORMAL, K_BRANCH, K_LIKELY,
                     K_J, K_JAL, K_JR, K_JALR, K_BAL, K_BAL_LIKELY, K_ERET,
                     K_INVALID)

JR_RA = 0x03E00008
CONF_ORDER = ("entry", "extra", "call", "tail", "dataptr", "codeptr", "gap")


class Func(object):
    __slots__ = ("addr", "conf", "body", "jumptables", "calls", "tails",
                 "indirect_jumps", "invalid", "codeptrs", "delay_ctis",
                 "out_of_range")

    def __init__(self, addr, conf):
        self.addr = addr
        self.conf = conf
        self.body = ()
        self.jumptables = {}
        self.calls = set()
        self.tails = set()
        self.indirect_jumps = []
        self.invalid = []
        self.codeptrs = set()
        self.delay_ctis = []
        self.out_of_range = []


class Analysis(object):
    def __init__(self, prog, text_lo=None, text_hi=None, log=None):
        self.prog = prog
        self.text_lo = text_lo if text_lo is not None else prog.base
        self.text_hi = text_hi if text_hi is not None else prog.end
        self.user_text_hi = text_hi is not None
        # code outside .text proper (static constructors placed among the
        # data): [(lo, hi)], traced like text but never grown into
        self.extra_text = []
        self.funcs = {}             # addr -> Func
        self.jt_targets = set()     # case labels, never function entries
        self.rejected = {}          # addr -> reason, for the report
        self.log = log or (lambda *a: None)
        self._sorted = []
        self._sorted_n = -1

    # ---- helpers ---------------------------------------------------------

    def in_text(self, a):
        if a & 3:
            return False
        if self.text_lo <= a < self.text_hi:
            return True
        for lo, hi in self.extra_text:
            if lo <= a < hi:
                return True
        return False

    def in_extra(self, a):
        return any(lo <= a < hi for lo, hi in self.extra_text)

    def text_top(self):
        """The highest traced address of .text proper."""
        return max(a for f in self.funcs.values() for a in f.body
                   if not self.in_extra(a))

    def w(self, a):
        return self.prog.word(a)

    def add(self, addr, conf):
        f = self.funcs.get(addr)
        if f is None:
            self.funcs[addr] = Func(addr, conf)
            return True
        if CONF_ORDER.index(conf) < CONF_ORDER.index(f.conf):
            f.conf = conf
        return False

    # ---- body tracing ----------------------------------------------------

    def trace(self, f):
        prog_w = self.prog.word
        start = f.addr
        entries = self.funcs
        body = set()
        work = [start]
        f.jumptables = {}
        f.calls = set()
        f.tails = set()
        f.indirect_jumps = []
        f.invalid = []
        f.delay_ctis = []
        f.out_of_range = []
        in_text = self.in_text
        while work:
            pc = work.pop()
            while True:
                if pc in body:
                    break
                if not in_text(pc):
                    f.out_of_range.append(pc)
                    break
                if pc != start and pc in entries:
                    f.tails.add(pc)
                    break
                body.add(pc)
                w = prog_w(pc)
                name, kind = decode(w)
                if kind == K_NORMAL:
                    pc += 4
                    continue
                if kind == K_INVALID:
                    f.invalid.append(pc)
                    break
                if kind == K_ERET:
                    break
                ds = pc + 4
                if in_text(ds):
                    body.add(ds)
                    dk = decode(prog_w(ds))[1]
                    if dk == K_INVALID:
                        f.invalid.append(ds)
                    elif dk != K_NORMAL:
                        f.delay_ctis.append(pc)
                if kind in (K_BRANCH, K_LIKELY):
                    t = branch_target(w, pc)
                    if t != start and t in entries:
                        f.tails.add(t)
                    else:
                        work.append(t)
                    if is_unconditional_branch(name, w):
                        break
                    pc += 8
                    continue
                if kind in (K_BAL, K_BAL_LIKELY):
                    f.calls.add(branch_target(w, pc))
                    pc += 8
                    continue
                if kind == K_JAL:
                    f.calls.add(jump_target(w, pc))
                    pc += 8
                    continue
                if kind == K_JALR:
                    pc += 8
                    continue
                if kind == K_J:
                    t = jump_target(w, pc)
                    if t != start and t in entries:
                        f.tails.add(t)
                    else:
                        work.append(t)
                    break
                # K_JR
                rs = (w >> 21) & 31
                if rs != 31:
                    tbl = self.jump_table(pc, rs, start)
                    if tbl:
                        f.jumptables[pc] = tbl
                        for t in tbl[1]:
                            self.jt_targets.add(t)
                            work.append(t)
                    else:
                        f.indirect_jumps.append(pc)
                break
        f.body = tuple(sorted(body))
        return f

    # ---- jump tables -----------------------------------------------------
    #
    # A forward symbolic pass over the straight-line window before `jr rX`:
    #   lui rA,hi / addiu rA,rA,lo          const
    #   sll rI,rX,2                         idx4(rX)
    #   addu rB,rA,rI                       base + idx4
    #   lw rT,lo(rB)                        load(table)
    # An `sltiu rC,rX,N` before the sll (with rX not redefined in between)
    # bounds the index; the bound travels with the scaled value. Without one
    # the table is read until the first word that is not a case of this
    # function.

    def jump_table(self, jr_pc, reg, fstart=None):
        lo = max(self.text_lo, jr_pc - 4 * 24)
        val = {}
        bound = {}
        for a in range(lo, jr_pc, 4):
            w = self.w(a)
            name, kind = decode(w)
            rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
            sa = (w >> 6) & 31
            dst, v = None, None
            if name == "lui":
                dst, v = rt, ("c", (w & 0xFFFF) << 16)
            elif name in ("addiu", "daddiu"):
                dst = rt
                s = val.get(rs)
                if s and s[0] == "c":
                    v = ("c", (s[1] + simm16(w)) & 0xFFFFFFFF)
                elif s and s[0] == "s":
                    v = ("s", (s[1] + simm16(w)) & 0xFFFFFFFF, s[2])
            elif name == "ori":
                dst = rt
                s = val.get(rs)
                if s and s[0] == "c":
                    v = ("c", s[1] | (w & 0xFFFF))
            elif name == "sll" and sa == 2:
                dst, v = rd, ("i", bound.get(rt))
            elif name in ("addu", "daddu"):
                dst = rd
                a1, a2 = val.get(rs), val.get(rt)
                if a2 and a2[0] == "c" and (not a1 or a1[0] == "i"):
                    a1, a2 = a2, a1
                    rs, rt = rt, rs
                if a1 and a1[0] == "c":
                    if a2 and a2[0] == "i":
                        v = ("s", a1[1], a2[1])
                    elif not a2:
                        # an index scaled somewhere we did not follow
                        v = ("s", a1[1], None)
            elif name == "lw":
                dst = rt
                s = val.get(rs)
                if s and s[0] == "s":
                    v = ("l", (s[1] + simm16(w)) & 0xFFFFFFFF, s[2])
            elif name == "sltiu":
                dst = rt
            elif kind != K_NORMAL:
                continue
            else:
                # any other instruction that writes a GPR kills what we knew
                dst = _gpr_dest(name, w)
            if dst is not None and dst != 0:
                if name != "sltiu" or dst != rs:
                    bound.pop(dst, None)
                if name == "sltiu":
                    bound[rs] = w & 0xFFFF
                val[dst] = v
                if v is None:
                    val.pop(dst, None)
        s = val.get(reg)
        if not s or s[0] != "l":
            return None
        base, n = s[1], s[2]
        lim = None
        if fstart is not None:
            lim = (min(fstart, jr_pc), self.next_entry(jr_pc))
        return self._read_table(base, n, jr_pc, lim)

    def next_entry(self, a):
        """The first known entry above `a` (or the end of text)."""
        if self._sorted_n != len(self.funcs):
            self._sorted = sorted(self.funcs)
            self._sorted_n = len(self.funcs)
        i = bisect.bisect_right(self._sorted, a)
        return self._sorted[i] if i < len(self._sorted) else self.text_hi

    def _read_table(self, base, n, jr_pc, lim=None):
        """(base, targets, bounded) for a table of `n` code addresses, or of
        as many as run before the first word that is not one."""
        targets = []
        for i in range(n if n is not None else 1024):
            a = base + 4 * i
            if not self.prog.contains(a):
                break
            t = self.w(a)
            bad = not self.in_text(t) or abs(t - jr_pc) > 0x40000
            if not bad and n is None and lim is not None:
                # an unbounded table stops at the first case outside this
                # function's stretch of text: the next table is someone
                # else's
                bad = not lim[0] <= t < lim[1]
            if bad:
                if n is not None:
                    # a bounded table must be all code: the bound was not
                    # this index's after all, read it unbounded
                    return self._read_table(base, None, jr_pc, lim)
                break
            targets.append(t)
        if not targets:
            return None
        return (base, targets, n is not None)

    # ---- entry plausibility ---------------------------------------------

    def prologue(self, a):
        w = self.w(a)
        return (w >> 16) == 0x27BD and w & 0x8000

    def after_function_end(self, a):
        """True if `a` follows (past nop padding) the delay slot of a jr ra,
        a j or an unconditional branch: where a new function would start."""
        p = a - 4
        n = 0
        while p >= self.text_lo and self.w(p) == 0 and n < 16:
            p -= 4
            n += 1
        if p < self.text_lo:
            return True
        # p is the last nonzero word: either the delay slot of the CTI at p-4,
        # or itself a jr ra whose delay slot was a nop (consumed above)
        for c in (p, p - 4):
            if c < self.text_lo:
                continue
            w = self.w(c)
            if c == p and n == 0:
                continue        # no padding: p is a delay slot, not the CTI
            name, kind = decode(w)
            if w == JR_RA or kind == K_J or kind == K_ERET or (
                    kind == K_JR) or (
                    kind in (K_BRANCH, K_LIKELY) and
                    is_unconditional_branch(name, w)):
                return True
        return False

    def decodes_cleanly(self, a, n=64):
        """The straight-line run from `a` to its first CTI (and delay slot)
        is all valid instructions."""
        for i in range(n):
            p = a + 4 * i
            if not self.in_text(p):
                return False
            name, kind = decode(self.w(p))
            if kind == K_INVALID:
                return False
            if kind != K_NORMAL:
                if kind == K_ERET:
                    return True
                return self.in_text(p + 4) and \
                    decode(self.w(p + 4))[1] != K_INVALID
        return True

    def plausible_start(self, a):
        if not self.in_text(a):
            return "outside text"
        if a in self.funcs:
            return None
        if a in self.jt_targets:
            return "jump-table case label"
        if self.w(a) == 0 and not self.prologue(a + 4):
            return "starts with nop"
        if not self.decodes_cleanly(a):
            return "does not decode"
        if self.prologue(a) or self.after_function_end(a):
            return None
        return "no prologue, not after a function end"

    # ---- the passes -------------------------------------------------------

    def trace_all(self, todo):
        new_calls = set()
        grew = False
        while todo:
            nxt = set()
            for a in sorted(todo):
                f = self.trace(self.funcs[a])
                for c in f.calls:
                    if not self.in_text(c) and not self.user_text_hi and \
                            not c & 3 and self.text_hi <= c < min(
                                self.prog.end, self.text_hi + 0x10000):
                        # a call just past the end of what we took for text:
                        # text goes on (the ELF has no section bounds)
                        self.text_hi = min(self.prog.end, c + 0x10000)
                        grew = True
                    if self.in_text(c) and self.add(c, "call"):
                        nxt.add(c)
                        self.rejected.pop(c, None)
                    elif not self.in_text(c):
                        self.rejected[c] = "call target outside text"
            new_calls |= nxt
            todo = nxt
        if grew:
            top = self.text_top()
            self.text_hi = (top + 4 + 15) & ~15
            self.log("text grows to 0x%08x" % self.text_hi)
        return new_calls

    def covered(self):
        cov = set()
        for f in self.funcs.values():
            cov.update(f.body)
        return cov

    def find_codeptrs(self, f):
        out = set()
        body = f.body
        bodyset = set(body)
        for a in body:
            w = self.w(a)
            if w >> 26 != 0x0F:
                continue
            rt = (w >> 16) & 31
            hi = (w & 0xFFFF) << 16
            for k in range(1, 9):
                b = a + 4 * k
                if b not in bodyset:
                    break
                w2 = self.w(b)
                name, kind = decode(w2)
                if name in ("addiu", "ori") and (w2 >> 21) & 31 == rt:
                    v = (hi + simm16(w2)) & 0xFFFFFFFF if name == "addiu" \
                        else hi | (w2 & 0xFFFF)
                    if self.in_text(v):
                        out.add(v)
                if _gpr_dest(name, w2) == rt or kind != K_NORMAL:
                    break
        f.codeptrs = out
        return out

    def addresses(self, f):
        """every address the function could make with a lui and an addiu or
        ori, whatever is between them (more than it does make)"""
        hi, lo = set(), set()
        for a in f.body:
            w = self.w(a)
            if w >> 26 == 0x0F:
                hi.add((w & 0xFFFF) << 16)
            elif w >> 26 == 0x09 and simm16(w):
                lo.add(simm16(w))
            elif w >> 26 == 0x0D:
                lo.add(w & 0xFFFF)
        return set((h + x) & 0xFFFFFFFF for h in hi for x in lo
                   if self.in_text((h + x) & 0xFFFFFFFF))

    def run(self, extra=()):
        prog = self.prog
        self.add(prog.entry, "entry")
        for a in extra:
            self.add(a, "extra")
        self.trace_all(set(self.funcs))
        if not self.user_text_hi:
            top = self.text_top()
            self.text_hi = (top + 4 + 15) & ~15
            self.log("text: 0x%08x..0x%08x (end of traced code)"
                     % (self.text_lo, self.text_hi))
        # Strict rounds take only candidates (data and code pointers, gap
        # starts) with a stack-frame prologue and trace them, so the jump
        # tables inside them are known: their case labels follow
        # unconditional branches and would otherwise pass as function
        # starts. Once a strict round finds nothing, a weak round also takes
        # candidates that merely follow the end of a function; strict rounds
        # resume after any weak success.
        strict = True
        for rnd in range(40):
            changed = set()
            cov = self.covered()
            cands = set()
            for v in self.data_pointers(cov):
                cands.add((v, "dataptr"))
            for f in list(self.funcs.values()):
                for v in self.find_codeptrs(f):
                    cands.add((v, "codeptr"))
            for v, conf in sorted(cands):
                if v in self.funcs:
                    continue
                why = self.plausible_start(v)
                if why is None and not self.prologue(v):
                    if strict:
                        continue
                    if v in cov:
                        why = "inside traced code, no prologue"
                if why is None:
                    self.add(v, conf)
                    self.rejected.pop(v, None)
                    changed.add(v)
                else:
                    self.rejected[v] = conf + ": " + why
            changed |= self.trace_all(changed)
            changed |= self.fill_gaps(strict)
            self.log("round %d (%s): %d new entries, %d functions"
                     % (rnd, "strict" if strict else "weak", len(changed),
                        len(self.funcs)))
            if not changed:
                if not strict:
                    break
                strict = False
            else:
                strict = True
        # final pass: every body traced against the final entry set, so a j
        # or a fall-through onto any entry becomes a tail call
        for f in self.funcs.values():
            self.trace(f)
        return self

    def data_pointers(self, cov):
        """Words outside traced code whose value is a 4-aligned text
        address."""
        base, lo, hi = self.prog.base, self.text_lo, self.text_hi
        out = set()
        for i, v in enumerate(self.prog.words):
            if lo <= v < hi and not v & 3 and base + 4 * i not in cov:
                out.add(v)
        return out

    def fill_gaps(self, strict=False):
        added = set()
        cov = self.covered()
        a = self.text_lo
        while a < self.text_hi:
            if a in cov or self.w(a) == 0:
                a += 4
                continue
            # a gap starts here; find its end
            b = a
            while b < self.text_hi and b not in cov:
                b += 4
            p = a
            while p < b:
                if self.w(p) == 0:
                    p += 4
                    continue
                if self.plausible_start(p) is None and p not in self.funcs \
                        and (not strict or self.prologue(p)):
                    self.add(p, "gap")
                    f = self.trace(self.funcs[p])
                    if f.invalid or f.out_of_range or \
                            any(x in cov for x in f.body):
                        del self.funcs[p]
                        self.rejected[p] = "gap: bad body"
                    else:
                        added.add(p)
                        cov.update(f.body)
                        for c in self.trace_all({p}):
                            added.add(c)
                            cov.update(self.funcs[c].body)
                        p = max(p + 4, max(x for x in f.body if x < b + 4) + 4
                                if any(x < b + 4 for x in f.body) else p + 4)
                        continue
                # skip to just after the next jr ra + delay slot, or to the
                # next prologue, whichever comes first
                q = p + 4
                while q < b and not self.prologue(q) and \
                        self.w(q - 8) != JR_RA:
                    q += 4
                p = q
            a = b
        return added


_WRITES_RT = {"addi", "addiu", "slti", "sltiu", "andi", "ori", "xori", "lui",
              "daddi", "daddiu", "ldl", "ldr", "lq", "lb", "lh", "lwl", "lw",
              "lbu", "lhu", "lwr", "lwu", "ld", "mfc1", "cfc1", "mfc0",
              "qmfc2", "cfc2"}
_NO_GPR = {"sb", "sh", "sw", "sd", "sq", "swl", "swr", "sdl", "sdr", "swc1",
           "sqc2", "lwc1", "lqc2", "cache", "pref", "sync", "mthi", "mtlo",
           "mthi1", "mtlo1", "div", "divu", "div1", "divu1", "mtc1", "ctc1", "mtc0", "qmtc2",
           "ctc2", "syscall", "break", "pmthi", "pmtlo", "pmthl.lw", "mtsa",
           "mtsab", "mtsah", "nop"}


def _gpr_dest(name, w):
    """The GPR an ordinary instruction writes, or None."""
    if name in _WRITES_RT:
        return (w >> 16) & 31
    if name in _NO_GPR or name.startswith("v") or name.endswith(".s") \
            or name.startswith("t") or name.startswith("c."):
        return None
    if name in ("mult", "multu", "madd", "maddu", "mult1", "multu1",
                "madd1", "maddu1"):
        return (w >> 11) & 31
    return (w >> 11) & 31
