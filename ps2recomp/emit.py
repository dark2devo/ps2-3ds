"""Lays traced functions out as C: one `void f_XXXXXXXX(EECtx *ctx)` per
function, intra-function control flow as gotos, delay slots folded into the
branch that owns them.

Branch layout (D = the delay slot's C, T = a transfer to the target):
  beq/bne/...   c_ = cond; D; if (c_) T;        (just `if (cond) T;` when D
                                                 is empty)
  b*l (likely)  if (cond) { D; T; }
  j             D; T;
  jal           ra = pc+8; D; f_target(ctx);
  jalr          t_ = rs; rd = pc+8; D; ee_call_indirect(ctx, t_);
  jr ra         D; return;
  jr rX         t_ = rX; D; switch (t_) { case...: goto L; default: indirect }
                (or just the indirect tail call when no table was found)
T is `goto L_target` inside the body, `{ f_target(ctx); return; }` for a tail
call into another function and `{ ee_call_indirect(ctx, t); return; }`
otherwise. A delay slot that is itself a branch target is also emitted on its
own, after the branch.
"""
from decoder import (decode, branch_target, jump_target, disasm, K_NORMAL,
                     K_BRANCH, K_LIKELY, K_J, K_JAL, K_JR, K_JALR, K_BAL,
                     K_BAL_LIKELY, K_ERET, K_INVALID,
                     is_unconditional_branch)
import os
import re
import codegen
from regcache import regcache
from regcache32 import regcache32, parse
from framesave import framesave
from memform import memform


SHL = re.compile(r"R\((\d+)\)\.d\[0\] = R\((\d+)\)\.d\[0\] << (\d+);")
SHR = re.compile(r"R\((\d+)\)\.d\[0\] = (?:R\((\d+)\)\.d\[0\] >> (\d+)|"
                 r"\(uint64_t\)\(R\((\d+)\)\.sd\[0\] >> (\d+)\));")
LEAVES = re.compile(r"\bgoto\b|\breturn;|^L_|\bf_[0-9a-f]{8}\(ctx\)|"
                    r"ee_call_indirect|ee_syscall|ee_break|ee_cop0_op|"
                    r"ee_bad_insn|\bswitch\b", re.M)


def narrow(text):
    """dsll32 r, s, k then dsrl32 / dsra32 r, r, k is how the compiler
    extends a bool or a short: 64-bit shifts that keep 32 - k bits of the
    low word. As two shifts of words."""
    if not os.environ.get("PS2RECOMP_NO_SX"):
        pos = 0
        while True:
            m = SHL.search(text, pos)
            if not m:
                break
            pos = m.end()
            n, k = m.group(1), int(m.group(3))
            if k <= 32 or n == "0":
                continue
            reg = re.compile(r"R\(%s\)" % n)
            u = reg.search(text, pos)
            v = text.rfind("R(", 0, u.end()) if u else -1
            e = SHR.match(text, v) if u else None
            if not e or e.group(1) != n or LEAVES.search(text, pos, v):
                continue
            src, j = e.group(2) or e.group(4), int(e.group(3) or e.group(5))
            if src != n or j != k:
                continue
            a = "R(%s).d[0] = EE_S32(R(%s).w[0] << %d);" % (
                n, m.group(2), k - 32)
            b = "R(%s).d[0] = EE_S32(R(%s).%s[0] >> %d);" % (
                n, n, "w" if e.group(2) else "sw", k - 32)
            text = text[:m.start()] + a + text[pos:e.start()] + b + \
                text[e.end():]
            pos = m.start() + len(a)
        # what stays of a 64-bit shift left by 32 or more is the low word
        text = re.sub(r"(= )R\((\d+)\)\.d\[0\] (<< (?:3[2-9]|[4-6]\d);)",
                      r"\1(uint64_t)R(\2).w[0] \3", text)
    return text


