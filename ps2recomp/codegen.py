"""Per-instruction C emission for ps2recomp.

`stmt(w, pc)` gives the C for an instruction that does not transfer control
(None if the generator has no translation for it); `cond(w, name)` gives the
condition of a branch. Control flow itself is laid out by emit.py.

Conventions of the emitted C (see include/ee_ops.h):
  R(n)            ctx->r[n], an ee_u128; scalar code touches .d[0]/.w[0]
  writes to r0    dropped (loads included: r0 must stay zero)
  reads of r0     constant 0
  32-bit results  sign-extended into d[0]; d[1] (the upper 64 bits) is left
                  alone by every non-MMI instruction, as on the R5900
"""
from decoder import decode, simm16

# ---- operand spellings ------------------------------------------------------


def u64(r):
    return "0ull" if r == 0 else "R(%d).d[0]" % r


def s64(r):
    return "0ll" if r == 0 else "R(%d).sd[0]" % r


def u32(r):
    return "0u" if r == 0 else "R(%d).w[0]" % r


def s32(r):
    return "0" if r == 0 else "R(%d).sw[0]" % r


def set32(r, e):
    if r == 0:
        return ""
    return "R(%d).d[0] = EE_S32(%s);" % (r, e)


def set64(r, e):
    if r == 0:
        return ""
    return "R(%d).d[0] = %s;" % (r, e)


def addr(w):
    rs = (w >> 21) & 31
    off = simm16(w)
    if rs == 0:
        return "0x%08xu" % (off & 0xFFFFFFFF)
    if off == 0:
        return "R(%d).w[0]" % rs
    return "R(%d).w[0] + 0x%08xu" % (rs, off & 0xFFFFFFFF)


def imm_s64(w):
    v = simm16(w)
    return "(uint64_t)%dll" % v if v < 0 else "%dull" % v


def F(n):
    return "ctx->f[%d].f" % n


def FU(n):
    return "ctx->f[%d].u" % n


# ---- scalar instructions ---------------------------------------------------

