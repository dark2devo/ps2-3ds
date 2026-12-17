"""Register caching in 32-bit locals: a pass over one emitted function's C
(FuncEmitter.emit) that keeps every GPR's low word in a `uint32_t rN` and
knows, at each point, where the whole 64-bit value is.

Why: the EE's GPRs are 64 bits (128 with the MMI half), the 3DS's ARM11 has
32-bit registers, and most of the game's values are sign-extended words
(addu, lw, lui, slt...). A 64-bit local takes two ARM registers and its
high half is computed and carried even where nothing reads it; registers
in ctx->r are memory. Here a value known to be a sign-extended word lives
in the local alone, and its high half is made (an asr) where a 64-bit use
or a copy to ctx needs it.

States of a register (its low word is always right in rN):
  S  the value is sign-extended from rN; ctx->r[n].d[0] may be stale
  B  both: sign-extended from rN, and ctx->r[n].d[0] holds it too
  C  ctx->r[n].d[0] holds the value (any 64 bits); rN is its low word
At a join S and C meet as C: the S edges store first ("flush"). Order
B < S < C; a join takes the greater.

What moves a register between them:
  - a write R(n).d[0] = e: S when e is a sign-extended word (EE_S32, a
    (int32_t) / (int16_t) / (int8_t) load, an unsigned byte or halfword
    load, a 0/1 comparison, a constant that fits, a copy or AND / OR /
    XOR of S/B values, an AND with a mask below 2^31), else C (the value
    goes to ctx and its low word to rN). sp is also written through at
    once (the runtime's backtrace reads it): B instead of S.
  - a whole-register copy R(n) = R(m) (Metrowerks' 128-bit move, paddub
    rd, rs, zero): the high 64 bits in ctx, rN = rM, n takes m's state.
  - SQ: from rN and the high half in ctx when S. LQ: C.
  - a call or other runtime entry (as regcache.py's CALL) and a return:
    S registers are stored (B); after a call the registers a callee may
    change (not s0..s7, gp, sp, fp) are C, their low words loaded again.
  - any other use of the whole register (an MMI operand, a partial word
    other than the low one, an address taken): stored first when S, and
    C afterwards if it may have been written.
Interrupt handlers and other threads have their own EECtx and C stacks,
as for regcache.py.

With liveness.py's facts (`live`) a register nothing reads again is in state
B whatever its local holds: no join, call or return stores it; and a store
whose upper half nothing reads is of the low word.

The C the emitter writes has a small grammar (labels, gotos, if without
else, blocks, a switch of gotos, simple statements); a function the parser
does not take is left to regcache.py.
"""
import os
import re

import liveness
import signext

CALL = re.compile(r"\bf_[0-9a-f]{8}\(ctx\)|\bee_call_indirect\(|"
                  r"\bee_(?:syscall|break|cop0_op|bad_insn)\(")
SAVED = set(range(16, 24)) | {28, 29, 30}
SP = 29
ACC = re.compile(r"R\((\d+)\)(?:\.(d|sd|w|sw)\[0\])?")
B_, S_, C_ = 0, 1, 2            # join = max
CHECK = os.environ.get("PS2RECOMP_SX_CHECK")            # signext.py
POISON = os.environ.get("PS2RECOMP_LIVE_POISON")        # liveness.py


class ParseError(Exception):
    pass


# ---- parsing ---------------------------------------------------------------

def _balanced(s, i, open_="(", close=")"):
    """s[i] == open_: the index after its match"""
    depth = 0
    while i < len(s):
        c = s[i]
        if c == open_:
            depth += 1
        elif c == close:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise ParseError("unbalanced")


