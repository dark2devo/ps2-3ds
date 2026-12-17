"""Which registers hold a sign-extended 32-bit word, over the whole program
(for regcache32.py and liveness.py). PS2RECOMP_NO_SX turns it off.

regcache32 knows it inside a function, from how a value is made. What comes
from outside (arguments, results of calls) it had to take for any 64 bits,
though nearly all are ints and pointers: each was read whole, compared
whole, copied whole, and so its upper half had to be made and stored by the
code it came from. Forward data flow, one bit a register, true until shown
false:

  IN(g)   the arguments at g's start: so at every direct call of g
  OUT(g)  v0 and the others at g's returns: so at every one of them

(An argument register not written since the call before holds nothing the
callee expects: such a site says nothing of it. Op.gar: the registers so.)

Calls through pointers cannot be followed. The ABI passes and returns ints
sign-extended, so there a value is taken for a sign-extended word unless its
receiver works on all its 64 bits. "Works": arithmetic, shifts, a 64-bit
store; not a compare or a move, which the compiler writes the same for both
widths. That comes from liveness.py run with only those uses counted (its
"typed" needs), so through moves and direct calls too. The one way to be
wrong is a 64-bit value that goes through a pointer call and is only
compared after it.

So most such calls pass words and return one: upper halves are not stored
for them. They go through ee_call_indirect, whose table has, for the
functions that do read an argument's upper half, an entry that makes it. A
call that may pass 64 bits is "wide" (Op.wide): ee_call_wide calls the
function itself. It and ee_call_wret, for the others whose result is used so
(Op.wret), make v0's upper half when the function returns a word (its OUT).

PS2RECOMP_SX_CHECK=1 makes a build that tests it: every store writes both
halves, and each argument and result taken for a word is tested where it
arrives (ee_sx_bad, in recomp_dispatch.c, prints those that are not), as is
each target of a call through a pointer (it must be one whose address was
found in the program: liveness.py counts on that).
"""
import os
import re

CHECK = os.environ.get("PS2RECOMP_SX_CHECK")
SAVED = sum(1 << n for n in list(range(16, 24)) + [28, 29, 30])
ALWAYS = 1 << 28 | 1 << 29          # gp and sp: addresses in RAM
ARGS = sum(1 << n for n in list(range(4, 12)) + [25])
GPRS = (1 << 32) - 1
HOMED = GPRS << 32


def regs_h(h):
    """the upper-half bits of a liveness set, as a set of registers"""
    h |= h >> 128
    return sum(1 << n for n in range(64) if h >> 2 * n & 2)


def h_bits(sx):
    """the upper-half liveness bits of the registers sx"""
    r = 0
    while sx:
        b = sx & -sx
        r |= 2 << 2 * (b.bit_length() - 1)
        sx ^= b
    return r


