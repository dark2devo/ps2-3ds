#!/usr/bin/env python3
"""Differential tests: hand-assembled R5900 snippets, recompiled by
ps2recomp, built with the host gcc and run, against tests/oracle.py (an
extension of tools/mipsemu.py) running the same words.

    python3 -I ps2recomp/tests/test_recomp.py [-k NAME] [-O LEVEL] [--keep]
                                              [--cc gcc]

Every case is a function assembled at its own address with its own 1 KB data
window. Registers start from seeded random 128-bit values (sp, ra and a0 --
the data window -- excepted), FPRs and VU0 registers from random floats, the
data window from random bytes; afterwards every GPR (all 128 bits), HI/LO
(128 bits, so HI1/LO1 too), the FPRs, ACC, the condition bit, vf1-31, VU0
ACC, Q, I, the clip flags, the data window and the stack top must match.
"""
import argparse
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.dirname(HERE)
sys.path.insert(0, PKG)
# every register is compared, also those nothing would read again
os.environ["PS2RECOMP_NO_LIVE"] = "1"
sys.path.insert(0, HERE)

from asm import assemble                     # noqa: E402
from oracle import Oracle, write_elf, M64, M128   # noqa: E402
from elfload import Program                  # noqa: E402
from analysis import Analysis                # noqa: E402
import ps2recomp                             # noqa: E402

BASE = 0x00100000
CODE_SLOT = 0x400
HELPERS = 0x00118000
DATA = 0x00180000
DATA_SLOT = 0x400
STACK_TOP = 0x01FF0000
RETURN = 0x0FFFFFF0

CASES = []


def case(name, src, regs=None, entry=None):
    """entry: a label to start at instead of the first instruction."""
    CASES.append(dict(name=name, src=src, regs=regs or {}, entry=entry))


# ---- shared helper functions (callees) --------------------------------------

HELPER_SRC = """
helper_add:                  # v0 = a1 + a2, clobbers t9
    addu  v0, a1, a2
    jr    ra
    addiu t9, zero, 99
helper_nested:               # calls helper_add twice, keeps ra on the stack
    addiu sp, sp, -32
    sd    ra, 16(sp)
    sd    s0, 0(sp)
    jal   helper_add
    move  s0, a1
    move  a1, v0
    jal   helper_add
    move  a2, s0
    ld    s0, 0(sp)
    ld    ra, 16(sp)
    jr    ra
    addiu sp, sp, 32
helper_tail:                 # reached by j: returns to the j-er's caller
    addiu v1, v1, 1000
    jr    ra
    nop
"""

# ---- integer ALU --------------------------------------------------------------