class P(object):
    def __init__(self, s):
        self.s, self.i = s, 0

    def ws(self):
        s = self.s
        out = []
        while self.i < len(s):
            if s[self.i] in " \t\n":
                self.i += 1
            elif s.startswith("/*", self.i):
                j = s.index("*/", self.i) + 2
                out.append(("comment", s[self.i:j]))
                self.i = j
            else:
                break
        return out

    def stmts(self, end=None):
        out = []
        while True:
            out += self.ws()
            if self.i >= len(self.s):
                if end:
                    raise ParseError("eof")
                return out
            if end and self.s.startswith(end, self.i):
                return out
            if self.s.startswith("case ", self.i) or \
                    self.s.startswith("default:", self.i):
                return out
            out.append(self.stmt())

    def stmt(self):
        s, i = self.s, self.i
        m = re.compile(r"L_([0-9a-f]{8}):;").match(s, i)
        if m:
            self.i = m.end()
            return ("label", m.group(1))
        if s[i] == "{":
            self.i += 1
            body = self.stmts("}")
            self.i += 1
            return ("block", body)
        if s.startswith("if (", i):
            j = _balanced(s, i + 3)
            cond = s[i + 4:j - 1]
            self.i = j
            self.ws()
            return ("if", cond, self.stmt())
        if s.startswith("switch (", i):
            j = _balanced(s, i + 7)
            expr = s[i + 8:j - 1]
            self.i = j
            self.ws()
            if s[self.i] != "{":
                raise ParseError("switch")
            self.i += 1
            cases = []
            while True:
                self.ws()
                if s[self.i] == "}":
                    self.i += 1
                    break
                m = re.compile(r"(case [^:]*|default):").match(s, self.i)
                if not m:
                    raise ParseError("case")
                self.i = m.end()
                cases.append((m.group(1), self.stmts("}")))
            return ("switch", expr, cases)
        m = re.compile(r"goto L_([0-9a-f]{8});").match(s, i)
        if m:
            self.i = m.end()
            return ("goto", m.group(1))
        if s.startswith("return;", i):
            self.i += 7
            return ("return", i)            # (i: no two nodes are the same)
        if s[i] == ";":
            self.i += 1
            return ("block", [])
        # a simple statement: up to the ; at depth 0
        j, depth = i, 0
        while j < len(s):
            c = s[j]
            if c in "([":
                depth += 1
            elif c in ")]":
                depth -= 1
            elif c in "{}":
                raise ParseError("brace in statement")
            elif c == ";" and depth == 0:
                break
            j += 1
        else:
            raise ParseError("no ;")
        self.i = j + 1
        return ("simple", s[i:j].strip())


# ---- sign-extended words ---------------------------------------------------

def _whole_call(e, prefix):
    """e is prefix(...) and nothing after its parenthesis"""
    if not e.startswith(prefix):
        return False
    try:
        return _balanced(e, len(prefix) - 1) == len(e)
    except ParseError:
        return False


def _const(e):
    m = re.fullmatch(r"(0x[0-9a-f]+|\d+)ull", e)
    if m:
        return int(m.group(1), 0)
    m = re.fullmatch(r"0ull \+ (0x[0-9a-f]+|\d+)ull", e)
    if m:
        return int(m.group(1), 0)
    m = re.fullmatch(r"\(uint64_t\)-(\d+)ll", e)
    if m:
        return (-int(m.group(1))) & (2 ** 64 - 1)
    return None


def _fits(v):
    return v < 2 ** 31 or v >= 2 ** 64 - 2 ** 31


def _sx(e, st):
    """e (the C of a 64-bit value, before rewriting) is a sign-extended
    word, given the registers' states st"""
    e = e.strip()
    for p in ("EE_S32(", "(uint64_t)(int64_t)(int32_t)",
              "(uint64_t)(int64_t)(int16_t)", "(uint64_t)(int64_t)(int8_t)",
              "(uint64_t)ee_rd8(", "(uint64_t)ee_rd16(", "ee_mult(",
              "ee_multu(", "ee_madd(", "ee_maddu("):
        if p.endswith("("):
            if _whole_call(e, p):
                return True
        elif e.startswith(p):
            rest = e[len(p):]
            if re.fullmatch(r"ee_rd(8|16|32)\(.*\)", rest) and \
                    _whole_call(rest, rest[:rest.index("(") + 1]):
                return True
    if e.startswith("(uint64_t)(") and _whole_call(e[10:], "(") and \
            re.search(r" (<|==|!=) ", e) and \
            not re.search(r"[-+*/&|^~]", e[11:-1].replace("(int64_t)", "")
                          .replace("(uint64_t)", "")):
        return True                         # slt and kin: 0 or 1
    v = _const(e)
    if v is not None:
        return _fits(v)
    if e in ("ctx->lo.d[0]", "ctx->hi.d[0]"):
        return True                         # mult and div leave words
    m = re.fullmatch(r"R\((\d+)\)\.d\[0\]", e)
    if m:
        n = int(m.group(1))
        return n == 0 or st.get(n) in (B_, S_)
    m = re.fullmatch(r"(\S+) ([&|^]) (\S+)", e)
    if m:
        a, op, b = m.group(1), m.group(2), m.group(3)
        if op == "&":
            for x in (a, b):
                v = _const(x)
                if v is not None and v < 2 ** 31:
                    return True
        return _sx(a, st) and _sx(b, st)
    return False


