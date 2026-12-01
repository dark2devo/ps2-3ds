"""R5900 (PS2 Emotion Engine) instruction decoder for ps2recomp.

decode(word) -> (name, kind). `name` is the mnemonic the code generator
keys on (COP2 forms are spelled "vadd.bc", "vmula.q", ...); `kind` says how
the instruction transfers control. Decoding depends on the word only, so the
result is memoised: the whole SLUS_209.40 text decodes in well under a
second.

Coverage: the whole EE user instruction set -- MIPS I-III integer (no
dmult/ddiv, which the R5900 lacks), the EE's three-operand mult, the second
pipeline (mult1/div1/madd1/mfhi1...), all of MMI0-3, COP0 (mfc0/mtc0/bc0,
eret/ei/di/tlb*), COP1 single precision with the EE's ACC forms, and COP2
(VU0 macro mode, every upper and lower instruction plus the transfers).
Anything else decodes as "invalid".
"""

# kinds
K_NORMAL = 0
K_BRANCH = 1        # conditional (or always-taken beq/bgez) relative branch
K_LIKELY = 2        # branch-likely: delay slot annulled when not taken
K_J = 3             # j
K_JAL = 4           # jal
K_JR = 5            # jr
K_JALR = 6          # jalr
K_BAL = 7           # bltzal/bgezal: conditional relative call
K_BAL_LIKELY = 8    # bltzall/bgezall
K_ERET = 9          # eret: ends the path
K_INVALID = 10

CTI = (K_BRANCH, K_LIKELY, K_J, K_JAL, K_JR, K_JALR, K_BAL, K_BAL_LIKELY,
       K_ERET)          # control-transfer kinds (all but eret have a delay slot)

REG = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
       "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
       "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
       "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]

OPS = {
    0x02: "j", 0x03: "jal", 0x04: "beq", 0x05: "bne", 0x06: "blez",
    0x07: "bgtz", 0x08: "addi", 0x09: "addiu", 0x0a: "slti", 0x0b: "sltiu",
    0x0c: "andi", 0x0d: "ori", 0x0e: "xori", 0x0f: "lui",
    0x14: "beql", 0x15: "bnel", 0x16: "blezl", 0x17: "bgtzl",
    0x18: "daddi", 0x19: "daddiu", 0x1a: "ldl", 0x1b: "ldr",
    0x1e: "lq", 0x1f: "sq",
    0x20: "lb", 0x21: "lh", 0x22: "lwl", 0x23: "lw", 0x24: "lbu",
    0x25: "lhu", 0x26: "lwr", 0x27: "lwu", 0x28: "sb", 0x29: "sh",
    0x2a: "swl", 0x2b: "sw", 0x2c: "sdl", 0x2d: "sdr", 0x2e: "swr",
    0x2f: "cache", 0x31: "lwc1", 0x33: "pref", 0x36: "lqc2", 0x37: "ld",
    0x39: "swc1", 0x3e: "sqc2", 0x3f: "sd",
}
SPECIAL = {
    0x00: "sll", 0x02: "srl", 0x03: "sra", 0x04: "sllv", 0x06: "srlv",
    0x07: "srav", 0x08: "jr", 0x09: "jalr", 0x0a: "movz", 0x0b: "movn",
    0x0c: "syscall", 0x0d: "break", 0x0f: "sync", 0x10: "mfhi",
    0x11: "mthi", 0x12: "mflo", 0x13: "mtlo", 0x14: "dsllv",
    0x16: "dsrlv", 0x17: "dsrav", 0x18: "mult", 0x19: "multu",
    0x1a: "div", 0x1b: "divu",
    0x20: "add", 0x21: "addu", 0x22: "sub",
    0x23: "subu", 0x24: "and", 0x25: "or", 0x26: "xor", 0x27: "nor",
    0x28: "mfsa", 0x29: "mtsa",
    0x2a: "slt", 0x2b: "sltu", 0x2c: "dadd", 0x2d: "daddu", 0x2e: "dsub",
    0x2f: "dsubu", 0x30: "tge", 0x31: "tgeu", 0x32: "tlt", 0x33: "tltu",
    0x34: "teq", 0x36: "tne",
    0x38: "dsll", 0x3a: "dsrl", 0x3b: "dsra",
    0x3c: "dsll32", 0x3e: "dsrl32", 0x3f: "dsra32",
}
REGIMM = {0x00: "bltz", 0x01: "bgez", 0x02: "bltzl", 0x03: "bgezl",
          0x08: "tgei", 0x09: "tgeiu", 0x0a: "tlti", 0x0b: "tltiu",
          0x0c: "teqi", 0x0e: "tnei",
          0x10: "bltzal", 0x11: "bgezal", 0x12: "bltzall", 0x13: "bgezall",
          0x18: "mtsab", 0x19: "mtsah"}