class FuncEmitter(object):
    def __init__(self, prog, funcs, comments=True,
                 regs=not os.environ.get("PS2RECOMP_NO_REGCACHE")):
        self.prog = prog
        self.regs = regs            # GPRs in C locals (regcache.py)
        self.funcs = funcs
        self.comments = comments
        self.untranslated = {}      # name -> count (sites)

    def prepare(self, f):
        """(for liveness.py) f's C before the register passes, its homed
        registers, and the parsed form: kept for emit"""
        text, homed, p = narrow(self.text(f, "\x05")), set(), None
        lo, hi = (int(x, 16) for x in os.environ.get(
            "PS2RECOMP_RC32_RANGE", "0:ffffffff").split(":"))
        if not os.environ.get("PS2RECOMP_NO_RC32") and lo <= f.addr < hi:
            if not os.environ.get("PS2RECOMP_NO_FRAMESAVE"):
                text2, homed = framesave(text)
                p = parse(text2) if homed else None
                if p is not None:
                    return text2, homed & p[2], p
            homed, p = set(), parse(text)
        return text, homed, p

    def finish(self, prep, live, cname, sx=None, addr=0):
        """the C of what prepare gave, with its solved liveness.Flow"""
        text, homed, p = prep
        out = regcache32(text, homed, p, live, sx, addr) if p is not None else None
        if out is None:
            if live is not None:        # its callers count on the flow
                raise RuntimeError("%s: parsed, but not emitted" % cname)
            out = regcache(text)
        return memform(out.replace("\x05", cname))

    def emit(self, f, cname=None):
        """f's C by itself (no liveness)"""
        cname = cname or "f_%08x" % f.addr
        if not self.regs:
            return self.text(f, cname)
        prep = self.prepare(f)
        out = regcache32(prep[0], prep[1], prep[2]) if prep[2] else None
        return memform((out or regcache(prep[0])).replace("\x05", cname))

    def text(self, f, cname=None):
        """f's C; `cname` replaces f_XXXXXXXX (the HLE overrides keep the
        recompiled body as orig_XXXXXXXX)."""
        prog = self.prog
        word = prog.word
        body = f.body
        bodyset = set(body)
        info = {}
        targets = {f.addr}
        delay = set()
        for pc in body:
            w = word(pc)
            name, kind = decode(w)
            info[pc] = (w, name, kind)
            if kind in (K_NORMAL, K_INVALID):
                continue
            if kind != K_ERET:
                delay.add(pc + 4)
            if kind in (K_BRANCH, K_LIKELY):
                t = branch_target(w, pc)
                if t in bodyset:
                    targets.add(t)
            elif kind == K_J:
                t = jump_target(w, pc)
                if t in bodyset:
                    targets.add(t)
        for jr, (_base, tgts, _b) in f.jumptables.items():
            targets.update(t for t in tgts if t in bodyset)
        emitted = [pc for pc in body if pc not in delay or pc in targets]
        emitset = set(emitted)
        labels = set()
        self._labels = labels
        self._emitset = emitset
        self._f = f
        need_c = need_t = False
        chunks = []
        for i, pc in enumerate(emitted):
            nxt = emitted[i + 1] if i + 1 < len(emitted) else None
            w, name, kind = info[pc]
            lines = []
            if self.comments:
                lines.append("    /* %08x: %s */" % (pc, disasm(w, pc)))
            succ = None
            if kind == K_NORMAL:
                lines.append(self._stmt(w, pc))
                succ = pc + 4
            elif kind == K_INVALID:
                lines.append("    ee_bad_insn(ctx, 0x%08xu, 0x%08xu); return;"
                             % (pc, w))
                self.untranslated["invalid"] = \
                    self.untranslated.get("invalid", 0) + 1
            elif kind == K_ERET:
                lines.append("    ctx->pc = 0x%08xu; ee_cop0_op(ctx, 0x%08xu, "
                             "EE_C0_ERET); return;" % (pc, pc))
            else:
                ds = self._delay(pc + 4, info)
                if kind in (K_BRANCH, K_LIKELY):
                    t = branch_target(w, pc)
                    c = codegen.cond(w, name)
                    always = is_unconditional_branch(name, w) or c == "1"
                    if always:
                        lines.append("    %s%s" % (ds, self._jump(t, pc)))
                    elif kind == K_LIKELY:
                        lines.append("    if (%s) { %s%s }"
                                     % (c, ds, self._jump(t, pc)))
                        succ = pc + 8
                    elif not ds:
                        lines.append("    if (%s) %s" % (c, self._jump(t, pc)))
                        succ = pc + 8
                    else:
                        need_c = True
                        lines.append("    c_ = (%s); %sif (c_) %s"
                                     % (c, ds, self._jump(t, pc)))
                        succ = pc + 8
                elif kind in (K_BAL, K_BAL_LIKELY):
                    t = branch_target(w, pc)
                    need_c = True
                    ra = "R(31).d[0] = 0x%08xull; " % (pc + 8)
                    if kind == K_BAL:
                        lines.append("    c_ = (%s); %s%sif (c_) %s"
                                     % (codegen.cond(w, name), ra, ds,
                                        self._call(t, pc)))
                    else:
                        lines.append("    c_ = (%s); %sif (c_) { %s%s }"
                                     % (codegen.cond(w, name), ra, ds,
                                        self._call(t, pc)))
                    succ = pc + 8
                elif kind == K_J:
                    lines.append("    %s%s" % (ds, self._jump(jump_target(w, pc),
                                                              pc)))
                elif kind == K_JAL:
                    t = jump_target(w, pc)
                    lines.append("    R(31).d[0] = 0x%08xull; %s%s"
                                 % (pc + 8, ds, self._call(t, pc)))
                    succ = pc + 8
                elif kind == K_JALR:
                    rs, rd = (w >> 21) & 31, (w >> 11) & 31
                    need_t = True
                    ra = "R(%d).d[0] = 0x%08xull; " % (rd, pc + 8) if rd else ""
                    lines.append("    t_ = %s; %s%sEE_CALL_PC(ctx, 0x%08xu); "
                                 "ee_call_indirect(ctx, t_);"
                                 % (codegen.u32(rs), ra, ds, pc))
                    succ = pc + 8
                else:   # K_JR
                    rs = (w >> 21) & 31
                    if rs == 31:
                        lines.append("    %sreturn;" % ds)
                    else:
                        need_t = True
                        lines.append("    t_ = %s; %s%s" % (
                            codegen.u32(rs), ds, self._switch(f, pc)))
            if succ is not None and succ != nxt:
                lines.append("    " + self._jump(succ, pc))
            chunks.append((pc, lines))
        out = ["void %s(EECtx *ctx)\n{" % (cname or "f_%08x" % f.addr)]
        entry_hook = "    EE_FUNC_ENTRY(ctx, 0x%08xu);" % f.addr
        if need_c:
            out.append("    int c_;")
        if need_t:
            out.append("    uint32_t t_;")
        out.append(entry_hook)
        if emitted[0] != f.addr:
            # the body reaches below its entry (a j back to code before it):
            # the C is in address order, so start with a jump to the entry
            labels.add(f.addr)
            out.append("    goto L_%08x;" % f.addr)
        for pc, lines in chunks:
            if pc in labels:
                out.append("L_%08x:;" % pc)
            out.extend(l for l in lines if l.strip())
        out.append("}\n")
        text = "\n".join(out)
        return text

    # ---- pieces -----------------------------------------------------------

    def _stmt(self, w, pc):
        s = codegen.stmt(w, pc)
        if s is None:
            name = decode(w)[0]
            self.untranslated[name] = self.untranslated.get(name, 0) + 1
            return "    ctx->pc = 0x%08xu; ee_bad_insn(ctx, 0x%08xu, " \
                   "0x%08xu); return;" % (pc, pc, w)
        return "    " + self._mark(s) if s else ""

    def _mark(self, s):
        # one instruction's C between \x01 and \x02, for regcache's syncs
        # around 128-bit uses (the marks are gone from what is written)
        return "\x01%s\x02" % s if self.regs and s else s

    def _delay(self, pc, info):
        if pc not in info:
            # delay slot outside text: nothing sensible to run
            return "ee_bad_insn(ctx, 0x%08xu, 0u); " % pc
        w, name, kind = info[pc]
        if kind != K_NORMAL:
            self.untranslated["cti-in-delay-slot"] = \
                self.untranslated.get("cti-in-delay-slot", 0) + 1
            return "ee_bad_insn(ctx, 0x%08xu, 0x%08xu); " % (pc, w)
        s = codegen.stmt(w, pc)
        if s is None:
            self.untranslated[name] = self.untranslated.get(name, 0) + 1
            return "ee_bad_insn(ctx, 0x%08xu, 0x%08xu); " % (pc, w)
        return self._mark(s) + " " if s else ""

    def _jump(self, t, pc, hook=True):
        """Control goes to t (a branch, j, or fall-through)."""
        if t in self._emitset:
            self._labels.add(t)
            if hook and t <= pc:
                return "{ EE_LOOP_HOOK(ctx); goto L_%08x; }" % t
            return "goto L_%08x;" % t
        if t in self.funcs:
            return "{ f_%08x(ctx); return; }" % t
        return "{ EE_CALL_PC(ctx, 0x%08xu); ee_call_indirect(ctx, 0x%08xu); return; }" \
            % (pc, t)

    def _call(self, t, pc):
        if t in self.funcs:
            return "f_%08x(ctx);" % t
        return "{ EE_CALL_PC(ctx, 0x%08xu); ee_call_indirect(ctx, 0x%08xu); }" % (pc, t)

    def _switch(self, f, pc):
        tbl = f.jumptables.get(pc)
        tail = "EE_CALL_PC(ctx, 0x%08xu); ee_call_indirect(ctx, t_); return;" % pc
        if not tbl:
            return tail
        cases = []
        for t in sorted(set(tbl[1])):
            cases.append("case 0x%08xu: %s" % (t, self._jump(t, pc, False)))
        return "switch (t_) { %s default: %s }" % (" ".join(cases), tail)