# ---- the pass --------------------------------------------------------------

def _sext(n):
    return "((uint64_t)(int64_t)(int32_t)r%d)" % n


class Pass(object):
    def __init__(self, regs, homed=frozenset(), live=None, sx=None):
        self.sx = sx                        # signext.SignExt, or None
        self.live = live                    # liveness.Flow, or None
        self.now = -1                       # what is needed at this point
        self.bit = {n: 2 * (n + 32 if n in homed else n) for n in regs}
        self.regs = regs                    # the cached registers
        self.homed = homed                  # in function locals (framesave)
        self.label_in = {}                  # label -> state map
        self.changed = False
        self.out = None                     # list of lines when emitting

    # states -----------------------------------------------------------------

    def at(self, st, live):
        """what is needed here: the other registers' values are let go"""
        self.now = live
        for n, b in self.bit.items():
            if st[n] != B_ and not live >> b & 3:
                if POISON and self.out is not None:
                    self.emit("    R(%d).d[0] = 0xdeadbeefdeadbeefull;" % n)
                st[n] = B_

    def join_into(self, lab, st):
        if self.out is not None:            # (all joins are known)
            return
        cur = self.label_in.get(lab)
        if cur is None:
            new = dict(st)
        else:
            new = {n: max(cur[n], st[n]) for n in self.regs}
        if new != cur:
            self.label_in[lab] = new
            self.changed = True

    def flush(self, st, which=None):
        """store the S registers (of `which`): their C"""
        code = []
        for n in sorted(self.regs if which is None else which):
            if st.get(n) == S_:
                if self.now >> self.bit[n] & 2 or CHECK:
                    code.append("R(%d).d[0] = %s;" % (n, _sext(n)))
                else:
                    code.append("R(%d).w[0] = r%d;" % (n, n))
                    if POISON:
                        code.append("R(%d).w[1] = 0xdeadbeefu;" % n)
                st[n] = B_
        return code

    def edge(self, st, lab):
        """code on an edge to label lab: S registers the label has as C"""
        tgt = self.label_in.get(lab)
        if tgt is None:
            return []
        return self.flush(st, [n for n in self.regs
                               if st[n] == S_ and tgt[n] == C_])

    # rewriting reads ------------------------------------------------------------

    def reads(self, e, st):
        def acc(m):
            n = int(m.group(1))
            f = m.group(2)
            if n not in self.regs or f is None:
                return m.group(0)
            if f == "w":
                return "r%d" % n
            if f == "sw":
                return "((int32_t)r%d)" % n
            if st[n] == C_:
                return m.group(0)
            return _sext(n) if f == "d" else "((int64_t)(int32_t)r%d)" % n
        return ACC.sub(acc, e)

    # simple statements ------------------------------------------------------------

    def simple(self, s, st, nd=None):
        """(code before, the statement's C, code after); updates st"""
        known = nxt = 0
        wide_call = False
        if self.sx and nd is not None:
            op = self.live.at[id(nd)][0]
            if op.call is not None and op.sx != -1:
                known = self.sx.after(op)
                nxt = self.live.after(nd)
                wide_call = "wide" if op.wide else "wret" if op.wret else ""
        pre, post = [], []
        regs = self.regs
        m = re.fullmatch(r"R\((\d+)\)\.d\[0\] = (.*)", s, re.S)
        if m and int(m.group(1)) in regs and not CALL.search(s) and \
                not self._wide(m.group(2)):
            n, rhs = int(m.group(1)), m.group(2)
            sx = _sx(rhs, st)
            e = self.reads(rhs, st)
            if sx:
                code = "r%d = (uint32_t)(%s);" % (n, e)
                if n == SP:
                    # (in RAM: the upper half stays 0)
                    code += " R(%d).w[0] = r%d;" % (n, n)
                    st[n] = B_
                else:
                    st[n] = S_
            else:
                code = "R(%d).d[0] = %s; r%d = R(%d).w[0];" % (n, e, n, n)
                st[n] = C_
            return pre, code, post
        m = re.fullmatch(r"R\((\d+)\) = R\((\d+)\)", s)
        if m and int(m.group(1)) in regs and int(m.group(2)) in regs:
            n, k = int(m.group(1)), int(m.group(2))
            if st[k] == C_:
                code = "R(%d) = R(%d); r%d = r%d;" % (n, k, n, k)
                st[n] = C_
            else:
                code = "R(%d).d[1] = R(%d).d[1]; r%d = r%d;" % (n, k, n, k)
                if n == SP:
                    code += " R(%d).d[0] = %s;" % (n, _sext(n))
                    st[n] = B_
                else:
                    st[n] = S_
            return pre, code, post
        m = re.fullmatch(r"R\((\d+)\) = R\(0\)", s)
        if m and int(m.group(1)) in regs:
            n = int(m.group(1))
            st[n] = B_ if n == SP else S_
            return pre, "R(%d).d[1] = 0; r%d = 0;%s" % (
                n, n, " R(%d).d[0] = 0;" % n if n == SP else ""), post
        m = re.fullmatch(r"ee_(wr|rd)128\(ctx, ([^;&]*), &R\((\d+)\)\)", s)
        if m and int(m.group(3)) in regs and not self._wide(m.group(2)):
            n = int(m.group(3))
            a = self.reads(m.group(2), st)
            if m.group(1) == "rd":
                st[n] = C_
                return pre, "ee_rd128(ctx, %s, &R(%d)); r%d = R(%d).w[0];" \
                    % (a, n, n, n), post
            if st[n] != C_:
                return pre, "ee_wr128_lh(ctx, %s, %s, R(%d).d[1]);" \
                    % (a, _sext(n), n), post
            return pre, "ee_wr128(ctx, %s, &R(%d));" % (a, n), post
        # anything else: whole-register uses go through ctx
        wide = self._wide(s)
        writes = self._writes(s)
        call = CALL.search(s)
        if call:
            pre += self.flush(st, self.regs - self.homed)
        else:
            pre += self.flush(st, wide | writes)
        if wide_call:
            s = s.replace("ee_call_indirect(", "ee_call_%s(" % wide_call)
        code = self.reads(self._hide_lvalues(s), st)
        code = self._show_lvalues(code) + ";"
        for n in sorted(writes):
            if n in regs:
                post.append("r%d = R(%d).w[0];" % (n, n))
                st[n] = C_
        if call:
            for n in sorted(regs):
                if n not in SAVED and n not in writes and \
                        n not in self.homed:
                    post.append("r%d = R(%d).w[0];" % (n, n))
                    st[n] = C_ if not known >> n & 1 else \
                        S_ if nxt >> 2 * n & 2 else B_
            if CHECK:
                for n in sorted(regs):
                    if known >> n & 1 and n not in SAVED and \
                            n not in self.homed and \
                            self.live.at[id(nd)][1].live >> 2 * n & 1:
                        post.append(signext.check(n, self.pc))
        return pre, code, post

    def _wide(self, s):
        """registers s uses other than through .d/.sd/.w/.sw[0]"""
        return set(int(m.group(1)) for m in ACC.finditer(s)
                   if m.group(2) is None and int(m.group(1)) in self.regs)

    def _writes(self, s):
        out = set()
        for m in re.finditer(r"(&?)R\((\d+)\)(\.\w+\[\d\])?(\s*=(?!=))?", s):
            if m.group(1) or m.group(4):
                out.add(int(m.group(2)))
        return out & self.regs

    _LV = re.compile(r"R\((\d+)\)(\.\w+\[\d\])(\s*=(?!=))")

    def _hide_lvalues(self, s):
        # an assignment's target stays in ctx: keep it from the rewrite
        return self._LV.sub(lambda m: "\x03%s\x04%s%s" % (
            m.group(1), m.group(2), m.group(3)), s)

    def _show_lvalues(self, s):
        return re.sub(r"\x03(\d+)\x04", r"R(\1)", s)

    # statements -----------------------------------------------------------------

    def emit(self, line):
        if self.out is not None:
            self.out.append(line)

    def run(self, nodes, st):
        """runs the nodes from state st (None: not reached); the state after"""
        for nd in nodes:
            st = self.node(nd, st)
        return st

    def node(self, nd, st):
        k = nd[0]
        if k == "comment":
            self.emit("    " + nd[1])
            self.pc = int(nd[1][3:11], 16)
            return st
        if self.sx and st is not None and self.out is not None:
            op = self.live.at[id(nd)][0]
            if op.sx != -1:
                need = op.live | op.live >> liveness.ASSUMED
                for n, b in self.bit.items():
                    if st[n] == C_ and op.sx >> b // 2 & 1 and need >> b & 3:
                        raise RuntimeError("%08x r%d: known for a word at %s, "
                                           "not here" % (self.pc, n, nd[:2]))
        if self.live and st is not None:
            self.at(st, self.live.before(nd))
        if k == "label":
            lab = nd[1]
            if st is not None:
                code = self.edge(st, lab)
                if code:
                    self.emit("    " + " ".join(code))
                self.join_into(lab, st)
            self.emit("L_%s:;" % lab)
            li = self.label_in.get(lab)
            return dict(li) if li is not None else None
        if st is None and self.out is None:
            return None                     # not reached yet, or never
        if st is None:
            st = {n: C_ for n in self.regs}     # not reached: any is right
            dead = True
        else:
            dead = False
        if k == "goto":
            code = self.edge(st, nd[1])
            if not dead:
                self.join_into(nd[1], st)
            self.emit("    %sgoto L_%s;" % (
                "".join(c + " " for c in code), nd[1]) if not code else
                "    { %s goto L_%s; }" % (" ".join(code), nd[1]))
            return None
        if k == "return":
            code = self.flush(st, self.regs - self.homed)
            self.emit("    { %s return; }" % " ".join(code) if code
                      else "    return;")
            return None
        if k == "block":
            self.emit("    {")
            st2 = self.run(nd[1], st)
            self.emit("    }")
            return st2
        if k == "simple":
            pre, code, post = self.simple(nd[1], st, nd)
            self.emit("    " + " ".join(pre + [code] + post))
            return st
        if k == "if":
            cond, body = nd[1], nd[2]
            # the registers the body may change: stored before the test,
            # so the two ways meet without a conflict
            pre = []
            if not _ends(body):
                ch = self._changes(body)
                pre = self.flush(st, ch if ch is not None else self.regs)
            pre += self.flush(st, self._wide(cond))
            if pre:
                self.emit("    " + " ".join(pre))
            self.emit("    if (%s) {" % self.reads(cond, st))
            st2 = self.node(body, dict(st))
            if self.live:
                self.at(st, self.live.after(nd))
                if st2 is not None:
                    self.at(st2, self.now)
            if st2 is not None:
                # the two ways meet: what the body left S where the other
                # way has C is stored at the body's end
                code = self.flush(st2, [n for n in self.regs
                                        if st2[n] == S_ and st[n] == C_])
                if code:
                    self.emit("    " + " ".join(code))
            self.emit("    }")
            if st2 is None:
                return st
            return {n: max(st[n], st2[n]) for n in self.regs}
        if k == "switch":
            self.emit("    switch (%s) {" % self.reads(nd[1], st))
            after = None
            for lab, body in nd[2]:
                self.emit("    %s:" % lab)
                st2 = self.run(body, dict(st))
                if st2 is not None:
                    raise ParseError("switch case falls through")
            self.emit("    }")
            return after
        raise ParseError(k)

    def _changes(self, nd):
        """registers a statement may change the state of (None: all, a call)"""
        out = set()
        for s in _simples(nd):
            if CALL.search(s):
                return None
            out |= self._writes(s)
            m = re.fullmatch(r"R\((\d+)\)\.d\[0\] = .*", s, re.S)
            if m:
                out.add(int(m.group(1)))
            m = re.fullmatch(r"R\((\d+)\) = R\(\d+\)", s)
            if m:
                out.add(int(m.group(1)))
            m = re.fullmatch(r"ee_rd128\(ctx, [^;&]*, &R\((\d+)\)\)", s)
            if m:
                out.add(int(m.group(1)))
        return out & self.regs