class SignExt(object):
    """flows: liveness.Flow of each function (their ops get .sx: what is
    known before the op); typed: liveness.Program of the 64-bit uses;
    taken: the functions whose address is taken; hle: those replaced"""

    def __init__(self, flows, typed, taken, hle):
        self.flows = flows
        callers = {a: set() for a in flows}
        for a, fl in flows.items():
            if fl is not None:
                for c in fl.calls:
                    callers[c].add(a)
        unknown = {a for a in flows if flows[a] is None}
        self.start, self.out = {}, {}
        for a in flows:
            v = ARGS
            if a in taken or a in hle or not callers[a]:
                v &= ~regs_h(typed.li[a])
            self.start[a] = v | ALWAYS
            self.out[a] = 0 if a in unknown else GPRS & ~SAVED
            if a in hle:
                self.out[a] &= 1 << 2 | 1 << 3
        for a in typed.callees_of_unparsed:
            self.start[a] = ALWAYS
        for fl in flows.values():
            if fl is not None:
                for op in fl.ops:
                    op.sx = -1
                    op.gar = 0
                    if op.call == "ind":
                        t = 0
                        for s in op.succ:
                            t |= s.live         # (typed is solved)
                        op.after = (1 << 2 | 1 << 3) & ~regs_h(t)
        self.callers = callers
        self.hle = hle
        todo = [a for a in flows if flows[a] is not None]
        queued = set(todo)
        self.runs = 0
        while todo:
            a = todo.pop()
            queued.discard(a)
            self.runs += 1
            for x in self.run(a):
                if x not in queued and flows[x] is not None:
                    queued.add(x)
                    todo.append(x)

        self.wide = self.wret = 0
        for fl in flows.values():
            for op in fl.ops if fl else ():
                if op.call == "ind" and op.sx != -1:
                    op.wide = bool(ARGS & ~(1 << 25) & ~op.sx & ~op.gar)
                    op.wret = not op.after >> 2 & 1
                    self.wide += op.wide
                    self.wret += op.wret and not op.wide

    def after(self, op):
        """what is known after op, a call or not"""
        v, c = op.sx, op.call
        if c is None:
            if op.fd is not None and v & op.fd == op.fd:
                return v | op.fk
            return v & ~op.fk
        keep = v & (HOMED | SAVED)
        if c == "ind":
            return keep | op.after
        if c == "sys":
            return keep
        return keep | self.out[c]

    def run(self, a):
        fl = self.flows[a]
        again = set()
        work = [fl.entry]
        fl.entry.sx &= self.start[a]
        while work:
            op = work.pop()
            if op.call == "ret":
                o = self.out[a] & op.sx
                if o != self.out[a]:
                    self.out[a] = o
                    again |= self.callers[a]
                continue
            if op.call not in (None, "ind", "sys"):
                s = self.start[op.call] & (op.sx | ALWAYS | op.gar)
                if s != self.start[op.call]:
                    self.start[op.call] = s
                    again.add(op.call)
            v = self.after(op)
            g = op.gar & ~op.fk if op.call is None else ARGS
            for s in op.succ:
                if s.sx & v != s.sx or s.run != self.runs or g & ~s.gar:
                    s.sx &= v
                    s.gar |= g
                    s.run = self.runs
                    work.append(s)
        return again

    def apply(self):
        """the uses of upper halves that the facts make needless"""
        n = 0
        for fl in self.flows.values():
            if fl is None:
                continue
            for op in fl.ops:
                d = op.dh | (op.cond[1] if op.cond else 0)
                if not d:
                    continue
                h = ~h_bits(op.sx & ((1 << 64) - 1) if op.sx != -1 else
                            (1 << 64) - 1)
                n += bin(op.use & op.dh & ~h).count("1")
                op.use &= h | ~op.dh
                if op.cond:
                    op.cond = (op.cond[0], op.cond[1] & h)
        return n


CHECK_C = r"""/* PS2RECOMP_SX_CHECK (signext.py) */
#include <stdio.h>
static int seen(uint32_t pc, int n)
{
    static struct { uint32_t pc; int n; } t[4096];
    uint32_t h = (pc >> 2 ^ (uint32_t)n << 7) & 4095;
    if (t[h].pc == pc && t[h].n == n)
        return 1;
    t[h].pc = pc;
    t[h].n = n;
    return 0;
}
void ee_sx_bad(EECtx *ctx, int n, uint32_t pc)
{
    if (!seen(pc, n))
        fprintf(stderr, "sx check: r%%d at %%08x: %%016llx ra %%08x\n", n, pc,
                (unsigned long long)ctx->r[n].d[0], ctx->r[31].w[0]);
}
static const uint32_t ee_taken[] = { %s };
static void EE_CHECK_TAKEN(EECtx *ctx, uint32_t addr)
{
    uint32_t lo = 0, hi = sizeof ee_taken / 4;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (ee_taken[mid] == addr)
            return;
        if (ee_taken[mid] < addr) lo = mid + 1; else hi = mid;
    }
    if (!seen(addr, 99))
        fprintf(stderr, "sx check: call through a pointer to %%08x, not "
                "among the addresses found, ra %%08x\n", addr,
                ctx->r[31].w[0]);
}

"""


def check(n, pc):
    return ("if (ctx->r[%d].d[0] != (uint64_t)(int64_t)(int32_t)"
            "ctx->r[%d].w[0]) ee_sx_bad(ctx, %d, 0x%08xu);" % (n, n, n, pc))


IS_CMP = re.compile(r"(c_ = |\(uint64_t\)\(.* (<|==|!=) )")