def _special(name, w, pc):
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    rd, sa = (w >> 11) & 31, (w >> 6) & 31
    if name == "sll":
        if w == 0:
            return ""
        return set32(rd, "%s << %d" % (u32(rt), sa))
    if name == "srl":
        return set32(rd, "%s >> %d" % (u32(rt), sa))
    if name == "sra":
        return set32(rd, "%s >> %d" % (s32(rt), sa))
    if name == "sllv":
        return set32(rd, "%s << (%s & 31)" % (u32(rt), u32(rs)))
    if name == "srlv":
        return set32(rd, "%s >> (%s & 31)" % (u32(rt), u32(rs)))
    if name == "srav":
        return set32(rd, "%s >> (%s & 31)" % (s32(rt), u32(rs)))
    if name == "dsll":
        return set64(rd, "%s << %d" % (u64(rt), sa))
    if name == "dsrl":
        return set64(rd, "%s >> %d" % (u64(rt), sa))
    if name == "dsra":
        return set64(rd, "(uint64_t)(%s >> %d)" % (s64(rt), sa))
    if name == "dsll32":
        return set64(rd, "%s << %d" % (u64(rt), sa + 32))
    if name == "dsrl32":
        return set64(rd, "%s >> %d" % (u64(rt), sa + 32))
    if name == "dsra32":
        return set64(rd, "(uint64_t)(%s >> %d)" % (s64(rt), sa + 32))
    if name == "dsllv":
        return set64(rd, "%s << (%s & 63)" % (u64(rt), u32(rs)))
    if name == "dsrlv":
        return set64(rd, "%s >> (%s & 63)" % (u64(rt), u32(rs)))
    if name == "dsrav":
        return set64(rd, "(uint64_t)(%s >> (%s & 63))" % (s64(rt), u32(rs)))
    if name == "movz":
        if rd == 0:
            return ""
        return "if (%s == 0) { R(%d).d[0] = %s; }" % (u64(rt), rd, u64(rs))
    if name == "movn":
        if rd == 0:
            return ""
        return "if (%s != 0) { R(%d).d[0] = %s; }" % (u64(rt), rd, u64(rs))
    if name == "syscall":
        return "ctx->pc = 0x%08xu; ee_syscall(ctx, 0x%08xu, 0x%xu);" % (
            pc, pc, (w >> 6) & 0xFFFFF)
    if name == "break":
        return "ctx->pc = 0x%08xu; ee_break(ctx, 0x%08xu, 0x%xu, 0);" % (
            pc, pc, (w >> 6) & 0xFFFFF)
    if name == "sync":
        return ""
    if name in ("mfhi", "mflo"):
        return set64(rd, "ctx->%s.d[0]" % name[2:])
    if name in ("mthi", "mtlo"):
        return "ctx->%s.d[0] = %s;" % (name[2:], u64(rs))
    if name in ("mult", "multu"):
        e = "ee_%s(ctx, 0, %s, %s)" % (name, s32(rs) if name == "mult"
                                       else u32(rs),
                                       s32(rt) if name == "mult" else u32(rt))
        return set64(rd, e) if rd else e + ";"
    if name == "div":
        return "ee_div(ctx, 0, %s, %s);" % (s32(rs), s32(rt))
    if name == "divu":
        return "ee_divu(ctx, 0, %s, %s);" % (u32(rs), u32(rt))
    if name in ("add", "addu"):
        return set32(rd, "%s + %s" % (u32(rs), u32(rt)))
    if name in ("sub", "subu"):
        return set32(rd, "%s - %s" % (u32(rs), u32(rt)))
    if name in ("dadd", "daddu"):
        if rt == 0:
            return set64(rd, u64(rs))
        if rs == 0:
            return set64(rd, u64(rt))
        return set64(rd, "%s + %s" % (u64(rs), u64(rt)))
    if name in ("dsub", "dsubu"):
        return set64(rd, "%s - %s" % (u64(rs), u64(rt)))
    if name == "and":
        return set64(rd, "%s & %s" % (u64(rs), u64(rt)))
    if name == "or":
        if rt == 0:
            return set64(rd, u64(rs))
        return set64(rd, "%s | %s" % (u64(rs), u64(rt)))
    if name == "xor":
        return set64(rd, "%s ^ %s" % (u64(rs), u64(rt)))
    if name == "nor":
        return set64(rd, "~(%s | %s)" % (u64(rs), u64(rt)))
    if name == "slt":
        return set64(rd, "(uint64_t)(%s < %s)" % (s64(rs), s64(rt)))
    if name == "sltu":
        return set64(rd, "(uint64_t)(%s < %s)" % (u64(rs), u64(rt)))
    if name == "mfsa":
        return set64(rd, "(uint64_t)ctx->sa")
    if name == "mtsa":
        return "ctx->sa = %s & 15u;" % u32(rs)
    if name in ("tge", "tgeu", "tlt", "tltu", "teq", "tne"):
        a, b = (s64(rs), s64(rt)) if name in ("tge", "tlt", "teq", "tne") \
            else (u64(rs), u64(rt))
        op = {"tge": ">=", "tgeu": ">=", "tlt": "<", "tltu": "<",
              "teq": "==", "tne": "!="}[name]
        return "if (%s %s %s) { ctx->pc = 0x%08xu; ee_break(ctx, 0x%08xu, " \
               "0x%xu, 1); }" % (a, op, b, pc, pc, (w >> 6) & 0x3FF)
    return None


def _regimm(name, w, pc):
    rs = (w >> 21) & 31
    imm = w & 0xFFFF
    if name == "mtsab":
        return "ctx->sa = (%s & 15u) ^ %du;" % (u32(rs), imm & 15)
    if name == "mtsah":
        return "ctx->sa = ((%s & 7u) ^ %du) * 2u;" % (u32(rs), imm & 7)
    if name in ("tgei", "tgeiu", "tlti", "tltiu", "teqi", "tnei"):
        signed = name in ("tgei", "tlti", "teqi", "tnei")
        a = s64(rs) if signed else u64(rs)
        b = "%dll" % simm16(w) if signed else imm_s64(w)
        op = {"tgei": ">=", "tgeiu": ">=", "tlti": "<", "tltiu": "<",
              "teqi": "==", "tnei": "!="}[name]
        return "if (%s %s %s) { ctx->pc = 0x%08xu; ee_break(ctx, 0x%08xu, " \
               "0, 1); }" % (a, op, b, pc, pc)
    return None


