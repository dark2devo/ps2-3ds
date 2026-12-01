"""A tiny R5900 assembler for ps2recomp's tests.

    words = assemble('''
        addiu v0, zero, 3
    loop:
        addiu v0, v0, -1
        bne   v0, zero, loop
        nop
        jr    ra
        nop
    ''', base=0x100000)

Labels end in ':'; `sym` maps extra names (other test functions, data) to
addresses. Operands: GPR names or $n, fN for COP1, vfN[xyzw] for VU0, plain
or hex integers, `off(reg)`. VU0 ops take their dest mask as a suffix
(vmul.xyz) and broadcast forms are spelled vmulx / vaddy... with the field on
the last operand as written by the EE assembler (vf3x). Only what the tests
need is here; an unknown mnemonic raises.
"""
import re

REGS = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
        "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
        "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]
RIDX = {n: i for i, n in enumerate(REGS)}
RIDX["s8"] = 30

SPECIAL = {"sll": 0, "srl": 2, "sra": 3, "sllv": 4, "srlv": 6, "srav": 7,
           "jr": 8, "jalr": 9, "movz": 10, "movn": 11, "syscall": 12,
           "break": 13, "sync": 15, "mfhi": 16, "mthi": 17, "mflo": 18,
           "mtlo": 19, "dsllv": 20, "dsrlv": 22, "dsrav": 23, "mult": 24,
           "multu": 25, "div": 26, "divu": 27, "add": 32, "addu": 33,
           "sub": 34, "subu": 35, "and": 36, "or": 37, "xor": 38, "nor": 39,
           "mfsa": 40, "mtsa": 41, "slt": 42, "sltu": 43, "dadd": 44,
           "daddu": 45, "dsub": 46, "dsubu": 47, "dsll": 56, "dsrl": 58,
           "dsra": 59, "dsll32": 60, "dsrl32": 62, "dsra32": 63}
IMM = {"addi": 8, "addiu": 9, "slti": 10, "sltiu": 11, "andi": 12, "ori": 13,
       "xori": 14, "daddi": 24, "daddiu": 25}
MEM = {"ldl": 26, "ldr": 27, "lq": 30, "sq": 31, "lb": 32, "lh": 33,
       "lwl": 34, "lw": 35, "lbu": 36, "lhu": 37, "lwr": 38, "lwu": 39,
       "sb": 40, "sh": 41, "swl": 42, "sw": 43, "sdl": 44, "sdr": 45,
       "swr": 46, "lwc1": 49, "lqc2": 54, "ld": 55, "swc1": 57, "sqc2": 62,
       "sd": 63}
BR2 = {"beq": 4, "bne": 5, "beql": 20, "bnel": 21}
BR1 = {"blez": 6, "bgtz": 7, "blezl": 22, "bgtzl": 23}
REGIMM = {"bltz": 0, "bgez": 1, "bltzl": 2, "bgezl": 3, "bltzal": 16,
          "bgezal": 17, "bltzall": 18, "bgezall": 19}
MMI_FN = {"madd": 0, "maddu": 1, "plzcw": 4, "mfhi1": 16, "mthi1": 17,
          "mflo1": 18, "mtlo1": 19, "mult1": 24, "multu1": 25, "div1": 26,
          "divu1": 27, "madd1": 32, "maddu1": 33, "psllh": 52, "psrlh": 54,
          "psrah": 55, "psllw": 60, "psrlw": 62, "psraw": 63}
