# ps2recomp -- the EE executable as C

The Yu-Gi-Oh! port runs the game's own code. `ps2recomp/` statically
recompiles the Emotion Engine executable `SLUS_209.40` (R5900, Metrowerks
MW MIPS C 2.4.1, no symbols) into portable C99 that builds with the host
gcc and with devkitARM for the New 3DS. The design follows the sibling P3P3DS
project's PSPRecomp (function discovery, one C function per guest function,
a context struct, a sorted dispatch table for indirect calls, the output
split over many files), adapted to the R5900: 128-bit GPRs, MMI, the second
multiply pipeline, the EE's float model and VU0 macro mode.

The generated C is derived from the game binary: it goes to `build-ygo/`
(gitignored) and is never committed. The syscalls, IOP RPC, VU1 microcode
and the main loop the runtime has to provide are surveyed in
[ee-runtime.md](ee-runtime.md).

## Use

    python3 -I ps2recomp/ps2recomp.py                    # -> build-ygo/recomp
    python3 -I ps2recomp/compile_check.py                # gcc + arm-none-eabi-gcc -c
    python3 -I ps2recomp/tests/test_recomp.py            # snippets vs the oracle
    python3 -I ps2recomp/tests/test_elf.py               # game functions vs the oracle

The ELF is found like the other ygo tools: `$YGO_DISC/SLUS_209.40`, else the
first `PS2 Files/YGO-CMC` above the checkout. `ps2recomp.py ELF -o DIR`
takes another; `--entries FILE` adds function entries (one hex address a
line -- the way to feed back addresses the runtime reports through
`ee_unresolved_call`), `--per-file N` sets the instructions per output file,
`--patch ADDR:OLD:NEW` translates another instruction at an address (`ps2rt/recomp.args`),
`--no-comments` drops the per-instruction disassembly comments.
`compile_check.py` needs `source /etc/profile.d/devkit-env.sh` (or
`$DEVKITARM`) for the ARM half.

Output, in `build-ygo/recomp/`:

| file | |
|---|---|
| `recomp_NNN.c` | the functions, ~10 000 instructions a file (75 files) |
| `recomp_funcs.h` | a prototype for every `f_XXXXXXXX` |
| `recomp_dispatch.c` | `ee_func_addrs[]`, `ee_lookup_func()` (binary search), `ee_call_indirect()` |
| `functions.csv` | address, confidence, size, calls, tail calls, tables, indirect jumps |
| `report.txt` | coverage, opcode histogram, untranslated encodings, rejected candidates, unresolved `jr` |

## Pipeline

| module | does |
|---|---|
| `elfload.py` | PT_LOAD segments into one image, the entry, gp from `.reginfo` (`0x00476670`) |
| `decoder.py` | word -> (mnemonic, control-flow kind), memoised; the whole EE user set |
| `analysis.py` | function discovery and bodies, jump tables |
| `codegen.py` | one instruction -> C statement(s); branch conditions |
| `emit.py` | a function's body -> C with gotos, delay slots folded in |
| `ps2recomp.py` | the driver: files, dispatch table, report |

The whole ELF takes about 7 s (3-4 s analysis, 3 s writing 57 MB of C).

### Function discovery

`SLUS_209.40` has one RWX segment (text and data together, `0x00100000` to
`0x0046e800`, .bss to `0x0050ab80`) and no symbols. Entries come from, in
decreasing confidence:

| source | count | what |
|---|---|---|
| entry | 1 | `0x002790b8` (crt0: clears the GPRs with `padduw`, sets up the thread) |
| call | 4789 | `jal` / `bgezal` targets in traced code |
| dataptr | 4666 | words outside traced code pointing at a plausible start in text (vtables, callback tables) |
| codeptr | 206 | `lui`/`addiu` (or `ori`) pairs in traced code that build one (thread entries, callbacks) |
| gap | 2343 | untraced text that decodes cleanly from a plausible start |
| **total** | **12005** | |

A *plausible start* decodes cleanly to its first branch and either opens
with `addiu sp,sp,-N` or follows (past nop padding) a `jr ra`, `j`, `eret`
or unconditional branch. The order matters: strict rounds take only
candidates with a prologue and trace them first, so the jump tables inside
them are resolved before weaker candidates are considered -- otherwise the
tables' case labels (which follow unconditional branches too) pass as
functions and the switch bodies get traced once per case. Gap candidates
whose trace runs into already-traced code (dead code inside a function)
are dropped. Text ends where traced code ends (`0x003d8750`), grown when a
call lands just past it; after that come the VU microcode and data.