_LOADS = {"lb": ("ee_rd8", "(uint64_t)(int64_t)(int8_t)"),
          "lbu": ("ee_rd8", "(uint64_t)"),
          "lh": ("ee_rd16", "(uint64_t)(int64_t)(int16_t)"),
          "lhu": ("ee_rd16", "(uint64_t)"),
          "lw": ("ee_rd32", "(uint64_t)(int64_t)(int32_t)"),
          "lwu": ("ee_rd32", "(uint64_t)"),
          "ld": ("ee_rd64", "")}
_STORES = {"sb": ("ee_wr8", "(uint8_t)"), "sh": ("ee_wr16", "(uint16_t)"),
           "sw": ("ee_wr32", "(uint32_t)"), "sd": ("ee_wr64", "")}


def _immediate(name, w, pc):
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    imm = w & 0xFFFF
    si = simm16(w)
    if name in ("addi", "addiu"):
        if rs == 0:
            return set64(rt, "(uint64_t)%dll" % si if si < 0 else "%dull" % si)
        return set32(rt, "%s + 0x%08xu" % (u32(rs), si & 0xFFFFFFFF))
    if name in ("daddi", "daddiu"):
        return set64(rt, "%s + %s" % (u64(rs), imm_s64(w)))
    if name == "slti":
        return set64(rt, "(uint64_t)(%s < %dll)" % (s64(rs), si))
    if name == "sltiu":
        return set64(rt, "(uint64_t)(%s < %s)" % (u64(rs), imm_s64(w)))
    if name == "andi":
        return set64(rt, "%s & 0x%xull" % (u64(rs), imm))
    if name == "ori":
        return set64(rt, "%s | 0x%xull" % (u64(rs), imm))
    if name == "xori":
        return set64(rt, "%s ^ 0x%xull" % (u64(rs), imm))
    if name == "lui":
        v = (imm << 16)
        v = v - (1 << 32) if v & 0x80000000 else v
        return set64(rt, "(uint64_t)%dll" % v if v < 0 else "0x%xull" % v)
    if name in _LOADS:
        if rt == 0:
            return ""
        fn, cast = _LOADS[name]
        return "R(%d).d[0] = %s%s(ctx, %s);" % (rt, cast, fn, addr(w))
    if name in _STORES:
        fn, cast = _STORES[name]
        return "%s(ctx, %s, %s%s);" % (fn, addr(w), cast, u64(rt))
    if name in ("lwl", "lwr", "ldl", "ldr"):
        if rt == 0:
            return ""
        return "R(%d).d[0] = ee_%s(ctx, %s, R(%d).d[0]);" % (rt, name,
                                                              addr(w), rt)
    if name in ("swl", "swr", "sdl", "sdr"):
        return "ee_%s(ctx, %s, %s);" % (name, addr(w), u64(rt))
    if name == "lq":
        if rt == 0:
            return ""
        return "ee_rd128(ctx, %s, &R(%d));" % (addr(w), rt)
    if name == "sq":
        return "ee_wr128(ctx, %s, &R(%d));" % (addr(w), rt)
    if name == "lwc1":
        return "ctx->f[%d].u = ee_rd32(ctx, %s);" % (rt, addr(w))
    if name == "swc1":
        return "ee_wr32(ctx, %s, ctx->f[%d].u);" % (addr(w), rt)
    if name == "lqc2":
        if rt == 0:
            return ""
        return "ee_rd128(ctx, %s, (ee_u128 *)&ctx->vf[%d]);" % (addr(w), rt)
    if name == "sqc2":
        if rt == 0:
            return "ee_wr128(ctx, %s, (const ee_u128 *)&ee_vf0);" % addr(w)
        return "ee_wr128(ctx, %s, (const ee_u128 *)&ctx->vf[%d]);" % (
            addr(w), rt)
    if name == "cache":
        return "ee_cache_op(ctx, %du, %s);" % (rt, addr(w))
    if name == "pref":
        return ""
    return None


# ---- COP0 / COP1 -------------------------------------------------------------

def _cop0(name, w, pc):
    rt, rd = (w >> 16) & 31, (w >> 11) & 31
    if name == "mfc0":
        return set32(rt, "ee_cop0_read(ctx, %d, %d)" % (rd, w & 7)) or \
            "(void)ee_cop0_read(ctx, %d, %d);" % (rd, w & 7)
    if name == "mtc0":
        return "ee_cop0_write(ctx, %d, %d, %s);" % (rd, w & 7, u32(rt))
    op = {"eret": "EE_C0_ERET", "ei": "EE_C0_EI", "di": "EE_C0_DI",
          "tlbr": "EE_C0_TLBR", "tlbwi": "EE_C0_TLBWI",
          "tlbwr": "EE_C0_TLBWR", "tlbp": "EE_C0_TLBP"}.get(name)
    if op:
        return "ctx->pc = 0x%08xu; ee_cop0_op(ctx, 0x%08xu, %s);" % (pc, pc, op)
    return None


