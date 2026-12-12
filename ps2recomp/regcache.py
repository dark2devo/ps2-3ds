"""Register caching: a pass over one emitted function's C that keeps GPRs in
C locals instead of ctx->r[n].

Why: every guest store is a memcpy into ctx->ram (a char pointer), so the
compiler must assume it changed ctx->r and reload each register after it;
on the 3DS's ARM11 the generated code is mostly those loads and stores.
A local `uint64_t rN` has no address taken, so it stays in a register (or
a stack slot no store can touch).

Which registers: those the function only touches as R(n).d/.sd/.w/.sw[0]
(a 128-bit use, R(n) = .., &R(n), .w[1].., leaves n in ctx), and only
where the uses outweigh the copies at calls (below). An SQ / LQ of the
whole register (the callee-saved saves and restores of every function's
prologue and epilogue) does not count: it stores / loads the low half
from / to the local and the high half from / to ctx (ee_wr128_lh /
ee_rd128_lh), so s0..s7 can be cached too.

Where ctx->r must be right:
  - at every call (f_X(ctx), ee_call_indirect, syscalls, break, EI/DI,
    bad instruction) and return: the written cached registers are stored
    before it ("flush"); after a call that returns, the cached registers a
    callee may change are loaded again ("reload"). The MIPS callee-saved
    registers (s0..s7, gp, sp, fp) keep their value over a call, so they
    are not reloaded.
  - sp is also written through at once: the runtime's backtrace reads it.
Interrupt handlers run on their own context (rt.irq_ctx) and each thread
has its own EECtx and C stack (a coroutine), so a thread switch or an
interrupt at a loop hook or a hardware access does not need ctx->r: the
locals stay this thread's registers.
"""
import re

ACC = re.compile(r"R\((\d+)\)(\.(?:d|sd|w|sw)\[0\])?")
WRITE = re.compile(r"R\((\d+)\)\.d\[0\] = ")
CALL = (r"(?:f_[0-9a-f]{8}\(ctx\)|ee_call_indirect\(ctx, [^()]*\)|"
        r"ee_(?:syscall|break|cop0_op|bad_insn)\([^()]*\))")
SYNC = re.compile(r"(" + CALL + r");(\s*return;)?|\breturn;")
SAVED = set(range(16, 24)) | {28, 29, 30}
SP = 29
CAST = {".d[0]": "r%d", ".sd[0]": "((int64_t)r%d)",
        ".w[0]": "((uint32_t)r%d)", ".sw[0]": "((int32_t)r%d)"}


STMT = re.compile("\x01([^\x01\x02]*)\x02")
WR128 = re.compile(r"^ee_wr128\(ctx, [^;]*, &R\((\d+)\)\);$")
# SQ / LQ of a whole register (the callee-saved saves and restores): with
# the register cached they move its low half from / to the local and the
# high half from / to ctx (ee_wr128_lh / ee_rd128_lh), with no copies
SQLQ = re.compile(r"ee_(wr|rd)128\(ctx, ([^;&]*?), &R\((\d+)\)\);")


def wide(stmt):
    """The registers one instruction's C uses whole (not as R(n).x[0]):
    {n: (read, written)}; SQ / LQ of a whole register are not counted."""
    out = {}
    stmt = SQLQ.sub("", stmt)
    for m in ACC.finditer(stmt):
        if m.group(2):
            continue
        n = int(m.group(1))
        r, w = out.get(n, (False, False))
        pre = stmt[:m.start()]
        if stmt[m.end():].lstrip().startswith("= "):
            w = True                            # R(n) = ...
            if not re.search(r"^\s*$", pre):   # (not the whole statement)
                r = True
        elif pre.endswith("&"):
            wm = WR128.match(stmt)
            if wm and int(wm.group(1)) == n:
                r = True                        # stored, not changed
            else:
                r = w = True
        else:
            r = True
        out[n] = (r, w)
    return out