A function's body is everything reachable from its entry by branches,
`j` to non-entries and jump tables; it stops at `jr ra`, at other entries
(a fall-through or branch into another entry is a tail call) and at `j` to
an entry. Bodies may overlap -- code shared by two entries is duplicated in
the C (2.9% of emitted instructions).

Jump tables: a forward symbolic pass over the 24 instructions before
`jr rX` follows `lui`/`addiu` constants, `sll ...,2` indices, the `addu`
and the `lw`; an `sltiu` on the index before the `sll` bounds the table,
else it is read until the first word that is not a code address inside the
function's stretch of text. 147 tables resolve; 135 `jr rX` do not, and go
through `ee_call_indirect` -- almost all are C++ virtual tail calls
(`lw t9,0(a0); lw t9,N(t9); jr t9`) or tail calls through a table of
function pointers, which is what they are.

Coverage of `0x00100000..0x003d8750`: 726 862 of 745 940 words (97.4%);
of the 682 939 non-zero words, 681 739 (**99.82%**). The ~1 200 non-zero
words left are unreachable fragments (974 rejected gap candidates run into
other code). No traced function contains an invalid encoding.

### The C

```c
void f_002b16c0(EECtx *ctx)
{
    /* 002b16c0: andi v0,a0,0xffff */
    R(2).d[0] = R(4).d[0] & 0xffffull;
    ...
    /* 002b16e0: lw v1,0(v0) */
    R(3).d[0] = (uint64_t)(int64_t)(int32_t)ee_rd32(ctx, R(2).w[0]);
```

* `ctx->r[n]` is an `ee_u128`. Scalar instructions write the low 64 bits
  and leave the upper 64 alone, as the R5900 does; 32-bit results are
  sign-extended (`EE_S32`). Reads of `$zero` are the constant 0, writes to
  it are dropped (`r[0]` stays zero for the MMI helpers that read it).
* `paddub/padduw/por rd, rs, zero` -- Metrowerks' 128-bit register move,
  17 700 of them -- become a plain struct copy.
* Branches: `c_ = cond; <delay slot>; if (c_) goto L;` (the condition is
  read before the slot runs); branch-likely `if (cond) { <slot>; goto L; }`.
  A delay slot that is itself a branch target is emitted a second time on
  its own. Backward gotos pass through `EE_LOOP_HOOK(ctx)` (empty unless the
  runtime defines it -- for preempting loops that poll a vsync flag).
* Calls: `R(31).d[0] = pc + 8; <slot>; f_target(ctx);` and the code after
  the call continues: a `jr ra` is a C `return`. `jalr`, `jr rX` without a
  table and jumps outside known code go through
  `ee_call_indirect(ctx, addr)`, which binary-searches the 12 005-entry
  table and calls `ee_unresolved_call()` when it misses. `ctx->pc` is set
  before every hook and indirect call.
* Memory: `ee_rd8/16/32/64/128`, `ee_wr*` -- one compare and a `memcpy` on
  `ctx->ram` for addresses below 32 MB; everything else (the uncached and
  KSEG mirrors `0x20000000`/`0x30000000`/`0x80000000`/`0xA0000000`, the
  scratchpad at `0x70000000`, hardware registers at `0x1000xxxx`/`0x1200xxxx`,
  VU memory) goes to the runtime's `ee_mem_read_slow`/`ee_mem_write_slow`.
  `lq`/`sq`/`lqc2`/`sqc2` drop the low four address bits. `lwl/lwr/ldl/ldr`
  and the stores merge as on a little-endian R5900 (`lwr` keeps bits 63..32
  unless it loads a whole word).

### Upper halves

The passes after `emit.py`: `framesave.py`, then `regcache32.py` (registers
in 32-bit locals) with `liveness.py` (backward: what is read later) and
`signext.py` (forward: what is a sign-extended word), both over the whole
program. `PS2RECOMP_NO_SX` / `PS2RECOMP_NO_LIVE` turn them off,
`PS2RECOMP_SX_CHECK=1` / `PS2RECOMP_LIVE_POISON=1` make test builds.
Functions in `--hle`'s list marked `words` read their arguments as words.