MMI = {
    0x00: "madd", 0x01: "maddu", 0x04: "plzcw",
    0x10: "mfhi1", 0x11: "mthi1", 0x12: "mflo1", 0x13: "mtlo1",
    0x18: "mult1", 0x19: "multu1", 0x1a: "div1", 0x1b: "divu1",
    0x20: "madd1", 0x21: "maddu1",
    0x34: "psllh", 0x36: "psrlh", 0x37: "psrah",
    0x3c: "psllw", 0x3e: "psrlw", 0x3f: "psraw",
}
MMI0 = {
    0x00: "paddw", 0x01: "psubw", 0x02: "pcgtw", 0x03: "pmaxw",
    0x04: "paddh", 0x05: "psubh", 0x06: "pcgth", 0x07: "pmaxh",
    0x08: "paddb", 0x09: "psubb", 0x0a: "pcgtb",
    0x10: "paddsw", 0x11: "psubsw", 0x12: "pextlw", 0x13: "ppacw",
    0x14: "paddsh", 0x15: "psubsh", 0x16: "pextlh", 0x17: "ppach",
    0x18: "paddsb", 0x19: "psubsb", 0x1a: "pextlb", 0x1b: "ppacb",
    0x1e: "pext5", 0x1f: "ppac5",
}
MMI1 = {
    0x01: "pabsw", 0x02: "pceqw", 0x03: "pminw",
    0x04: "padsbh", 0x05: "pabsh", 0x06: "pceqh", 0x07: "pminh",
    0x0a: "pceqb",
    0x10: "padduw", 0x11: "psubuw", 0x12: "pextuw",
    0x14: "padduh", 0x15: "psubuh", 0x16: "pextuh",
    0x18: "paddub", 0x19: "psubub", 0x1a: "pextub", 0x1b: "qfsrv",
}
MMI2 = {
    0x00: "pmaddw", 0x02: "psllvw", 0x03: "psrlvw", 0x04: "pmsubw",
    0x08: "pmfhi", 0x09: "pmflo", 0x0a: "pinth", 0x0c: "pmultw",
    0x0d: "pdivw", 0x0e: "pcpyld",
    0x10: "pmaddh", 0x11: "phmadh", 0x12: "pand", 0x13: "pxor",
    0x14: "pmsubh", 0x15: "phmsbh", 0x1a: "pexeh", 0x1b: "prevh",
    0x1c: "pmulth", 0x1d: "pdivbw", 0x1e: "pexew", 0x1f: "prot3w",
}
MMI3 = {
    0x00: "pmadduw", 0x03: "psravw", 0x08: "pmthi", 0x09: "pmtlo",
    0x0a: "pinteh", 0x0c: "pmultuw", 0x0d: "pdivuw", 0x0e: "pcpyud",
    0x12: "por", 0x13: "pnor", 0x1a: "pexch", 0x1b: "pcpyh",
    0x1e: "pexcw",
}
PMFHL = {0: "pmfhl.lw", 1: "pmfhl.uw", 2: "pmfhl.slw", 3: "pmfhl.lh",
         4: "pmfhl.sh"}
COP1_S = {
    0x00: "add.s", 0x01: "sub.s", 0x02: "mul.s", 0x03: "div.s",
    0x04: "sqrt.s", 0x05: "abs.s", 0x06: "mov.s", 0x07: "neg.s",
    0x16: "rsqrt.s", 0x18: "adda.s", 0x19: "suba.s", 0x1a: "mula.s",
    0x1c: "madd.s", 0x1d: "msub.s", 0x1e: "madda.s", 0x1f: "msuba.s",
    0x24: "cvt.w.s", 0x28: "max.s", 0x29: "min.s",
}
# c.cond.s: the EE implements only F, EQ, LT and LE; the other twelve
# condition encodings decode as invalid.
COP1_S.update({0x30: "c.f.s", 0x32: "c.eq.s", 0x34: "c.lt.s", 0x36: "c.le.s"})
COP1_W = {0x20: "cvt.s.w"}

BC = "xyzw"


