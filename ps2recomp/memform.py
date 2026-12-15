"""The last pass over a function's C: its memory accesses in the forms of
ee_ops.h that need fewer instructions (EE_MEMFORM there).
PS2RECOMP_NO_MEMFORM turns it off."""
import os
import re

ACC = re.compile(r"\bee_(rd|wr)(8|16|32|64)\(ctx, r(\d+)"
                 r"(?: \+ 0x([0-9a-f]+)u)?(?=[,)])")
ENTRY = re.compile(r"    EE_FUNC_ENTRY\(.*\n")


def memform(text):
    if os.environ.get("PS2RECOMP_NO_MEMFORM"):
        return text
    used = []

    def acc(m):
        op = "ee_%s%s" % (m.group(1), m.group(2))
        b, o = int(m.group(3)), int(m.group(4) or "0", 16)
        used.append(b)
        if b == 29:
            return "%s_s(ram_, r29%s" % (op, " + 0x%xu" % o if o else "")
        if o >= 1 << 31:
            o -= 1 << 32
        return "%s_o(ctx, ram_, r%d, %d" % (op, b, o)
    text = ACC.sub(acc, text)
    if not used:
        return text
    m = ENTRY.search(text)
    return text[:m.end()] + "    uint8_t *const ram_ = ctx->ram;\n" + \
        text[m.end():]