### `include/ee_ctx.h` -- the runtime interface

`EECtx` holds the 32 128-bit GPRs, HI and LO as 128-bit registers (HI1/LO1
are their upper halves, so `pmfhi` after `mult1` sees them, as on the
hardware), SA, the COP1 registers, ACC and FCR31, VU0's vf/vi registers
(control registers at vi16..31, Q at vi22, I at vi21, clip flags at vi18)
and ACC, and pointers to RAM (32 MB), the scratchpad (16 KB) and VU0 data
memory (4 KB). The hooks a runtime implements:

| hook | for |
|---|---|
| `ee_mem_read_slow` / `_write_slow` / `_read128_slow` / `_write128_slow` | everything outside main RAM |
| `ee_syscall(ctx, pc, code)` | `syscall` (the call number is in v1); 167 sites |
| `ee_break(ctx, pc, code, kind)` | `break` and taken traps |
| `ee_cop0_read` / `ee_cop0_write` / `ee_cop0_op` / `ee_cop0_cond` | `mfc0` (Status, Cause, EPC, BadVAddr), `mtc0`, `eret`/`ei`/`di`/`tlb*`, `bc0f` |
| `ee_cop2_cond` | `bc2f/t` (VU0 busy) |
| `ee_vu0_callms` | `vcallms`/`vcallmsr` (none in this game) |
| `ee_vu_ctrl_read` / `_write` | `cfc2` of VPU-STAT, `ctc2` to FBRST and CMSAR1 (starts VU1) |
| `ee_cache_op` | `cache` |
| `ee_unresolved_call`, `ee_bad_insn` | dispatch misses, untranslatable words |

and the generated `ee_call_indirect`, `ee_lookup_func`, `ee_func_addrs[]`
and `ee_func_count` come back the other way. `ps2recomp/runtime/ee_runtime_ref.c`
is a minimal implementation (RAM mirrors, scratchpad and VU0 memory in the
slow path, everything else logged or fatal) that the tests link and the real
runtime can start from.

### Floats

The EE FPU and VU have no infinities, NaNs or denormals and round toward
zero. `ee_ops.h` computes in host single precision and, with `EE_FPU_CLAMP`
(default 1), turns an infinite or NaN result into +/-`FLT_MAX`; division
(`div.s`, `vdiv`, `rsqrt.s`, `vrsqrt`) by zero or by a denormal gives
+/-`FLT_MAX` by the XOR of the signs (0/0 included); `sqrt.s`/`vsqrt` take
the root of the magnitude; `cvt.w.s`/`vftoi` truncate and saturate.
`madd.s`/`vmadd` round the product and then the sum (no fused multiply-add:
the C has separate `ee_fmul`/`ee_fadd`). What stays host behaviour is the
rounding mode and denormals: a runtime that wants the EE's chopping sets
round-toward-zero (ARM FPSCR.RMode = 3; `fesetround(FE_TOWARDZERO)` on the
host) and FPSCR.FZ for the flush to zero. Inputs that are infinity/NaN bit
patterns (which the EE would read as huge numbers) are not specially
handled.

### VU0 macro mode

All macro-mode instructions translate, upper (lane-wise add/sub/mul/max/
min/madd/msub in their plain, broadcast, Q and I forms, into a register or
ACC; `vopmula`/`vopmsub`; `vabs`, `vmove`, `vmr32`, `vitof*`, `vftoi*`;
`vclipw`; `vdiv`/`vsqrt`/`vrsqrt` into Q) and lower (`viadd`/`visub`/
`viand`/`vior`/`viaddi`, `vmtir`/`vmfir`, `vilwr`/`viswr`, `vlqi`/`vlqd`/
`vsqi`/`vsqd` on VU0 data memory, `vrinit`/`vrget`/`vrnext`/`vrxor`), and
the transfers. vf00 reads as (0,0,0,1) and is never written. The MAC and
status flags are not computed (no instruction in the game reads them;
`cfc2` of vi16/vi17 returns whatever was stored); the clip flags are.
`vwaitq`/`vnop` are no-ops: macro mode is synchronous here.

## Instruction coverage

Every encoding that occurs in traced code is translated -- the report's
"untranslated" lines are empty. The histogram (each covered address once):