def _cop1(name, w, pc):
    rt = (w >> 16) & 31
    fs, fd, ft = (w >> 11) & 31, (w >> 6) & 31, rt
    if name == "mfc1":
        return set32(rt, "ctx->f[%d].u" % fs)
    if name == "mtc1":
        return "ctx->f[%d].u = %s;" % (fs, u32(rt))
    if name == "cfc1":
        # FCR0, the implementation/revision register, reads 0x2E30
        return set32(rt, "ctx->fcr31" if fs == 31 else "0x2E30u")
    if name == "ctc1":
        return "ctx->fcr31 = %s;" % u32(rt) if fs == 31 else ""
    bin_ = {"add.s": "ee_fadd", "sub.s": "ee_fsub", "mul.s": "ee_fmul",
            "div.s": "ee_fdiv", "max.s": "ee_fmax", "min.s": "ee_fmin"}
    if name in bin_:
        return "%s = %s(%s, %s);" % (F(fd), bin_[name], F(fs), F(ft))
    if name == "sqrt.s":
        return "%s = ee_fsqrt(%s);" % (F(fd), F(ft))
    if name == "rsqrt.s":
        return "%s = ee_frsqrt(%s, %s);" % (F(fd), F(fs), F(ft))
    if name == "abs.s":
        return "%s = %s & 0x7FFFFFFFu;" % (FU(fd), FU(fs))
    if name == "neg.s":
        return "%s = %s ^ 0x80000000u;" % (FU(fd), FU(fs))
    if name == "mov.s":
        return "%s = %s;" % (FU(fd), FU(fs))
    if name == "adda.s":
        return "ctx->facc.f = ee_fadd(%s, %s);" % (F(fs), F(ft))
    if name == "suba.s":
        return "ctx->facc.f = ee_fsub(%s, %s);" % (F(fs), F(ft))
    if name == "mula.s":
        return "ctx->facc.f = ee_fmul(%s, %s);" % (F(fs), F(ft))
    if name == "madd.s":
        return "%s = ee_fadd(ctx->facc.f, ee_fmul(%s, %s));" % (F(fd), F(fs),
                                                                 F(ft))
    if name == "msub.s":
        return "%s = ee_fsub(ctx->facc.f, ee_fmul(%s, %s));" % (F(fd), F(fs),
                                                                 F(ft))
    if name == "madda.s":
        return "ctx->facc.f = ee_fadd(ctx->facc.f, ee_fmul(%s, %s));" % (
            F(fs), F(ft))
    if name == "msuba.s":
        return "ctx->facc.f = ee_fsub(ctx->facc.f, ee_fmul(%s, %s));" % (
            F(fs), F(ft))
    if name == "cvt.w.s":
        return "ctx->f[%d].s = ee_cvtws(%s);" % (fd, F(fs))
    if name == "cvt.s.w":
        return "%s = (float)ctx->f[%d].s;" % (F(fd), fs)
    if name.startswith("c.") and name.endswith(".s"):
        e = {"c.f.s": "0", "c.eq.s": "%s == %s", "c.lt.s": "%s < %s",
             "c.le.s": "%s <= %s"}[name]
        if "%" in e:
            e = e % (F(fs), F(ft))
        return "EE_SETFCC(ctx, %s);" % e
    return None


# ---- COP2: VU0 macro mode ----------------------------------------------------

LANES = "xyzw"


def vfr(n):
    """A vf register as an rvalue ee_vf."""
    return "ee_vf0" if n == 0 else "ctx->vf[%d]" % n


def _lanes(mask):
    return [k for k in range(4) if mask & (8 >> k)]