MMI_SUB = {}
for _fn, _tab in ((8, {"paddw": 0, "psubw": 1, "pcgtw": 2, "pmaxw": 3,
                       "paddh": 4, "psubh": 5, "pcgth": 6, "pmaxh": 7,
                       "paddb": 8, "psubb": 9, "pcgtb": 10, "paddsw": 16,
                       "psubsw": 17, "pextlw": 18, "ppacw": 19,
                       "paddsh": 20, "psubsh": 21, "pextlh": 22,
                       "ppach": 23, "paddsb": 24, "psubsb": 25,
                       "pextlb": 26, "ppacb": 27, "pext5": 30,
                       "ppac5": 31}),
                  (40, {"pabsw": 1, "pceqw": 2, "pminw": 3, "padsbh": 4,
                        "pabsh": 5, "pceqh": 6, "pminh": 7, "pceqb": 10,
                        "padduw": 16, "psubuw": 17, "pextuw": 18,
                        "padduh": 20, "psubuh": 21, "pextuh": 22,
                        "paddub": 24, "psubub": 25, "pextub": 26,
                        "qfsrv": 27}),
                  (9, {"pmaddw": 0, "psllvw": 2, "psrlvw": 3, "pmsubw": 4,
                       "pmfhi": 8, "pmflo": 9, "pinth": 10, "pmultw": 12,
                       "pdivw": 13, "pcpyld": 14, "pmaddh": 16,
                       "phmadh": 17, "pand": 18, "pxor": 19, "pmsubh": 20,
                       "phmsbh": 21, "pexeh": 26, "prevh": 27,
                       "pmulth": 28, "pdivbw": 29, "pexew": 30,
                       "prot3w": 31}),
                  (41, {"pmadduw": 0, "psravw": 3, "pmthi": 8, "pmtlo": 9,
                        "pinteh": 10, "pmultuw": 12, "pdivuw": 13,
                        "pcpyud": 14, "por": 18, "pnor": 19, "pexch": 26,
                        "pcpyh": 27, "pexcw": 30})):
    for _n, _sa in _tab.items():
        MMI_SUB[_n] = (_fn, _sa)
# rd, rt forms (rs = 0)
MMI_RD_RT = {"pabsw", "pabsh", "pext5", "ppac5", "pcpyh", "pexeh", "prevh",
             "pexch", "pexew", "pexcw", "prot3w"}
COP1_S = {"add.s": 0, "sub.s": 1, "mul.s": 2, "div.s": 3, "sqrt.s": 4,
          "abs.s": 5, "mov.s": 6, "neg.s": 7, "rsqrt.s": 22, "adda.s": 24,
          "suba.s": 25, "mula.s": 26, "madd.s": 28, "msub.s": 29,
          "madda.s": 30, "msuba.s": 31, "cvt.w.s": 36, "max.s": 40,
          "min.s": 41, "c.f.s": 48, "c.eq.s": 50, "c.lt.s": 52,
          "c.le.s": 54}
VU_BC = {"vadd": 0, "vsub": 1, "vmadd": 2, "vmsub": 3, "vmax": 4,
         "vmini": 5, "vmul": 6}
VU_FT = {"vadd": 0x28, "vmadd": 0x29, "vmul": 0x2a, "vmax": 0x2b,
         "vsub": 0x2c, "vmsub": 0x2d, "vopmsub": 0x2e, "vmini": 0x2f}
VU_Q = {"vmulq": 0x1c, "vaddq": 0x20, "vmaddq": 0x21, "vsubq": 0x24,
        "vmsubq": 0x25, "vmuli": 0x1e, "vaddi": 0x22, "vmaddi": 0x23,
        "vsubi": 0x26, "vmsubi": 0x27, "vmaxi": 0x1d, "vminii": 0x1f}
VU_ACC_BC = {"vadda": 0, "vsuba": 1, "vmadda": 2, "vmsuba": 3}
VU_ACC_FT = {"vadda": 0x28, "vmadda": 0x29, "vmula": 0x2a, "vsuba": 0x2c,
             "vmsuba": 0x2d, "vopmula": 0x2e}
VU_CVT = {"vitof0": 0x10, "vitof4": 0x11, "vitof12": 0x12, "vitof15": 0x13,
          "vftoi0": 0x14, "vftoi4": 0x15, "vftoi12": 0x16, "vftoi15": 0x17,
          "vabs": 0x1d, "vmove": 0x30, "vmr32": 0x31}


class AsmError(Exception):
    pass


def reg(s):
    s = s.strip()
    if s.startswith("$"):
        s = s[1:]
        if s.isdigit():
            return int(s)
    if s in RIDX:
        return RIDX[s]
    raise AsmError("bad register %r" % s)


def freg(s):
    s = s.strip()
    if not re.match(r"^\$?f\d+$", s):
        raise AsmError("bad fpr %r" % s)
    return int(s.lstrip("$f"))


def vreg(s):
    """vfN or vfNx -> (N, lane or None)"""
    m = re.match(r"^vf(\d+)([xyzw]?)$", s.strip())
    if not m:
        raise AsmError("bad vf %r" % s)
    return int(m.group(1)), ("xyzw".index(m.group(2)) if m.group(2) else None)


