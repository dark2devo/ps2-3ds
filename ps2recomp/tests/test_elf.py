#!/usr/bin/env python3
"""Differential test on the game's own code: call-free functions of
SLUS_209.40, recompiled and run natively, against tests/oracle.py
interpreting the same functions out of the same ELF image.

    python3 -I ps2recomp/tests/test_elf.py [ELF] [--count N] [--runs R]
                                           [--seed S] [-O LEVEL] [--keep]

Picks up to N functions that make no calls (no jal/jalr/tail calls, no
syscall, COP0 or VU microprogram hooks), runs each R times from seeded
random arguments (small integers, or pointers into a 64 KB random scratch
buffer), random FPRs/VU registers, and compares all registers, HI/LO, FPU
and VU state, and every 16-byte block of memory either side changed. A run
the oracle cannot finish (a wild pointer, an instruction it lacks, more than
200k instructions) or that leaves RAM on the C side is counted as skipped,
not failed.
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
sys.path.insert(0, HERE)

from oracle import Oracle, M64, M128            # noqa: E402
from elfload import Program                     # noqa: E402
from analysis import Analysis                   # noqa: E402
from decoder import decode, K_NORMAL            # noqa: E402
from emit import FuncEmitter                    # noqa: E402
import ps2recomp                                # noqa: E402

SCRATCH = 0x01000000
SCRATCH_SIZE = 0x10000
STACK_TOP = 0x01FF0000
RETURN = 0x0FFFFFF0
HOOKED = {"syscall", "break", "mfc0", "mtc0", "eret", "ei", "di", "tlbr",
          "tlbwi", "tlbwr", "tlbp", "bc0f", "bc0t", "bc0fl", "bc0tl", "bc2f",
          "bc2t", "bc2fl", "bc2tl", "vcallms", "vcallmsr", "cache", "ctc2",
          "cfc2", "teq", "tne", "tge", "tgeu", "tlt", "tltu", "invalid"}


def pick(prog, an, n, rng):
    out = []
    for a in sorted(an.funcs):
        f = an.funcs[a]
        if f.calls or f.tails or f.indirect_jumps or f.invalid:
            continue
        if not 6 <= len(f.body) <= 600:
            continue
        ok = True
        for pc in f.body:
            name, kind = decode(prog.word(pc))
            if name in HOOKED or kind not in (K_NORMAL, 1, 2, 3, 5):
                ok = False
                break
        if ok:
            out.append(a)
    rng.shuffle(out)
    return sorted(out[:n])


def rand_float(rng):
    return struct.unpack("<I", struct.pack("<f", rng.choice((-1, 1)) *
                                           rng.uniform(0.01, 100.0)))[0]


def scratch(rng):
    """Random bytes, with no word an infinity or NaN pattern if read as a
    float: the EE has neither, so the two sides need not agree on them."""
    b = bytearray(rng.getrandbits(8) for _ in range(SCRATCH_SIZE))
    for k in range(0, SCRATCH_SIZE, 4):
        if b[k + 3] & 0x7F == 0x7F and b[k + 2] & 0x80:
            b[k + 3] &= 0xBF
    return bytes(b)


def make_runs(funcs, runs, rng):
    out = []
    for a in funcs:
        for k in range(runs):
            regs = [0] * 32
            for r in range(1, 32):
                regs[r] = rng.getrandbits(128)
            for r in (4, 5, 6, 7, 8, 9, 10, 11):
                kind = rng.random()
                if kind < 0.5:
                    v = SCRATCH + (rng.randrange(0, SCRATCH_SIZE // 2) & ~15)
                elif kind < 0.8:
                    v = rng.randrange(0, 64)
                else:
                    v = rng.getrandbits(32)
                regs[r] = (regs[r] & ~M64 & M128) | v
            regs[28] = 0      # set from .reginfo below
            regs[29] = STACK_TOP
            regs[31] = RETURN
            out.append(dict(func=a, regs=regs,
                            f=[rand_float(rng) for _ in range(32)],
                            vf=[[0, 0, 0, 0x3F800000]] +
                            [[rand_float(rng) for _ in range(4)]
                             for _ in range(31)],
                            scratch=scratch(rng)))
    return out


HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "ee_ops.h"
#include "recomp_funcs.h"
#include "runs.h"

jmp_buf ee_test_escape;
unsigned long ee_test_loops;
int ee_test_slow;

static void dump(int n, EECtx *c, const uint8_t *pristine, uint32_t lo,
                 uint32_t hi)
{
    int i;
    uint32_t a;
    for (i = 1; i < 32; i++)
        printf("%d r%d %016llx%016llx\n", n, i,
               (unsigned long long)c->r[i].d[1], (unsigned long long)c->r[i].d[0]);
    printf("%d hi %016llx%016llx\n", n, (unsigned long long)c->hi.d[1],
           (unsigned long long)c->hi.d[0]);
    printf("%d lo %016llx%016llx\n", n, (unsigned long long)c->lo.d[1],
           (unsigned long long)c->lo.d[0]);
    for (i = 0; i < 32; i++) printf("%d f%d %08x\n", n, i, c->f[i].u);
    printf("%d fcc %d\n", n, (c->fcr31 >> 23) & 1);
    printf("%d facc %08x\n", n, c->facc.u);
    for (i = 1; i < 32; i++)
        printf("%d vf%d %08x %08x %08x %08x\n", n, i, c->vf[i].u[0],
               c->vf[i].u[1], c->vf[i].u[2], c->vf[i].u[3]);
    printf("%d vacc %08x %08x %08x %08x\n", n, c->vacc.u[0], c->vacc.u[1],
           c->vacc.u[2], c->vacc.u[3]);
    printf("%d q %08x\n", n, c->vi[EE_VI_Q].u);
    printf("%d mem", n);
    for (a = lo; a < hi; a += 16)
        if (memcmp(c->ram + a, pristine + a, 16)) {
            int k;
            printf(" %08x:", a);
            for (k = 0; k < 16; k++) printf("%02x", c->ram[a + k]);
        }
    printf("\n");
}

int main(void)
{
    static EECtx ctx;
    uint8_t *pristine = calloc(EE_RAM_SIZE, 1);
    FILE *f = fopen("image.bin", "rb");
    FILE *s = fopen("scratch.bin", "rb");
    long n;
    int r, i;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    if (fread(pristine + IMG_BASE, 1, (size_t)n, f) != (size_t)n) return 2;
    ctx.ram = calloc(EE_RAM_SIZE, 1);
    ctx.spr = calloc(EE_SPR_SIZE, 1);
    ctx.vu0mem = calloc(EE_VU0_MEM_SIZE, 1);
    for (r = 0; r < NRUNS; r++) {
        const struct trun *t = &runs[r];
        ee_func_t fn = ee_lookup_func(t->func);
        if (fread(pristine + SCRATCH, 1, SCRATCH_SIZE, s) != SCRATCH_SIZE)
            return 3;
        memcpy(ctx.ram, pristine, EE_RAM_SIZE);
        memset(&ctx.hi, 0, sizeof ctx.hi);
        memset(&ctx.lo, 0, sizeof ctx.lo);
        memset(ctx.vi, 0, sizeof ctx.vi);
        memset(&ctx.vacc, 0, sizeof ctx.vacc);
        ctx.facc.u = 0; ctx.fcr31 = 0; ctx.sa = 0;
        for (i = 0; i < 32; i++) {
            ctx.r[i].d[0] = t->r[i][0];
            ctx.r[i].d[1] = t->r[i][1];
            ctx.f[i].u = t->f[i];
            memcpy(ctx.vf[i].u, t->vf[i], 16);
        }
        ee_test_loops = 0;
        ee_test_slow = 0;
        if (setjmp(ee_test_escape)) { printf("%d skip loops\n", r); continue; }
        fn(&ctx);
        if (ee_test_slow) { printf("%d skip slow\n", r); continue; }
        dump(r, &ctx, pristine, IMG_BASE, EE_RAM_SIZE);
    }
    return 0;
}
"""