def _vu_upper(name, w):
    """The lane-wise float ops: d = op(s, t) (or with ACC, or into ACC)."""
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    mask = (w >> 21) & 15
    base, _, form = name.partition(".")
    into_acc = base in ("vadda", "vsuba", "vmula", "vmadda", "vmsuba")
    op = base[:-1] if into_acc else base       # vadda -> vadd
    if form == "bc":
        tsrc = "t.f[%d]" % (w & 3)
    elif form == "q":
        tsrc = "ctx->vi[EE_VI_Q].f"
    elif form == "i":
        tsrc = "ctx->vi[EE_VI_I].f"
    else:
        tsrc = None
    dst = "ctx->vacc" if into_acc else ("ctx->vf[%d]" % fd)
    if not into_acc and fd == 0:
        return ""
    lines = ["{ const ee_vf s = %s, t = %s, a = ctx->vacc; (void)t; (void)a;"
             % (vfr(fs), vfr(ft))]
    for k in _lanes(mask):
        tk = tsrc or "t.f[%d]" % k
        sk = "s.f[%d]" % k
        if op == "vadd":
            e = "ee_fadd(%s, %s)" % (sk, tk)
        elif op == "vsub":
            e = "ee_fsub(%s, %s)" % (sk, tk)
        elif op == "vmul":
            e = "ee_fmul(%s, %s)" % (sk, tk)
        elif op == "vmax":
            e = "ee_fmax(%s, %s)" % (sk, tk)
        elif op == "vmini":
            e = "ee_fmin(%s, %s)" % (sk, tk)
        elif op == "vmadd":
            e = "ee_fadd(a.f[%d], ee_fmul(%s, %s))" % (k, sk, tk)
        elif op == "vmsub":
            e = "ee_fsub(a.f[%d], ee_fmul(%s, %s))" % (k, sk, tk)
        else:
            return None
        lines.append(" %s.f[%d] = %s;" % (dst, k, e))
    lines.append(" }")
    return "".join(lines)