def num(s, sym):
    s = s.strip()
    if s in sym:
        return sym[s]
    return int(s, 0)


def memop(s, sym):
    m = re.match(r"^(.*)\((.*)\)$", s.strip())
    if not m:
        raise AsmError("bad memory operand %r" % s)
    off = m.group(1).strip()
    return (num(off, sym) if off else 0), reg(m.group(2))


def dest(sfx):
    m = 0
    for c in sfx:
        m |= 8 >> "xyzw".index(c)
    return m


def r_type(rs, rt, rd, sa, fn, op=0):
    return (op << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | fn


def i_type(op, rs, rt, imm):
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def one(mn, ops, pc, sym):
    """Encode one instruction at pc."""
    def rel(label):
        t = num(label, sym)
        d = (t - pc - 4)
        if d & 3:
            raise AsmError("misaligned branch")
        return (d >> 2) & 0xFFFF

    if mn == "nop":
        return 0
    if mn in ("move",):
        return r_type(reg(ops[1]), 0, reg(ops[0]), 0, 45)       # daddu
    if mn == "li":
        v = num(ops[1], sym)
        return i_type(9, 0, reg(ops[0]), v)
    if mn == "b":
        return i_type(4, 0, 0, rel(ops[0]))
    if mn in SPECIAL:
        fn = SPECIAL[mn]
        if mn in ("sll", "srl", "sra", "dsll", "dsrl", "dsra", "dsll32",
                  "dsrl32", "dsra32"):
            return r_type(0, reg(ops[1]), reg(ops[0]), num(ops[2], sym), fn)
        if mn in ("sllv", "srlv", "srav", "dsllv", "dsrlv", "dsrav"):
            return r_type(reg(ops[2]), reg(ops[1]), reg(ops[0]), 0, fn)
        if mn == "jr":
            return r_type(reg(ops[0]), 0, 0, 0, fn)
        if mn == "jalr":
            if len(ops) == 1:
                return r_type(reg(ops[0]), 0, 31, 0, fn)
            return r_type(reg(ops[1]), 0, reg(ops[0]), 0, fn)
        if mn in ("syscall", "break"):
            return ((num(ops[0], sym) if ops else 0) << 6) | fn
        if mn == "sync":
            return fn
        if mn in ("mfhi", "mflo", "mfsa"):
            return r_type(0, 0, reg(ops[0]), 0, fn)
        if mn in ("mthi", "mtlo", "mtsa"):
            return r_type(reg(ops[0]), 0, 0, 0, fn)
        if mn in ("mult", "multu", "div", "divu"):
            if len(ops) == 3:
                return r_type(reg(ops[1]), reg(ops[2]), reg(ops[0]), 0, fn)
            return r_type(reg(ops[0]), reg(ops[1]), 0, 0, fn)
        return r_type(reg(ops[1]), reg(ops[2]), reg(ops[0]), 0, fn)
    if mn in IMM:
        return i_type(IMM[mn], reg(ops[1]), reg(ops[0]), num(ops[2], sym))
    if mn == "lui":
        return i_type(15, 0, reg(ops[0]), num(ops[1], sym))
    if mn in MEM:
        off, base = memop(ops[1], sym)
        if mn in ("lwc1", "swc1"):
            t = freg(ops[0])
        elif mn in ("lqc2", "sqc2"):
            t = vreg(ops[0])[0]
        else:
            t = reg(ops[0])
        return i_type(MEM[mn], base, t, off)
    if mn in BR2:
        return i_type(BR2[mn], reg(ops[0]), reg(ops[1]), rel(ops[2]))
    if mn in BR1:
        return i_type(BR1[mn], reg(ops[0]), 0, rel(ops[1]))
    if mn in REGIMM:
        return i_type(1, reg(ops[0]), REGIMM[mn], rel(ops[1]))
    if mn == "mtsab":
        return i_type(1, reg(ops[0]), 0x18, num(ops[1], sym))
    if mn == "mtsah":
        return i_type(1, reg(ops[0]), 0x19, num(ops[1], sym))
    if mn in ("j", "jal"):
        t = num(ops[0], sym)
        return ((2 if mn == "j" else 3) << 26) | ((t >> 2) & 0x03FFFFFF)
    if mn in MMI_FN:
        fn = MMI_FN[mn]
        if mn in ("mfhi1", "mflo1"):
            return r_type(0, 0, reg(ops[0]), 0, fn, 0x1c)
        if mn in ("mthi1", "mtlo1"):
            return r_type(reg(ops[0]), 0, 0, 0, fn, 0x1c)
        if mn in ("psllh", "psrlh", "psrah", "psllw", "psrlw", "psraw"):
            return r_type(0, reg(ops[1]), reg(ops[0]), num(ops[2], sym), fn,
                          0x1c)
        if mn == "plzcw":
            return r_type(reg(ops[1]), 0, reg(ops[0]), 0, fn, 0x1c)
        if mn in ("div1", "divu1") or len(ops) == 2:
            return r_type(reg(ops[0]), reg(ops[1]), 0, 0, fn, 0x1c)
        return r_type(reg(ops[1]), reg(ops[2]), reg(ops[0]), 0, fn, 0x1c)
    if mn in MMI_SUB:
        fn, sa = MMI_SUB[mn]
        if mn in ("pmfhi", "pmflo"):
            return r_type(0, 0, reg(ops[0]), sa, fn, 0x1c)
        if mn in ("pmthi", "pmtlo"):
            return r_type(reg(ops[0]), 0, 0, sa, fn, 0x1c)
        if mn in ("pdivw", "pdivuw", "pdivbw"):
            return r_type(reg(ops[0]), reg(ops[1]), 0, sa, fn, 0x1c)
        if mn in MMI_RD_RT:
            return r_type(0, reg(ops[1]), reg(ops[0]), sa, fn, 0x1c)
        return r_type(reg(ops[1]), reg(ops[2]), reg(ops[0]), sa, fn, 0x1c)
    if mn.startswith("pmfhl."):
        sa = ("lw", "uw", "slw", "lh", "sh").index(mn[6:])
        return r_type(0, 0, reg(ops[0]), sa, 0x30, 0x1c)
    if mn == "pmthl.lw":
        return r_type(reg(ops[0]), 0, 0, 0, 0x31, 0x1c)
    # COP1
    if mn in ("mfc1", "mtc1"):
        return (0x11 << 26) | ((0 if mn == "mfc1" else 4) << 21) | \
            (reg(ops[0]) << 16) | (freg(ops[1]) << 11)
    if mn in ("cfc1", "ctc1"):
        return (0x11 << 26) | ((2 if mn == "cfc1" else 6) << 21) | \
            (reg(ops[0]) << 16) | (num(ops[1], sym) << 11)
    if mn in ("bc1f", "bc1t", "bc1fl", "bc1tl"):
        return (0x11 << 26) | (8 << 21) | \
            (("bc1f", "bc1t", "bc1fl", "bc1tl").index(mn) << 16) | rel(ops[0])
    if mn == "cvt.s.w":
        return (0x11 << 26) | (0x14 << 21) | (freg(ops[1]) << 11) | \
            (freg(ops[0]) << 6) | 0x20
    if mn in COP1_S:
        fn = COP1_S[mn]
        base = (0x11 << 26) | (0x10 << 21) | fn
        if mn.startswith("c."):
            return base | (freg(ops[1]) << 16) | (freg(ops[0]) << 11)
        if mn in ("adda.s", "suba.s", "mula.s", "madda.s", "msuba.s"):
            return base | (freg(ops[1]) << 16) | (freg(ops[0]) << 11)
        if mn == "sqrt.s":
            return base | (freg(ops[1]) << 16) | (freg(ops[0]) << 6)
        if mn in ("abs.s", "mov.s", "neg.s", "cvt.w.s"):
            return base | (freg(ops[1]) << 11) | (freg(ops[0]) << 6)
        return base | (freg(ops[2]) << 16) | (freg(ops[1]) << 11) | \
            (freg(ops[0]) << 6)
    # COP2
    if mn in ("qmfc2", "qmtc2", "cfc2", "ctc2"):
        rs = {"qmfc2": 1, "cfc2": 2, "qmtc2": 5, "ctc2": 6}[mn]
        if mn in ("cfc2", "ctc2"):
            m = re.match(r"^vi(\d+)$", ops[1].strip())
            fs = int(m.group(1))
        else:
            fs = vreg(ops[1])[0]
        return (0x12 << 26) | (rs << 21) | (reg(ops[0]) << 16) | (fs << 11)
    base_mn, _, sfx = mn.partition(".")
    co = (0x12 << 26) | (1 << 25)
    if base_mn in ("vnop", "vwaitq"):
        return co | (0x2ff if base_mn == "vnop" else 0x3bf)
    if base_mn in ("vdiv", "vrsqrt"):
        fs, fsf = vreg(ops[0])
        ft, ftf = vreg(ops[1])
        return co | (ftf << 23) | (fsf << 21) | (ft << 16) | (fs << 11) | \
            (0x3bc if base_mn == "vdiv" else 0x3be)
    if base_mn == "vsqrt":
        ft, ftf = vreg(ops[0])
        return co | (ftf << 23) | (ft << 16) | 0x3bd
    if base_mn == "vclipw":
        fs, _ = vreg(ops[0])
        ft, _ = vreg(ops[1])
        return co | (0xE << 21) | (ft << 16) | (fs << 11) | 0x1ff
    dm = dest(sfx) << 21
    if base_mn == "vopmula":
        fs, ft = vreg(ops[1])[0], vreg(ops[2])[0]
        return co | dm | (ft << 16) | (fs << 11) | 0x2fe
    if base_mn in VU_CVT:
        ft, fs = vreg(ops[0])[0], vreg(ops[1])[0]
        idx = VU_CVT[base_mn]
        return co | dm | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | \
            0x3c | (idx & 3)
    if len(base_mn) >= 5 and base_mn[:-1] in VU_BC and base_mn[-1] in "xyzw" \
            and ops[0].strip() != "ACC":
        fd, fs = vreg(ops[0])[0], vreg(ops[1])[0]
        ft, _l = vreg(ops[2])
        bc = "xyzw".index(base_mn[-1])
        return co | dm | (ft << 16) | (fs << 11) | (fd << 6) | \
            (VU_BC[base_mn[:-1]] * 4 + bc)
    if ops and ops[0].strip() == "ACC":
        fs = vreg(ops[1])[0]
        if base_mn[-1] in "xyzw" and base_mn[:-1] in ("vadda", "vsuba",
                                                      "vmadda", "vmsuba",
                                                      "vmula"):
            bc = "xyzw".index(base_mn[-1])
            ft = vreg(ops[2])[0]
            if base_mn[:-1] == "vmula":
                idx = 0x18 + bc
            else:
                idx = VU_ACC_BC[base_mn[:-1]] * 4 + bc
            return co | dm | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | \
                0x3c | (idx & 3)
        if base_mn in VU_ACC_FT:
            ft = vreg(ops[2])[0]
            idx = VU_ACC_FT[base_mn]
            return co | dm | (ft << 16) | (fs << 11) | ((idx >> 2) << 6) | \
                0x3c | (idx & 3)
    if base_mn in VU_Q:
        fd, fs = vreg(ops[0])[0], vreg(ops[1])[0]
        return co | dm | (fs << 11) | (fd << 6) | VU_Q[base_mn]
    if base_mn in VU_FT:
        fd, fs, ft = vreg(ops[0])[0], vreg(ops[1])[0], vreg(ops[2])[0]
        return co | dm | (ft << 16) | (fs << 11) | (fd << 6) | VU_FT[base_mn]
    raise AsmError("unknown mnemonic %r" % mn)


def split_ops(s):
    return [o.strip() for o in s.split(",")] if s.strip() else []


def assemble(src, base=0, sym=None):
    """Two passes: labels, then encoding. Returns the list of words."""
    sym = dict(sym or {})
    lines = []
    pc = base
    for raw in src.splitlines():
        line = raw.split("#")[0].split(";")[0].strip()
        if not line:
            continue
        while ":" in line.split()[0] if line.split() else False:
            lab, _, line = line.partition(":")
            sym[lab.strip()] = pc
            line = line.strip()
            if not line:
                break
        if not line:
            continue
        if line.startswith(".word"):
            for v in split_ops(line[5:]):
                lines.append((pc, ".word", [v]))
                pc += 4
            continue
        mn, _, rest = line.partition(" ")
        lines.append((pc, mn.strip(), split_ops(rest)))
        pc += 4
    out = []
    for pc, mn, ops in lines:
        if mn == ".word":
            out.append(num(ops[0], sym) & 0xFFFFFFFF)
        else:
            out.append(one(mn, ops, pc, sym) & 0xFFFFFFFF)
    return out