def _vu_base():
    t = {}
    for i, n in enumerate(("vadd", "vsub", "vmadd", "vmsub", "vmax",
                           "vmini", "vmul")):
        for b in range(4):
            t[i * 4 + b] = n + ".bc"
    t.update({0x1c: "vmul.q", 0x1d: "vmax.i", 0x1e: "vmul.i",
              0x1f: "vmini.i", 0x20: "vadd.q", 0x21: "vmadd.q",
              0x22: "vadd.i", 0x23: "vmadd.i", 0x24: "vsub.q",
              0x25: "vmsub.q", 0x26: "vsub.i", 0x27: "vmsub.i",
              0x28: "vadd", 0x29: "vmadd", 0x2a: "vmul", 0x2b: "vmax",
              0x2c: "vsub", 0x2d: "vmsub", 0x2e: "vopmsub", 0x2f: "vmini",
              0x30: "viadd", 0x31: "visub", 0x32: "viaddi", 0x34: "viand",
              0x35: "vior", 0x38: "vcallms", 0x39: "vcallmsr"})
    return t


def _vu_special():
    t = {}
    for i, n in enumerate(("vadda", "vsuba", "vmadda", "vmsuba")):
        for b in range(4):
            t[i * 4 + b] = n + ".bc"
    for i, q in enumerate(("0", "4", "12", "15")):
        t[0x10 + i] = "vitof" + q
        t[0x14 + i] = "vftoi" + q
    for b in range(4):
        t[0x18 + b] = "vmula.bc"
    t.update({0x1c: "vmula.q", 0x1d: "vabs", 0x1e: "vmula.i",
              0x1f: "vclipw", 0x20: "vadda.q", 0x21: "vmadda.q",
              0x22: "vadda.i", 0x23: "vmadda.i", 0x24: "vsuba.q",
              0x25: "vmsuba.q", 0x26: "vsuba.i", 0x27: "vmsuba.i",
              0x28: "vadda", 0x29: "vmadda", 0x2a: "vmula", 0x2c: "vsuba",
              0x2d: "vmsuba", 0x2e: "vopmula", 0x2f: "vnop", 0x30: "vmove",
              0x31: "vmr32", 0x34: "vlqi", 0x35: "vsqi", 0x36: "vlqd",
              0x37: "vsqd", 0x38: "vdiv", 0x39: "vsqrt", 0x3a: "vrsqrt",
              0x3b: "vwaitq", 0x3c: "vmtir", 0x3d: "vmfir", 0x3e: "vilwr",
              0x3f: "viswr", 0x40: "vrnext", 0x41: "vrget", 0x42: "vrinit",
              0x43: "vrxor"})
    return t


VU_BASE = _vu_base()
VU_SPECIAL = _vu_special()

_BRANCH_OPS = {"beq": K_BRANCH, "bne": K_BRANCH, "blez": K_BRANCH,
               "bgtz": K_BRANCH, "beql": K_LIKELY, "bnel": K_LIKELY,
               "blezl": K_LIKELY, "bgtzl": K_LIKELY,
               "bltz": K_BRANCH, "bgez": K_BRANCH, "bltzl": K_LIKELY,
               "bgezl": K_LIKELY, "bltzal": K_BAL, "bgezal": K_BAL,
               "bltzall": K_BAL_LIKELY, "bgezall": K_BAL_LIKELY,
               "bc0f": K_BRANCH, "bc0t": K_BRANCH, "bc0fl": K_LIKELY,
               "bc0tl": K_LIKELY, "bc1f": K_BRANCH, "bc1t": K_BRANCH,
               "bc1fl": K_LIKELY, "bc1tl": K_LIKELY, "bc2f": K_BRANCH,
               "bc2t": K_BRANCH, "bc2fl": K_LIKELY, "bc2tl": K_LIKELY,
               "j": K_J, "jal": K_JAL, "jr": K_JR, "jalr": K_JALR,
               "eret": K_ERET}