def _cop2(name, w, pc):
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    rt = ft
    mask = (w >> 21) & 15
    if name == "qmfc2":
        if rt == 0:
            return ""
        return "memcpy(&R(%d), &%s, 16);" % (rt, vfr(fs))
    if name == "qmtc2":
        if fs == 0:
            return ""
        return "memcpy(&ctx->vf[%d], &R(%d), 16);" % (fs, rt)
    if name == "cfc2":
        if fs == EE_VI_VPU_STAT:
            e = "ee_vu_ctrl_read(ctx, %d)" % fs
        elif fs == 0:
            e = "0u"
        else:
            e = "ctx->vi[%d].u" % fs
        return set32(rt, e)
    if name == "ctc2":
        if fs == 0:
            return ""
        if fs < 16:
            return "ctx->vi[%d].u = %s & 0xFFFFu;" % (fs, u32(rt))
        if fs in (EE_VI_FBRST, EE_VI_CMSAR1):
            return "ctx->pc = 0x%08xu; ee_vu_ctrl_write(ctx, %d, %s);" % (
                pc, fs, u32(rt))
        if fs == EE_VI_CLIP:
            return "ctx->vi[%d].u = %s & 0xFFFFFFu;" % (fs, u32(rt))
        return "ctx->vi[%d].u = %s;" % (fs, u32(rt))
    if name in ("vnop", "vwaitq"):
        return ""
    if name == "vcallms":
        return "ctx->pc = 0x%08xu; ee_vu0_callms(ctx, 0x%xu);" % (
            pc, ((w >> 6) & 0x7FFF) * 8)
    if name == "vcallmsr":
        return "ctx->pc = 0x%08xu; ee_vu0_callms(ctx, " \
               "(ctx->vi[EE_VI_CMSAR0].u & 0xFFFFu) * 8u);" % pc
    base = name.split(".")[0]
    if base in ("vadd", "vsub", "vmul", "vmax", "vmini", "vmadd", "vmsub",
                "vadda", "vsuba", "vmula", "vmadda", "vmsuba"):
        return _vu_upper(name, w)
    if name in ("vopmula", "vopmsub"):
        # ACC.xyz = s.yzx * t.zxy ; vopmsub: fd.xyz = ACC.xyz - that
        out = ["{ const ee_vf s = %s, t = %s, a = ctx->vacc;" % (vfr(fs),
                                                                  vfr(ft))]
        rot_s, rot_t = (1, 2, 0), (2, 0, 1)
        for k in _lanes(mask & 14):
            p = "ee_fmul(s.f[%d], t.f[%d])" % (rot_s[k], rot_t[k])
            if name == "vopmula":
                out.append(" ctx->vacc.f[%d] = %s;" % (k, p))
            elif fd:
                out.append(" ctx->vf[%d].f[%d] = ee_fsub(a.f[%d], %s);"
                           % (fd, k, k, p))
        out.append(" (void)a; }")
        return "".join(out)
    if name in ("vabs", "vmove", "vmr32", "vitof0", "vitof4", "vitof12",
                "vitof15", "vftoi0", "vftoi4", "vftoi12", "vftoi15"):
        if ft == 0:
            return ""
        out = ["{ const ee_vf s = %s;" % vfr(fs)]
        for k in _lanes(mask):
            if name == "vabs":
                e = "ctx->vf[%d].u[%d] = s.u[%d] & 0x7FFFFFFFu;" % (ft, k, k)
            elif name == "vmove":
                e = "ctx->vf[%d].u[%d] = s.u[%d];" % (ft, k, k)
            elif name == "vmr32":
                e = "ctx->vf[%d].u[%d] = s.u[%d];" % (ft, k, (k + 1) & 3)
            elif name.startswith("vitof"):
                sh = int(name[5:])
                e = "ctx->vf[%d].f[%d] = (float)s.s[%d]%s;" % (
                    ft, k, k, " * (1.0f / %d.0f)" % (1 << sh) if sh else "")
            else:
                sh = int(name[5:])
                e = "ctx->vf[%d].s[%d] = ee_cvtws(%s);" % (
                    ft, k, "s.f[%d] * %d.0f" % (k, 1 << sh) if sh
                    else "s.f[%d]" % k)
            out.append(" " + e)
        out.append(" }")
        return "".join(out)
    if name == "vclipw":
        return "ee_vclip(ctx, &%s, %s.f[3]);" % (vfr(fs), vfr(ft))
    fsf, ftf = (w >> 21) & 3, (w >> 23) & 3
    if name == "vdiv":
        return "ctx->vi[EE_VI_Q].f = ee_fdiv(%s.f[%d], %s.f[%d]);" % (
            vfr(fs), fsf, vfr(ft), ftf)
    if name == "vsqrt":
        return "ctx->vi[EE_VI_Q].f = ee_fsqrt(%s.f[%d]);" % (vfr(ft), ftf)
    if name == "vrsqrt":
        return "ctx->vi[EE_VI_Q].f = ee_frsqrt(%s.f[%d], %s.f[%d]);" % (
            vfr(fs), fsf, vfr(ft), ftf)
    # integer unit
    def vi(n):
        return "0u" if n == 0 else "ctx->vi[%d].u" % n

    def vi_set(n, e):
        return "" if n == 0 else "ctx->vi[%d].u = (%s) & 0xFFFFu;" % (n, e)
    if name == "viadd":
        return vi_set(fd, "%s + %s" % (vi(fs), vi(ft)))
    if name == "visub":
        return vi_set(fd, "%s - %s" % (vi(fs), vi(ft)))
    if name == "viand":
        return vi_set(fd, "%s & %s" % (vi(fs), vi(ft)))
    if name == "vior":
        return vi_set(fd, "%s | %s" % (vi(fs), vi(ft)))
    if name == "viaddi":
        imm = fd - 32 if fd & 0x10 else fd
        return vi_set(ft, "%s + (uint32_t)%d" % (vi(fs), imm))
    if name == "vmtir":
        return vi_set(ft, "%s.u[%d]" % (vfr(fs), fsf))
    if name == "vmfir":
        if ft == 0:
            return ""
        return "".join("ctx->vf[%d].s[%d] = (int16_t)%s;" % (ft, k, vi(fs))
                       for k in _lanes(mask))
    vmem = "ctx->vu0mem + ((%s & 0xFFu) << 4)"
    if name in ("vilwr", "viswr"):
        # one lane (the first set in the mask) for vilwr; all set for viswr
        if name == "vilwr":
            ks = _lanes(mask)
            if not ks or ft == 0:
                return ""
            return "{ uint32_t v_; memcpy(&v_, %s + %d, 4); %s }" % (
                vmem % vi(fs), 4 * ks[0], vi_set(ft, "v_"))
        return "".join("{ uint32_t v_ = %s; memcpy(%s + %d, &v_, 4); }" % (
            vi(ft), vmem % vi(fs), 4 * k) for k in _lanes(mask))
    if name in ("vlqi", "vlqd", "vsqi", "vsqd"):
        load = name.startswith("vl")
        ireg = fs if load else ft
        vreg = ft if load else fs
        out = ["{"]
        if name.endswith("d") and ireg:
            out.append(" %s" % vi_set(ireg, "%s - 1u" % vi(ireg)))
        for k in _lanes(mask):
            if load and vreg:
                out.append(" memcpy(&ctx->vf[%d].u[%d], %s + %d, 4);"
                           % (vreg, k, vmem % vi(ireg), 4 * k))
            elif not load:
                out.append(" memcpy(%s + %d, &%s.u[%d], 4);"
                           % (vmem % vi(ireg), 4 * k, vfr(vreg), k))
        if name.endswith("i") and ireg:
            out.append(" %s" % vi_set(ireg, "%s + 1u" % vi(ireg)))
        out.append(" }")
        return "".join(out)
    if name == "vrinit":
        return "ctx->vi[EE_VI_R].u = 0x3F800000u | (%s.u[%d] & 0x7FFFFFu);" % (
            vfr(fs), fsf)
    if name == "vrxor":
        return "ctx->vi[EE_VI_R].u = 0x3F800000u | ((ctx->vi[EE_VI_R].u ^ " \
               "%s.u[%d]) & 0x7FFFFFu);" % (vfr(fs), fsf)
    if name in ("vrnext", "vrget"):
        out = []
        if name == "vrnext":
            out.append("ctx->vi[EE_VI_R].u = ee_vrnext(ctx->vi[EE_VI_R].u);")
        if ft:
            out.extend("ctx->vf[%d].u[%d] = ctx->vi[EE_VI_R].u;" % (ft, k)
                       for k in _lanes(mask))
        return "".join(out)
    return None


