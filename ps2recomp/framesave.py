"""Callee-saved registers in C locals instead of the guest stack (a
performance pass that departs from exact emulation; PS2RECOMP_NO_FRAMESAVE
turns it off).

A function's prologue stores the callee-saved registers it uses (s0..s7,
fp) and ra to its frame (SQ / SD to sp+K) and its epilogue loads them back.
Under the EE calling convention a callee leaves s0..s7 and fp as it found
them, and ra matters only to the `jr ra` that the recompiled code already
turns into a C return. So such a register can live in a local of the
function's own ("home", ee_u128 h_N) for its whole body: ctx->r[N] keeps
the caller's value untouched, the prologue's store is dropped, and the
epilogue's load becomes a copy of ctx->r[N] (the caller's value, which the
store would have saved). Calls need not store a homed register to ctx nor
load it after: no callee reads or changes the local.

What departs from the PS2: the frame's save slots are not written (a
reader of the stack, such as a debugger's backtrace, sees stale words),
and a callee that broke the convention would not be seen.

A register is homed when:
  - it is stored to an sp slot only in the function's straight-line start
    (before any label, branch, call or return, and before the register is
    written), and loaded only from that slot, with the same width;
  - nothing else in the function reads or writes that slot by address;
  - sp changes only at the start and right before a return.
"""
import re

HOMEABLE = set(range(16, 24)) | {30, 31}
SLOT = re.compile(r"ee_(rd|wr)(8|16|32|64|128)\(ctx, R\(29\)\.w\[0\]"
                  r"(?: \+ (0x[0-9a-f]+)u)?(?=[,)])")
ST128 = re.compile(r"ee_wr128\(ctx, R\(29\)\.w\[0\](?: \+ (0x[0-9a-f]+)u)?, "
                   r"&R\((\d+)\)\);")
ST64 = re.compile(r"ee_wr64\(ctx, R\(29\)\.w\[0\](?: \+ (0x[0-9a-f]+)u)?, "
                  r"R\((\d+)\)\.d\[0\]\);")
LD128 = re.compile(r"ee_rd128\(ctx, R\(29\)\.w\[0\](?: \+ (0x[0-9a-f]+)u)?, "
                   r"&R\((\d+)\)\);")
LD64 = re.compile(r"R\((\d+)\)\.d\[0\] = ee_rd64\(ctx, R\(29\)\.w\[0\]"
                  r"(?: \+ (0x[0-9a-f]+)u)?\);")
CTRL = re.compile(r"\bgoto\b|\bif \(|\breturn;|\bf_[0-9a-f]{8}\(ctx\)|"
                  r"ee_call_indirect|ee_syscall|ee_break|ee_cop0_op|"
                  r"ee_bad_insn|\bswitch\b|^L_")


def framesave(text, entry_marker="EE_FUNC_ENTRY("):
    """(text with the homed registers' saves and restores rewritten, the
    set of homed registers)"""
    t = text.replace("\x01", "").replace("\x02", "")
    head, sep, body = t.partition(entry_marker)
    if not sep:
        return text, set()
    # sp: written at the start and just before returns only
    lines = body.split("\n")
    for i, l in enumerate(lines):
        for m in re.finditer(r"R\(29\)\.d\[0\] = ", l):
            first = not any(CTRL.search(x) or re.search(r"R\(29\)\.d\[0\] = ", x)
                            for x in lines[1:i])
            if not first and not l.rstrip().endswith("return;"):
                return text, set()
    if re.search(r"R\(29\)(?!\.w\[0\]|\.d\[0\] = )|"
                 r"R\(29\)\.w\[0\] [-+] (?!0x)", body):
        return text, set()
    # the slots: who stores, who loads, anything else
    slots = {}
    for m in SLOT.finditer(body):
        k = int(m.group(3) or "0", 16)
        slots.setdefault(k, []).append(m.start())
    st, ld = {}, {}
    for rx, kind, w in ((ST128, "st", 128), (ST64, "st", 64)):
        for m in rx.finditer(body):
            k, n = int(m.group(1) or "0", 16), int(m.group(2))
            st.setdefault(k, []).append((n, w, m.start()))
    for m in LD128.finditer(body):
        k, n = int(m.group(1) or "0", 16), int(m.group(2))
        ld.setdefault(k, []).append((n, 128, m.start()))
    for m in LD64.finditer(body):
        k, n = int(m.group(2) or "0", 16), int(m.group(1))
        ld.setdefault(k, []).append((n, 64, m.start()))
    # sp + K taken as an address (a pointer into the frame)
    taken = set(int(m.group(1), 16) for m in re.finditer(
        r"EE_S32\(R\(29\)\.w\[0\] \+ (0x[0-9a-f]+)u\)", body))
    # the straight-line start: up to the first control transfer or label
    start_end = len(body)
    pos = 0
    for l in lines[1:]:
        pos = body.index(l, pos) if l else pos
        if CTRL.search(l.strip()) or l.startswith("L_"):
            start_end = pos
            break
    homed = {}
    for k, ss in st.items():
        if len(ss) != 1 or k in taken:
            continue
        n, w, p = ss[0]
        if n not in HOMEABLE or p >= start_end:
            continue
        ls = ld.get(k, [])
        if len(slots[k]) != 1 + len(ls):
            continue                    # another access to the slot
        if any(x[0] != n or x[1] != w for x in ls):
            continue
        # n not written before its store
        if re.search(r"R\(%d\)(\.d\[0\])? = |&R\(%d\)\)" % (n, n),
                     body[:p].replace("&R(%d));" % n, "")):
            continue
        if n in homed:
            del homed[n]
            continue
        homed[n] = (k, w)
    if not homed:
        return text, set()
    # rewrite: drop the stores, loads copy the caller's value from ctx
    for n, (k, w) in homed.items():
        off = "" if k == 0 else " + 0x%08xu" % k
        if w == 128:
            body = body.replace("ee_wr128(ctx, R(29).w[0]%s, &R(%d));"
                                % (off, n), "", 1)
            body = body.replace("ee_rd128(ctx, R(29).w[0]%s, &R(%d));"
                                % (off, n), "R(%d) = ctx->r[%d];" % (n, n))
        else:
            body = body.replace("ee_wr64(ctx, R(29).w[0]%s, R(%d).d[0]);"
                                % (off, n), "", 1)
            body = body.replace("R(%d).d[0] = ee_rd64(ctx, R(29).w[0]%s);"
                                % (n, off),
                                "R(%d).d[0] = ctx->r[%d].d[0];" % (n, n))
    return head + sep + body, set(homed)