def regcache(text, entry_marker="EE_FUNC_ENTRY("):
    """text: one function's C as FuncEmitter.emit gives it, each
    instruction's C between \\x01 and \\x02."""
    uses, bad, wcost = {}, set(), {}
    stmts = STMT.findall(text)
    outside = STMT.sub("", text)
    for m in ACC.finditer(outside):
        if not m.group(2):
            bad.add(int(m.group(1)))
    for st in stmts:
        for n, (r, w) in wide(st).items():
            wcost[n] = wcost.get(n, 0) + r + w
    for m in ACC.finditer(text):
        n = int(m.group(1))
        uses[n] = uses.get(n, 0) + 1
    written = set(int(m.group(1)) for m in WRITE.finditer(text))
    written |= set(int(m.group(3)) for m in SQLQ.finditer(text)
                   if m.group(1) == "rd")
    ncalls = len(re.findall(CALL, text))
    nret = len(re.findall(r"\breturn;", text))
    cache = []
    for n, u in sorted(uses.items()):
        if n == 0 or n in bad:
            continue
        w = n in written and n != SP
        cost = 1 + ncalls * ((n not in SAVED) + w) + nret * w + 2 * wcost.get(n, 0)
        if u > cost:
            cache.append(n)
    if not cache:
        return text.replace("\x01", "").replace("\x02", "")
    cset = set(cache)
    flush = "".join("R(%d).d[0] = r%d; " % (n, n) for n in cache
                    if n in written and n != SP)
    reload = "".join("r%d = R(%d).d[0]; " % (n, n) for n in cache
                     if n not in SAVED)

    def sync(m):
        if m.group(1) is None:              # a return
            return "{ %sreturn; }" % flush if flush else m.group(0)
        if m.group(2):                      # a tail call
            return "{ %s%s; return; }" % (flush, m.group(1))
        return "{ %s%s; %s}" % (flush, m.group(1), reload)

    head, sep, body = text.partition(entry_marker)
    if not sep:
        return text.replace("\x01", "").replace("\x02", "")
    line_end = body.index("\n") + 1
    entry, body = body[:line_end], body[line_end:]
    body = SYNC.sub(sync, body)

    def acc(m):
        n = int(m.group(1))
        if n not in cset or not m.group(2):
            return m.group(0)
        return CAST[m.group(2)] % n
    # the flush/reload copies name R(n).d[0] themselves: keep those as they
    # are by swapping them out while the uses are rewritten
    keep = []

    def hold_text(t):
        keep.append(t)
        return "\x00%d\x00" % (len(keep) - 1)

    def hold(m):
        return hold_text(m.group(0))
    body = re.sub(r"R\(\d+\)\.d\[0\] = r\d+;|r\d+ = R\(\d+\)\.d\[0\];", hold, body)

    def sqlq(m):
        n = int(m.group(3))
        if n not in cset:
            return m.group(0)
        a = ACC.sub(acc, m.group(2))
        if m.group(1) == "wr":
            return hold_text("ee_wr128_lh(ctx, %s, r%d, R(%d).d[1]);"
                             % (a, n, n))
        return hold_text("r%d = ee_rd128_lh(ctx, %s, &R(%d).d[1]);"
                         % (n, a, n))

    def stmt(m):
        st = SQLQ.sub(sqlq, m.group(1))
        pre, post = "", ""
        for n, (r, w) in sorted(wide(st).items()):
            if n not in cset:
                continue
            if r:
                pre += hold_text("R(%d).d[0] = r%d;" % (n, n)) + " "
            if w:
                post += " " + hold_text("r%d = R(%d).d[0];" % (n, n))
        return pre + ACC.sub(acc, st) + post
    body = STMT.sub(stmt, body)
    body = ACC.sub(acc, body)
    body = re.sub(r"\x00(\d+)\x00", lambda m: keep[int(m.group(1))], body)
    if SP in cset:
        # (after the rewrite: a guest write to sp is now `r29 = ...;`; sp
        # is never reloaded, so no copy has that form)
        body = re.sub(r"\br29 = ([^;]*);", r"r29 = \1; R(29).d[0] = r29;", body)
    decl = "    uint64_t %s;\n" % ", ".join("r%d = R(%d).d[0]" % (n, n)
                                          for n in cache)
    return head + sep + entry + decl + body