EE_VI_CLIP, EE_VI_FBRST, EE_VI_VPU_STAT, EE_VI_CMSAR1 = 18, 28, 29, 31


# ---- MMI ---------------------------------------------------------------------

_MMI_RS_RT = {"paddw", "psubw", "pcgtw", "pmaxw", "paddh", "psubh", "pcgth",
              "pmaxh", "paddb", "psubb", "pcgtb", "paddsw", "psubsw",
              "paddsh", "psubsh", "paddsb", "psubsb", "pceqw", "pminw",
              "pceqh", "pminh", "pceqb", "padduw", "psubuw", "padduh",
              "psubuh", "paddub", "psubub", "pand", "por", "pxor", "pnor",
              "padsbh", "pextlw", "pextuw", "pextlh", "pextuh", "pextlb",
              "pextub", "ppacw", "ppach", "ppacb", "pinth", "pinteh",
              "pcpyld", "pcpyud", "psllvw", "psrlvw", "psravw"}
_MMI_RT = {"pabsw", "pabsh", "pext5", "ppac5", "pcpyh", "pexeh", "prevh",
           "pexch", "pexew", "pexcw", "prot3w"}
_MMI_SHIFT = {"psllh", "psrlh", "psrah", "psllw", "psrlw", "psraw"}


def _mmi(name, w, pc):
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    rd, sa = (w >> 11) & 31, (w >> 6) & 31
    d = "&R(%d)" % rd if rd else "NULL"
    if name in _MMI_RS_RT:
        if not rd:
            return ""
        if rt == 0 and name in ("paddub", "padduw", "paddb", "paddh",
                                "paddw", "por", "pxor"):
            # adding (or or-ing) zero: Metrowerks' 128-bit register move
            return "R(%d) = R(%d);" % (rd, rs) if rd != rs else ""
        return "ee_%s(&R(%d), R(%d), R(%d));" % (name, rd, rs, rt)
    if name in _MMI_RT:
        if not rd:
            return ""
        return "ee_%s(&R(%d), R(0), R(%d));" % (name, rd, rt)
    if name in _MMI_SHIFT:
        if not rd:
            return ""
        return "ee_%s(&R(%d), R(%d), %du);" % (name, rd, rt, sa)
    if name == "plzcw":
        return "ee_plzcw(&R(%d), R(%d));" % (rd, rs) if rd else ""
    if name == "qfsrv":
        return "ee_qfsrv(&R(%d), R(%d), R(%d), ctx->sa);" % (rd, rs, rt) \
            if rd else ""
    if name in ("madd", "maddu", "madd1", "maddu1", "mult1", "multu1"):
        p = 1 if name.endswith("1") else 0
        base = name.rstrip("1")
        signed = base in ("madd", "mult")
        e = "ee_%s(ctx, %d, %s, %s)" % (base, p, s32(rs) if signed else u32(rs),
                                        s32(rt) if signed else u32(rt))
        return set64(rd, e) if rd else e + ";"
    if name in ("div1", "divu1"):
        if name == "div1":
            return "ee_div(ctx, 1, %s, %s);" % (s32(rs), s32(rt))
        return "ee_divu(ctx, 1, %s, %s);" % (u32(rs), u32(rt))
    if name in ("mfhi1", "mflo1"):
        return set64(rd, "ctx->%s.d[1]" % name[2:4])
    if name in ("mthi1", "mtlo1"):
        return "ctx->%s.d[1] = %s;" % (name[2:4], u64(rs))
    if name in ("pmfhi", "pmflo"):
        return "R(%d) = ctx->%s;" % (rd, name[3:]) if rd else ""
    if name in ("pmthi", "pmtlo"):
        return "ctx->%s = R(%d);" % (name[3:], rs)
    if name.startswith("pmfhl."):
        fmt = ("lw", "uw", "slw", "lh", "sh").index(name[6:])
        return "ee_pmfhl(ctx, &R(%d), %d);" % (rd, fmt) if rd else ""
    if name == "pmthl.lw":
        return "ee_pmthl(ctx, R(%d));" % rs
    if name in ("pmulth", "pmaddh", "pmsubh"):
        return "ee_pmulth(ctx, %s, R(%d), R(%d), %d, %d);" % (
            d, rs, rt, name != "pmulth", name == "pmsubh")
    if name in ("phmadh", "phmsbh"):
        return "ee_phmadh(ctx, %s, R(%d), R(%d), %d);" % (d, rs, rt,
                                                          name == "phmsbh")
    if name in ("pmultw", "pmaddw", "pmsubw", "pmultuw", "pmadduw"):
        mode = 0 if "mult" in name else 1 if "madd" in name else 2
        return "ee_pmultw(ctx, %s, R(%d), R(%d), %d, %d);" % (
            d, rs, rt, mode, name.endswith("uw"))
    if name in ("pdivw", "pdivuw", "pdivbw"):
        return "ee_%s(ctx, R(%d), R(%d));" % (name, rs, rt)
    return None


