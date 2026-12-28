# Yu-Gi-Oh! CMC -- the VU microcode and its recompiler

Alchemy draws everything 3D (and its sprites) through one library of VU
microcode in `SLUS_209.40`. This document describes the library, the
execution model the port uses for it, and the VU -> C static recompiler
that runs it on the 3DS. `ee-runtime.md` section 5 is the survey that led
here.

| file | what |
|---|---|
| `tools/ygo_vu.py` | the library: module table, blocks, structured decoder, entry points, `--hazards` survey |
| `tools/vuemu.py` | the reference interpreter (the model below, in exact integer arithmetic); `--self-test` |
| `ps2recomp/vu/vurecomp.py` | the recompiler: library -> `build-ygo/vu/*.c` (derived data, gitignored) |
| `ps2recomp/vu/vu_state.h` | `VUState` and the runtime API -- the contract with the EE runtime and the GS back end |
| `ps2recomp/vu/vu_float.h` | the float model and pipeline helpers, inline, for the generated code |
| `ps2recomp/vu/vu_runtime.c` | `vu_exec` (dispatch by micro address), upload map, EFU, state I/O |
| `ps2recomp/vu/vu_native.c` | hand-written C for the hottest modules, run instead of their blocks (section 3, "Native modules") |
| `ps2recomp/vu/Makefile`, `test/vu_check_main.c` | host build of the generated code and its test driver |
| `tools/ygo_vu_check.py` | the differential tests (C vs Python, bit for bit) |

    python3 -I tools/ygo_vu.py                    # module table and blocks
    python3 -I tools/ygo_vu.py --dis TRANS_MVP    # one module (or a library offset)
    python3 -I tools/ygo_vu.py --hazards          # what the code relies on
    python3 -I tools/vuemu.py --self-test
    python3 -I tools/ygo_vu_check.py              # generate, build, test (~3 min)

## 1. The library and its tables

**The code.** 81 728 bytes at EE `0x003d8780..0x003ec6c0`, right after the
last function of `.text`: 10 216 raw 64-bit instruction pairs (lower word
first, then upper, little endian). Not wrapped in VIF codes; the uploader
builds MPGs from it (templates `MARK; MPG num=0 addr=0` at `0x003f8c48`,
`0x003fcbe8`, patched per upload by the module manager initialised at
`0x00240d00`: 384 records of 64 bytes at `0x00474420`, capacities 512
(VU0) and 2048 (VU1) instructions). Every pair decodes; no D/T/M bits are
set anywhere; 12 E-bits; 179 I-bits.

**Symbol string** at `0x003f98f0`, NUL-terminated ASCII:

    vu1_entry_UCODE_BEGIN;0;vu1_entry_EXECUTE_PATH;16;vu1_end_EXECUTE_PATH;144;...

pairs of `name;decimal byte offset from the library start`. 177
`vu1_entry_` symbols, 175 with a matching `vu1_end_` (UCODE_BEGIN at 0 and
CULL_SHARED at 61648, the start of CULL_FRONTFACE, have none), in library
order. A *module* is the range
`[entry, end)`. Several names can share a range (`LIGHT_LOCAL_1_NOSPEC`,
`LIGHT_LOCAL_OBJ_1_NOSPEC` and `LIGHT_SHARED_LOCAL_1_NOSPEC` are one
code range) and some modules lie inside another (`LIGHT_N_POSITIONAL`,
4 pairs, sits at the start of `LIGHT_SHARED`, 372 pairs). Two stretches
belong to no module: offset 0..16 (UCODE_BEGIN: `E nop / b 0x0000` and a
pad pair) and 53616..53632 inside the CLIP group.

**Module records** at `0x003f6d60`: `.`-separated records
`NAME;stage mask;;slot word;;;;SHARED` (172 records, 155 distinct names --
`TRANS_MVPS_TEXTURE` and friends appear twice, once per SHARED group).
`SHARED` names the shared block the module needs uploaded with it
(`LIGHT_N_POSITIONAL;16384;;1;;;;LIGHT_SHARED`). The 20 modules without a
record are exactly the `*_SHARED*` blocks themselves. The stage mask is a
bit set by pipeline stage (observed: EXECUTE `0x40000000`, BLEND `0x4`,
LIGHT `0x80/0x100/0x2000/0x4000/0x8000`, TEXGEN `0x1000`, FOG
`0x1000000`, VIEWPORT `0x2000000/0x4000000/0x8000000`, CALC
`0x20000000`, MULTIPASS `0x10000/0x200000/0x80000000`, TRANS/COMPRESS
combinations such as `0x2040800`) **(meaning of each bit: guess)**. The
slot word's low byte is a flag set (`0x01` 125 records, `0x31` 14, `0x05`
6, `0x11` 4, `0x131` 4, `0x51`, `0x41`) and its high half a small index
(0..16) **(guess: variant/slot number)**.

**Blocks.** Modules whose ranges overlap are uploaded together (a module
and its SHARED group); the union is a *block*: 143 blocks. Every
PC-relative branch in the library stays inside its block (checked by
`--hazards`), so a block is position independent apart from `bal`/`jalr`
link values and `jr` targets, which are absolute micro addresses. The
recompiler's unit is the block.