def _ends(nd):
    """the statement always leaves by a goto or a return"""
    if nd[0] in ("goto", "return"):
        return True
    if nd[0] == "block":
        body = [x for x in nd[1] if x[0] != "comment"]
        return bool(body) and _ends(body[-1])
    return False


def _simples(nd):
    k = nd[0]
    if k == "simple":
        yield nd[1]
    elif k == "block":
        for x in nd[1]:
            yield from _simples(x)
    elif k == "if":
        yield nd[1]
        yield from _simples(nd[2])
    elif k == "switch":
        yield nd[1]
        for _, b in nd[2]:
            for x in b:
                yield from _simples(x)


def parse(text, entry_marker="EE_FUNC_ENTRY("):
    """text: one function's C as FuncEmitter.emit gives it (the \\x01 \\x02
    marks are ignored): (what comes before the body, the body's nodes, its
    registers); None when the parser does not take it"""
    text = text.replace("\x01", "").replace("\x02", "")
    head, sep, body = text.partition(entry_marker)
    if not sep:
        return None
    line_end = body.index("\n") + 1
    entry, body = body[:line_end], body[line_end:]
    body = body.rstrip()
    if not body.endswith("}"):
        return None
    body = body[:-1]
    try:
        nodes = P(body).stmts()
    except (ParseError, ValueError, IndexError):
        return None
    regs = set(int(m.group(1)) for m in ACC.finditer(body)) - {0}
    return head + sep + entry, nodes, regs