# ---- entry points --------------------------------------------------------

def stmt(w, pc):
    """C for a non-control-transfer instruction, "" for a no-op, None if the
    generator cannot translate it."""
    name, _kind = decode(w)
    op = w >> 26
    if op == 0:
        return _special(name, w, pc)
    if op == 1:
        return _regimm(name, w, pc)
    if op == 0x10:
        return _cop0(name, w, pc)
    if op == 0x11:
        return _cop1(name, w, pc)
    if op == 0x12:
        return _cop2(name, w, pc)
    if op == 0x1c:
        return _mmi(name, w, pc)
    return _immediate(name, w, pc)


def cond(w, name):
    """The C condition under which a branch is taken."""
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if name in ("beq", "beql"):
        if rs == rt:
            return "1"
        return "%s == %s" % (u64(rs), u64(rt))
    if name in ("bne", "bnel"):
        return "%s != %s" % (u64(rs), u64(rt))
    if name in ("blez", "blezl"):
        return "%s <= 0" % s64(rs)
    if name in ("bgtz", "bgtzl"):
        return "%s > 0" % s64(rs)
    if name in ("bltz", "bltzl", "bltzal", "bltzall"):
        return "%s < 0" % s64(rs)
    if name in ("bgez", "bgezl", "bgezal", "bgezall"):
        return "1" if rs == 0 else "%s >= 0" % s64(rs)
    if name.startswith("bc1"):
        c = "(ctx->fcr31 & EE_FCC)"
    elif name.startswith("bc0"):
        c = "ee_cop0_cond(ctx)"
    elif name.startswith("bc2"):
        c = "ee_cop2_cond(ctx)"
    else:
        raise ValueError(name)
    return c if name[3] == "t" else "!" + c


def implemented(name, w):
    """True if the generator translates this encoding (for the report)."""
    from decoder import K_NORMAL
    _n, kind = decode(w)
    if kind != K_NORMAL:
        return True
    return stmt(w, 0) is not None