| family | modules | pairs | what |
|---|---:|---:|---|
| EXECUTE_*, XGKICK_GS | 11 | 6..42 | batch dispatcher: relocate batch pointers by TOP, `jr` to the next stage from a jump list in data memory (qword 78, then 79..), stop (`E`) and kick |
| TRANS_* (incl. SPRITE, MV*) | 33 | 22..100 | transform: model-view-projection, perspective divide (`div` -> Q), clip codes, sprites |
| LIGHT_* | 50 | 4..372 | lighting: 4 infinite lights, local (point) and spot lights, with/without specular, `_MC_A/D/E/S/AD` = material colour as ambient/diffuse/emissive/specular |
| CLIP_* | 25 | 4..334 | trivial reject/cull, guard-band clipping of strips/fans/lines/sprites (CLIP_SHARED 334) |
| VIEWPORT_KICK_END* | 8 | 42..62 | viewport scale/offset, `ftoi4` to GS fixed point, build the GIF tag, `xgkick` |
| CALC_*, NORMALIZE_NORMALS | 5 | 22..72 | matrix products, normal matrix, normalisation |
| TEXGEN_*, FOG_*, CLIP_FOG_* | 10 | 24..98 | texture coordinate generation (linear, spherical env map, eye), fog (linear, exp, exp2: the exp is a polynomial in the microcode) |
| CULL_* | 3 | 2..32 | back/front-face culling |
| MULTIPASS_* | 19 | 32..66 | save/replay vertex output for multi-pass rendering |
| COMPRESS_*, DECOMPRESSION* | 13 | 66..118 | compressed (integer) vertex formats |
| PARTICLE_UPDATE, SCALE_COLORS | 2 | 36..122 | |
| BLEND_W1..W4(_NORMAL) | 8 | 50..66 | skinning with 1..4 weights; no EFU, no XGKICK: run on VU0 in micro mode (fits its 512 pairs) |

The full list with offsets: `python3 -I tools/ygo_vu.py` or
`python3 -I tools/ygo_elf_scan.py vu`.

**How the pipeline is driven** (from EXECUTE_PATH/RENDERLIST/ENDSTAGE and
the stage endings): VIF1 unpacks a batch to TOP; MSCAL starts the first
stage; `xtop vi03` gives the batch base; stages read the vertex count at
`TOP+0` and the relocated pointers at `TOP+1`, and leave with
`ilw.x vi04,0(vi01); jr vi04; iaddiu vi01,vi01,1` -- vi01 walks a list of
module addresses (in pairs, i.e. micro address / 8) that the EE wrote to
data memory. EXECUTE_ENDSTAGE begins with an E-bit pair: the program stops
there and the next MSCNT resumes at the pair after the delay slot, which
is why E-bit continuations are entry points. The CLIP stages call CULL_*
and back with `jalr`/`jr vi15`.

## 2. Execution model

The model is what `tools/vuemu.py` implements and what the generated C
reproduces exactly. Where it simplifies the hardware, the survey in
section 4 shows the library does not depend on the difference.

* **Pairs.** One pair per cycle. Upper and lower read the state as it was
  before the pair; the lower's writes land, then the upper's (so when both
  write one VF register the upper wins; a store in the lower stores the
  value from before the upper of the same pair; an upper reads the value
  from before a load in its own lower). The library relies on all three
  (72 + 10 cases, section 4).
