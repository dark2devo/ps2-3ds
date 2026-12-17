"""Which guest registers are still needed, over the whole program: for
regcache32.py, which stored every register it had changed to ctx->r at each
join, call and return, though most are never read again (the compiler cannot
drop the stores: ctx is visible outside). PS2RECOMP_NO_LIVE turns it off.

Per register two facts: L, the low word is read before the register is
written again, and H, the upper half of the 64-bit value is (a store whose
H is dead is a 32-bit one). Backward data flow over each function's parsed C
(regcache32.P), and between functions:

  LO(g)  needed when g returns: what any caller of g reads after the call
  LI(g)  needed when g starts: the flow of g from LO(g) at its returns

A direct call to g needs LI(g) (LO(g) holds what is needed after the call,
so what g leaves alone is in LI(g) too). Both start empty and only grow,
until nothing changes. What is assumed, and not computed:

  - every function's LO has v0 (its low word), and the registers a callee keeps (s0..s7,
    gp, sp, fp): the runtime calls functions too;
  - a call through a pointer goes to a function whose address was found in
    the program ("taken"): it reads the argument registers' low words (a wide
    call, signext.py: whole, where one of those needs it), t9, gp, sp, and
    leaves nothing but v0 and the kept ones to read (nothing in the game
    reads v1 after one before writing it); what is read after such calls is
    in the LO of each of them;
  - a function the runtime replaces (--hle) reads the argument registers' low
    words, and what its recompiled original does; a syscall reads them too,
    and v1 (ee_break and ee_bad_insn stop the program);
  - functions the parser does not take read everything, and need everything
    after the calls in them.

An argument register a callee needs (assumed above, or read: a function with
a variable argument list reads all eight) is often one the caller never set
for that call. Such a need (bits 128 up) ends, going back, at the call
before: no compiled code expects an argument register to survive a call.
One the code itself reads after a call is followed into it, as any other
register (hand-written library code passes values so).
PS2RECOMP_LIVE_POISON=1 writes garbage where a store is dropped, to test
all this: such a build must run as the normal one.

Registers kept in a function's locals (framesave.py, "homed") are followed
as registers of their own (bits 64 up); one read before it is written is
the caller's.

An upper half is not read where signext.py knows the value for a
sign-extended word (Op.dh: the bits that go then).
"""
import re

import signext

CALLF = re.compile(r"\bf_([0-9a-f]{8})\(ctx\)")
REG = re.compile(r"(\((?:uint32_t|uint16_t|uint8_t|int32_t|int16_t|int8_t)\))?"
                 r"(&)?R\((\d+)\)(?:\.(\w+)\[(\d)\])?(\s*=(?!=))?")
BITWISE = re.compile(r"(?:[\s()&|^~]|\(uint64_t\)|0x[0-9a-f]+ull|\d+ull|"
                     r"R\(\d+\)\.d\[0\])+")
ALL = (1 << 64) - 1


def lh(n):
    return 3 << (2 * n)


def mask(*ns):
    r = 0
    for n in ns:
        r |= lh(n)
    return r


KEPT = mask(*(list(range(16, 24)) + [28, 29, 30]))
ASSUMED = 128                   # where the assumed needs' bits start
ARGREGS = mask(*(list(range(4, 12)) + [25]))
ARGS = ARGREGS << ASSUMED | KEPT
VARARGS = 256                   # and those of a variable argument list
BOTH = 1 | 1 << ASSUMED | 1 << VARARGS
H_BITS = int("10" * 64, 2)
LOW_ARGS = (ARGREGS & ~H_BITS) << ASSUMED | KEPT


class _AllB(object):
    """the registers' states for regcache32._sx: all sign-extended"""
    def get(self, n):
        return 0


ALL_B = _AllB()


def sx_of(e, st):
    import regcache32
    return regcache32._sx(e, st)


class Op(object):
    """use, kill: the needs it makes and ends; cond (h, g): needs g where one
    of h is needed after it; dh: the bits of use that go when the register is
    known for a sign-extended word; tuse: use without the upper halves only
    compared. For signext.py: fk, the registers written; fd, they are words
    if those are (None: they are not)."""
    __slots__ = ("use", "kill", "cond", "call", "succ", "live", "dh", "tuse",
                 "fk", "fd", "txt", "sx", "gar", "after", "run", "known",
                 "wide", "wret")

    def __init__(self, use=0, kill=0, cond=None, call=None, succ=(), dh=0,
                 cmp=False, fk=0, fd=None):
        self.use, self.kill, self.cond = use, kill, cond
        self.call, self.succ = call, list(succ)
        self.live = 0
        self.txt = None
        self.dh = dh
        self.tuse = use & ~dh if cmp else use
        self.fk, self.fd = fk, fd
        self.run = 0
        self.known = -1
        self.wide = self.wret = False