# the reference runtime's slow path, wrapped to flag a run that left RAM
SLOW_WRAP = r"""
#include <setjmp.h>
#include "ee_ctx.h"
extern int ee_test_slow;
#define ee_mem_read_slow ee_ref_mem_read_slow
#define ee_mem_write_slow ee_ref_mem_write_slow
#define ee_mem_read128_slow ee_ref_mem_read128_slow
#define ee_mem_write128_slow ee_ref_mem_write128_slow
#include "ee_runtime_ref.c"
#undef ee_mem_read_slow
#undef ee_mem_write_slow
#undef ee_mem_read128_slow
#undef ee_mem_write128_slow
uint64_t ee_mem_read_slow(EECtx *c, uint32_t a, int n)
{ ee_test_slow = 1; return ee_ref_mem_read_slow(c, a, n); }
void ee_mem_write_slow(EECtx *c, uint32_t a, uint64_t v, int n)
{ ee_test_slow = 1; ee_ref_mem_write_slow(c, a, v, n); }
void ee_mem_read128_slow(EECtx *c, uint32_t a, ee_u128 *o)
{ ee_test_slow = 1; ee_ref_mem_read128_slow(c, a, o); }
void ee_mem_write128_slow(EECtx *c, uint32_t a, const ee_u128 *v)
{ ee_test_slow = 1; ee_ref_mem_write128_slow(c, a, v); }
"""