* **I bit.** The lower word is a float loaded into I *after* the upper
  executes: an upper reading I in an I-bit pair sees the old I. The
  library relies on it 16 times (e.g. FOG_LINEAR's `minii.w vf16,vf16,I /
  loi 0` clamps with the previous 255.0 and loads 0 for the next `maxi`;
  MULTIPASS_GOTO builds a GIF tag from two I values in a row).
* **VF, VI, ACC** results are visible to the next pair. The hardware
  stalls a reader until an FMAC result is ready, so a straight sequential
  model computes the same values; stalls are not counted (except below).
* **Q** (div 7, sqrt 7, rsqrt 13 cycles) and **P** (eleng 18, erleng 24,
  ercpr 12, eexp 44; the others per the VU manual) are written that many
  cycles after the op issues; a read at cycle >= issue + latency sees the
  new value. `waitq`/`waitp`, and a new div/EFU op while one is pending,
  stall the cycle counter until the pending result is written. The
  library's shortest Q/P read distances are exactly 7 (div), 13 (rsqrt),
  12 (ercpr) and 24 (erleng): it is scheduled to the latency.
* **Flags.** MAC, status Z/S/U/O (+ sticky) and the clip flag take the
  result of an upper op 4 cycles after it issues; `fmand/fmeq/fmor`,
  `fsand/fseq/fsor` and `fcand/fceq/fcor/fcget` read the committed value.
  The status D/I bits are set when Q is written. `fsset` sets the sticky
  bits, `fcset` sets the clip flag (pending clip results still shift in
  after it). Only add/sub/mul/madd/msub (and their ACC forms),
  opmula/opmsub set MAC/status; max/mini, ftoi/itof, abs and clip do not.
  MAC lanes outside the dest mask are 0.
* **Branches** have one delay slot; a conditional branch reads the VI
  values after the previous pair (no "old VI" quirk, see section 5).
  `bal`/`jalr` link = (address of the pair after the delay slot) / 8;
  `jr` target = VI * 8, masked to the micro memory.
* **E bit.** The pair after it (delay slot) still executes; then the
  program stops with TPC = the following pair, and everything in flight
  (Q, P, flags) completes.
* **Memory.** VU1 data 16 KB, VU0 4 KB, addresses wrap (VU0's VU1
  register window at 0x4000 is not modelled). `ilw/ilwr` read the low 16
  bits of the first lane in dest; `isw/iswr` write the zero-extended value
  to every lane in dest. `mfir` sign-extends. VI registers are 16 bits.
  `xgkick vi` hands the GIF packet's qword address to `vu_xgkick()`
  immediately (the GS consumes it before the VU continues).
* **EFU** ops are approximations made of the model's own operations:
  eleng = sqrt(x*x + y*y + z*z), erleng = 1/that (as rsqrt), ercpr = 1/x,
  eexp = 1/(1 + c1 x + ... + c6 x^6)^4 with the coefficients FOG_EXP
  itself uses (`0x3e7fffa8`, `0x3d0007f4`, ...). esin/eatan* are not in the
  library and not implemented.

### Float model

PS2 floats have no Inf/NaN/denormals, and the library depends on it:
MULTIPASS_GOTO makes a GIF tag word `0xfffffffe` with `addi.z
vf14,vf00,I` (I = `0xfffffffe`), which is a number to the VU and a NaN to
an IEEE unit. The model:

* exponent 0 is zero (sign kept, mantissa ignored); exponent 255 is an
  ordinary number up to (2 - 2^-23) * 2^128;
* add, sub, mul, div, sqrt: the exact result **rounded toward zero** to a
  24-bit mantissa (the VU truncates); `madd`/`msub` round the product,
  then the sum;
* |result| >= 2^129: +-`0x7fffffff`, O flag; 0 < |result| < 2^-126:
  +-0, U and Z flags; Z = result is zero, S = sign bit of the result
  (a -0 sets S); exact zero sums are +0 except -0 + -0;
* div x/0: +-`0x7fffffff` (sign of x xor 0), D flag (I flag for 0/0);
  sqrt of a negative: sqrt(|x|) and I flag; rsqrt = x / sqrt(|y|) with
  the same rules; ftoi truncates and saturates to `0x7fffffff` /
  `0x80000000`; itof rounds toward zero; max/mini compare the raw
  sign-magnitude bits (-0 below +0); clip compares |x| > |w| with
  exponent-0 values as zero; abs clears the sign bit.

The Python does this with exact integers; the C runs the arithmetic in
double, which holds every operand (exponent 255 too) and every product
exactly; sums are exact when the exponents differ by 28 or less, and a
larger gap is short-cut (the small operand only matters to the truncation
when the signs differ: the result is then the next magnitude down); a
double quotient or square root of two such numbers never lands on the
wrong side of a 24-bit boundary, so truncating it is the exact
round-toward-zero result. No FPU mode or compiler flag is involved, and
FP contraction cannot change an exact product.

**Known differences from the hardware** (accepted, and the same in both
implementations): the VU's adder aligns by truncating the smaller operand
without a sticky bit, so some subtractions come out one ulp from true
round-toward-zero; its multiplier is not exactly round-toward-zero either
(PCSX2's Ps2Float documents the cases). EFU results are not the
hardware's bit patterns. These matter for bit-exact GS output against a
real PS2, not for the look of a frame.

## 3. The recompiler

`vurecomp.py` emits, per block, `int vu_blk_XXXXX(VUState *vu, uint32_t
entry, uint32_t base)`: a `switch` on `entry` (module entries, the pair
after each E-bit's delay slot, the pair after each `bal`/`jalr`'s delay
slot) into straight C with a label at every branch target. Each pair is
stall adjustment (`waitq`, div/EFU while busy), upper compute into
temporaries, lower, upper commit, `cyc++` -- the pair rules above. A
branch evaluates its condition, emits the delay slot inline, then jumps
(a delay slot that is itself a target gets a second, standalone copy).
`jr`/`jalr` and falling off the block return `VU_RET_JUMP` with
`vu->tpc`; the E-bit returns `VU_STOP_END`. Taken backward branches and
dispatches decrement `vu->budget` (a watchdog; `VU_STOP_BUDGET` at < 0).

`vu_exec(vu, pc)` maps the micro address to a library pair through
`vu->umap` (filled by `vu_map_code` at MPG upload), finds the block,
checks the whole block is uploaded contiguously at the implied base
(`VU_STOP_SPLIT` otherwise), and calls the block; a `jr` loops back into
the dispatcher. Unknown code (`VU_STOP_NOCODE`) and a jump into the middle
of a block that is not an entry point (`VU_STOP_BADPC`) stop with
`vu->tpc` set -- the runtime should log them; an interpreter fallback in C
could be generated later if the game ever uploads non-library code (it
has no other microcode).

`int vu1_mod_NAME(VUState *vu, uint32_t micro_addr)` runs one module as
if uploaded with its entry at `micro_addr` (the brief's
`vu1_mod_NAME(VUState*)` needs the address: link values and jump-table
targets are absolute micro addresses). BLEND modules use the same code on
a VU0 state (`vu_reset(vu, 0)`: 4 KB data, 4 KB micro memory).

The generated C is 145 files (one per block, so they compile in
parallel), ~119 000 lines; derived from the game, so it lives in
`build-ygo/vu/` and is never committed. It is portable C99: it builds without
warnings with host gcc (`-Wall -Wextra`, 18 s with `-j16`) and with
devkitARM's arm-none-eabi-gcc (`-march=armv6k -mfloat-abi=hard`): 3.86 MB
of ARM code at `-O2`, 1.48 MB at `-Os` (the float helpers are inlined at
every lane; making them out-of-line calls is the size/speed knob).
The exact mode computes every flag; the fast mode below drops the ones no
read can see.

### Fast mode

`vurecomp.py --fast` (into `build-ygo/vu-fast/`) is what the PC runner and
the 3DS build use by default; `make VU_EXACT=1` builds the exact model
from `build-ygo/vu/` (the PC runner then becomes `ygo_pc_exact`), which
stays the reference that `ygo_vu_check.py` tests against vuemu.

* **Arithmetic in float32.** add/sub/mul/madd/msub, div/sqrt/rsqrt, ftoi
  and itof run on the host's single-precision unit, in round toward zero
  (the PC runner and the 3DS already set it for the EE FPU): for operands
  and results of exponent 1..254 that is the model's exact result. A
  result of exponent 255 (an exponent-255 operand -- a PS2 number, a NaN
  or Inf to the host -- or an overflow) is recomputed by the exact
  function, out of line; a result of exponent 0 becomes a signed zero.
  `madd`/`msub` test once, after the sum (a product below 2^-126 is not
  flushed before it); ftoi falls back to the exact function only when the
  scaled value reaches 2^31. Known differences: denormal operands (zero to
  the PS2, tiny numbers to the PC; the 3DS's RunFast mode flushes them
  too) and products >= 2^128 of normal operands (FLT_MAX instead of an
  exponent-255 number). MULTIPASS_GOTO's `0xfffffffe` GIF tag goes through
  the exact path and stays bit-exact. On the 3DS the exponent-0 test
  (`vu_xz`) is left out: RunFast's flush-to-zero already makes every
  exponent-0 result a signed zero, so it never changed a result there.
  What is left per op is the exponent-255 test. Removing it needs a
  bound on every value the op can see (an op on finite inputs can still
  overflow: a product of two values of 2^64 or a 1/w from `div`); the
  plan, not done: per block, an interval analysis of the dataflow from
  bounds checked once where values enter (loads, the block's live-in
  registers, `div`/`rsqrt` results), and a second copy of the block
  without the tests that each check jumps out of (to the same pair in
  the tested copy, which shares the C locals) when a value is out of
  range.
* **Flag liveness.** A MAC/status push is emitted only if a flag read
  (`fm*`, `fsset`, `fseq`/`fsor`, `fsand` with a Z/S/U/O bit) can see it:
  following every path from the op inside the block, the op is dead once
  a later flag-setting op lies at least 4 pairs before the read (it has
  landed whatever the stalls, cycles >= pairs). Leaving the block reads
  nothing: the generator checks that no entry point reads a MAC/status
  flag before setting one. 89 of 4 377 pushes stay. CLIP is kept
  everywhere: TRANS_MVPN's `fcget` for a strip's first vertex reads the
  previous program's last clip result, so clip results are live across
  programs.
* **Dead results.** An upper op without live flags that writes only vf00
  (the library's `add.xyzw vf00,vf00,vfNN` padding) generates nothing.

The pipeline bookkeeping (cycle count, Q/P latencies, the clip queue)
stays as in the exact mode, so stalls, Q/P timing and branches on flags
are unchanged.

`vu_exec` also caches its check that a block is uploaded whole (per
block: the base and the upload-map generation it was checked at), in both
modes.

**Checking it.** The PC runner (built with `-DVU_PROFILE`) records the VU
programs of a window of vsyncs, `YGO_VU_REC=FILE,V0,V1[,MAX]`;
`python3 -I tools/ygo_vu_fastcheck.py FILE...` runs them through both
builds' `vu_check` and compares stop reasons, TPC, VI registers, the
XGKICKed GIF packets word by word and the final state. On the title
(vsyncs 1400..1410), the menu (1800..1810) and the campaign island
(2700..2710): 3 510 programs, control flow identical, all 887 372 GIF
packet words bit-identical; what differs is the MAC/status flags and
the flag queue (1 758 state words) and 671 VF / 10 data-memory words
(intermediate values, e.g. a product left unflushed). The PC runner's
frames over vsyncs 0..2718 (738 PNGs: title, menu, island) are
byte-identical between `ygo_pc` and `ygo_pc_exact`.

### Native modules

`ps2recomp/vu/vu_native.c`: hand-written C for the three modules that
take ~72 % of VU1's time on the 3D screens (Select Area, the loading
screens): TRANS_MVP_SCALE (library `0x007e0`), LIGHT_INFINITE_4_MC_AD
(`0x05de0`) and VIEWPORT_KICK_END_ARRAY (`0x0b1b0`); and TRANS_MP
(`0x01120`, TRANS_MVP_SCALE without the colours, its matrix at qwords
12..15), added 2026-12-11. Each is a block of
its own with one entry; `vu_exec` runs the native function instead of the
generated block when it enters that block at its start (`run_block`). The
identity is the library offset the upload map gives for the address,
with the whole block checked uploaded, as for the generated code;
`vu_native_init` matches the table against `vu_blocks` (offsets, size,
name) at `vu_reset`.

A native module does the module's work per vertex, without the pair
model: no cycle counter per pair, no Q/clip queues, no per-lane exponent
test, the vertex loop written as a loop over vertices (the microcode's
software pipelining, read-ahead and odd/even tails turned into a plain
loop plus the final register values). It then leaves VUState exactly as
the recompiled block would: every VF/VI register the module writes
(read-ahead loads and the lanes nothing reads included), ACC, I, Q with
`q_next`/`q_ready`/`q_flags` and the status D/I bits, the clip flag, the
cycle count (a closed formula per module: e.g. TRANS_MVP_SCALE 30 + 21k +
19 or 20 pairs), the budget (taken backward branches), the data memory
(including what the microcode writes past the end of a batch) and the
XGKICKs, at the same points.

* **Float path**: each microcode op on each lane is one float op, same
  operands, same order (`madd` as `acc + a*b` with the product unrounded
  to zero, as `vu_xmadd`), round toward zero from the runner; the PC
  flushes exponent-0 results as `vu_xz` does, the 3DS's VFP does it in
  flush-to-zero mode. That is the fast mode's arithmetic exactly as long
  as no result reaches exponent 255, which bounds on the operands
  guarantee (TRANS: matrix and position < 2^40, colour and scale < 2^60;
  LIGHT: directions, normals, light colours < 2^16, ambient, emissive,
  colours < 2^60; VIEWPORT: scale, offset, S, T, Q, position < 2^40).
* **Exact path, per vertex**: a vertex with an operand outside the bounds
  (the modules light and transform a few vertices past the batch, which
  read whatever is there: colours of ~2^30 are common), and the last
  vertex of each run (whose intermediate values are left in registers),
  go through the fast mode's own helpers (`vu_xmul`, `vu_xmadd`, ...).
* **Declines** (nothing changed, the generated block runs): VU0, a count
  out of range, buffers that wrap or overlap in a way that would make the
  microcode's read-ahead see other values than a vertex-by-vertex loop
  (LIGHT's colours may overlap its normals from below: Select Area has
  batches where the 4 extra colours run into the normals), a fixed qword
  (32, 77) inside a buffer, the budget running out, or a Q/P/flag/clip
  result from the previous module still in flight at the module's first
  point that could see it (it is otherwise committed at entry, which
  leaves the same state). On the Free Battle route none of these happen.

`vu_native_mode` (vu_state.h): 0 off, 1 on (default), 2 check -- run the
native function on a copy of the state, then the generated block on the
real one, and compare the whole saved state (`vu_state_save`: registers,
pipeline, cycle, budget, data memory) and every XGKICKed packet
(`vu_xgkick_tap` in `gsvu.c`); differences go to stderr and
`vu_native_stats`. PC: `ygo_pc --vu-native 0|1|check` (the counts are
printed at exit); `vu_check` with `VU_NATIVE=1|2` in the environment
(off by default, so `ygo_vu_check.py` and `ygo_vu_fastcheck.py` still
test the generated code); 3DS: `vunative=0` in `sdmc:/ygocmc_config.txt`,
`vunative_from=V` to switch them on at vsync V (a before/after in one
run).

Added 2026-12-17 for the attack animation, where LIGHT_LOCAL took 68 % of
VU1's time: **LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED** (`0x08b00`: any
number of local lights, then four infinite ones) and **BLEND_W2_NORMAL**
(`0x13a40`: skinning with two bones). A vertex that faces away from a
local light without an ambient part skips the division and the roots; a
second bone of weight 0 is not computed. ARM instructions on programs
recorded in that scene (qemu-arm, 60 programs): LIGHT_LOCAL 3.4 M -> 0.77 M,
BLEND_W2_NORMAL 0.30 M -> 0.18 M; of that, `-O3` in place
of `-O2` for `vu_native.c` gives each module 5-28 %, the older ones too. Checked: the scene
on the PC, 55 845 and 38 144 runs, and the 6 000 recorded programs with
counts (1..53 vertices, 0..4 lights) and operands changed at random
(15 000 programs): 0 differences.

**TRANS_MP checked** the same way (2026-12-11, vsyncs 0..6600): 194 406
runs compared, 0 differences, 0 declined.

**Checked**: `ygo_pc --vu-native check` over the Free Battle route to the
duel arena (`freebattle_psv.txt`, vsyncs 0..6600): 481 483
TRANS_MVP_SCALE, 553 837 LIGHT_INFINITE_4_MC_AD and 791 665
VIEWPORT_KICK_END_ARRAY runs compared, **0 differences** in state or
packets, 0 declined (169 019 LIGHT vertices and 660 VIEWPORT vertices
took the exact path besides the last of each run). The 1 925 programs
recorded at Select Area (`YGO_VU_REC`, vsyncs 4300..4304; 4 092 runs of
the three modules) through `vu_check` with `VU_NATIVE=2`: 0 differences. PC frames and `index.txt`
over vsyncs 0..4600 (1 332 PNGs) byte-identical to the build without the
native modules.

### HLE chains

`ps2recomp/vu/vu_hle.c` (`vu_hle.h`): a VU1 program whose jump list is a
known chain over one batch is not run at all. `vu_exec` asks `vu_hle_try`
at every block start; at EXECUTE_CONVERT_COLOR it reads the rest of the
jump list (library offsets through the upload map) and, for

    EXECUTE_CONVERT_COLOR [LIGHT_INFINITE_4_MC_AD]
    ( TRANS_MVP_SCALE
    | TRANS_MV [TRANS_MT_NONPROJECTIVE] TRANS_MP SCALE_COLORS
    | TRANS_MVN TEXGEN_SPHERICAL TRANS_MP SCALE_COLORS )
    [CLIP_TRIANGLESTRIP_ARRAY CLIP_SHARED+0x270] [FOG_LINEAR]
    VIEWPORT_KICK_END_ARRAY EXECUTE_ENDSTAGE

(the kind: `VU_HLE_LIGHT`, `_MV`, `_NRM`, `_TEXGEN`, `_TEXMAT`, `_FOG`;
~95 % of the vertices of Select Area and Area 1 -- the light+fog chain
with TRANS_MVP_SCALE alone ~77 %), captures the batch -- the vertices as
the VIF unpacked them (position, normal, colour bytes, S/T and the third
texture word: 40 bytes each), the GIF tag templates, the matrices (qwords
0..3 MV or 4..7 MVP, 8..10 normals, 12..15 MP, 16..19 texture, 20..23
TEXGEN), colour scale (29), lights (qword 75.z: directions, colours,
ambient, emissive), fog (31) and viewport (44, 45) -- into a
`VuHleBatch`, hands it to `vu_hle_emit`, and goes on at EXECUTE_ENDSTAGE
with vi01 as VIEWPORT_KICK_END_ARRAY leaves it. The modules' other
results (registers, the transformed vertices in place, qwords 32 and 77)
are not made: the next program does not read them (below).
VIEWPORT_KICK_END_ARRAY's ST.w of even vertices is vf18.w, which it never
writes: 1.0 after LIGHT, the w of the last normal TRANS_MVN loads (index
n if n is odd, else n - 1), else as the program found it.

TEXGEN_SPHERICAL per vertex (eye position e and normal n from TRANS_MVN):
Q = rsqrt(|e|^2), r = (e - 2n (n.e)) Q, m = qwords 20..23 * (r, 1),
P = erleng(m + (0, 0, 1)), S, T = 0.5 + (0.5 m.xy) P.
TRANS_MT_NONPROJECTIVE: S, T = qwords 16..19 * (S, T, R, 1), R the third
word of the unpacked texture coordinate (stale memory where the VIF
unpacks two: 0 * R).

TRANS_CONVERT_MVP_SCALE (0x00c30) starts a chain too: it is
EXECUTE_CONVERT_COLOR and TRANS_MVP_SCALE in one module (the same pairs,
itof0 folded in), with the clip stage, FOG_LINEAR and the end as above;
kind 00. It made ~77 % of the kicks of a duel's arena (route to vsync
7500). **Checked** 2026-12-16 on that route: 876 274 batches compared, 0
differences (269 853 of kind 00); mode 1 with `--threads 2`, 2 266 frames
byte-identical to `--vu-hle 0`. The game draws its 2D (text boxes, HUD)
with it as well; a shader does not truncate positions to 1/16 pixel, and
text loses rows by it, so with `vu_hle_flat` 0 (the 3DS) batches whose
matrix makes w constant stay with the microcode.

LIGHT_INFINITE_4 starts a chain as well (`VU_HLE_LMAT`): the colour is the
light's sum and ambient alone, alpha lcol[0].w, the unpacked colours are
not read. And the clip stage can be CLIP_TRIANGLESTRIP_ARRAY_CULLFACE
(`VU_HLE_CULL`), which never takes the no-clip exit: CLIP_STANDARD loops
over the triangles, each through the modules at qwords 33.x
(CLIP_VERTEX_SETUP), 35.x (CULL_BACKFACE), 36.x ([CLIP_FOG_LINEAR]
VIEWPORT_KICK_END_CLIP), a packet each with the tag of qword 25, then an
empty tag (qword 73). CULL_BACKFACE leaves a strip's triangle i when (-1)^i
times its area in x/w, y/w is not negative; the 3DS swaps the odd
triangles' vertices and sets the PICA's culling.

The same loop starts from CLIP_TRIANGLESTRIP_CULLFACE (0x0cee0: one strip,
`VU_HLE_ONE` with `_CULL`) and CLIP_TRIANGLE_CULLFACE (0x0ce90: loose
triangles, `VU_HLE_TRI` too; three vertices each, the sign always +). The
Condemned Warehouse is drawn with them. EXECUTE_SET_CONVERT_COLOR (0x0c420)
starts a chain as EXECUTE_CONVERT_COLOR does, with qword 27 as every
vertex's colour (`VU_HLE_SETC`); it writes the colours before the rest is
read, by fours, so a batch where they overlap is declined.

LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED (`VU_HLE_LOCAL`, with `_LIGHT` and
`_LMAT`) starts one like LIGHT_INFINITE_4: the attack scene's monsters, 95 %
of VU1's time there. BLEND_* before it stays a native module. Qword 75.z = p:
p.x the number of local lights L, p+1..3 the material's emissive, ambient and
diffuse, p+5 the scene's ambient, five qwords a light from p+6 (attenuation,
position, ambient, diffuse, unused), then the infinite lights' 3 directions
and 4 colours. The colour starts from emissive + ambient * scene (times 255),
each local light adds (diffuse max(d.n, 0) + ambient) / (a0 + a1 |d| +
a2 |d|^2), and the infinite lights as elsewhere. Declined: over 4 local
lights (the game has 2), colours that overlap the positions, normals or
parameters. TRANS_SETCONVERT_MVP_SCALE (0x00a20, `VU_HLE_SETC`) is
TRANS_CONVERT_MVP_SCALE with qword 27 as every vertex's colour. **Checked**
2026-12-20 on the 6 000 programs recorded in that scene: 2 600 chains
compared, 0 differences; the other 2 397 reach the clip stage, which the 3DS
does itself. `VU_HLE=2 vu_check cases FILE OUT` repeats it, `VU_HLE=3` takes
the chains as the 3DS does. Programs changed at random (fz.rec) give 10
differences, from kinds 20 and 32 and the same ones before this change:
colours over 255, which the game does not have.

Where the batch goes (`gsvu.c`, record `R_HLE` on the VU thread's queue):
`gs_hw_hle_hook` if a GPU back end draws it itself, else `vu_hle_build`,
which makes the packets the chain would have kicked with the fast mode's
helpers in the microcode's order (as the native modules' exact paths and
the generated FOG_LINEAR), and kicks them. With the clip stage,
`vu_hle_clipcheck` (default 1) transforms the batch at capture and
declines it when a vertex is outside the guard band (the microcode would
clip; a GPU back end clips itself and can set it to 0).

Declined (the chain runs): a count or strip count out of range, a strip
of 0 or over 1000 vertices, strips longer than the count, a colour word
over 255, and, with LIGHT and TRANS_MVN, a colour buffer whose end runs
into the normals: LIGHT writes max(n, 1) + 4 colours, and where the
normal buffer starts right after the colours TRANS_MVN and TEXGEN then
read lit colours as the first normals (in Select Area and Area 1 ~1/6 of
those batches; vertex 0's S, T differ). `vu_hle_mode`: 0 off (default), 1 on, 2 check (capture and
build, then run the chain and compare its XGKICKs word for word);
`ygo_pc --vu-hle 0|1|check`.

**Checked** (2026-12-11, Free Battle route, vsyncs 0..5100): check mode,
444 751 batches compared, 0 differences, 2 208 declined (all: the clip
stage would clip); mode 1, 444 751 batches (21.6 M vertices) taken over,
the 1 390 PNG frames byte-identical to `--vu-hle 0`, serial and
`--threads 2`. With the other kinds (same route): 584 240 batches
compared, 0 differences (kinds 21: 444 751, 32: 42 308, 23: 33 772, 12:
30 086, 2f: 28 067, 33: 5 256), 13 083 declined (7 378 would clip, the
rest the colour/normal overlap); mode 1 with `--threads 2`, 584 240
batches (28.4 M vertices), the 1 390 frames byte-identical.

## 4. What the library relies on

`python3 -I tools/ygo_vu.py --hazards` (paths followed inside blocks, 14
pairs back for flags and Q, 50 for P):

| case | count | model |
|---|---:|---|
| upper reads a VF its own lower writes (old value) | 72 | pairs read old state |
| lower reads a VF its own upper writes (old value: `mulz.w vf30 / sq.xyzw vf30`) | 10 | pairs read old state |
| upper and lower write one VF | 0 | upper wins |
| I-bit pair whose upper reads I | 16 | old I |
| Q/P read before the result is due | 0 | latencies above |
| shortest Q read after div / rsqrt, P after ercpr / erleng | 7 / 13 / 12 / 24 | exactly the latencies |
| flag reads (MAC/status / clip) | 65 / 72 | |
| flag reads that see a *different* writer with the 4-cycle delay than without | 25 | 4-cycle delay |
| flag reads whose writer would change if FMAC stalls were counted | 6 | all `fsand vi13,0x030` after `waitq` (tests only D/I, which do not depend on it) |
| VI written by the pair just before the branch reading it | 95 | all flag reads (`fmand`, `fsand`, `fcand`, `fcor`) -> branch; never an IALU op |
| branch leaving its block, branch/E-bit in a delay slot | 0 | |

The 4-cycle flag delay is not optional: LIGHT_SHARED's spot-light path
does `subai.w ACC,vf23,I` (I = 180.0), three more FMAC ops on xyz, then
`fmand` with mask 1 (Zw) -- with the delay it tests "cutoff == 180
degrees", without it the w lane of an xyz op, always 0. In
TRANS_MVSPRITE_GLOBAL the second `fcand vi01,0x3f` of a sprite comes 3
pairs after its `clipw`, so it still sees the previous vertex's clip
codes -- with the delay (as on hardware, if the clip flag has the FMAC
latency) the sprite's second vertex is not tested on its own; harmless
(it only affects culling), and reproduced as the hardware would do it.

## 5. Verification

`tools/ygo_vu_check.py` (results of the run committed with this file):

* vuemu `--self-test`: rounding toward zero, exponent 255 pass-through,
  overflow/underflow, denormal inputs, signed zeros, div/sqrt/rsqrt
  special cases, ftoi/itof saturation and rounding, max of -0/+0, clip
  bits, eexp against exp(); a pair where the lower reads the upper's
  destination, an I-bit pair, MAC flag visible at +4 and not at +1, the
  E-bit's delay slot and TPC. All pass.
* Float model, C (double) vs Python (exact integers): 300 000 random ops
  over add/sub/mul/madd/div/sqrt/rsqrt/ftoi/itof/max/mini/clip and the
  nine EFU ops, operands biased to cancellation, exponent gaps 0..40,
  exponents 0/1/254/255 and the special patterns: **0 mismatches**.
* All 175 modules, 20 random states each (vertex/matrix-like floats,
  small integers for counts and pointers, raw bit patterns, random TOP/
  ITOP/I/Q/P/flags/cycle, budget 40..1000) with the block uploaded at a
  random micro address, plus 5 render chains x 20 (EXECUTE_PATH ->
  TRANS_MVP/TRANS_MVPS(+LIGHT_INFINITE_4)/TRANS_SPRITE/TRANS_MVPS_TEXTURE
  (+FOG_LINEAR)/TRANS_MVP+CLIP_TRIVIAL_REJECT+CLIP_TRIANGLESTRIP ->
  VIEWPORT_KICK_END* -> EXECUTE_END, with the jump list, a batch header
  and vertices at TOP and a matrix at qwords 4..7): **180/180 pass, 3600
  cases, 0 mismatches**, 13.4 M pairs executed, 2 491 XGKICKed packets
  compared, 92.8 % of the library's pairs executed at least once. Stops:
  259 E-bit, 1 327 budget, 1 956 jump to code not uploaded (the random
  jump lists), 58 jump into a non-entry.
* Mutations of the C side are caught, each within 3 trials per module:
  MAC flag latency 3 (TRANS_MVP*), clip flag without delay (CLIP_SHARED,
  TRANS_SPRITE_GLOBAL), the add short-cut at an exponent gap of 20 (208
  float-model mismatches, TRANS_MVP* vertex output), div latency 8
  (TRANS_MVP*), upper committed before the lower (FOG_LINEAR,
  DECOMPRESSION, the TEXTURE+FOG chain).

## 6. Hot modules and the PICA200

Per vertex, the work is in TRANS_* (4x4 transform, perspective divide,
clip codes), LIGHT_* (dot products, `eleng`/`erleng` for local lights,
spot cones, specular via EFU/`eexp`-like polynomials), BLEND_* (skinning:
2..4 matrix-vector products per vertex, matrix index from the vertex
data -- `itof0`, `* 4.0000005`, `ftoi0`, `mtir`), CLIP_* and
VIEWPORT_KICK_END* (viewport transform, `ftoi4` to GS 12.4 fixed point,
the GIF tag, `xgkick`). Those five families are where the ARM11 time
goes; EXECUTE_*, CALC_*, MULTIPASS_* run per batch, not per vertex.

**Mapping them to PICA200 vertex shaders later** (not done now): the
PICA200 shader unit has 4-wide float24 registers, 96 vec4 float uniforms,
`dp3/dp4/mul/mad/rcp/rsq/ex2/lg2/min/max/slt`, loops and an address
register for indexed uniforms -- a close match for the arithmetic:

* TRANS_MVP/MVPS: four `dp4`s against a uniform matrix; the perspective
  divide, `ftoi4` and the GS fixed-point offsets disappear (the PICA200
  takes clip-space positions and divides itself).
* LIGHT_INFINITE_4 (+_SPEC, _MC_*): `dp3`, `max`, `mad` per light;
  specular powers by `lg2/ex2`. Local and spot lights add `rsq` (for
  `erleng`) and a cone test. Straightforward.
* BLEND_W1..W4: matrix palette skinning with `mova` indexing; 96 uniforms
  hold ~20 3x4 matrices besides the view matrices -- batches with more
  bones need splitting.
* CLIP_*, CULL_*: the PICA200 clips and culls in hardware: drop them.
* FOG_*: the PICA200 has fixed-function fog by depth LUT; TEXGEN_*:
  sphere/eye mapping are a few `dp3/mad` in the shader.
* COMPRESS_*/DECOMPRESSION: integer vertex formats -> PICA200 attribute
  formats (byte/short with scale) instead of shader code.
* float24 instead of float32 is fine for geometry; the GIF packets'
  colour/ST/Q encodings become attribute outputs.

The obstacle is not the arithmetic but the interface: the modules read
Alchemy's batch layout in VU memory (matrices at fixed qwords, the
relocated pointers at TOP+1, the jump list) and emit GS packets, so a
PICA200 path means recognising the composition of a batch (its jump
list), lifting its uniforms out of VU memory, and drawing with an
equivalent shader -- an HLE of `igPsx2VertexStream` rather than a
translation of microcode. The recompiled modules stay as the reference
and the fallback for compositions not covered.

## 7. Unknowns and risks

* **Hardware model gaps**: FMAC stalls are not counted (only Q/P stalls);
  the survey shows no result depends on them inside a block, but a flag
  or Q read in the first pairs of a module after a jump from another
  module would depend on the previous module's timing (model: the cycle
  counter carries across jumps, so in-flight results land at the same
  pair count as without the jump). XGKICK is synchronous. VU0's VU1
  register window and the M bit (VU0/COP2 interlock) are not modelled.
* **Branch reading a VI written just before it**: PCSX2 makes such a
  branch read the *old* value for some IALU writes. The library never
  does that with an IALU op; its 95 cases are flag reads feeding a
  branch, where only the new value makes sense. Revisit if a mismatch
  with hardware shows up.
* **fcset with clip results in flight** (one use, CLIP_SHARED `0d420`):
  modelled as "pending results still shift in afterwards".
* **Float model** is round-toward-zero, not the VU's exact adder/multiplier
  behaviour; EFU values are approximations (section 2).
* **Performance** on the ARM11: every FMAC lane is a double operation
  plus integer packing, and every flag-setting op computes MAC; expect to
  need the flag-liveness pass and possibly a float32 fast path before a
  duel runs at speed. Code size is 1.5..3.9 MB of ARM code (section 3),
  more than the "< 1 MB" estimated in `ee-runtime.md`; it fits the budget.
* **Upload layout**: if Alchemy ever uploads a block in two pieces or
  overwrites part of a block that is still in the jump list, `vu_exec`
  stops with `VU_STOP_SPLIT`; the module manager's own layout logic
  (`0x00240d00` and its users) has not been read.
* **Stage mask / slot word** meanings in the module records are guesses.