class Flow(object):
    """one function's statements as operations with successors"""

    def __init__(self, nodes, homed):
        self.homed = homed
        self.ops = []
        self.labels = {}
        self.at = {}            # id(node) -> (its op, the op after it)
        self.calls = set()
        self.saves = {}         # argument register -> its sd to the stack
        end = self.new(Op(use=ALL | ALL << 64))     # not reached
        self.entry = self.seq(nodes, end)
        # a variable argument list: every argument register from some on goes
        # to the stack (sd) whatever it holds. Not a use of 64 bits, and the
        # upper halves are needed (va) only of those the function that makes
        # the call has set: bits VARARGS up, which end at its start too
        self.va = 0
        if 11 in self.saves and 10 in self.saves:
            for op in self.saves.values():
                op.tuse &= ~op.dh
                op.use &= ~op.dh
                self.va |= op.dh

    def new(self, op):
        self.ops.append(op)
        return op

    def bits(self, n):
        return lh(n + 32 if n in self.homed else n)

    def uses(self, s):
        """(registers s reads, those read in full only if H of the one it
        writes is needed)"""
        use = 0
        for m in REG.finditer(s):
            n = int(m.group(3))
            if n == 0:
                continue
            b = self.bits(n)
            f, i = m.group(4), m.group(5)
            if m.group(2) is None and m.group(6) is None and i == "0" and \
                    (f in ("w", "sw") or (m.group(1) and f in ("d", "sd"))):
                b &= ~H_BITS
            use |= b
        return use

    def bit(self, n):
        """signext.py's bit of register n"""
        return 1 << (n + 32 if n in self.homed else n) if n else 0

    def droppable(self, s):
        """the upper halves s reads as 64-bit values (regcache32 makes them
        from the low word where it can)"""
        r = 0
        for m in re.finditer(r"R\((\d+)\)\.s?d\[0\](?!\s*=(?!=))", s):
            r |= self.bits(int(m.group(1)))
        for m in re.finditer(r"&?R\((\d+)\)(?!\.s?d\[0\])(\.s?w\[0\])?", s):
            if not m.group(2):              # also read otherwise
                r &= ~self.bits(int(m.group(1)))
        return r & H_BITS if s else 0

    def simple(self, s, nxt):
        wide = any(m.group(1) is None for m in
                   re.finditer(r"R\(\d+\)(\.s?[dw]\[0\])?", s))
        m = re.fullmatch(r"R\((\d+)\)\.d\[0\] = (.*)", s, re.S)
        if m:
            n, rhs = int(m.group(1)), m.group(2)
            kill = self.bits(n) * BOTH if n else 0
            use = self.uses(rhs)
            fd = None
            if not wide and sx_of(rhs, {}):
                fd = 0
            elif not wide and sx_of(rhs, ALL_B):
                fd = 0
                for k in re.findall(r"R\((\d+)\)", rhs):
                    fd |= self.bit(int(k))
            if BITWISE.fullmatch(rhs):
                return self.new(Op(use & ~H_BITS, kill,
                                   (self.bits(n) & H_BITS,
                                    0 if fd == 0 else use & H_BITS),
                                   succ=[nxt], fk=self.bit(n), fd=fd))
            op = self.new(Op(use, kill, succ=[nxt], dh=self.droppable(rhs),
                             cmp=bool(signext.IS_CMP.match(rhs)),
                             fk=self.bit(n), fd=fd))
            if re.match(r"ee_ld[lr]\(", rhs):   # (one half of an unaligned
                op.tuse &= ~self.bits(n)        # load: the other replaces it)
            return op
        m = re.fullmatch(r"R\((\d+)\) = (R\((\d+)\)|ctx->r\[\d+\])", s)
        if m:
            n, k = int(m.group(1)), m.group(3)
            use = self.uses(m.group(2))
            return self.new(Op(use & ~H_BITS, self.bits(n) * BOTH,
                               (self.bits(n) & H_BITS, use & H_BITS),
                               succ=[nxt], fk=self.bit(n),
                               fd=self.bit(int(k)) if k else None))
        m = re.fullmatch(r"ee_rd128\(ctx, ([^;&]*), &R\((\d+)\)\)", s)
        if m:
            n = int(m.group(2))
            return self.new(Op(self.uses(m.group(1)), self.bits(n) * BOTH,
                               succ=[nxt], fk=self.bit(n)))
        m = re.fullmatch(r"ee_wr128\(ctx, ([^;&]*), &R\((\d+)\)\)", s)
        if m:
            n = int(m.group(2))
            op = self.new(Op(self.uses(s), succ=[nxt], dh=self.bits(n) &
                             H_BITS & ~self.uses(m.group(1))))
            if m.group(1).startswith("R(29).") and (16 <= n < 24 or n > 29):
                op.tuse &= ~H_BITS          # (saved whole: not a use)
            return op
        call = None
        use = self.uses(s)
        fk = 0
        for m in re.finditer(r"(&?)R\((\d+)\)(\.\w+\[\d\])?(\s*=(?!=))?", s):
            if m.group(1) or m.group(4):
                fk |= self.bit(int(m.group(2)))
        m = CALLF.search(s)
        if m:
            call = int(m.group(1), 16)
            self.calls.add(call)
        elif "ee_call_indirect(" in s:
            call = "ind"
        elif "ee_syscall(" in s:
            use |= LOW_ARGS | 1 << 2 * 3
            call = "sys"
        elif re.search(r"\bee_(break|cop0_op|bad_insn)\(", s):
            call = "sys"
        op = self.new(Op(use, 0, None, call, [nxt], dh=self.droppable(s),
                         cmp=bool(signext.IS_CMP.match(s)), fk=fk))
        m = re.fullmatch(r"ee_wr64\(ctx, R\(29\)\.w\[0\][^,]*, "
                         r"R\(([4-9]|1[01])\)\.d\[0\]\)", s)
        if m:
            self.saves[int(m.group(1))] = op
        if call == "sys" or re.fullmatch(
                r"ee_wr(64|128)\(ctx, R\(29\)\.w\[0\][^,]*, "
                r"&?R\((1[6-9]|2[0-3]|3[01])\)(\.d\[0\])?\)", s):
            op.tuse &= ~H_BITS      # (s0.. kept, or saved whole)
        return op

    def seq(self, nodes, nxt):
        for nd in reversed(nodes):
            nxt = self.node(nd, nxt)
        return nxt

    def label(self, lab):
        if lab not in self.labels:
            self.labels[lab] = self.new(Op())
        return self.labels[lab]

    def node(self, nd, nxt):
        k = nd[0]
        if k == "comment":
            return nxt
        if k == "label":
            op = self.label(nd[1])
            op.succ = [nxt]
        elif k == "goto":
            op = self.new(Op(succ=[self.label(nd[1])]))
        elif k == "return":
            op = self.new(Op(call="ret"))
        elif k == "block":
            op = self.seq(nd[1], nxt)
        elif k == "simple":
            op = self.simple(nd[1], nxt)
            op.txt = nd[1]
        elif k == "if":
            op = self.new(Op(self.uses(nd[1]), succ=[self.node(nd[2], nxt),
                                                     nxt],
                             dh=self.droppable(nd[1]), cmp=True))
        else:                   # switch: every case leaves
            op = self.new(Op(self.uses(nd[1])))
            op.succ = [self.seq(b, nxt) for _, b in nd[2]]
            if not any(lab == "default" for lab, _ in nd[2]):
                op.succ.append(nxt)
        self.at[id(nd)] = (op, nxt)
        return op

    @staticmethod
    def before_op(op):
        return op.live | op.live >> ASSUMED | op.live >> VARARGS

    def before(self, nd):
        v = self.at[id(nd)][0].live
        return v | v >> ASSUMED | v >> VARARGS

    def after(self, nd):
        v = self.at[id(nd)][1].live
        return v | v >> ASSUMED | v >> VARARGS