def passed(live, start, sx):
    """the registers that come in, or from a call, as a word and go on to
    where the upper half is read: to be made here, though nothing here may
    touch them"""
    v = start & signext.regs_h(live.before_op(live.entry))
    for op, nxt in live.at.values():
        if op.call not in (None, "ret") and op.sx != -1:
            v |= sx.after(op) & ~signext.SAVED & \
                signext.regs_h(nxt.live)
    v &= signext.GPRS & ~signext.ALWAYS
    return set(n for n in range(1, 32) if v >> n & 1)


def regcache32(text, homed=frozenset(), parsed=None, live=None, sx=None,
               addr=0):
    """the function's C with its registers in locals; None when the parser
    does not take it. parsed: parse(text), if done; live: liveness.Flow of
    its nodes, solved; sx: signext.SignExt, with the function's address"""
    parsed = parsed or parse(text)
    if parsed is None:
        return None
    top, nodes, regs = parsed
    if sx:
        regs = regs | passed(live, sx.start[addr], sx) - set(homed)
    if not regs:
        return text.replace("\x01", "").replace("\x02", "")
    homed = set(homed) & regs
    ps = Pass(regs, homed, live, sx)
    ps.pc = addr
    start = {n: C_ for n in regs}
    if sx:
        for n in regs - homed:
            # (S: something here needs the upper half, and has to make it)
            if sx.start[addr] >> n & 1:
                start[n] = S_ if live.before_op(live.entry) >> 2 * n & 2 \
                    and n != SP else B_
    try:
        for _ in range(64):
            ps.changed = False
            ps.run(nodes, dict(start))
            if not ps.changed:
                break
        else:
            return None
        ps.out = []
        ps.run(nodes, dict(start))
    except ParseError:
        return None
    decl = "    uint32_t %s;\n" % ", ".join(
        "r%d = R(%d).w[0]" % (n, n) for n in sorted(regs))
    if sx and CHECK:
        decl += "".join(
            "    %s\n" % signext.check(n, addr) for n in sorted(regs - homed)
            if sx.start[addr] >> n & 1 and live.entry.live >> 2 * n & 1)
    out = decl + "\n".join(ps.out) + "\n}\n"
    if homed:
        out = re.sub(r"R\((\d+)\)", lambda m: "h_%s" % m.group(1)
                     if int(m.group(1)) in homed else m.group(0), out)
        out = "    ee_u128 %s;\n" % ", ".join(
            "h_%d = ctx->r[%d]" % (n, n) for n in sorted(homed)) + out
    return top + out