| class | mnemonics (count) |
|---|---|
| integer | addiu 96012, lw 80507, lui 53026, nop 45123, daddu 40102, sw 32897, addu 21277, lbu 16591, sll 14948, andi 13780, sd 12922, sb 12330, ld 11678, lhu 6032, or 5550, ori 4477, sh 4462, slt 4425, and 4276, slti 3250, subu 2744, sltu 2645, sra 1848, srl 1834, daddiu 1635, lb 1516, lh 1206, sltiu 796, dsll 480, movz 439, sllv 377, xori 365, movn 276, dsubu 267, xor 165, nor 137, srlv 124, srav 112, sub 87, dsrl 81, lwu 63, addi 34, dsllv 34, dsra 30, dsrlv 18, add 3; dsll32 8308, dsrl32 5013, dsra32 2722 |
| unaligned | ldl/ldr/sdl/sdr 88 each, lwl/lwr/swl/swr 17 each |
| mult/div | mult 1782, mfhi 679, div 335, mflo 255, divu 123, multu 69, mtlo 4, mthi 1; mult1 169, mflo1 12, div1 11, maddu 7, madd 3, mfhi1/mthi1/mtlo1 1 |
| control | beq 41802, jal 37148, bne 19125, jr 11259, jalr 4187, beql 1572, bltz 1091, blez 1031, bgez 1020, j 928, bnel 699, bgtz 227, bgezl 87, blezl 56, bltzl 52, bgtzl 20 |
| 128-bit / MMI | paddub 17694, lq 16006, sq 15894, qfsrv 106, paddh 76, mtsab 60, prot3w 52, psrlh 50, pcpyld 45, pcpyud 38, pextlb 38, pand 30, pnor 30, padduw 29, pextub 20, psubb 15, por 12, pcgth 6, psrah 6, pmaxh 4, pminh 4, ppacb 4, psllh 4, psubw 4, pcpyh 3, pxor 3, pmfhl.lh 2, pmulth 2, psubsh 2, mfsa 1, mtsah 1, plzcw 1 |
| COP1 | lwc1 9146, swc1 6730, mtc1 4441, mul.s 2270, add.s 1540, cvt.s.w 1486, div.s 1367, mov.s 1195, sub.s 948, mfc1 778, cvt.w.s 769, bc1f 710, c.lt.s 632, bc1t 630, c.le.s 495, madd.s 297, neg.s 253, c.eq.s 234, adda.s 198, mula.s 134, msub.s 70, sqrt.s 64, suba.s 36, bc1fl 15, bc1tl 6, ctc1 1 |
| COP2 (VU0) | vmadda.bc 130, lqc2 128, qmtc2 69, vmadd.bc 69, vmula.bc 67, sqc2 41, qmfc2 26, vclipw 24, cfc2 17, vmul.i 16, vmul.bc 12, vadd 5, vnop 5, ctc2 3, vadd.bc 2, vadda.bc 2, vdiv 2, vmul 2, vmul.q 2, vwaitq 2 |
| system | syscall 167, sync 70, break 47, mfc0 24, cache 17, ei 17, mtc0 4, di 2, bc0f 1, eret 1 |

The decoder and code generator also cover what the game does not use (the
rest of MMI0-3, all VU0 macro instructions, traps, `pmthl`, the other
`pmfhl` forms...); anything a future ELF used that is missing would show in
the report and be emitted as an `ee_bad_insn()` call rather than silently
mistranslated.

## Verification