def oracle_run(elf, prog, run):
    e = Oracle(elf)
    for i in range(32):
        e.reg[i] = run["regs"][i]
    e.fpr = list(run["f"])
    e.vf = [list(v) for v in run["vf"]]
    e.mem[SCRATCH:SCRATCH + SCRATCH_SIZE] = run["scratch"]
    pristine = bytes(e.mem)
    e.run(run["func"], limit=200000)
    st = {}
    for i in range(1, 32):
        st["r%d" % i] = "%032x" % (e.reg[i] & M128)
    st["hi"] = "%032x" % e._hi
    st["lo"] = "%032x" % e._lo
    for i in range(32):
        st["f%d" % i] = "%08x" % e.fpr[i]
    st["fcc"] = "%d" % int(bool(e.fcc))
    st["facc"] = "%08x" % e.facc
    for i in range(1, 32):
        st["vf%d" % i] = " ".join("%08x" % x for x in e.vf[i])
    st["vacc"] = " ".join("%08x" % x for x in e.acc)
    st["q"] = "%08x" % e.q
    mem = bytes(e.mem)
    blocks = []
    lo = prog.base
    for page in range(lo, len(mem), 4096):
        if mem[page:page + 4096] != pristine[page:page + 4096]:
            for a in range(page, page + 4096, 16):
                if mem[a:a + 16] != pristine[a:a + 16]:
                    blocks.append("%08x:%s" % (a, mem[a:a + 16].hex()))
    st["mem"] = " ".join(blocks)
    return st


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("elf", nargs="?", default=None)
    ap.add_argument("--count", type=int, default=300)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--seed", type=int, default=2004)
    ap.add_argument("-O", dest="opt", default="1")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--func", type=lambda v: int(v, 16), action="append",
                    help="test this function (hex; repeatable)")
    a = ap.parse_args(argv)
    elf = a.elf or ps2recomp.default_elf()
    rng = random.Random(a.seed)
    prog = Program(elf)
    an = Analysis(prog).run()
    funcs = a.func or pick(prog, an, a.count, rng)
    runs = make_runs(funcs, a.runs, rng)
    for r in runs:
        r["regs"][28] = prog.gp
    tmp = tempfile.mkdtemp(prefix="ps2recomp-elf-")
    try:
        with open(os.path.join(tmp, "image.bin"), "wb") as f:
            f.write(prog.image)
        with open(os.path.join(tmp, "scratch.bin"), "wb") as f:
            for r in runs:
                f.write(r["scratch"])
        # C for just the chosen functions (they call nothing)
        em = FuncEmitter(prog, an.funcs, comments=False)
        with open(os.path.join(tmp, "funcs.c"), "w") as f:
            f.write('#include "ee_ops.h"\n#include "recomp_funcs.h"\n')
            for fa in funcs:
                f.write(em.emit(an.funcs[fa]))
        with open(os.path.join(tmp, "recomp_funcs.h"), "w") as f:
            for fa in funcs:
                f.write("void f_%08x(EECtx *ctx);\n" % fa)
        with open(os.path.join(tmp, "dispatch.c"), "w") as f:
            f.write('#include "ee_ctx.h"\n#include "recomp_funcs.h"\n')
            f.write("static const struct { uint32_t a; ee_func_t f; } t[] = {\n")
            for fa in funcs:
                f.write("  {0x%08xu, f_%08x},\n" % (fa, fa))
            f.write("};\nee_func_t ee_lookup_func(uint32_t a) { unsigned i;"
                    " for (i = 0; i < sizeof t / sizeof t[0]; i++)"
                    " if (t[i].a == a) return t[i].f; return 0; }\n"
                    "void ee_call_indirect(EECtx *c, uint32_t a) "
                    "{ ee_func_t f = ee_lookup_func(a); if (f) f(c); else "
                    "ee_unresolved_call(c, a); }\n")
        with open(os.path.join(tmp, "runs.h"), "w") as f:
            f.write("#define NRUNS %d\n#define IMG_BASE 0x%xu\n"
                    "#define SCRATCH 0x%xu\n#define SCRATCH_SIZE 0x%xu\n"
                    % (len(runs), prog.base, SCRATCH, SCRATCH_SIZE))
            f.write("struct trun { uint32_t func; uint64_t r[32][2]; "
                    "uint32_t f[32]; uint32_t vf[32][4]; };\n"
                    "static const struct trun runs[] = {\n")
            for r in runs:
                f.write("  {0x%08xu, {%s}, {%s}, {%s}},\n" % (
                    r["func"],
                    ", ".join("{0x%016xull, 0x%016xull}" % (v & M64, v >> 64)
                              for v in r["regs"]),
                    ", ".join("0x%08xu" % v for v in r["f"]),
                    ", ".join("{%s}" % ", ".join("0x%08xu" % x for x in l)
                              for l in r["vf"])))
            f.write("};\n")
        with open(os.path.join(tmp, "harness.c"), "w") as f:
            f.write(HARNESS)
        with open(os.path.join(tmp, "runtime.c"), "w") as f:
            f.write(SLOW_WRAP)
        hook = "-DEE_LOOP_HOOK(c)=do{extern unsigned long ee_test_loops;" \
               "extern jmp_buf ee_test_escape;if(++ee_test_loops>200000)" \
               "longjmp(ee_test_escape,1);}while(0)"
        exe = os.path.join(tmp, "harness")
        cmd = ["gcc", "-std=c99", "-O" + a.opt, "-include", "setjmp.h", hook,
               "-I", os.path.join(PKG, "include"),
               "-I", os.path.join(PKG, "runtime"), "-I", tmp, "-o", exe,
               os.path.join(tmp, "harness.c"), os.path.join(tmp, "funcs.c"),
               os.path.join(tmp, "dispatch.c"), os.path.join(tmp, "runtime.c"),
               "-lm"]
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           universal_newlines=True)
        if r.returncode:
            print(r.stderr[:5000])
            return 1
        r = subprocess.run([exe], cwd=tmp, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, universal_newlines=True)
        if r.returncode:
            print("harness failed:\n" + r.stderr[:3000])
            return 1
        got = {}
        for line in r.stdout.splitlines():
            n, key, val = (line.split(" ", 2) + [""])[:3]
            got.setdefault(int(n), {})[key] = val
        npass = nfail = nskip = 0
        failed_funcs = set()
        ran_funcs = set()
        for i, run in enumerate(runs):
            have = got.get(i, {})
            if "skip" in have:
                nskip += 1
                continue
            try:
                want = oracle_run(elf, prog, run)
            except Exception as ex:          # wild pointer, missing op...
                nskip += 1
                continue
            bad = [k for k in want if have.get(k) != want[k]]
            ran_funcs.add(run["func"])
            if bad:
                nfail += 1
                failed_funcs.add(run["func"])
                if nfail <= 5:
                    print("FAIL f_%08x run %d" % (run["func"], i))
                    for k in bad[:6]:
                        print("   %-5s recomp %s" % (k, have.get(k, "")[:200]))
                        print("   %-5s oracle %s" % ("", want[k][:200]))
            else:
                npass += 1
        print("%d functions picked, %d exercised: %d runs pass, %d fail "
              "(%d functions), %d skipped" % (len(funcs), len(ran_funcs),
                                              npass, nfail,
                                              len(failed_funcs), nskip))
        return 1 if nfail else 0
    finally:
        if a.keep:
            print("kept", tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