case("alu32", """
    addu  v0, t0, t1
    subu  v1, t0, t1
    addiu t2, t0, -32768
    addiu t3, zero, -1
    addi  t4, t1, 0x7fff
    sub   t5, t1, t0
    sll   t6, t0, 31
    srl   t7, t0, 7
    sra   s0, t1, 3
    sllv  s1, t0, t2
    srlv  s2, t1, t3
    srav  s3, t3, t0
    lui   s4, 0x8001
    andi  s5, t0, 0xf0f0
    ori   s6, t1, 0x8000
    xori  s7, t0, 0xffff
    and   t8, t0, t1
    or    t9, t0, t1
    xor   k0, t0, t1
    nor   k1, t0, t1
    jr    ra
    nop
""")
case("compare", """
    slt   v0, t0, t1
    sltu  v1, t0, t1
    slti  t2, t0, -5
    sltiu t3, t0, -5
    slti  t4, t3, 1
    sltiu t5, zero, 1
    addiu t6, zero, -7
    slt   t7, t6, zero
    sltu  s0, t6, zero
    sltiu s1, t6, -6
    slti  s2, t6, -7
    jr    ra
    nop
""")
case("alu64", """
    daddu  v0, t0, t1
    dsubu  v1, t0, t1
    daddiu t2, t0, -1
    dadd   t3, t1, t1
    dsub   t4, zero, t0
    dsll   t5, t0, 13
    dsrl   t6, t0, 13
    dsra   t7, t1, 5
    dsll32 s0, t0, 3
    dsrl32 s1, t1, 0
    dsra32 s2, t1, 31
    dsllv  s3, t0, t1
    dsrlv  s4, t1, t0
    dsrav  s5, t1, t2
    movz   s6, t0, zero
    movn   s7, t1, zero
    movz   t8, t1, t0
    movn   t9, t1, t0
    move   k0, t1
    jr     ra
    nop
""")
case("muldiv", """
    mult   t0, t1
    mfhi   v0
    mflo   v1
    multu  t2, t0, t1
    mfhi   t3
    div    t0, t1
    mflo   t4
    mfhi   t5
    divu   t0, t1
    mflo   t6
    mfhi   t7
    div    t0, zero
    mflo   s0
    mfhi   s1
    divu   t1, zero
    mflo   s2
    lui    s3, 0x8000
    addiu  s4, zero, -1
    div    s3, s4
    mflo   s5
    mfhi   s6
    mthi   t0
    mtlo   t1
    mult   s7, t1, t1
    jr     ra
    nop
""")
case("pipe1", """
    mult1  v0, t0, t1
    multu1 v1, t1, t2
    mfhi1  t3
    mflo1  t4
    div1   t0, t1
    mfhi1  t5
    mflo1  t6
    divu1  t1, t2
    mfhi1  t7
    mflo1  s0
    mthi1  t0
    mtlo1  t1
    mult   t0, t2
    madd   s1, t1, t2
    maddu  s2, t0, t1
    madd1  s3, t0, t1
    maddu1 s4, t2, t1
    mfhi   s5
    mfhi1  s6
    jr     ra
    nop
""")

# ---- memory --------------------------------------------------------------------

case("loadstore", """
    lb    v0, 3(a0)
    lbu   v1, 3(a0)
    lh    t0, 6(a0)
    lhu   t1, 6(a0)
    lw    t2, 8(a0)
    lwu   t3, 12(a0)
    ld    t4, 16(a0)
    lq    t5, 32(a0)
    lq    t6, 52(a0)          # lq/sq ignore the low four address bits
    sb    t1, 64(a0)
    sh    t2, 66(a0)
    sw    t4, 68(a0)
    sd    t3, 72(a0)
    sq    t5, 96(a0)
    sq    t7, 121(a0)
    ld    t7, 96(a0)
    jr    ra
    nop
""")
case("unaligned", """
    lwl   v0, 4(a0)
    lwr   v0, 1(a0)
    lwl   v1, 10(a0)
    lwr   v1, 7(a0)
    ldl   t0, 14(a0)
    ldr   t0, 7(a0)
    ldl   t1, 26(a0)
    ldr   t1, 19(a0)
    swl   t2, 132(a0)
    swr   t2, 129(a0)
    sdl   t3, 150(a0)
    sdr   t3, 143(a0)
    sdl   t4, 167(a0)
    sdr   t4, 160(a0)
    swl   t5, 175(a0)
    swr   t5, 172(a0)
    jr    ra
    nop
""")

# ---- control flow --------------------------------------------------------------