**Snippet tests** (`tests/test_recomp.py`): 28 hand-assembled functions
(`tests/asm.py` is a small assembler) covering 32- and 64-bit ALU ops and
compares, mult/div with the EE's divide-by-zero results, the second
pipeline, every load/store including lq/sq masking and the unaligned
pairs, loops, delay slots that overwrite a branch's operand, every
branch-likely, a delay slot that is also a branch target, jal/jalr/bgezal/
a nested call/a `j` tail call, a function whose body reaches below its
entry, a jump-table switch with fall-through
cases, all 104 MMI instructions (with operands at the saturation edges),
the HI/LO MMI ops, qfsrv/mtsab/mtsah/plzcw/pdivbw, the COP1 set with the
EE's FLT_MAX results, the ACC forms and the four branches, and VU0 matrix
code (vmula/vmadda broadcast chains, lqc2/sqc2, qmtc2/qmfc2), I and Q
forms, vdiv/vsqrt/vrsqrt, vclipw, vopmula/vopmsub, vmax/vmini, vabs,
vmove, vmr32, vftoi0. Each runs from seeded random 128-bit registers and
random floats, and every GPR (128 bits), HI/LO (128 bits), FPR, ACC, the
condition bit, vf1-31, VU ACC, Q, I, the clip flags, the 1 KB data window
and the stack must match the oracle. The oracle (`tests/oracle.py`) is
`tools/mipsemu.py` extended to the hardware's model: HI1/LO1 as the upper
halves of HI/LO, scalar ops keeping the upper 64 bits, movz/movn testing
64 bits, every overflow +/-FLT_MAX, and an independent Python
implementation of all of MMI, mtsah/mfsa, the COP1 ACC forms and the VU0
control-register transfers. 28/28 pass at -O0, -O1, -O2 and -O3 (and
with clang) over ten different seeds; deliberately broken helpers (a non-saturating psubsh,
an `lwr` merging the wrong way, likely branches that do not annul, a wrong
vopmula lane order) each make cases fail.

**Game code** (`tests/test_elf.py`): picks call-free functions of
`SLUS_209.40` itself (no hooks), runs each three times from random
arguments (small integers or pointers into a 64 KB random buffer), random
registers and floats, recompiled and in the oracle, and compares all
registers and every 16-byte block of the 32 MB RAM either side changed.
Runs that wander out of RAM (wild pointers from random data) or loop more
than 200 000 times are skipped. With the default 300 functions: 250
exercised, 601 runs pass, 0 fail (299 skipped); with 1 000 functions and two
runs each (`--seed 99 --count 1000 --runs 2`): 767 exercised, 1 339 runs
pass, 0 fail (661 skipped). It found one real bug: 306 functions whose body
reaches below their entry (a `j` back to code before it) started running
at the lowest address; the C now opens with a `goto` to the entry.

**Whole-ELF build** (`compile_check.py`, 16 jobs, -O1, -Wall):

| | errors | warnings | objects | wall | slowest file |
|---|---|---|---|---|---|
| host gcc 15.2 (x86-64) | 0 | 0 | 26.1 MB | 45 s | 15 s |
| arm-none-eabi-gcc (devkitARM, -march=armv6k -mfloat-abi=hard) | 0 | 0 | 24.2 MB | 57 s | 18 s |

75 files, 57 MB of C with comments. The ARM code is 19.3 MB of .text
(about 26 bytes per MIPS instruction): it fits the New 3DS, but see the
performance note below.

## Known gaps

* **Threads and non-returning control flow.** Guest functions are C
  functions, so a guest call stack is the host's. The EE kernel's threads
  (CreateThread/StartThread/SleepThread...), `setjmp`/`longjmp`-style code
  and exception handlers that `eret` need the runtime: host threads or
  coroutines per EE thread, `ee_syscall` hooks that switch between them, and
  `ee_unresolved_call` for a `jr` to a return address that is not a
  function entry. `ExitThread`-like syscalls that never return need a
  longjmp out of the hook.
* **Interrupt and DMA handlers** registered through syscalls are called by
  the runtime with `ee_call_indirect`; nothing preempts guest code except
  `EE_LOOP_HOOK` at back edges.
* **Discovery is heuristic.** `gap` and weak `dataptr` entries may include
  a few spurious functions (harmless: extra C), and an entry reached only
  through a computed address may be missing: the runtime reports it through
  `ee_unresolved_call`, and `--entries` adds it.
* **Floats:** host rounding mode and denormals unless the runtime sets
  them (above); infinity/NaN input bit patterns are not read as the EE
  would; VU MAC/status flags are not computed.
* **Performance is untuned.** Every GPR lives in `ctx` memory and every
  scalar write stores 64 bits (two stores on ARM); memory goes through
  `memcpy` on `ctx->ram`, so gcc cannot keep registers in host registers
  across loads and stores. Next: cache GPRs in C locals within a function
  (spilled around calls and hooks), drop the upper-32-bit stores where a
  value is provably only used as 32 bits, and give the generated code a
  restrict-qualified RAM pointer.
* The IOP side (IRX modules, sound driver) is not recompiled -- the
  runtime emulates the RPC services instead (see ee-runtime.md).