class Program(object):
    """flows: address -> Flow (None: not parsed); calls_of: address -> the
    direct callees of those; hle: the replaced addresses; rt: the functions
    the runtime names; taken: those whose address is in the program; typed:
    count only the 64-bit uses signext.py asks for; words: the hle whose
    native code reads words only, whatever the original does"""

    def __init__(self, flows, calls_of, hle, rt=(), taken=None, typed=False,
                 sx=None, words=()):
        self.flows, self.hle = flows, set(hle)
        self.typed = typed
        self.words = words      # of hle: read their arguments' low words
        self.sx = sx            # signext.SignExt: what is known for a word
        # needs no upper half from the other side of a call
        self.known = {a: ~(signext.h_bits(sx.start[a]) * BOTH) for a in flows} \
            if sx else {a: -1 for a in flows}
        if sx:
            for fl in flows.values():
                for op in fl.ops if fl else ():
                    if op.call not in (None, "ret", "sys") and op.sx != -1:
                        op.known = ~signext.h_bits(
                            sx.after(op) & signext.GPRS & ~signext.SAVED)
        self.taken = set(flows) if taken is None else set(taken)
        self.ind_li = 0                 # what the taken ones need
        self.callees_of_unparsed = set()
        for fl in flows.values():
            if fl is not None:
                for op in fl.ops:
                    op.live = 0
        self.lo = {a: mask(2) & ~H_BITS | KEPT for a in flows}
        self.li = {a: 0 for a in flows}
        self.ind = 0                    # read after calls through pointers
        for a, cs in calls_of.items():
            if flows[a] is None:
                self.li[a] = ALL    # (real reads)
                for c in cs:
                    self.lo[c] = ALL
                    self.callees_of_unparsed.add(c)
        self.callers = {a: set() for a in flows}
        for a, cs in calls_of.items():
            for c in cs:
                self.callers[c].add(a)
        self.solve()

    def need(self, a):
        """a call to a: what it needs"""
        v = self.li[a]
        if a in self.hle:
            if a in self.words:
                v &= ~(ARGREGS & H_BITS) * BOTH
            v |= LOW_ARGS | self.lo[a] & ~mask(2, 3)
        return v & ~ARGREGS | (v & ARGREGS) << ASSUMED | self.va(a)

    def wide_li(self):
        """what a wide call needs. The fifth argument on: only where set in
        the function that makes the call (the callee may take fewer)"""
        v = self.ind_li >> ASSUMED & H_BITS & mask(8, 9, 10, 11)
        return self.ind_li & ~(v << ASSUMED) | v << VARARGS

    def va(self, a):
        fl = self.flows[a]
        return 0 if self.typed or fl is None else fl.va << VARARGS

    def run(self, a):
        """the flow of a once; the callees whose LO grew"""
        fl, lo = self.flows[a], self.lo[a]
        if a in self.taken and not self.typed:
            # (its v0 a word: a wide call makes the upper half itself)
            lo |= self.ind & ~(2 << 2 * 2) if self.sx and \
                self.sx.out[a] >> 2 & 1 else self.ind
        # native code does not save the kept registers as the original does:
        # what its caller reads goes through the functions it calls
        keeps = lo & ALL & ~mask(2, 3) if a in self.hle else 0
        typed = self.typed
        grew = set()
        changed = True
        while changed:
            changed = False
            # (built backwards: in this order most successors come first)
            for op in fl.ops:
                out = 0
                for s in op.succ:
                    out |= s.live
                c = op.call
                use = op.tuse if typed else op.use
                if c is None or c == "sys":
                    v = use | (out & ~op.kill)
                    if op.cond:
                        if out & op.cond[0]:
                            v |= op.cond[1]
                        if (out >> ASSUMED | out >> VARARGS) & op.cond[0]:
                            # (a register that outlives calls: needed
                            # across them)
                            keep = op.cond[1] & (KEPT | ALL << 64)
                            v |= keep | (op.cond[1] & ~keep) << ASSUMED
                elif c == "ret":
                    v = lo
                elif c == "ind":
                    o = out & (KEPT | mask(2)) & op.known | keeps
                    if o & ~self.ind:
                        self.ind |= o
                        self.ind_grew = True
                    v = use | (out & ALL << 64) | (o & ~mask(2)) | \
                        LOW_ARGS | (self.wide_li() if op.wide or not self.sx
                                    else self.ind_li & ~(H_BITS * BOTH))
                else:
                    o = out & ALL & op.known | keeps
                    if o & ~self.lo[c]:
                        self.lo[c] |= o
                        grew.add(c)
                    v = use | (out & ALL << 64) | self.need(c)
                if v & ~op.live:
                    op.live |= v
                    changed = True
        return grew

    def solve(self):
        todo = [a for a in self.flows if self.flows[a] is not None]
        queued = set(todo)
        self.rounds = 0
        self.ind_grew = False
        while todo:
            a = todo.pop()
            queued.discard(a)
            self.rounds += 1
            again = self.run(a)
            e = self.flows[a].entry.live
            li = (e & (ALL | ALL << ASSUMED)) | (e >> 64 & ALL)
            li &= self.known[a]
            if li != self.li[a]:
                self.li[a] = li
                again |= self.callers[a]
                if a in self.taken:
                    v = li & ARGREGS | li >> ASSUMED & ARGREGS
                    v = v << ASSUMED | self.va(a)
                    if v & ~self.ind_li:
                        self.ind_li |= v
                        self.ind_grew = True
            again.discard(None)
            if a in again and not self.flows[a]:
                again.discard(a)
            if self.ind_grew:
                self.ind_grew = False
                again |= set(self.flows)
            for x in again:
                if self.hle and x in self.hle:
                    again = again | self.callers[x]
            for x in again:
                if x not in queued and self.flows[x] is not None:
                    queued.add(x)
                    todo.append(x)