case("loop", """
    addiu v0, zero, 0
    addiu t0, zero, 10
loop:
    addu  v0, v0, t0
    addiu t0, t0, -1
    bne   t0, zero, loop
    addiu v1, v1, 1           # delay slot runs every time
    jr    ra
    nop
""")
case("delay_reads_old", """
    addiu t0, zero, 5
    beq   t0, t0, over        # always taken
    addiu t0, zero, 7         # delay slot: t0 = 7 before the target runs
    addiu v0, zero, 1         # skipped
over:
    addu  v1, t0, zero
    bgez  t1, pos
    subu  t2, zero, t1        # condition read before the slot overwrites t2
    addiu t3, zero, 1
pos:
    blez  t2, np
    addiu t2, t2, 100
    addiu t4, zero, 2
np:
    jr    ra
    nop
""")
case("likely", """
    addiu t0, zero, 3
    addiu v0, zero, 0
l1:
    addiu t0, t0, -1
    bnel  t0, zero, l1
    addiu v0, v0, 10          # only when taken
    beql  t0, t1, no          # not taken: slot annulled
    addiu v1, zero, 77
    bgtzl t0, no
    addiu v1, zero, 78
    blezl t0, yes
    addiu t2, zero, 55
no:
    addiu t3, zero, 1
yes:
    bltzl t0, no2
    addiu t4, zero, 9
    bgezl t0, no2
    addiu t5, zero, 11
no2:
    jr    ra
    nop
""")
case("slot_target", """
    addiu v0, zero, 0
    addiu t1, zero, 0
top:
    addiu t1, t1, 1
    slti  at, t1, 3
    beq   at, zero, out
    nop
    beq   zero, zero, shared  # into the delay slot below
    addiu v0, v0, 100
out:
    b     done
shared:
    addiu v0, v0, 5           # delay slot of `b done`, also a branch target
    b     top
    nop
done:
    jr    ra
    nop
""")
case("body_below_entry", """
frag:                         # reached only by the j below: part of the
    addiu v0, v0, 3           # function, at a lower address than its entry
    jr    ra
    addiu v1, zero, 9
start:
    addiu v0, zero, 1
    j     frag
    nop
""", entry="start")
case("calls", """
    addiu sp, sp, -16
    sd    ra, 0(sp)
    jal   helper_add
    addiu a1, zero, 40        # delay slot runs before the call
    move  s0, v0
    lui   t0, %hi_helper_add
    addiu t0, t0, %lo_helper_add
    jalr  t0
    addiu a2, zero, 2
    move  s1, v0
    jal   helper_nested
    addiu a1, zero, 7
    move  s2, v0
    bgezal zero, helper_add
    addiu a2, zero, 1000
    move  s3, v0
    ld    ra, 0(sp)
    addiu sp, sp, 16
    j     helper_tail         # a tail call: helper_tail returns for us
    addiu v1, zero, 5
""")
case("switch", """
    andi  t0, t0, 7
    addiu v0, zero, 0
again:
    sltiu at, t0, 5
    beq   at, zero, dflt
    sll   t1, t0, 2
    lui   at, %hi_jt_switch
    addu  at, at, t1
    lw    t1, %lo_jt_switch(at)
    jr    t1
    nop
c0: addiu v0, v0, 1
    b     next
    nop
c1: addiu v0, v0, 20
    b     next
    nop
c2: b     next
    addiu v0, v0, 300
c3: addiu v0, v0, 4000
c4: addiu v0, v0, 50000      # c3 falls into c4
    b     next
    nop
dflt:
    addiu v0, v0, 7
next:
    addiu t0, t0, 1
    sltiu at, t0, 8
    bne   at, zero, again
    nop
    jr    ra
    nop
""", regs={8: 0})

# ---- MMI -----------------------------------------------------------------------

_MMI3 = ["paddw", "psubw", "pcgtw", "pmaxw", "paddh", "psubh", "pcgth",
         "pmaxh", "paddb", "psubb", "pcgtb", "paddsw", "psubsw", "pextlw",
         "ppacw", "paddsh", "psubsh", "pextlh", "ppach", "paddsb", "psubsb",
         "pextlb", "ppacb", "pceqw", "pminw", "padsbh", "pceqh", "pminh",
         "pceqb", "padduw", "psubuw", "pextuw", "padduh", "psubuh", "pextuh",
         "paddub", "psubub", "pextub", "pand", "pxor", "por", "pnor",
         "pinth", "pinteh", "pcpyld", "pcpyud", "psllvw", "psrlvw", "psravw"]
_MMI2 = ["pabsw", "pabsh", "pext5", "ppac5", "pcpyh", "pexeh", "prevh",
         "pexch", "pexew", "pexcw", "prot3w"]
_MMI_SH = [("psllh", 3), ("psrlh", 15), ("psrah", 9), ("psllw", 31),
           ("psrlw", 5), ("psraw", 17)]
_DST = ["v0", "v1", "a1", "a2", "a3", "t4", "t5", "t6", "t7", "s0", "s1",
        "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp",
        "fp"]


