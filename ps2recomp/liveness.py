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

  - every function's LO has v0, and the registers a callee keeps (s0..s7,
    gp, sp, fp): the runtime calls functions too;
  - a call through a pointer reads the argument registers (a0..a3, t0..t3),
    t9, gp, sp, and leaves nothing but v0, v1 and the kept ones to read; any
    function may be its target, so what is read after such calls is in
    every LO;
  - a function the runtime replaces (--hle) reads the same, and what its
    recompiled original does; a syscall reads the same and v1 (ee_break and
    ee_bad_insn stop the program);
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
"""
import re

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
BOTH = 1 | 1 << ASSUMED
H_BITS = int("10" * 64, 2)


class Op(object):
    __slots__ = ("use", "kill", "cond", "call", "succ", "live")

    def __init__(self, use=0, kill=0, cond=None, call=None, succ=()):
        self.use, self.kill, self.cond = use, kill, cond
        self.call, self.succ = call, list(succ)
        self.live = 0


class Flow(object):
    """one function's statements as operations with successors"""

    def __init__(self, nodes, homed):
        self.homed = homed
        self.ops = []
        self.labels = {}
        self.at = {}            # id(node) -> (its op, the op after it)
        self.calls = set()
        end = self.new(Op(use=ALL | ALL << 64))     # not reached
        self.entry = self.seq(nodes, end)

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

    def simple(self, s, nxt):
        m = re.fullmatch(r"R\((\d+)\)\.d\[0\] = (.*)", s, re.S)
        if m:
            n, rhs = int(m.group(1)), m.group(2)
            kill = self.bits(n) * BOTH if n else 0
            use = self.uses(rhs)
            if BITWISE.fullmatch(rhs):
                return self.new(Op(use & ~H_BITS, kill,
                                   (self.bits(n) & H_BITS, use & H_BITS),
                                   succ=[nxt]))
            return self.new(Op(use, kill, succ=[nxt]))
        m = re.fullmatch(r"R\((\d+)\) = (R\(\d+\)|ctx->r\[\d+\])", s)
        if m:
            return self.new(Op(self.uses(m.group(2)), self.bits(int(m.group(1))) * BOTH,
                               succ=[nxt]))
        m = re.fullmatch(r"ee_rd128\(ctx, ([^;&]*), &R\((\d+)\)\)", s)
        if m:
            return self.new(Op(self.uses(m.group(1)), self.bits(int(m.group(2))) * BOTH,
                               succ=[nxt]))
        call = None
        use = self.uses(s)
        m = CALLF.search(s)
        if m:
            call = int(m.group(1), 16)
            self.calls.add(call)
        elif "ee_call_indirect(" in s:
            call = "ind"
        elif "ee_syscall(" in s:
            use |= ARGS | lh(3)
        return self.new(Op(use, 0, None, call, [nxt]))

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
        elif k == "if":
            op = self.new(Op(self.uses(nd[1]), succ=[self.node(nd[2], nxt),
                                                     nxt]))
        else:                   # switch: every case leaves
            op = self.new(Op(self.uses(nd[1])))
            op.succ = [self.seq(b, nxt) for _, b in nd[2]]
            if not any(lab == "default" for lab, _ in nd[2]):
                op.succ.append(nxt)
        self.at[id(nd)] = (op, nxt)
        return op

    def before(self, nd):
        v = self.at[id(nd)][0].live
        return v | v >> ASSUMED

    def after(self, nd):
        v = self.at[id(nd)][1].live
        return v | v >> ASSUMED


class Program(object):
    """flows: address -> Flow (None: not parsed); calls_of: address -> the
    direct callees of those; hle: the replaced addresses; rt: the functions
    the runtime names"""

    def __init__(self, flows, calls_of, hle, rt=()):
        self.flows, self.hle = flows, set(hle)
        self.lo = {a: mask(2) | KEPT for a in flows}
        self.li = {a: 0 for a in flows}
        self.ind = 0                    # read after calls through pointers
        for a in rt:
            if a in self.lo:
                self.lo[a] |= mask(3)
        for a, cs in calls_of.items():
            if flows[a] is None:
                self.li[a] = ALL    # (real reads)
                for c in cs:
                    self.lo[c] = ALL
        self.callers = {a: set() for a in flows}
        for a, cs in calls_of.items():
            for c in cs:
                self.callers[c].add(a)
        self.solve()

    def need(self, a):
        """a call to a: what it needs"""
        v = self.li[a]
        if a in self.hle:
            v |= ARGS | self.lo[a]
        return v & ~ARGREGS | (v & ARGREGS) << ASSUMED

    def run(self, a):
        """the flow of a once; the callees whose LO grew"""
        fl, lo = self.flows[a], self.lo[a] | self.ind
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
                if c is None:
                    v = op.use | (out & ~op.kill)
                    if op.cond:
                        if out & op.cond[0]:
                            v |= op.cond[1]
                        if out >> ASSUMED & op.cond[0]:
                            # (a register that outlives calls: needed
                            # across them)
                            keep = op.cond[1] & (KEPT | ALL << 64)
                            v |= keep | (op.cond[1] & ~keep) << ASSUMED
                elif c == "ret":
                    v = lo
                elif c == "ind":
                    o = out & (KEPT | mask(2, 3))
                    if o & ~self.ind:
                        self.ind |= o
                        self.ind_grew = True
                    v = op.use | (out & ALL << 64) | (o & ~mask(2)) | ARGS
                else:
                    o = out & ALL
                    if o & ~self.lo[c]:
                        self.lo[c] |= o
                        grew.add(c)
                    v = op.use | (out & ALL << 64) | self.need(c)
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
            if li != self.li[a]:
                self.li[a] = li
                again |= self.callers[a]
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