def _name(w):
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    rd, sa, fn = (w >> 11) & 31, (w >> 6) & 31, w & 63
    if op == 0:
        n = SPECIAL.get(fn)
        if n == "jr" and (rt or rd or sa):
            return None
        return n
    if op == 1:
        return REGIMM.get(rt)
    if op == 0x10:                                  # COP0
        if rs == 0:
            return "mfc0"
        if rs == 4:
            return "mtc0"
        if rs == 8:
            return ("bc0f", "bc0t", "bc0fl", "bc0tl")[rt] if rt < 4 else None
        if rs == 0x10:
            return {0x01: "tlbr", 0x02: "tlbwi", 0x06: "tlbwr",
                    0x08: "tlbp", 0x18: "eret", 0x38: "ei",
                    0x39: "di"}.get(fn)
        return None
    if op == 0x11:                                  # COP1
        if rs == 0:
            return "mfc1"
        if rs == 2:
            return "cfc1"
        if rs == 4:
            return "mtc1"
        if rs == 6:
            return "ctc1"
        if rs == 8:
            return ("bc1f", "bc1t", "bc1fl", "bc1tl")[rt] if rt < 4 else None
        if rs == 0x10:
            return COP1_S.get(fn)
        if rs == 0x14:
            return COP1_W.get(fn)
        return None
    if op == 0x12:                                  # COP2
        if not (w >> 25) & 1:
            if rs == 1:
                return "qmfc2"
            if rs == 2:
                return "cfc2"
            if rs == 5:
                return "qmtc2"
            if rs == 6:
                return "ctc2"
            if rs == 8:
                return ("bc2f", "bc2t", "bc2fl", "bc2tl")[rt] if rt < 4 else None
            return None
        if fn >= 0x3c:
            return VU_SPECIAL.get((w & 3) | ((w >> 4) & 0x7c))
        return VU_BASE.get(fn)
    if op == 0x1c:                                  # MMI
        if fn == 0x08:
            return MMI0.get(sa)
        if fn == 0x28:
            return MMI1.get(sa)
        if fn == 0x09:
            return MMI2.get(sa)
        if fn == 0x29:
            return MMI3.get(sa)
        if fn == 0x30:
            return PMFHL.get(sa)
        if fn == 0x31:
            return "pmthl.lw" if sa == 0 else None
        return MMI.get(fn)
    return OPS.get(op)


_cache = {}


def decode(w):
    """word -> (name, kind); unknown encodings give ("invalid", K_INVALID)."""
    r = _cache.get(w)
    if r is None:
        n = _name(w)
        if n is None:
            r = ("invalid", K_INVALID)
        else:
            r = (n, _BRANCH_OPS.get(n, K_NORMAL))
        _cache[w] = r
    return r


def simm16(w):
    i = w & 0xFFFF
    return i - 0x10000 if i & 0x8000 else i


def branch_target(w, pc):
    return (pc + 4 + (simm16(w) << 2)) & 0xFFFFFFFF


def jump_target(w, pc):
    return ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)


def is_unconditional_branch(name, w):
    """beq x,x / bgez zero: always taken (b / bal-style idioms)."""
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if name == "beq" and rs == rt:
        return True
    if name in ("bgez", "bgezl") and rs == 0:
        return True
    return False


def disasm(w, pc=0):
    """A short text form, for comments in the generated C and for reports."""
    name, kind = decode(w)
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    rd, sa = (w >> 11) & 31, (w >> 6) & 31
    if w == 0:
        return "nop"
    if kind in (K_BRANCH, K_LIKELY, K_BAL, K_BAL_LIKELY):
        return "%s %s,%s,0x%08x" % (name, REG[rs], REG[rt], branch_target(w, pc))
    if kind in (K_J, K_JAL):
        return "%s 0x%08x" % (name, jump_target(w, pc))
    if name in ("jr", "jalr"):
        return "%s %s" % (name, REG[rs]) + (",%s" % REG[rd] if name == "jalr" else "")
    op = w >> 26
    if op in (0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29,
              0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x37, 0x3f, 0x1a, 0x1b, 0x1e,
              0x1f):
        return "%s %s,%d(%s)" % (name, REG[rt], simm16(w), REG[rs])
    if op in (0x31, 0x39):
        return "%s $f%d,%d(%s)" % (name, rt, simm16(w), REG[rs])
    if op in (0x36, 0x3e):
        return "%s vf%d,%d(%s)" % (name, rt, simm16(w), REG[rs])
    if op in (0x08, 0x09, 0x0a, 0x0b, 0x18, 0x19):
        return "%s %s,%s,%d" % (name, REG[rt], REG[rs], simm16(w))
    if op in (0x0c, 0x0d, 0x0e):
        return "%s %s,%s,0x%x" % (name, REG[rt], REG[rs], w & 0xFFFF)
    if op == 0x0f:
        return "lui %s,0x%x" % (REG[rt], w & 0xFFFF)
    if op in (0, 0x1c):
        return "%s %s,%s,%s,%d" % (name, REG[rd], REG[rs], REG[rt], sa)
    return "%s 0x%08x" % (name, w)