def _mmi_cases():
    ops = [("%s %%s, t0, t1" % o) for o in _MMI3] + \
          [("%s %%s, t2, t3" % o) for o in _MMI3] + \
          [("%s %%s, t1" % o) for o in _MMI2] + \
          [("%s %%s, t0, %d" % o) for o in _MMI_SH] + \
          [("paddsw %s, t2, t2"), ("psubuw %s, t3, t2"),
           ("paddub %s, t0, zero"), ("por %s, t1, zero")]
    for i in range(0, len(ops), len(_DST)):
        chunk = ops[i:i + len(_DST)]
        body = "\n".join("    " + op % _DST[k] for k, op in enumerate(chunk))
        case("mmi_%d" % (i // len(_DST)), body + "\n    jr ra\n    nop\n",
             regs=_SAT_REGS)


# lanes near the saturation edges for t2/t3
_SAT_REGS = {10: 0x7FFFFFF0_8000000F_7FF0800F_00FF80FF,
             11: 0x00000020_FFFFFFF0_00208010_FF017F01}
_mmi_cases()
case("mmi_hilo", """
    pmulth v0, t0, t1
    pmfhi  v1
    pmflo  a1
    pmaddh a2, t1, t2
    pmsubh a3, t2, t3
    phmadh t4, t0, t3
    phmsbh t5, t1, t2
    pmfhl.lw t6
    pmfhl.uw t7
    pmfhl.slw s0
    pmfhl.lh s1
    pmfhl.sh s2
    pmultw s3, t0, t1
    pmaddw s4, t1, t2
    pmsubw s5, t2, t3
    pmultuw s6, t0, t3
    pmadduw s7, t1, t0
    pmfhi  t8
    pmthl.lw t2
    pmflo  t9
    pmthi  t0
    pmtlo  t1
    pdivw  t2, t3
    pmfhi  k0
    pmflo  k1
    pdivuw t0, t1
    pmfhi  gp
    pmflo  fp
    jr     ra
    nop
""")
case("mmi_misc", """
    pdivbw t2, t3
    pmfhi  v0
    pmflo  v1
    plzcw  a1, t0
    plzcw  a2, zero
    mtsab  t1, 5
    qfsrv  a3, t0, t1
    mfsa   t4
    mtsab  zero, 0
    qfsrv  t5, t0, t1
    mtsah  t2, 3
    qfsrv  t6, t1, t0
    mfsa   t7
    madd1  s0, t0, t1
    pmfhi  s1
    jr     ra
    nop
""", regs={11: 0x00000000_00000005_00000000_0000fff9})

# ---- COP1 ----------------------------------------------------------------------

case("fpu", """
    add.s  f0, f1, f2
    sub.s  f3, f4, f5
    mul.s  f6, f7, f8
    div.s  f9, f10, f11
    sqrt.s f12, f13
    abs.s  f14, f15
    neg.s  f16, f17
    mov.s  f18, f19
    max.s  f20, f21, f22
    min.s  f23, f24, f25
    cvt.w.s f26, f27
    mfc1   v0, f26
    mtc1   t0, f28
    cvt.s.w f29, f28
    mfc1   v1, f0
    jr     ra
    nop
""")
case("fpu_ee", """
    mtc1   zero, f0
    div.s  f1, f2, f0          # x/0 -> +/-FLT_MAX
    neg.s  f3, f0
    div.s  f4, f0, f3          # 0/-0 -> -FLT_MAX
    lui    t0, 0x7f00
    mtc1   t0, f5
    mul.s  f6, f5, f5          # overflow -> FLT_MAX
    neg.s  f7, f5
    mul.s  f8, f7, f5          # -> -FLT_MAX
    neg.s  f9, f10
    abs.s  f9, f9
    neg.s  f9, f9
    sqrt.s f11, f9             # root of the magnitude
    lui    t1, 0x4f80
    mtc1   t1, f12
    cvt.w.s f13, f12           # 2^32 saturates
    neg.s  f12, f12
    cvt.w.s f14, f12
    rsqrt.s f15, f16, f17
    rsqrt.s f18, f16, f0
    jr     ra
    nop
""")
case("fpu_acc", """
    adda.s  f1, f2
    madd.s  f0, f3, f4
    msub.s  f5, f6, f7
    mula.s  f8, f9
    madda.s f10, f11
    msuba.s f12, f13
    madd.s  f14, f15, f16
    suba.s  f17, f18
    msub.s  f19, f20, f21
    jr      ra
    nop
""")
case("fpu_branch", """
    addiu  v0, zero, 0
    c.lt.s f1, f2
    bc1t   a
    addiu  v0, v0, 1
    addiu  v0, v0, 2
a:  c.le.s f2, f2
    bc1f   b
    addiu  v0, v0, 4
    addiu  v0, v0, 8
b:  c.eq.s f3, f4
    bc1tl  c
    addiu  v0, v0, 16
    addiu  v0, v0, 32
c:  c.f.s  f1, f1
    bc1fl  d
    addiu  v0, v0, 64
    addiu  v0, v0, 128
d:  cfc1   v1, 31
    c.eq.s f5, f5
    cfc1   t0, 31
    ctc1   zero, 31
    cfc1   t1, 31
    cfc1   t2, 0
    jr     ra
    nop
""")

# ---- COP2 / VU0 macro mode --------------------------------------------------

case("vu_matrix", """
    lqc2   vf1, 0(a0)
    lqc2   vf2, 16(a0)
    lqc2   vf3, 32(a0)
    lqc2   vf4, 48(a0)
    lqc2   vf5, 64(a0)
    vmulax.xyzw ACC, vf1, vf5
    vmadday.xyzw ACC, vf2, vf5
    vmaddaz.xyzw ACC, vf3, vf5
    vmaddw.xyzw vf6, vf4, vf5
    sqc2   vf6, 128(a0)
    vmulay.xy ACC, vf1, vf2
    vaddax.zw ACC, vf3, vf4
    vmaddz.xyz vf7, vf5, vf6
    vaddx.xyzw vf8, vf6, vf6
    vadd.xz vf9, vf6, vf7
    vmul.yw vf10, vf6, vf7
    vsub.xyzw vf11, vf6, vf1
    vmulx.xyzw vf1, vf1, vf1
    qmfc2  v0, vf6
    lq     t0, 80(a0)          # floats: random bits could be NaNs, which
    qmtc2  t0, vf12            # the EE does not have
    vmulw.xyzw vf13, vf12, vf0
    sqc2   vf13, 144(a0)
    jr     ra
    nop
""", regs=None)
case("vu_misc", """
    lui    t0, 0x4040
    ctc2   t0, vi21
    vmuli.xyz vf1, vf2
    vdiv   vf3x, vf4y
    vwaitq
    vmulq.xyzw vf5, vf6
    vaddq.x vf5, vf7
    vsqrt  vf8z
    vwaitq
    vmulq.w vf9, vf10
    vrsqrt vf11w, vf12x
    vmulq.xy vf13, vf13
    vnop
    ctc2   zero, vi18
    vclipw.xyz vf14, vf15
    vclipw.xyz vf16, vf17
    cfc2   v0, vi18
    vopmula.xyz ACC, vf18, vf19
    vopmsub.xyz vf20, vf19, vf18
    vmax.xyzw vf21, vf22, vf23
    vmini.xyzw vf22, vf23, vf24
    vmaxy.xz vf23, vf24, vf25
    vminiw.yw vf24, vf25, vf26
    vabs.xyzw vf25, vf26
    vmove.xw vf26, vf27
    vmr32.xyzw vf27, vf28
    vftoi0.xyzw vf28, vf29
    cfc2   v1, vi21
    vsuby.xyzw vf29, vf30, vf31
    vmsubx.xyzw vf30, vf31, vf1
    vmsuba.xyzw ACC, vf2, vf3
    vmadd.xyzw vf31, vf4, vf5
    jr     ra
    nop
""")


# ---- the harness ------------------------------------------------------------------

def rand_float(rng):
    return struct.unpack("<I", struct.pack("<f", rng.choice((-1, 1)) *
                                           rng.uniform(0.01, 100.0)))[0]


def build(cases, seed):
    rng = random.Random(seed)
    sym = {}
    srcs = []
    for i, c in enumerate(cases):
        c["addr"] = BASE + i * CODE_SLOT
        c["data"] = DATA + i * DATA_SLOT
    hw = assemble(HELPER_SRC, HELPERS)
    hsym = {}
    # helper labels
    pc = HELPERS
    for line in HELPER_SRC.splitlines():
        line = line.split("#")[0].strip()
        if line.endswith(":"):
            hsym[line[:-1]] = pc
        elif line:
            pc += 4
    image = bytearray(DATA + len(cases) * DATA_SLOT + 0x400 - BASE)
    image[HELPERS - BASE:HELPERS - BASE + 4 * len(hw)] = \
        struct.pack("<%dI" % len(hw), *hw)
    for i, c in enumerate(cases):
        data = bytes(rng.getrandbits(8) for _ in range(DATA_SLOT))
        # the vector tests want floats in their data window
        data = bytearray(data)
        for k in range(0, 96, 4):
            struct.pack_into("<I", data, k, rand_float(rng))
        jt = c["data"] + 0x300
        s = dict(hsym)
        for k, v in list(hsym.items()):
            s["%hi_" + k] = (v + 0x8000) >> 16
            s["%lo_" + k] = v & 0xFFFF
        s["%hi_jt_switch"] = (jt + 0x8000) >> 16
        s["%lo_jt_switch"] = jt & 0xFFFF
        if "jt_switch" in c["src"] or c["entry"]:
            # assemble once to find the case labels
            labels = {}
            pc2 = BASE + i * CODE_SLOT
            for line in c["src"].splitlines():
                line = line.split("#")[0].strip()
                if not line:
                    continue
                if ":" in line.split()[0]:
                    lab, _, rest = line.partition(":")
                    labels[lab.strip()] = pc2
                    if not rest.strip():
                        continue
                pc2 += 4
            if c["entry"]:
                c["addr"] = labels[c["entry"]]
            else:
                for k, lab in enumerate(("c0", "c1", "c2", "c3", "c4")):
                    struct.pack_into("<I", data, 0x300 + 4 * k, labels[lab])
        slot = BASE + i * CODE_SLOT
        words = assemble(c["src"], slot, s)
        if len(words) * 4 > CODE_SLOT:
            raise ValueError("case %s too long" % c["name"])
        o = slot - BASE
        image[o:o + 4 * len(words)] = struct.pack("<%dI" % len(words), *words)
        o = c["data"] - BASE
        image[o:o + DATA_SLOT] = data
        # initial state
        regs = [0] * 32
        for r in range(1, 32):
            regs[r] = rng.getrandbits(128)
        for r in (8, 9):              # keep shift/div operands interesting
            regs[r] = (regs[r] & ~M64) | rng.choice(
                (rng.getrandbits(64), rng.getrandbits(16),
                 (1 << 64) - rng.getrandbits(20)))
        regs[4] = c["data"]
        regs[29] = STACK_TOP
        regs[31] = RETURN
        for k, v in c["regs"].items():
            regs[k] = v
        c["init_r"] = regs
        c["init_f"] = [rand_float(rng) for _ in range(32)]
        c["init_vf"] = [[0, 0, 0, 0x3F800000]] + \
            [[rand_float(rng) for _ in range(4)] for _ in range(31)]
    return bytes(image), hsym


DUMP_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ee_ops.h"
#include "recomp_funcs.h"
#include "cases.h"

static void dump(const char *name, EECtx *c)
{
    int i, k;
    for (i = 1; i < 32; i++)
        printf("%s r%d %016llx%016llx\n", name, i,
               (unsigned long long)c->r[i].d[1], (unsigned long long)c->r[i].d[0]);
    printf("%s hi %016llx%016llx\n", name, (unsigned long long)c->hi.d[1],
           (unsigned long long)c->hi.d[0]);
    printf("%s lo %016llx%016llx\n", name, (unsigned long long)c->lo.d[1],
           (unsigned long long)c->lo.d[0]);
    for (i = 0; i < 32; i++)
        printf("%s f%d %08x\n", name, i, c->f[i].u);
    printf("%s facc %08x\n", name, c->facc.u);
    printf("%s fcc %d\n", name, (c->fcr31 >> 23) & 1);
    for (i = 1; i < 32; i++)
        printf("%s vf%d %08x %08x %08x %08x\n", name, i, c->vf[i].u[0],
               c->vf[i].u[1], c->vf[i].u[2], c->vf[i].u[3]);
    printf("%s vacc %08x %08x %08x %08x\n", name, c->vacc.u[0], c->vacc.u[1],
           c->vacc.u[2], c->vacc.u[3]);
    printf("%s q %08x\n%s i %08x\n%s clip %06x\n", name,
           c->vi[EE_VI_Q].u, name, c->vi[EE_VI_I].u, name,
           c->vi[EE_VI_CLIP].u & 0xFFFFFFu);
    (void)k;
}

static void dump_mem(const char *name, EECtx *c, uint32_t a, uint32_t n,
                     const char *tag)
{
    uint32_t i;
    printf("%s %s ", name, tag);
    for (i = 0; i < n; i++) printf("%02x", c->ram[a + i]);
    printf("\n");
}

int main(void)
{
    static EECtx ctx;
    FILE *f = fopen("image.bin", "rb");
    long n;
    int t, i;
    uint8_t *img;
    ctx.ram = calloc(EE_RAM_SIZE, 1);
    ctx.spr = calloc(EE_SPR_SIZE, 1);
    ctx.vu0mem = calloc(EE_VU0_MEM_SIZE, 1);
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    img = malloc((size_t)n);
    if (fread(img, 1, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    for (t = 0; t < NCASES; t++) {
        const struct tcase *tc = &cases[t];
        ee_func_t fn;
        memset(ctx.ram, 0, EE_RAM_SIZE);
        memcpy(ctx.ram + IMG_BASE, img, (size_t)n);
        memset(&ctx.r, 0, sizeof ctx.r);
        memset(&ctx.hi, 0, sizeof ctx.hi);
        memset(&ctx.lo, 0, sizeof ctx.lo);
        memset(ctx.vi, 0, sizeof ctx.vi);
        memset(&ctx.vacc, 0, sizeof ctx.vacc);
        ctx.facc.u = 0; ctx.fcr31 = 0; ctx.sa = 0;
        for (i = 1; i < 32; i++) {
            ctx.r[i].d[0] = tc->r[i][0];
            ctx.r[i].d[1] = tc->r[i][1];
        }
        for (i = 0; i < 32; i++) ctx.f[i].u = tc->f[i];
        for (i = 0; i < 32; i++) memcpy(ctx.vf[i].u, tc->vf[i], 16);
        fn = ee_lookup_func(tc->addr);
        if (!fn) { printf("%s missing\n", tc->name); continue; }
        fn(&ctx);
        dump(tc->name, &ctx);
        dump_mem(tc->name, &ctx, tc->data, 0x400, "data");
        dump_mem(tc->name, &ctx, STACK_TOP - 0x100, 0x100, "stack");
    }
    return 0;
}
"""


def write_cases_h(path, cases):
    with open(path, "w") as f:
        f.write("#define NCASES %d\n#define IMG_BASE 0x%xu\n"
                "#define STACK_TOP 0x%xu\n" % (len(cases), BASE, STACK_TOP))
        f.write("struct tcase { const char *name; uint32_t addr, data; "
                "uint64_t r[32][2]; uint32_t f[32]; uint32_t vf[32][4]; };\n")
        f.write("static const struct tcase cases[] = {\n")
        for c in cases:
            r = ", ".join("{0x%016xull, 0x%016xull}" % (v & M64, v >> 64)
                          for v in c["init_r"])
            fl = ", ".join("0x%08xu" % v for v in c["init_f"])
            vf = ", ".join("{%s}" % ", ".join("0x%08xu" % x for x in l)
                           for l in c["init_vf"])
            f.write("  {\"%s\", 0x%08xu, 0x%08xu, {%s}, {%s}, {%s}},\n"
                    % (c["name"], c["addr"], c["data"], r, fl, vf))
        f.write("};\n")


def oracle_state(elf, c):
    e = Oracle(elf)
    for i in range(32):
        e.reg[i] = c["init_r"][i]
    e.fpr = list(c["init_f"])
    e.vf = [list(v) for v in c["init_vf"]]
    e.run(c["addr"], limit=200000)
    st = {}
    for i in range(1, 32):
        st["r%d" % i] = "%032x" % (e.reg[i] & M128)
    st["hi"] = "%032x" % e._hi
    st["lo"] = "%032x" % e._lo
    for i in range(32):
        st["f%d" % i] = "%08x" % e.fpr[i]
    st["facc"] = "%08x" % e.facc
    st["fcc"] = "%d" % int(bool(e.fcc))
    for i in range(1, 32):
        st["vf%d" % i] = " ".join("%08x" % x for x in e.vf[i])
    st["vacc"] = " ".join("%08x" % x for x in e.acc)
    st["q"] = "%08x" % e.q
    st["i"] = "%08x" % e.i
    st["clip"] = "%06x" % e.clip
    st["data"] = e.read(c["data"], 0x400).hex()
    st["stack"] = e.read(STACK_TOP - 0x100, 0x100).hex()
    return st


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", help="only cases whose name contains this")
    ap.add_argument("-O", dest="opt", default="1")
    ap.add_argument("--cc", default="gcc")
    ap.add_argument("--seed", type=int, default=5900)
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--clamp", default="1", help="EE_FPU_CLAMP (default 1)")
    a = ap.parse_args(argv)
    cases = [c for c in CASES if not a.k or a.k in c["name"]]
    tmp = tempfile.mkdtemp(prefix="ps2recomp-test-")
    try:
        image, hsym = build(cases, a.seed)
        elf = os.path.join(tmp, "test.elf")
        write_elf(elf, BASE, image, cases[0]["addr"])
        with open(os.path.join(tmp, "image.bin"), "wb") as f:
            f.write(image)
        prog = Program(elf)
        an = Analysis(prog, text_lo=BASE, text_hi=DATA)
        an.run(extra=[c["addr"] for c in cases] + sorted(hsym.values()))
        out = os.path.join(tmp, "gen")
        _em, sources = ps2recomp.generate(prog, an, out, comments=True,
                                          src_name="tests")
        write_cases_h(os.path.join(out, "cases.h"), cases)
        with open(os.path.join(out, "harness.c"), "w") as f:
            f.write(DUMP_C)
        exe = os.path.join(out, "harness")
        cmd = [a.cc, "-std=c99", "-O" + a.opt, "-Wall", "-Wno-unused-label",
               "-DEE_FPU_CLAMP=" + a.clamp, "-I", os.path.join(PKG, "include"),
               "-I", out, "-o", exe, os.path.join(out, "harness.c"),
               os.path.join(PKG, "runtime", "ee_runtime_ref.c")] + \
            [os.path.join(out, s) for s in sources] + ["-lm"]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           universal_newlines=True)
        if r.returncode:
            print(r.stderr[:6000])
            return 1
        r = subprocess.run([exe], cwd=tmp, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, universal_newlines=True)
        if r.returncode:
            print("harness failed:\n" + r.stderr[:3000])
            return 1
        got = {}
        for line in r.stdout.splitlines():
            name, key, val = line.split(" ", 2)
            got.setdefault(name, {})[key] = val
        fails = 0
        for c in cases:
            want = oracle_state(elf, c)
            have = got.get(c["name"], {})
            bad = [k for k in want if have.get(k) != want[k]]
            if bad:
                fails += 1
                print("FAIL %s" % c["name"])
                for k in bad[:12]:
                    print("   %-6s recomp %s" % (k, have.get(k)))
                    print("   %-6s oracle %s" % ("", want[k]))
            else:
                print("ok   %s" % c["name"])
        print("%d of %d cases pass (-O%s, %s)" % (len(cases) - fails,
                                                  len(cases), a.opt, a.cc))
        return 1 if fails else 0
    finally:
        if a.keep:
            print("kept", tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
