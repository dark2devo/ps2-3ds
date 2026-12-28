# Yu-Gi-Oh! CMC -- performance log

Where the time goes, and what each speed-up changed, on the PC runner and
on the 3DS build in Azahar. `docs/ygo/3ds.md` has the 3DS side in full
(build, memory, what runs, the plan).

## How it is measured

* **PC runner**: `ygo_pc --profile N` prints, every N vsyncs, host
  milliseconds per vsync split into EE code (with the rest of the
  runtime), VU programs, GS work and the SPU2 mixer (CLOCK_MONOTONIC,
  through `Ps2rtConfig.clock` and `rt.prof_*`). Runs below: `--memcard
  none`, input script `500 4000 / 510 0 / 600 0010 / 610 0 / 650 4000 /
  660 0 / 1500 0008 / 1510 0` (no card, start anyway, START on the title),
  2000 vsyncs, the runner's default -O1, one core of a shared desktop x86
  (+-10 % between runs).
* **GS alone**: `gsdump_render` (-O2) replaying the GS dump of the same
  run's first 1 700 fields (`--dump-dir`), with frames 440-450 and
  1590-1600 and the final VRAM hashed: every GS change below is checked
  byte-identical against the first build's output.
* **3DS**: the bottom screen / `sdmc:/ygocmc_log.txt` speed lines
  (`svcGetSystemTick`), Azahar 2127.0.1 at its default CPU clock. That is
  emulated ARM11 time, not hardware time (see `3ds.md`, "Measured speed").

## Where the time goes (before)

PC, ms per vsync (budget 16.7):

| vsyncs | screen | total | EE | VU | GS | SPU2 |
|---|---|---|---|---|---|---|
| 300..400 | memory-card check | 17.4 | 0.47 | 0.16 | 16.7 | 0.02 |
| 900..1000 | Konami logo | 12.5 | 0.24 | 0.04 | 12.2 | 0.02 |
| 1400..1500 | title | 43.7 | 0.62 | 1.72 | 41.3 | 0.04 |
| 1900..2000 | main menu | 44.7 | 0.60 | 1.76 | 42.3 | 0.04 |

3DS (Azahar): GS 87-94 %, display readback 2-12 %, VU 0.5-3.5 %, EE and
runtime 1-2 %, SPU2 0.1-0.2 %, present 0.2 %.

The GS work, by pixels (gsdump of the 1 700 fields, 1.15 G pixels): 464 M
are full-screen clears (flat sprites with Z); the rest are triangle
strips -- 219 M untextured Gouraud blended, 183 M bilinear PSMT8 with
Gouraud, fog, blend and Z test in 15.9 M triangles (11.5 pixels each), 186 M
PSMT8 bilinear opaque, 62 M PSMCT24 bilinear. Texture sampling was ~40 % of
the GS time on the PC, the rest the pixel pipeline (double-precision
interpolation, the division by Q, swizzled frame/Z addresses, blending).

## Speed-ups

| commit | change | GS replay (PC, ms/field) | 3DS, memory-card screen (s per frame at vsync 350) |
|---|---|---|---|
| -- | first build | 17.94 | 2.58 |
| 76461a7 | clears skip the pixel pipeline; triangles step only the attributes in use; floor without libm | 16.53 | |
| a2c1e8e | decoded-texture cache (raw values per texture, invalidated by 8 KB page write generations); palette rebuilt only when the CLUT/TEXA/CSA change; with gs/ at -O3 on the 3DS (bc4bf47) | 15.3 | 2.06 |
| bc4bf47 | depth test before texturing, texture coordinates (the division) only for pixels that pass | 14.24-14.42 | |
| 2ce5031 | the 3DS samples the display at 320x240 (`gs_readback_display_scaled`) instead of reading back 640x448 | 14.47 (PC path unchanged) | 1.99 with bc4bf47 (readback 10 % -> 2.8 %) |

All GS changes are exact: the replay's frames and VRAM are byte-identical
to the first build's, and `make -C gs test` passes.

PC runner after them (same script, ms per vsync): memory-card check
16.1 (was 17.4), Konami 11.9 (12.5), title 39.3 (43.7), menu 39.5 (44.7);
GS 37.1 of the menu's 39.5.

3DS after them: 0.78 -> 1.11 vsync/s over vsyncs 300..400, boot to vsync
400 in 201 s instead of 277 s of emulated time, a frame of the screen at
vsync ~350 2.58 -> 1.99 s. The ARM11 gains more than the PC from the same
changes (-23 % vs -19 % on the GS, plus the readback).

## The GS on the PICA200 (3DS)

`gs/gs_hw.c` + `platform/3ds-ygo/gs_pica.c` (design and the mapping in
`gs.md`, "The PICA200 back end"): the GS's primitives are drawn by the
GPU into off-screen targets, the display is composed by textured quads,
nothing is read back. Same build, same SD card (a memory card with the
system data already on it), input `1500 0008 / 1510 0` (START on the
title), Azahar 2127.0.1 at its default clock (100 %); software GS selected
with `gs=sw` in `sdmc:/ygocmc_config.txt`. vsync/s from the log's speed
lines (one per emulated second, averaged over the
window):

| screen (vsyncs) | software GS | GPU | speed-up |
|---|---|---|---|
| memory-card check (300..400) | 1.12 vsync/s | 29.9 vsync/s | 27x |
| boot to vsync 400 | 201 s (run 5 in `3ds.md`) | 13.7 s | 15x |
| Konami logo (600..790) | -- (not reached in 10 min) | 93.6 vsync/s | |
| title (1350..1450) | ~0.33 vsync/s (1.30 at 400 % clock, `3ds.md`) | 6.67 vsync/s | ~20x |
| main menu (1700..1900) | -- | 6.68 vsync/s | |
| boot to vsync 2000 (main menu) | ~2200 s (552 s at 400 %) | 176 s | ~12x |

Where the time goes now (% of emulated ARM11 time, same windows):

| screen | EE + runtime | VU | GS (GIF, front end, citro3d) | present | SPU2 + ndsp |
|---|---|---|---|---|---|
| memory-card check, software GS | 3.0 | 0.5 | 93.0 (+3.1 readback) | 0.1 | 0.1 |
| memory-card check, GPU | 72.7 | 13.5 | 8.8 | 0.8 | 4.1 |
| Konami logo, GPU | 56.3 | 9.2 | 19.2 | 2.6 | 12.7 |
| title, GPU | 13.1 | 73.1 | 12.1 | 0.2 | 1.5 |
| main menu, GPU | 13.5 | 73.3 | 11.6 | 0.2 | 1.5 |

Waiting for the GPU (C3D_FrameBegin) is 0.0 % in Azahar, which runs the
PICA on the host and does not charge it to the ARM11; on hardware the
GPU's fill (a 512x512 target, ~700 k pixels a field at the title) runs
beside the CPU. Over the 2 000 vsyncs: 3.42 M primitives, 101 k state
builds, 20 900 draw calls (about 22 per presented frame), textures 98 315
hits / 74 misses (11.9 MB decoded), no download, 2 uploads (the targets'
first contents), no read of a target by the CPU side.

The screens match the PC runner's dumps (same card and input; 320x240,
mean absolute difference per channel 0.2 on the Konami logo, 3-4 on the
memory-card screen, ~7 on the title and menu: bilinear scaling of a
512-wide target against the PC's 640-wide picture, no missing geometry,
texture or blend).

## The VU fast mode

`vurecomp.py --fast` (`vu-microcode.md`, "Fast mode"; the default build,
`VU_EXACT=1` for the exact model): float32 arithmetic in round toward
zero with an exact fall-back for exponent-255 results, MAC/status pushes
only where a flag read can see them (89 of 4 377), nothing for results
that only reach vf00, FTOI/ITOF through the host's conversions, and a
cached whole-block check in `vu_exec`.

Hot modules at the title (PC, `YGO_VU_PROF=1 ygo_pc --profile 400`,
vsyncs 1200..1600, ~110 k VU pairs a vsync in ~360 module runs): TRANS_MV
25 %, TRANS_MP 22 %, TRANS_MT_NONPROJECTIVE 18 %, VIEWPORT_KICK_END_ARRAY
18 %, FOG_LINEAR 7 %, SCALE_COLORS 5 % of the exact build's VU time; the
menu is the same chain. On the island (2000..2400) TRANS_CONVERT_MVP_SCALE,
VIEWPORT_KICK_END_ARRAY and CLIP_SHARED (557 runs a vsync) lead.

PC runner, VU ms per vsync (`--profile 400`, campaign script, -O1):

| build | title (1200..1600) | menu (1600..2000) |
|---|---|---|
| exact (before) | 1.44 | 1.19 |
| float32 + flag liveness (3f3cadb) | 0.48 | 0.39 |
| + inlined helpers, one test per madd (9501140) | 0.37 | 0.31 |
| + fast FTOI/ITOF, cached block check (261b659) | 0.31 | 0.25 |

Azahar 2127.0.1, 100 % clock, same SD card and input as above (START at
vsync 1500), vsync/s from the speed lines:

| build | title (1350..1450) | menu (1700..1900) | boot to vsync 2000 |
|---|---|---|---|
| exact VU (before) | 6.67 | 6.68 | 176 s |
| float32 + flag liveness | 13.30 | 13.42 | 99.0 s |
| final (261b659) | **16.39** | **16.28** | **85.3 s** |

Where the time goes now (% of emulated ARM11 time; the before row is the
"title, GPU" row above):

| screen | EE + runtime | VU | GS (GIF, front end, citro3d) | present | SPU2 + ndsp |
|---|---|---|---|---|---|
| title, exact VU | 13.1 | 73.1 | 12.1 | 0.2 | 1.5 |
| title, fast VU | 32.2 | 35.4 | 28.3 | 0.5 | 3.7 |
| main menu, fast VU | 32.5 | 35.2 | 28.2 | 0.5 | 3.6 |

Per vsync that is VU 110 -> 21.6 ms of emulated time at the title (5.1x
cheaper), EE 19.6 -> 19.6 ms, GS 18.1 -> 17.3 ms.

Accuracy: on the title, menu and campaign island the fast mode's GIF
packets are bit-identical to the exact mode's (3 510 recorded programs,
887 372 packet words, `tools/ygo_vu_fastcheck.py`), and the PC runner's
738 frames over vsyncs 0..2718 are byte-identical between `ygo_pc` and
`ygo_pc_exact` (mean pixel difference 0). Only the MAC/status flags
nothing reads and a few intermediate VF/memory words differ. The 3DS
screenshots of the title and the menu look the same as before.

## The second core

`threads=2` in `sdmc:/ygocmc_config.txt` (`threads.md`: design and sync
points): VIF1, VU1, the GIF, the GS front end and citro3d on a thread on
core 2, the EE on the main thread. Same build (13d1ee1), same SD card and
input as above (START at vsync 1500), Azahar 2127.0.1 New 3DS, 100 % clock,
vsync/s from the speed lines (emulated ARM11 ticks):

| mode | title (~1360..1460) | menu (~1710..1910) | boot to vsync 2100 |
|---|---|---|---|
| serial (`threads=1`) | 16.18 | 16.19 | 91.5 s |
| threaded (`threads=2`) | **18.05** | **18.12** | 90.9 s (first run, without the busy-time clock: title 18.49, menu 18.62) |

+12 % at the title and menu (+14 % without the per-record busy-time
measurement, two `svcGetSystemTick` per queue record). Screenshots at
vsyncs 1400 and 1900 are byte-identical between the two modes; a threaded
run to vsync 6000 (title, menu, back to the title after the menu's idle
time-out) ran without a hang, 41 863 waits for the GS thread.

Where the time goes, threaded (% of emulated wall time on each core):

| screen | EE thread: EE + runtime | sound | waiting for the GS thread | GS thread: VU1 | GS front end + citro3d | VIF1 parser, queue, rest | present | idle |
|---|---|---|---|---|---|---|---|---|
| title | 12.4 | 3.8 | 83.8 | 36.6 | 35.7 | 22.5 | 0.4 | 4.8 |
| menu | 13.8 | 4.0 | 82.2 | 39.0 | 31.2 | 24.0 | 0.4 | 5.4 |

The serial "EE + runtime" 32 % was hiding the VIF1 parser (UNPACK of the
vertex data, MPG): it moved to the GS thread, which is now saturated
(~95 % busy). The EE's own work is only ~13 % plus 4 % sound, and the EE
waits ~83 % of the time -- at the CSR read in the game's GS interrupt
handler, one field after each frame's DMA kick (`threads.md`, "Where the
game waits"). The speed-up is bounded by the GS thread, not by the waits:
moving work off it is what pays now.

**How far to trust Azahar here.** Azahar runs the emulated ARM11 cores
one after another in slices on one host thread and advances every core's
tick counter by the instructions it ran, so a second core is modelled as a
full-speed parallel core in emulated time; core 2 is granted to the app
(`threadCreate(..., 2)` succeeded). It does not model the cores sharing the
L2 cache and the memory bus, cache-coherency traffic for the queue, the
cost of the kernel's event wake-ups on hardware, or `APT_SetAppCpuTimeLimit`
for core 1. The ARM11 cycle costs are Azahar's estimate in both modes. So
the ratio (+12-14 %) and the per-core shares are the useful part; on a
New 3DS the gain may be smaller (shared memory bandwidth: every VIF1 byte
is copied into the queue and read on the other core) or larger (Azahar charges
nothing for the GPU, and on hardware the main core would also wait for the
PICA200). Not yet measured on hardware.

PC runner: `--threads 2` gives byte-identical frames and `index.txt` to
the serial build over 2000 vsyncs of the title/menu script and 3000 of the
campaign script (the `gs.gsdump` differs only in where long GIF records
are split, 64 KB). Its timing says nothing about the 3DS: the software GS
is 97 % of the PC's time, so the GS thread is the whole frame.

## Making the GS thread cheaper

Same SD card, input and Azahar settings as above (START at vsync 1500,
100 % clock), vsync/s from the speed lines (`run` lines interpolated at
the window's ends). The speed runs have no `prof=1` (see below); the
per-core split comes from a second run with `prof=1`, which costs about
1 %.

| step | commit | serial: title / menu | threads=2: title / menu |
|---|---|---|---|
| before (13d1ee1) | | 16.18 / 16.19 | 18.10 / 18.12 |
| 1. VIF1 UNPACK streamed and specialised, no busy-time clock per record | 4e8e1e0 | 19.41 / 19.45 | 22.52 / 22.60 |
| 2. VU fast mode: VF/VI/ACC/I in C locals | 3e46228 | 21.47 / 21.44 | 25.19 / 25.28 |
| 3. GS front end: XGKICK in runs, strip vertices converted once, state compare by serial | 027cebd | 23.70 / 23.63 | 28.30 / 28.61 |
| 4. threads=2: VU1 on core 2, the GS stage on the main thread in its waits | 180d348 | 23.58 / 23.76 | **40.78 / 42.41** |
| GS interrupt check once per DMA kick (`threads.md`, the campaign's waits) | 9dbac9f | 23.58 / 23.76 | 40.91 / 42.13 |
| CLUT loads skipped when nothing changed (no palette rebuild per state) | (this) | **23.87 / 23.96** | **40.98 / 43.08** |

Where the time goes with `threads=2` (% of emulated wall time per core,
title; the menu is within 1 point):

| step | EE thread: EE + runtime | sound | wait | GS thread: VU1 | GS front end + citro3d | VIF1 parser, queue, rest | present | idle |
|---|---|---|---|---|---|---|---|---|
| before | 12.4 | 3.8 | 83.8 | 36.6 | 35.7 | 22.5 | 0.4 | 4.8 |
| 1 | 16.7 | 4.9 | 78.4 | 47.6 | 39.4 | 7.1 | 0.5 | 5.4 |
| 2 | 18.6 | 5.5 | 75.9 | 41.0 | 44.0 | 7.9 | 0.5 | 6.6 |
| 3 | 21.1 | 6.2 | 72.8 | 46.6 | 37.5 | 9.0 | 0.6 | 6.3 |

From step 4 on the GS front end runs on the main thread (core 0) and the
second core has only VU1 and the VIF1 parser:

| step | main: EE + runtime | sound | GS front end + citro3d | present | queue | idle | core 2: VU1 | VIF1 parser, rest | idle |
|---|---|---|---|---|---|---|---|---|---|
| 4, title | 30.1 | 9.0 | 54.4 | 1.1 | 1.2 | 4.3 | 72.0 | 13.1 | 14.9 |
| 4, menu | 32.0 | 9.2 | 56.0 | 1.1 | 1.1 | 0.4 | 74.3 | 13.6 | 12.1 |
| CLUT, title | 30.7 | 9.2 | 55.5 | 1.1 | 1.2 | 2.2 | 74.2 | 13.7 | 12.2 |
| CLUT, menu | 32.5 | 9.4 | 55.3 | 1.2 | 1.2 | 0.4 | 75.9 | 13.9 | 10.2 |

**Step 1.** At the title the game UNPACKs ~13 000 vectors a vsync, almost
all V3-32 (unmasked, or masked `0x40404040`: w from the row register),
V2-32 masked `0xf0f0f0f0` (z, w kept), V4-8 and V4-32, STMOD 0, WL = CL.
The old `do_unpack` copied each command's data into a staging buffer and
then, per vector, divided by WL (twice: no divide instruction on the
ARM11), switched on the element size per lane and on the mask per lane:
~270 ARM11 cycles a vector. Now the data is decoded straight from the
chunk as it arrives (only a vector split between two chunks is carried),
by one loop per format (32/16/8-bit, signed/unsigned, V4-5), with plain
stores or, under a mask, per-row select masks computed once per command;
STMOD 1/2 and filling writes (WL > CL) keep the per-lane rules. The VIF1
share of the GS thread fell from 22.5 % to 7.1 %.

The time split no longer reads `svcGetSystemTick` (an SVC) twice per
queue record, GIF transfer, XGKICK and VU program: the GS thread's busy
time is now the wall time minus the time it sleeps for work (read only
when it sleeps), and the VU/GS split is behind `prof=1` in
`sdmc:/ygocmc_config.txt` (`Ps2rtConfig.prof_detail`; `ygo_pc --profile`
turns it on). Without it the speed line shows VU and GS as 0 and their
time under "EE+runtime" (serial) or "VIF+other" (GS thread).

Exactness: the PC runner's frames and `index.txt` over 2000 vsyncs of the
title/menu script and 3000 of `campaign.txt` are byte-identical to the
previous build, serial and `--threads 2`; the Azahar screenshots at
vsyncs 1400 and 1900 are byte-identical to the previous build's, in both
thread modes. The same holds after each step below.

**Step 2.** The generated fast-mode code kept every VF lane, VI register,
ACC and I in `VUState`: each op loaded its operands from it and stored its
result, and since the exact fall-backs (out-of-line calls) and the stores
to VU data memory may alias the state, GCC could keep nothing in registers
across them. Now each block function keeps them in C locals (`cfR_K`,
`ciR`, `caK`, `cI`; vf00 and vi00 are constants, nothing writes them).
`vurecomp.py` (`cache_block`) works out, over a flow graph of the block's
pairs that covers every path the generated code can take, which registers
may have been written at each exit (stored back there: E-bit, jr/jalr, the
budget, falling off the block) and which are live at each entry (loaded
there, an exit's stores counting as reads). EFU ops get their operand as a
compound literal. VU1 time per vsync at the title: 21.3 -> 16.6 ms of
emulated time (-22 %); the 3DS library's code shrank from 23.0 to 21.0 MB.
On the PC's recorded programs (6 010 programs of the title, menu and
island) the new fast build's final states and XGKICKed packets are
bit-identical to the previous fast build's; `ygo_vu_fastcheck.py` (all
962 228 GIF words equal to the exact mode's) and `ygo_vu_check.py`
(180/180) pass.

**Step 3.** At the title the GS front end takes ~3 300 primitives and
~10 700 qwords a vsync (109 XGKICKs). `gs_gif_kick` fed the GIF one qword
at a time, each through `gs_gif_transfer` and a `%` (a library call on the
ARM11); it now walks the packet in runs up to the ring's end and stops at
the EOP tag in the same loop. A strip's vertex was converted three times
(once per triangle) in `gs_hw.c` and again three times in `gs_pica.c`;
both now keep the last four conversions by vertex id (`GSVertex.id`,
`GSHwVertex.id`) and state serial, so each vertex is converted once (flat
shading only overrides the colour). `GSHwState.serial` changes with every
state build and fog change: `gs_pica.c` compares the state with `memcmp`
only when the serial moved, and its clip-space and texture scales are
computed per state, not per draw. The approximation counters are added per
state, not per primitive. GS front end per vsync at the title: 17.7 ->
13.3 ms of emulated time. The 3DS output is unchanged: the screenshots are
byte-identical to the previous build's.

**Step 4.** After step 3 the GS thread was still saturated (VU1 47 %, GS
front end 38 %, VIF1 9 %, idle 6 %) while the EE waited 73 % of the time.
The GS side is now two stages (`threads.md`): VIF1 and VU1 stay on core 2;
each XGKICK packet (its length found by walking its GIFtags as
`gs_gif_kick` will), DIRECT data and the records that go on to the GS are
copied into a second queue, which the main thread runs while it waits for
the GS side -- so the GS front end and every citro3d call stay on the main
thread, the one that set citro3d up. With threads=2 the title and menu run
at 40.8 / 42.4 vsync/s (28.3 / 28.6 before, 16.2 at the start of this
work), and now the main thread is the busy one (idle 0.4-4 %): EE 30-32 %,
sound 9 %, GS front end 54-56 %. The serial mode is unchanged (23.6 /
23.8). Screenshots byte-identical in both modes; PC frames byte-identical,
serial and `--threads 2`.

**CLUT loads.** Every TEX0 write of an indexed texture bumped
`gs.clut_gen`, even when it loaded nothing (CLD 0, or CLD 4/5 with CBP0/1
unchanged) or reloaded the same entries, so `gs_hw.c` rebuilt and hashed
the 256-entry palette at nearly every state build, and `gs_clut_load`
swizzled 256 reads each time. Now a load is skipped when it would read
the same entries from the same place and no page there was written since
the last load (page write generations, as the decoded-texture cache; a
render target over the CLUT is downloaded first, as before), and
`clut_gen` moves only when the CLUT's contents change. On the PC replay of
the title/menu GS dump through `gs_hw.c` with a mock `be_draw`: 0.40 ->
0.38 ms a field. PC frames and Azahar screenshots byte-identical.

## The GS front end in batches

Same SD card, input and Azahar settings as above. At the title and menu
97 % of the GS primitives come in one kind of GIFtag: PACKED, NREG 3,
ST, RGBAQ, XYZF2, PRE with PRIM = triangle strip, ~29 loops a tag
(`gs/build/gshw_replay DUMP --tags`: 2.66 M of the 2.75 M loops in 2 000
fields). Each loop went through `packed()` three times, `vertex()` built a
44-byte `GSVertex`, the queue shifted two of them, `gs_hw_kick` converted
and cached three vertices per triangle and `be_draw` was called per
triangle, which looked each vertex up again and wrote three 32-byte
vertices into the arena.

* **A PACKED fast path** (`gs_gif.c` recognises the tag; `gs_hw.c`
  `gs_hw_packed_stq`): whole loops are decoded straight from the qwords
  into the back end's vertex format, each vertex once, and the triangles
  of the run go to the back end as indices in one batch (`batch` /
  `batch_done` in `GSHwBackend`; a batch ends only at a fog change, a
  state build or the end of the run). Flat shading writes three vertices
  per triangle in the last one's colour; ADC, strips, fans and lists keep
  the register path's queue semantics, and the registers and the queue
  are left as the register path would leave them.
* **Vertices straight into the arena**: `gs_pica.c` hands out arena space
  and the clip-space mapping (`GSHwXform`); the arena is now drawn with
  `C3D_DrawElements` (u16 indices after the vertices), so a strip vertex
  is written once instead of three times. `be_draw`, uploads and the
  present write sequential indices.
* **A ring for the vertex queue**: the register path writes a vertex
  into a free slot of `gs.vq[4]` and moves slot numbers (`gs.qs`), no
  struct copies.
* **PRIM writes** (a PRE in every strip's GIFtag) no longer count as a
  state change unless PRMODECONT = 1 and the attribute bits change: state
  builds over the 2 000 fields 93 859 -> 19 268.

`gs/tools/gshw_replay` (new) replays a GS dump through `gs_hw.c` with a
mock back end that hashes every vertex as `gs_pica.c` gives it to the GPU,
every state, texture, upload and present; consecutive PATH1 records are
joined into one transfer, as `gs_gif_kick` gets them. On the title/menu
dump (2 000 fields, -O2, desktop x86): 0.097 -> 0.083 ms a field (the
mock's hashing included), hash unchanged against the previous front end;
`gs_hw_tests` checks the batched path against `draw()` for strips, fans
and lists, Gouraud and flat, with ADC, fog changes and a tag split across
transfers.

Azahar, 100 % clock, vsync/s:

| build | serial: title / menu | threads=2: title / menu |
|---|---|---|
| before (b0eccda) | 23.84 / 23.97 | 40.98 / 43.08 |
| GS front end in batches | **28.59 / 28.50** | **42.25 / 42.29** |

Where the time goes with `threads=2` now (% of emulated wall time per core,
`prof=1`):

| screen | main: EE + runtime | sound | GS front end + citro3d | present | other wait | idle | core 2: VU1 | VIF1 parser, rest | idle |
|---|---|---|---|---|---|---|---|---|---|
| title | 31.0 | 9.3 | 26.4 (was 55.5) | 1.2 | 1.7 | 30.4 | 74.4 | 14.3 | 11.2 |
| menu | 32.5 | 9.3 | 25.2 (was 55.3) | 1.2 | 1.7 | 30.1 | 75.1 | 14.5 | 10.4 |

The GS front end's share of the main thread halved, and the serial mode
gained 20 %; with `threads=2` the main thread now idles 30 % and core 2
(VU1 + VIF1, ~89 % busy) is the limit, so the threaded speed barely
moved. Screenshots at vsyncs 1400 and 1900 byte-identical to the previous
build's in both modes; PC frames, `index.txt` and the `--wav` output
byte-identical (title/menu 2 000 vsyncs, campaign 3 000), serial and
`--threads 2`.

## VIF1 on the main thread

With threads=2 core 2 was the limit (VU1 74-75 %, the VIF1 parser and
the queues 14 %, idle 10 %) while the main thread idled 30 %. The VIF1
parser now runs on the main thread for VIF1 as well (`threads.md`): it
parses each DMA chunk as it is handed over and queues finished work --
an UNPACK's vectors with ROW/COL, STMOD and MASK applied and the lanes
each writes (`R_UNP`), MPG pieces, VU1 starts with their TOP/ITOP, DIRECT
data as GIF data. Core 2 only stores the vectors and runs VU1 (and walks
and copies the XGKICK packets: the walk now skips a GIFtag's data in one
step). MARK and the EE cycles per VU1 program come from that parser, as
in serial mode, so the length-only scan is gone.

Azahar, 100 % clock, `prof=1`, the user's save on the card (START at
vsync 1500), title (1300-1500) / menu (1550-2000), vsync/s:

| build | serial | threads=2 |
|---|---|---|
| before (0e90a0f) | 28.4 / 28.2 | 42.0 / 42.0 |
| VIF1 on the main thread | 28.2 / 28.2 | **45.6 / 46.0** |

| threads=2, menu | main: EE + runtime | sound | GS stage | present | other wait | idle | core 2: VU1 | VIF + other | idle |
|---|---|---|---|---|---|---|---|---|---|
| before | 32.4 | 9.3 | 25.1 | 1.2 | 1.8 | 30.3 | 75.3 | 14.5 | 10.2 |
| after | 45.9 | 10.2 | 27.3 | 1.3 | 1.5 | 13.8 | 78.3 | 9.3 | 12.3 |

The parser costs the main thread ~13 points, core 2 saves ~5 and the
two are now about equally busy (86-88 %); neither is saturated, so what
is left is the hand-off itself (core 2 waits for the next frame's data
while the main thread finishes its own work). PC frames, `index.txt` and
`--wav` byte-identical (title/menu 2000, campaign 3000, the Free Battle
script to 3500; serial and `--threads 2`), Azahar screenshots at 1400
and 1900 byte-identical in both modes.

**gs_pica: only the state that changed.** `apply()` re-set scissor,
depth, alpha test, blend and the texture at every state change (citro3d
then re-emits all of it); it now keeps what it last applied and sets
only the groups that differ. No measurable change at the title (few
state changes), screenshots byte-identical.

## Free Battle on the 3DS: the heavy screens

With the user's save (`3ds.md`, "Importing a PS2 save") and
`platform/pc-ygo/scripts/freebattle_psv.txt` as the input script, the
first run stopped at vsync 3384 with a libctru panic: the loading screen
after Load Data (NOW LOADING over the rotating hieroglyph rings, vsync
~3330-4200) draws ~5 500 batches a game frame, and `need()` only ended
the citro3d frame when the vertex arena filled, so the 1 MB GPU command
buffer overflowed first (`svcBreak` in `GPUCMD_AddInternal`; PC
0x015E7E50 / LR 0x015DF448 in that build). Now the frame also ends when
less than 64 KB of the command buffer is left, and `__wrap_svcBreak`
logs any libctru panic (reason, caller, command buffer fill, vsync)
before it breaks. On the PC the same screen shows no growth: the draws
rise as the screen builds up and then stay at the same count per frame.

That screen ran at 1.5 vsync/s with the GS stage ~92 % of the main
thread. `prof=2` (`3ds.md`) split it: the back end's texture creation
~20 %, batches ~9 %, the rest the GS front end. Per game frame the game
uploads ~1.5 MB of PSMT8/PSMT4 textures (PATH3) and draws ~120 000
PATH1 qwords; on `gshw_replay` of its dump (`--budget 6144`) 98 % of the
texture misses were contents decoded before, cycling through ~20 MB of
RGBA8 -- so the cache, keyed by place and generation with a 6 MB budget,
decoded and created ~16 MB of textures a frame. Fixes:

* **Textures found again by content** (`gs_hw.c`): an entry is valid at
  its place while no page there is newer than its stamp; indexed
  textures keep a copy of their VRAM pages (8 MB in all), and on a miss
  the pages are hashed (every 16th word) and compared, so the same
  contents anywhere reuse the decoded GPU texture.
* **Texture uploads by rows** (`gs_mem.c`): PSMCT32/PSMT8/PSMT4
  host->local transfers store a row's run with the swizzle row looked up
  once and the transfer state in locals (a byte store no longer forces
  its fields to be reloaded), touching each page once per run.
* **3DS texture budget 24 MB**, the linear heap 16 -> 40 MB (from the
  ~40 MB libctru left unallocated; the normal heap is capped by its
  address space and keeps its 96 MB).

`gshw_replay`, fields 3330-3500 of that dump, desktop x86, budget 24 MB:
9.7 -> 3.0 ms a field; 1 355 -> 24 MB of textures decoded.

Azahar, 100 % clock, threads=2, `prof=1`, vsync/s (the GS stage's share
of the main thread in brackets):

| screen (vsyncs) | before | content cache, 24 MB | + uploads by rows |
|---|---|---|---|
| NOW LOADING (3340-3480) | 1.56 (92 %) | 3.21 (74 %) | 3.72 (70 %) |
| NOW LOADING (3600-4100) | -- | 3.65 (76 %) | 4.16 (72 %) |
| Select Area (4220-4400) | -- | 3.95 (66 %) | 4.49 (60 %) |
| Area 1, opponent screens (4400-5100) | -- | 2.4-2.8 (75-79 %) | 3.1-3.4 (70-72 %) |
| opponent's NOW LOADING (5400-6300) | -- | -- | 8.97 (51 %) |

A 590 s run now gets to vsync 5 855 (the opponent's loading screen);
the first one stopped at 3 384, the second (crash fixed) reached 3 526.
With `prof=2` at the NOW LOADING screen the back end is ~21 % of the
time (batches 16 %, their draw calls 3.5 %, textures 1 %): the rest of
the GS stage is the front end, for ~120 000 PATH1 qwords (~38 000
vertices) and 30-100 000 PATH3 qwords a frame on these screens (the duel
arena: ~46 000 and 80-108 000).

## Batches on the 3D screens

`gshw_replay DUMP --from N` (new) counts, per field from field N on, the
batches gs_hw.c opens and the GPU draws gs_pica.c would issue (consecutive
batches with equal state bytes share one `C3D_DrawElements`), with the
state fields that changed at each new draw. On the PC Free Battle dump
(`freebattle_psv.txt`, 6 600 fields), per field:

| screen (fields) | triangles | batches (of one triangle) | GPU draws | broken by fog F | texture | blend | tex mode |
|---|---|---|---|---|---|---|---|
| NOW LOADING (3340-3480) | 10 845 | 7 797 (7 268) | 1 925 | 1 858 | 76 | 13 | 34 |
| Select Area (4220-4400) | 11 161 | 7 606 (7 022) | 838 | 784 | 59 | 12 | 24 |
| Area 1, opponents (4400-5100) | 7 698 | 4 712 (4 312) | 53 | 7 | 46 | 14 | 18 |
| duel arena (6100-6600) | 3 360 | 1 742 (1 490) | 43 | 0 | 39 | 12 | 16 |

Sprites and A+D register-list primitives are not a factor (11 `draw()`
calls a field); A+D writes between strips rebuild the state ~30 times a
field but mostly to equal GPU state. The two causes:

* **Fog F per triangle.** The fogged classes carry their own F in each
  XYZF2, and F was part of the state (a combiner constant): every new F
  closed the batch, and gs_pica.c re-set the combiner and issued a draw.
  F is now a vertex attribute (`GSHwVertex.f`, `GSHwOutVertex.f`, a
  ubyte4 attribute): the shader turns it into texcoord1 = (F + 0.5) / 256,
  unit 1 samples a 256x8 L8 ramp (texel x = x, nearest), and one combiner
  stage interpolates `c*f + fogcol*(1-f)` (`GPU_INTERPOLATE` with the fog
  colour as constant). F is interpolated across the triangle, as the GS
  and gs_draw.c do (before: the last vertex's F for the whole triangle,
  in two stages). The vertex grows from 28 to 32 bytes.
* **A batch per GIFtag.** The game sends its strips as ~6-loop PACKED
  tags; `gs_hw_packed_stq` opened and closed a batch per tag (every
  `be_batch` a `prep()` in gs_pica.c). The batch now stays open across
  tags and transfers while the GPU state is the same (a state rebuild
  that gives equal bytes keeps it; `B_s` holds the batch's state), and is
  closed before any other back-end call (target/texture creation and
  free, upload, download, `draw()`, present) or by `gs_hw_flush()`
  (gs_pica_exit). A new batch reserves room for 256 triangles at least.

After both, per field: Select Area 116 batches (16 of one triangle), 60
GPU draws (was 838); the title/menu dump 45 529 batches instead of 256 715
in 2 000 fields with the hash unchanged (the batch merge alone leaves the
mock's hash as it was; per-vertex fog changes it, since each vertex now
carries F and the state no longer does).

**PATH3 in runs.** `gif_run` handed IMAGE data to `gs_trx_write` one
qword at a time (90 M calls over 5 100 fields of the Free Battle dump,
26 % of the replay); on little-endian hosts the qwords are the bytes in
order, so a GIFtag's run goes in one call. Replay hash unchanged.

Azahar (the global `cpu_clock_percentage` was 400 in these runs: vsync/s
as measured, and divided by 4 for the 100 % clock), threads=2, `prof=1`,
the user's save, `freebattle_psv.txt` (to 8 400 with CROSS through the
duel intro). Before: df075ef, the same SD card and settings:

| screen (vsyncs) | before, 400 % | after, 400 % | before, 100 % | after, 100 % | GS stage of main thread |
|---|---|---|---|---|---|
| title (1300-1500) / menu (1550-2000), title.txt | 137.8 / 159.0 | 140.0 / 159.3 | ~46 | ~46 | 25-27 % |
| NOW LOADING (3340-3480) | 14.63 | 16.08 | 3.66 | 4.02 | 68 -> 50 % |
| NOW LOADING (3600-4100) | 16.36 | 18.00 | 4.09 | 4.50 | 71 -> 45 % |
| Select Area (4220-4400) | 17.54 | 18.87 | 4.39 | 4.72 | 57 -> 43 % |
| Area 1, opponent screens (4400-5100) | 12.71 | 14.36 | 3.18 | 3.59 | 70 -> 63 % |
| opponent's NOW LOADING (5400-5900) | 33.56 | 37.43 | 8.39 | 9.36 | 48 -> 40 % |
| duel arena (6300-7000) | 18.89 | 21.03 | 4.72 | 5.26 | 69 -> 64 % |
| duel dialogue (7000-8400) | 12.91 | 14.31 | 3.23 | 3.58 | 63 -> 57 % |

All 15 screenshots (1400 and 1900 of title.txt; 4300-8398 of the duel
run) are byte-identical to the previous build's: the missing ground is
still missing, so the one-triangle batches (gone now) were not its
cause. PC frames, `index.txt` and `--wav` byte-identical (title/menu
2 000, campaign 3 000, serial and `--threads 2`).

Where the time goes now: on the loading screens and Select Area the main
thread idles 23-28 % and core 2 (VU1 44-52 %) 41-50 %: neither is
saturated, the two wait for each other. On Area 1, the arena and the
dialogue the GS stage is still 57-64 % of the main thread with core 2
two-thirds idle: the GS front end (PATH3 texture uploads, ~80-108 000
qwords a frame in the arena, and their decoding) is the limit there.

## Texture uploads a column at a time

With the batches merged, `prof=2` puts gs_pica.c's callbacks at ~2 % of
the time on every 3D screen: the GS stage (45-64 % of the main thread)
is the front end. On the replay of the arena (fields 6300-6600, 642 KB
of host->local data a field, nearly all PSMT8 and PSMT4 textures at
x0 % 16 = 0, y0 % 4 = 0) `gs_trx_write` was 1.26 of 1.78 ms a field:
`trx_row8`/`trx_row4` store each byte (each nibble, read-modify-write)
at its own swizzled address.

Now, when a transfer is aligned to columns (x0 and w multiples of 16
for PSMT8, 32 for PSMT4; at a row start with y0 + y a multiple of 4; no
wrap at 2048) and the call holds 4 whole rows (the PATH3 runs above make
that the usual case), each column of a block -- 16x4 PSMT8 or 32x4 PSMT4
pixels, 64 contiguous bytes -- is written from the 4 rows at once
through a per-column-index permutation (`col8`/`col4`, built from
`gs_tab8`/`gs_tab4`), PSMT4 assembled in a local 64-byte column and
copied; one page touch per column. Everything else keeps the row path.
`gs_tests` checks whole uploads against a qword at a time for aligned,
misaligned and partial cases. Replay hash unchanged; arena 1.78 -> 1.12
ms a field.

Azahar, global clock 400 % (vsync/s measured; /4 for 100 %), threads=2:

| screen (vsyncs) | batches (a51890e), 400 % | + columns, 400 % | 100 % before -> after | GS stage of main thread |
|---|---|---|---|---|
| NOW LOADING (3340-3480) | 16.08 | 19.27 | 4.02 -> 4.82 | 50 -> 39 % |
| NOW LOADING (3600-4100) | 18.00 | 20.97 | 4.50 -> 5.24 | 45 -> 35 % |
| Select Area (4220-4400) | 18.87 | 21.58 | 4.72 -> 5.40 | 43 -> 35 % |
| Area 1, opponent screens (4400-5100) | 14.36 | 20.77 | 3.59 -> 5.19 | 63 -> 47 % |
| opponent's NOW LOADING (5400-5900) | 37.43 | 42.79 | 9.36 -> 10.70 | 40 -> 30 % |
| duel arena (6300-7000) | 21.03 | 30.36 | 5.26 -> 7.59 | 64 -> 48 % |
| duel dialogue (7000-8400) | 14.31 | 18.21 | 3.58 -> 4.55 | 57 -> 44 % |

All 15 screenshots byte-identical to the previous build's; PC frames,
`index.txt` and `--wav` byte-identical (serial and `--threads 2`).

## What limits the 3D screens now

**The PACKED vertex path in one step** (314040e): `conv()` then `out()`
became one function for the batched path, S/Q and T/Q as S*(1/Q) (one
division per vertex instead of three). The replay hash changes only in
s, t (equal with them left out over all 6 600 fields); Azahar
screenshots differ in 4-6 pixels by 1. Replay at Select Area 1.65 ->
1.16 ms a field; on Azahar the GS stage's share falls 1.5-2.3 points but
the speed stays within noise (19.55 / 20.93 / 21.53 / 20.73 / 41.96 /
30.47 / 18.16 vsync/s at 400 % on the windows above): the GS stage is no
longer what sets the pace.

Main thread / core 2 (% of wall time, `prof=1`, after it):

| screen | EE + runtime | GS stage | main idle | core 2: VU1 | core 2 idle |
|---|---|---|---|---|---|
| NOW LOADING (3600-4100) | 28 | 33 | 34 | 59 | 34 |
| Select Area (4220-4400) | 27 | 33 | 35 | 59 | 33 |
| Area 1 (4400-5100) | 27 | 46 | 23 | 40 | 53 |
| duel arena (6300-7000) | 38 | 46 | 10 | 30 | 64 |
| duel dialogue (7000-8400) | 35 | 43 | 17 | 33 | 60 |

* **The loading screens and Select Area are serial.** Both threads idle
  a third of the time. On the PC runner (`--threads 2`, Free Battle
  script) the EE waits for the whole GS side ~23 times a vsync there:
  20 706 waits in vsyncs 3300-4200 come from `rt_gsvu_irq_check` (SIGNAL
  or FINISH unmasked in IMR at the end of a DMA kick: serial mode would
  have raised the interrupt inside the kick) and 4 925 from CSR reads;
  Select Area 3 931 + 1 074 in 200 vsyncs. So each kick's VU1 work is on
  the EE's critical path. Ways out: make the VU thread report, from the
  GIFtags it already walks (PATH1) and the GIF data it forwards, whether
  the kick's work contains a SIGNAL/FINISH write at all, so the EE needs
  to wait only for VU1 (not for the GS stage's tail) or not at all when
  the kick cannot raise one; and a cheaper VU1.
* **VU1 there** (`YGO_VU_PROF=1 ygo_pc --profile 300`, serial):
  vsyncs 3600-3900 LIGHT_INFINITE_4_MC_AD 30 % (232 k pairs, 375 runs a
  vsync), VIEWPORT_KICK_END_ARRAY 24 %, TRANS_MVP_SCALE 18 %,
  TEXGEN_SPHERICAL 4 %, FOG_LINEAR 4 %; Select Area the same; the arena
  (6300-6600) CLIP_SHARED 27 % (3 474 runs a vsync), TRANS_CONVERT_MVP_SCALE
  26 %, VIEWPORT_KICK_END_ARRAY 17 %, VIEWPORT_KICK_END_CLIP 10 %. The
  generated code is already float ops on C locals; what is left per op is
  the exponent-255 test (`vu_xmul`/`vu_xmadd`), and multiplies by
  vf00w = 1.0 that could become plain adds.
* **The arena, Area 1 and the dialogue are main-thread bound** (EE 27-38 %,
  GS stage 43-46 %, core 2 idle 53-64 %): the GS front end (the PACKED
  path, GIF parsing, the remaining texture work) and the EE.

## Waits only for kicks that can raise SIGNAL or FINISH

The end-of-kick wait (`rt_gsvu_irq_check`) now waits for the whole GS
side only when the kick's work can write SIGNAL or FINISH (`threads.md`,
"Which kicks wait"): the EE walks the GIFtags of the PATH2/PATH3 data it
queues, and the VU thread counts the XGKICK packets that write either;
after a kick with a VU1 start the EE waits for the VU thread only. PC
runner, Free Battle, threads=2, vsyncs 3330-4349: 23 552 checks with
SIGNAL unmasked, 19 578 now wait for nothing, 894 for VU1 only, 3 080
for everything (~3 a vsync, from ~23).

Azahar, threads=2, `prof=1`, the user's save, `fb_duel.txt` (as above).
Measured with `cpu_clock_percentage` 400 (the global setting then; the
user had not set it and it is back to 100 now: later runs set 400 in the
per-title file only), vsync/s as measured, and /4 for the 100 % clock:

| screen (vsyncs) | before (314040e), 400 % | after, 400 % | 100 %: before -> after | main idle | core 2 idle |
|---|---|---|---|---|---|
| NOW LOADING (3340-3480) | 19.55 | 20.64 | 4.89 -> 5.16 | 30 -> 27 % | 39 -> 36 % |
| NOW LOADING (3600-4100) | 20.93 | 22.05 | 5.23 -> 5.51 | 34 -> 31 % | 34 -> 30 % |
| Select Area (4220-4400) | 21.53 | 22.51 | 5.38 -> 5.63 | 35 -> 32 % | 33 -> 30 % |
| Area 1, opponent screens (4400-5100) | 20.73 | 22.15 | 5.18 -> 5.54 | 23 -> 18 % | 53 -> 50 % |
| opponent's NOW LOADING (5400-5900) | 41.96 | 42.35 | 10.49 -> 10.59 | 7 -> 5 % | 68 -> 67 % |
| duel arena (6300-7000) | 30.47 | 30.90 | 7.62 -> 7.73 | 10 -> 9 % | 64 -> 63 % |
| duel dialogue (7000-8400) | 18.16 | 18.80 | 4.54 -> 4.70 | 17 -> 15 % | 60 -> 59 % |
| menu, this script (1550-2000) | 146.8 | 146.7 | 36.7 -> 36.7 | | |

All 15 screenshots byte-identical; PC frames, `index.txt` and `--wav`
byte-identical (title/menu 2 000, campaign 3 000, Free Battle 4 400;
serial and `--threads 2`). The loading screens and Select Area still
idle ~30 % on both threads: what remains are the ~3 full waits a vsync
(real SIGNAL/FINISH writes) and the CSR reads in the GS handler.

## The GS front end split; uploads a word at a time

`prof=2` now also prints a "gsfe" line (`3ds.md`): the VIF1 parser on the
main thread and three parts of the GS front end. Azahar, 400 % clock,
threads=2, % of wall time (after the per-kick waits):

| screen (vsyncs) | GS stage | VIF1 parser | trx (IMAGE into VRAM) | stq (PACKED vertices) | tex (lookups, in stq) | back end |
|---|---|---|---|---|---|---|
| NOW LOADING (3600-4100) | 40.5 | 12.4 | 7.0 | 24.3 | 10.0 | 2.8 |
| Select Area (4220-4400) | 38.9 | 12.4 | 6.3 | 23.5 | 8.9 | 2.5 |
| Area 1 (4400-5100) | 52.7 | 8.4 | 24.0 | 22.7 | 12.8 | 2.0 |
| duel arena (6300-7000) | 49.8 | 8.7 | 23.9 | 19.7 | 11.5 | 3.2 |

On Area 1 and the arena a quarter of the time went into writing the
streamed PSMT8/PSMT4 textures into the VRAM model: `trx_cols8/4` stored
each byte (each nibble) through a permutation table. Each column is now
built a 32-bit word at a time (`gs_mem.c`, `col8_put`/`col4_put`): a
column's word 4k + 2h + j interleaves rows h and h + 2, so PSMT8 words
are byte interleaves of two source words of each row and PSMT4 words
nibble interleaves after a 4x4 byte transpose of each row; odd columns
swap words 0-7 and 8-15. `gs_tests` (uploads by columns = by rows) and
the replay hash are unchanged; `gs_bench` (x86, 640x448): PSMT8 0.17 ->
0.13 ms, PSMT4 0.22 -> 0.08 ms. Only 2-7 % of the uploaded columns equal
what VRAM already holds there (the game streams different textures
through the same place), so skipping equal writes would not pay.

Azahar, 400 % clock (/4 for 100 %), threads=2, `prof=1`:

| screen (vsyncs) | before, 400 % | after, 400 % | 100 %: before -> after | GS stage |
|---|---|---|---|---|
| NOW LOADING (3340-3480) | 20.64 | 21.20 | 5.16 -> 5.30 | 39 -> 37 % |
| NOW LOADING (3600-4100) | 22.05 | 22.44 | 5.51 -> 5.61 | 35 -> 33 % |
| Select Area (4220-4400) | 22.51 | 22.87 | 5.63 -> 5.72 | 34 -> 32 % |
| Area 1, opponent screens (4400-5100) | 22.15 | 25.66 | 5.54 -> 6.42 | 49 -> 40 % |
| opponent's NOW LOADING (5400-5900) | 42.35 | 41.81 | 10.59 -> 10.45 | 29 -> 28 % |
| duel arena (6300-7000) | 30.90 | 36.25 | 7.73 -> 9.06 | 47 -> 38 % |
| duel dialogue (7000-8400) | 18.80 | 20.14 | 4.70 -> 5.04 | 44 -> 40 % |

All 15 screenshots byte-identical; PC frames, `index.txt` and `--wav`
byte-identical (title/menu, campaign, Free Battle 4 400; serial and
`--threads 2`).

## Texture lookups: word compares; VU on the 3DS without the exponent-0 test

* **`content_equal`** (the check that a streamed texture's pages equal a
  cached copy, every time a re-uploaded texture is bound) compared with
  the C library's `memcmp`; it now XORs 8 words at a time. `prof=2`,
  arena: `tex` 11.5 -> 9.4 %, Area 1 12.8 -> 8.6 %, NOW LOADING 10.0 ->
  7.2 %.
* **`vu_xz`** is left out on the 3DS: both threads that run VU code set
  the VFP's flush-to-zero (RunFast), so an exponent-0 result is a signed
  zero already and the test never changed one. The PC keeps it (its
  fast mode and `tools/ygo_vu_fastcheck.py` are unchanged). No
  measurable change: VU1 does not set the pace on these screens.

Azahar, 400 % clock (/4 for 100 %), threads=2, `prof=1`:

| screen (vsyncs) | before (22c5066), 400 % | after, 400 % | 100 %: before -> after |
|---|---|---|---|
| NOW LOADING (3340-3480) | 21.20 | 21.77 | 5.30 -> 5.44 |
| NOW LOADING (3600-4100) | 22.44 | 22.86 | 5.61 -> 5.72 |
| Select Area (4220-4400) | 22.87 | 23.21 | 5.72 -> 5.80 |
| Area 1, opponent screens (4400-5100) | 25.66 | 26.61 | 6.42 -> 6.65 |
| opponent's NOW LOADING (5400-5900) | 41.81 | 42.17 | 10.45 -> 10.54 |
| duel arena (6300-7000) | 36.25 | 37.02 | 9.06 -> 9.26 |
| duel dialogue (7000-8400) | 20.14 | 20.25 | 5.04 -> 5.06 |

All 15 screenshots byte-identical; PC frames, `index.txt` and `--wav`
byte-identical (serial and `--threads 2`).

Where the main thread goes now (`prof=2`, after the texture change, % of
wall time): NOW LOADING VIF1 parser 13, `stq` 22 (of which `tex` 7),
`trx` 5, idle 27; arena VIF1 10, `stq` 19 (`tex` 9), `trx` 10, EE and
runtime ~37, idle 8; dialogue `stq` 26 (`tex` 16, back-end texture
creation 7: misses), EE ~41.

## Fixed: missing ground on the 3D screens (no depth test on the GPU)

On Azahar the Free Battle 3D screens missed large ground geometry: the
Select Area island's terrain and the duel arena's stone floor and
lion-head wall, with the sky dome showing instead. Cause: `gs_pica.c`
attached the D24S8 buffer to a target by writing `frameBuf.depthBuf`
and `depthFmt` by hand; `depthMask` (the frame buffer's depth read and
write enables, GPUREG_DEPTHBUFFER_READ/WRITE) stayed 0, so every depth
test passed and no depth was written, and the scenes drew in submission
order: the game draws the sky dome after the ground, and the pillars,
buildings, trees and characters after the sky. Fix: `bind_target`
attaches it with `C3D_FrameBufDepth`. The 2D screens draw without depth,
so the title and menu are unchanged.

How it was found: `gshw_replay`-style mock back ends that rasterise one
pixel as the PICA would get it (clip coordinates, depth z/w, the state's
depth test) showed the front end's output right at a floor pixel and a
lion pixel (the floor or lion passes GEQUAL, the sky triangles at Z
~1 400 fail behind it), and the PC's software GS writes the same
primitives; so the back end lost the depth test. The texture cache, the
state diff, fog and one-triangle batches had been ruled out before.

Speed (Azahar at 400 %, the same run before and after): Select Area
21.7 -> 23.2 vsync/s, Area 1 and the opponent screens 21.2 -> 27.1, the
arena 30.4 -> 37.1 (the depth test now rejects hidden pixels).

## What is left, and the next steps

**After VIF1 on the main thread and the texture work** (Azahar, 100 %):
title and menu threads=2 45.6-46.0 vsync/s, serial 28.2; Free Battle's
3D screens 3-4.5 vsync/s with threads=2, the GS stage 60-72 % of the
main thread and core 2 half idle. In order of payoff:

* **The GS front end on the 3D screens**: ~38 000 vertices and 0.5-1.6
  MB of texture uploads a frame. Profile it on the 3DS (`prof=2` covers
  only the back end); candidates: the per-vertex PACKED path, the
  render-target uploads (`do_upload`, per pixel through `gs_mem_read`),
  the content hash of streamed textures.
* **Batches**: ~11 000 a vsync at the loading screen (16 % in
  `be_batch`): fewer, larger draws (state changes merged where the
  GS state differs only in ways the PICA state does not).
* **VU1** (core 2) and **EE register caching**, as below.

Before (0e90a0f): Azahar at a 100 % clock, title and menu: serial
28.5-28.6 vsync/s (16.2 before all this), threads=2 42.3 (18.1). With
threads=2 core 2 is the limit again: VU1 74-75 % and the VIF1 parser
with the queues 14 %, idle 10-11 %, while the main thread idles 30 % (EE
code and runtime 31-33 %, the SPU2 mixer and ndsp 9 %, the GS front end
and citro3d 25-26 %, present 1 %). Next, in order of payoff:

* **Work off core 2.** Done ("VIF1 on the main thread"): 42.0 -> 45.6-46.0
  vsync/s; both threads now 86-88 % busy at the title.
* **The PACKED fast path covers 97 % of the title's primitives**; the
  rest (sprites, A+D lists, other register lists) still goes through
  `gs_hw_kick` one primitive at a time; the GS front end is now ~26 % of
  the main thread (~3 ms of emulated time a vsync).
* **VU1** (core 2, 72-74 %): the hot chains as PICA200 vertex shaders
  (`vu-microcode.md`, section 6) would remove both VU1 and most of the GS
  front end's per-vertex work; a cheaper CLIP/Q pipeline in the fast mode.
* **EE register caching** in the recompiler: 30 % of the main thread at
  the title now, 70-86 % on the 2D memory-card screen.
* Measure on a New 3DS: Azahar models a second core as a full-speed
  parallel core and charges nothing for the GPU (see "The second core").

## Select Area: why it is serial; the GS registers from the VU thread

Measured from here on at Azahar's **100 % clock** (global setting, no
per-title override), threads=2, `prof=1`, the user's save, a short input
script (Free Battle, Load Data, then nothing: the island map stays up from
vsync ~4220), `vsyncs=4700`, the window 4250-4700. Baseline (5188717):
**5.94 vsync/s** (168 ms a vsync). Main thread: EE and runtime (with the
VIF1 parser) 32.7 %, sound 1.3, GS stage 31.4, other waits 4.6, idle
29.9; VU thread: VU1 67.6, VIF1 records and the rest 8.8, idle 23.6.

**What the waits are for.** A PC trace (serial, every XGKICK packet that
writes SIGNAL or FINISH, vsyncs 4250-4320): all of them come from one VU1
program, the one at micro address 0x230 (the end of the render list), and
are 2-3 qword packets the EE prepared: a SIGNAL (id `0x4eb`, mask all) or
a LABEL (an incrementing id, `0x1798`, `0x1799`, ...) followed by FINISH.
About three a vsync, each in its own DMA kick with SIGNAL/FINISH unmasked:
the game's GS interrupt handler reads SIGLBLID to learn how far the GS
has got with the render list (buffers it may reuse). So after each such
kick the EE must know whether VU1's packets of that kick raised SIGNAL or
FINISH, which only running VU1 to the end of the kick tells: the EE's work
and VU1's are serial. EE side + VU thread = 33 + 76 % of the time, nearly
all of it one after the other.

**The GS registers from the VU thread** (exact): the VU thread keeps CSR,
IMR and SIGLBLID as the GS will have them (`threads.md`, "The register
shadow"), so the EE's CSR/SIGLBLID reads and the interrupt checks wait for
VU1 only, never for the GS stage's tail, and the 3DS no longer drains the
GS stage at every vblank (only when APT has something to do). PC frames,
`index.txt` and `--wav` byte-identical (title/menu 2 000, campaign 3 000,
threads=2); no shadow mismatch at any full wait; Azahar screenshots at
1400, 1900 and 4600 byte-identical. Speed: **5.94 -> 5.94** vsync/s: the
GS stage was not on the critical path (it runs while the EE waits for
VU1). It is the ground for anything that lets the GS stage run behind
the EE.

## Select Area: VU1 in float locals (tried, slower); the EE side

**VU1's code with the registers in C floats** (tried, not kept): the fast
mode's generated code keeps every VF lane in a `uint32_t` local, so each
operation moves its operands into the VFP and the result back to test
the exponent. A version of `vurecomp.py` with `float` locals (helpers
`vu_y*` on floats; the exponent-255 test as `!(fabsf(r) <= FLT_MAX)`)
gave byte-identical PC frames and Azahar screenshots, but gcc's register
allocation of the big blocks got worse (LIGHT_INFINITE_4_MC_AD: 4 712
instructions instead of 3 653, values copied between stack slots) and
Select Area went **5.94 -> 5.36** vsync/s. VU1's code needs a different
approach (smaller C functions, or a hand-written vertex loop per hot
module) before the representation pays.

**The EE side** (gprof of the PC runner, serial, the difference between
runs to vsync 4250 and 6250, i.e. 2 000 vsyncs of Select Area): the
recompiled game's time is spread thin (no function above 0.1 s of the
2 000 vsyncs; the PC's software GS is 90 % of the run), VIF1 UNPACK and
the DMA come next. No busy-wait loop to fast-forward: when no EE thread
is ready the scheduler already jumps to the next event, and the time is
real game work (logic and the render list). EE : VU1 time is about 1 : 2
here, as on the 3DS.

## Frame skip (`frameskip=1`, off by default)

`frameskip=1` in `sdmc:/ygocmc_config.txt` (PC: `--frameskip`) draws and
shows every second game frame only. The game runs unchanged; between the
pictures shown, the VU1 programs whose packets only draw are not run:

* The stretches are the game's own frames: they start at a flip (a
  DISPFB write that changes the displayed buffer, in the EE's program
  order, `rt_fs_flip`), and every second one is skipped. The VU1 work
  between two flips is the frame the second flip shows (the game draws
  into the other buffer), so the drawn stretches are the shown ones.
* The platform calls `ps2rt_frame_shown()` where it would present a new
  picture (once per game frame, or after 60 fields without flips); it
  answers 1 only if no VU1 start was skipped in the frame on display (the
  previous picture stays on screen otherwise). With no flip for 8 fields
  skipping stops (`rt_fs_vblank`), and a picture without a flip is shown
  only if nothing was skipped in the last 8 fields.
* In a skipped stretch, a VU1 start (MSCAL/MSCALF, `ctc2 vi31`; MSCNT
  after a skipped program) is dropped on the EE side if that program has
  run to its end before and none of its XGKICK packets ever wrote SIGNAL,
  FINISH or LABEL (`fs_prog`, kept where VU1 runs: the VU thread's packet
  walk, or in serial mode a walk of each packet). On Select Area that
  keeps the program at 0x230 (the SIGNAL/LABEL/FINISH packets) and drops
  the render list's drawing ones. VIF1's own state (TOPS double buffering,
  MARK, the EE cycles of each start) and UNPACK/MPG go on as before, so
  the EE and the GS registers it reads see exactly what they would.
* The GS still gets everything else (PATH2/PATH3 uploads and state).

Checks (PC, threads=2, the Select Area script to vsync 4700):
`--wav`, the cycle count, frame steps and flips identical to a run
without frame skip; 335 000 VU1 programs skipped; every picture shown on
Select Area (113 from vsync 4250) byte-identical to the reference run's
display at that vsync. 9 pictures shown during the boot and loading
fades differ (a transition between two shown pictures). With frame skip
off, PC frames, `index.txt` and `--wav` byte-identical (serial and
threads=2) and Azahar's screenshots unchanged.

**Flicker on the NOW LOADING screen (fixed).** The first version
toggled the stretch where the platform asked, at the vblank after the one
with the flip and the frame step. On the loading screen after Free
Battle's Load Data (vsync ~3320-3420) the game draws the island's 3D
scene and then covers it with the loading picture, and that frame's VU1
work often runs over into the next field (5 fields for one frame at
3358-3363): the toggle fell inside it, so the 3D scene was drawn and the
cover skipped, and the picture shown had the island (or parts of it, the
rest stale) where NOW LOADING belongs. PC, serial: pictures at 3348 and
3363 showed the island where the reference shows NOW LOADING. With the
toggle at the flip: every picture shown to vsync 4700 (Select Area
included) byte-identical to the reference's display at that vsync,
serial and threads=2; VU1 programs skipped 313 607 (was 313 443); EE
cycles, frame steps and flips unchanged; frame skip off: frames and
`index.txt` byte-identical to the build before. Azahar (threads=2,
`prof=1`, `frameskip=1`): NOW LOADING clean on the shots at 3330-3450,
then Select Area 7.6-9.3 vsync/s, as before.

Azahar, 100 % clock, threads=2, `prof=1`: Select Area **5.94 -> 8.34**
vsync/s (main thread: EE 46 %, GS stage 28 %, idle 21 %; VU thread: VU1
48 %, idle 41 %); the menu 44 -> 50. The island map looks the same
(screenshot at 4600); motion is at 15 pictures a second of game time.

## VU1: the hot modules in hand-written C

`ps2recomp/vu/vu_native.c` (`vu-microcode.md`, "Native modules"):
TRANS_MVP_SCALE, LIGHT_INFINITE_4_MC_AD and VIEWPORT_KICK_END_ARRAY run
as per-vertex float loops instead of the recompiled pair-by-pair code,
selected by library identity in `vu_exec`, leaving the VU state exactly
as the recompiled block does (registers, Q/clip, cycle count, budget,
memory, packets). On by default; `vunative=0` (3DS config),
`--vu-native 0` (PC) for the recompiled path; `--vu-native check` runs
both and compares.

PC runner, serial, `YGO_VU_PROF=1 --profile 100`, Free Battle script, no
dump, same binary with `--vu-native 0` / `1`, host ms per vsync (desktop
x86, -O1):

| window | module | recompiled | native |
|---|---|---|---|
| Select Area (4300-4700) | LIGHT_INFINITE_4_MC_AD | 0.438 | 0.355 |
| | VIEWPORT_KICK_END_ARRAY | 0.364 | 0.278 |
| | TRANS_MVP_SCALE | 0.272 | 0.176 |
| | the three | 1.074 | 0.809 (-25 %) |
| | all VU | 1.637 | 1.373 (-16 %) |
| NOW LOADING (3600-4100) | the three | 1.399 | 1.053 (-25 %) |
| | all VU | 2.032 | 1.682 (-17 %) |

On the PC the generated code was already float32 on C locals, and the
native code still flushes exponent-0 results by a bit test per op (the
3DS's flush-to-zero VFP does that for free) and checks the operand
bounds per vertex, so the gain here understates the ARM11's: there the
recompiled code moves every lane between the core and the VFP registers
to test its exponent, which the native float path does not do. Not yet
measured on the 3DS: the one planned Azahar run (with `vunative=0` and
`vunative_from=4480`, a before/after on Select Area in one run) was not
made in this session. Next modules by time after these: FOG_LINEAR,
TEXGEN_SPHERICAL, TRANS_MP (~4 % each), CLIP_SHARED and
TRANS_CONVERT_MVP_SCALE in the arena.

Correctness: `--vu-native check` over vsyncs 0..6600 of the Free Battle
route (to the duel arena): 1.83 M module runs compared, 0 differences in
the saved state or the XGKICKed packets, 0 declined; PC frames and
`index.txt` (vsyncs 0..4600, 1 332 PNGs) byte-identical to the
recompiled path. Byte-identical by construction (same float ops in the
same order as the fast mode), so no tolerance is needed.

## Textures by their own blocks

Hardware (New 3DS, Select Area, per game frame): VU1 ~135 ms on core 2,
EE ~88 ms and the GS ~83 ms on core 1. The PC runner does not run
`gs_hw.c`, so the texture path was measured on `gshw_replay` (the front
end with a mock back end) over a PC dump of the Free Battle route
(`freebattle_psv.txt`, 5 100 fields), budget 24 MB as on the 3DS, with
the new `--pica 256`: textures go through the 3DS back end's CPU
conversion, now `gs/gs_hw_pica.c` (box filter to texmax, transparent
texels' colours, Morton tiling), shared by `gs_pica.c` and the replay.
New counters (`GSHwStats`; `gshw_replay --from N` prints them per field,
the 3DS's `prof=1` a "tex" line, `3ds.md`): lookups, hits at the place,
hits by content, misses by why, hash and compare bytes, texels converted
and read out of VRAM, and with `gs_hw_set_clock` the time by part.

Per field, before:

| window | lookups | hits: place | content | misses: new | stale | palette | texels converted | texture time (x86) |
|---|---|---|---|---|---|---|---|---|
| NOW LOADING (3600-4100) | 89.5 | 70.8 | 12.8 | 4.34 | 1.56 | 0 | 22 600 | 0.45 ms |
| Select Area (4250-4400) | 75.1 | 59.9 | 11.2 | 3.05 | 1.01 | 0.01 | 18 200 | 0.33 ms |
| Area 1 (4400-5100) | 55.2 | 32.0 | 20.2 | 2.11 | 0.90 | 0 | 15 400 | 0.44 ms |

No CLUT churn (palette misses ~0): the misses were PSMT8 64x64
textures at BPs that are not page-aligned (`0x2cb0`, `0x2cd0`, ...,
BW 1), new contents every frame by the page hash. The content key was
the texture's whole pages -- two 8 KB pages for a 4 KB texture, the rest
other textures the game uploads beside it -- so every upload next to it
changed the key, and the place entry went stale on any write to its
pages. Each such miss read the texels out of the swizzle
(`gs_tc_get`), converted them and made a PICA texture (box filter, edge
colours, tiling): `raw` + `convert` + `create` were half the texture
time.

**Now** (`gs_hw.c`): the key is the texture's own 256-byte blocks. Every
swizzle adds BP to an offset that depends on (PSM, BW, x, y) only, so
two textures with equal (PSM, BW, TW, TH) whose blocks (in a fixed
order, `tex_blocks`) hold equal bytes decode to equal texels wherever
they lie: no page alignment needed, any PSM (was PSMT8/PSMT4 only), the
copy kept per entry is its blocks (4 KB for that texture, not 16).
Content hits are still confirmed word for word (exact); the hash reads
two words a block (a quarter of the cache lines; it read every line
before, at a word in eight). The transfers and `gs_mem_write` also keep
a write generation per block (`gs_blk_gen`; writes that know only
their pages, the software rasteriser and VRAM resets, mark a page-wide
one, `gs_page_cgen`), so a place entry whose pages were written but not
its blocks is still a hit with no compare.

After, per field:

| window | hits: place (by blocks) | content | misses | texels converted | compared | texture time (x86) | front end, best of 5 (x86) |
|---|---|---|---|---|---|---|---|
| NOW LOADING | 71.3 (2.1) | 18.2 | 0 | 0 | 934 KB | 0.14 ms | 1.32 -> 1.10 ms |
| Select Area | 60.3 (1.2) | 14.9 | 0.01 | 1 750 | 808 KB | 0.10 ms | 1.10 -> 1.00 ms |
| Area 1 | 32.3 (0.8) | 22.9 | 0.01 | 2 700 | 1.55 MB | 0.15 ms | 1.37 -> 1.24 ms |

The whole 5 100 fields: misses 9 056 -> 160, 179 -> 45 MB of textures
made, draw calls 291 923 -> 291 542 (fewer texture handles for one
picture break fewer batches). Area 1's texture time by part, before ->
after (ms a field): lookup 0.015 -> 0.016, hash 0.040 -> 0.018, compare
0.10 -> 0.09, raw 0.025 -> 0.004, convert 0.004 -> 0.001, create 0.054
-> 0.011, copy 0.005 -> 0.000. The compare (the game re-uploads ~1.1 MB
of textures a field there and each is checked against its copy) is now
the bulk of it; on the ARM11 it is memory-bound (two reads a word), so
the "tex" line's `compare` share on hardware says whether a cheaper
check is worth having.

Checks: `gshw_replay --tex-content` (each bound texture hashed by its
content) gives the same hash before and after over all 5 100 fields, with
`--pica 256` (the texels the GPU gets at res=native) and with `--pica 0`
at a 6 MB budget;
PC frames, `index.txt` and the GS dump of the 5 100-vsync run
byte-identical (the PC uses `gs_mem.c`'s block generations too);
`make -C gs test` passes; the CIA builds. Not yet run on a 3DS.

## The GS stage on a third thread; a cheaper vertex path

**Where the main thread's time went** (hardware, run 7, `threads=2`,
`prof=1`, % of wall time): Select Area EE+runtime 43, GS stage 36, other
wait 4, idle 15; core 2 VU 47, VIF+other 15, idle 38. Area 1 EE+runtime
61, GS stage 35, other wait 1.4, idle 0; core 2 VU 33, VIF+other 15,
idle 52. The GS stage (GIF, GS model, `gs_hw.c`, the PICA back end,
citro3d, present) is all CPU work on the 3DS -- GPU drawing is ~23 % busy
and texture work ~3-6 % -- so the main thread was saturated while core 2
idled.

On the replay (`gshw_replay --pica 256 --budget 24576 --clip`, the Free
Battle route's GS dump, x86 -O2; gprof, so only roughly) the GS stage's
work is: the PACKED vertex path ~40 % (`gs_hw_packed_stq` and its
conversion, ~1.2 loops per call on these screens, so per-call costs
count), IMAGE uploads swizzled into VRAM (`gs_trx_write`, PSMT8 columns:
~1.1 MB a field in Area 1) ~30 %, the mock's per-vertex hashing and the
clipping ~14 %, GIF parsing, texture lookups and state builds the rest.
The citro3d calls themselves (~85 draws and their state a game frame)
are a small part. Splitting the stage at the back end (vertex work on
core 2, citro3d alone on the main thread) would have moved most of it but
needed a GPU operation queue, a vertex arena that lives across frames with
GPU-retire tracking, textures made without `linearAlloc` (libctru's linear
heap has no lock) and round trips for render targets and downloads; the
whole stage moves instead (`threads.md`, "The GS stage on a thread of its
own"): the main thread keeps only the EE, the runtime and sound.

**Expected on hardware** (from run 7's shares; the GS stage keeps its
cost, plus some for two threads sharing core 2's caches):

| screen | main thread after | core 2 after (`gscore=2`) | frame time | with `gscore=1` |
|---|---|---|---|---|
| Select Area | EE 44 % + waits for VU1 | VU+VIF 62 + GS 36 = 98 % | ~unchanged (core 2 full) | GS on core 1 (80 % cap): main and core 2 both under 70 %, +15-30 % |
| Area 1 | EE+sound 63 % | 48 + 35 = 83 % | x0.83: **+20 %** | x0.65-0.7: +40-50 % |

So `gscore=2` (the default, as asked) helps the main-thread-bound screens
(Area 1, the duel arena and dialogue, where core 2 idled 50-64 %) and
leaves Select Area, where core 2 is already busy, about where it was;
`gscore=1` is worth a run on hardware. The speed line shows the GS thread
("GS thread (core N): GS, present, other, idle"), so one run with `prof=1`
says which core is full.

**The vertex path** (`gs_hw.c`, `gs_hw_pica.c`, `gs_pica.c`), all exact:

* A strip vertex is converted straight from its loop's qwords
  (`conv_fast`) with the state and the mapping in a local copy (`ConvK`,
  made on the first vertex of a run, not per call): `decode()` into a
  `GSVertex` and `conv_out()` reloaded every state field from globals the
  arena stores may alias. Same operations, same bits.
* Clipping: the test per triangle is `|x| > w or |y| > w` (two compares
  per vertex instead of four), and once a batch has a clipped triangle,
  the triangles after it that need none are no longer copied vertex by
  vertex.
* The big-triangle diagnostic (`bigtri=10`, on by default; since removed
  with the tap dump) measured every
  drawn triangle with three divisions; a division-free bound
  (|det(x, y, w)| against |w0 w1 w2|) now skips those clearly under the
  limit first.

Replay, ms a field (best of 8, two interleaved rounds; the vertex path's
share is smaller on x86 than on the ARM11, which pays for the reloads and
divisions more): Select Area (4250-4400) 1.00-1.01 -> 0.96-0.97 (-4 %),
Area 1 (4400-5100) 1.19-1.21 -> 1.18-1.19 (-1.5 %). Hash unchanged
(`56364da7abb6ad1b` over the 5 100 fields with `--clip --pica 256`);
`make -C gs test` passes.

**Checks.** PC runner, Free Battle script to vsync 5100 with
`--dump-dir`: `--threads 2` (GS thread on) gives frames and `index.txt`
byte-identical to the serial build before the change (1 391 files).
A `--threads 2` run to vsync 7000 (through the duel
arena's intro) with `--profile 500` ran without a hang (47 043 waits); on
the PC the GS thread is the busy one (the software rasteriser: 97-100 %
of its time), the main thread waits 90 % and more. The VU thread's VU
column no longer counts its waits for room in q2 inside an XGKICK (they
were counted as both VU and idle, which a GS thread on core 2 that falls
behind would have made misleading). The CIA builds. Not yet run on a 3DS.

## Run 9: the GS thread is the limit; its time by part

**Hardware, run 9** (`threads=2`, `prof=1`; `hwlogs/run9A` with
`gscore=2`, `run9B` with `gscore=1`): the GS stage on its own thread
works (no corruption, no white triangle), and is now the bottleneck.
Select Area ~9.6 vsync/s (run 7: ~8.9): GS thread 85-95 % busy, the
main thread waits ~45 %, the VU thread ~37 % VU + 15 % VIF, ~48 % idle.
Area 1: 14 and 22-25 vsync/s, GS thread 70-85 %, main thread waits
~25 %; a heavier screen at ~5.7 vsync/s has the GS thread at 96 % and the
main thread waiting 35 %. `gscore=1` and `gscore=2` hardly differ. So
the GS stage itself (GIF, the GS memory model's uploads, `gs_hw.c`,
`gs_hw_pica.c`, citro3d) must get cheaper on the ARM11.

**Measuring it on the 3DS.** `prof=1` now prints a `gst` line every
second (`3ds.md`, "Testing on a real New 3DS"): the GS stage thread's
time by part -- GIF parsing and register writes, uploads into the VRAM
model, the strip vertex path, clipping, state builds and applies,
textures, citro3d draws and frame submission, GPU waits, the present,
readbacks, the rest and idle. The parts are exclusive and switched at
coarse boundaries with one `svcGetSystemTick` each (`gs_cat_enter` /
`gs_cat_leave`, `gs/gs.h`; the clock is set only with `prof>=1`);
`switches` counts them (Select Area on the replay: ~7 800 a field, ~5 400
in Area 1) so their own cost can be estimated (an SVC each, a few
hundred cycles: ~1-2 % at these rates). `gshw_replay --cats` prints the
same split on the PC (the mock back end's hashing counts as "other").

**On the PC replay** (`gshw_replay --pica 256 --budget 24576 --clip
--cats`, the Free Battle dump to field 5100, x86 -O2, ms a field;
`--cats` adds ~0.1 ms of clock reads):

| part | Select Area (4250-4400) before | after | Area 1 (4400-5100) before | after |
|---|---|---|---|---|
| upload (IMAGE into the VRAM model) | 0.28 | 0.15 | 0.69 | 0.39 |
| vertex (strip path) | 0.29 | 0.29 | 0.22 | 0.20 |
| gif (tags, registers) | 0.16 | 0.16 | 0.11 | 0.11 |
| tex (lookups; content compares) | 0.11 | 0.08 | 0.13 | 0.13 |
| clip | 0.06 | 0.06 | 0.08 | 0.08 |
| state | 0.006 | 0.006 | 0.005 | 0.005 |
| mock + replay loop ("other") | 0.26 | 0.25 | 0.12 | 0.12 |

Without `--cats`, best of 4, two interleaved rounds: Select Area
0.96-0.99 -> 0.86-0.90 ms a field, Area 1 1.17-1.19 -> 0.90-0.93. Hash
unchanged (`56364da7abb6ad1b` to field 5100, `8db56e5269732a04` to
4400).

**What changed.** The column uploads (`col8_put`, `col4_put`) loaded
and stored their words a byte at a time in C (`ld32`/`st32`); ARM GCC
merged those into word loads and stores, x86 GCC did not (it built each
word from bytes in registers). They are `memcpy`s of 4 bytes now (one
load or store on both), and the column helpers (`col8_pair`, `tr4`) are
forced inline: on the 3DS `col8_pair` was an out-of-line call, four per
64-byte column. So the x86 gain above is mostly x86's own; on the ARM11
only the calls go (~5-10 % of the upload part, an estimate). `gs_pica.c`
is built at `-O3` like `gs/`. The 3DS flags were checked: ARM mode,
`-march=armv6k -mtune=mpcore -mfloat-abi=hard` with devkitARM's default
FPU for armv6k being VFPv2 (`.fpu vfp`, `vmla`/`vdiv.f32` in the output);
no double-precision or soft-float helper in the vertex path; the integer
divisions (`__aeabi_idiv`, no hardware divide on the ARM11) are per
texture or target, not per vertex.

**Tried, not kept: skipping uploads equal to the last one.** A copy of
each host->local transfer's data per destination, and pieces equal to
it over blocks unwritten since were not written (exact: VRAM ends up
the same, and the texture cache would have found its entries valid in
place). On the replay 254 of 1 145 800 bytes a field in Area 1 qualified:
the game streams different textures through the same VRAM area within a
frame (A, B, C to X, every frame), so the area never holds the incoming
data. The texture cache's content hits (22.9 a field in Area 1, 1.55 MB
compared a field) are the same pattern seen from the other side.

**Next, depending on the `gst` line on hardware.** If upload and tex
dominate on the ARM11 (on the PC they are half of Area 1): keep, per
destination, the last few versions of the linear data with the block
image they produced; an incoming transfer equal to version v (a
sequential compare of the data, which must be read anyway) copies v's
blocks in instead of swizzling, and tags its blocks with v's id, so a
texture made from those blocks is confirmed by the tags instead of a
1.5 MB compare -- exact, but a larger change. If vertex and clip
dominate: the clip test in integer compares of the float bits (with the
VFP's flush-to-zero respected), and fewer per-call costs in
`gs_hw_packed_stq` (~1.2 loops a call). If draw (citro3d) dominates:
fewer state calls per batch in `apply()`.

**Also in this change** (`3ds.md`): the tap dump is removed (the white
triangle is fixed and confirmed; run 9's 3.6 MB PPM write took ~40 s and
held the game's disc reads 14-23 s), and the log is written once a
second instead of every 100 ms, without `O_APPEND`, with a
once-a-minute summary of its SD writes' cost.

## Run 10: the GPU waits, the clock reads, the log

**Hardware, run 10** (`hwlogs/run10.txt`, not committed; `threads=2`,
`prof=1`, `gscore=2`, a2fee0a):

* **One 10 s hang** at vsync 5278: a disc read of `D_AUDIO.BIN` took
  9 597 ms and the log's 1 824-byte write at offset 491 255 took
  9 978 ms at the same time -- the SD card itself stalled (the stall
  watchdog: EE +0 cycles, the main thread held in the read). Otherwise
  log writes averaged 20-25 ms, with bursts of 100-300 ms and one of
  1 132 ms.
* **Heavy 3D screens**: the GS thread is never idle. `gst`: gpuwait
  20-40 %, "other" up to 40 % (mostly wall time while the VU thread, above
  it on core 2, runs: 40-55 % of the core), tex 8-25 % (content
  compares), upload 8-20 %, vertex 8-15 %. citro3d's drawing time was
  43-65 ms a frame in Area 1, ~100 draws a frame.
* **Area 1 pan** (MARK 1, ~22 vsync/s): "gif" alone 33-45 %, upload 0,
  with ~127 000 part switches a second (94-97 000 elsewhere).

**The GPU waits** (`3ds.md`, "Frames in pieces"). citro3d keeps a
frame's command lists until `C3D_FrameEnd`, so the GPU started on a
frame only when the GS thread had built all of it, and the next
`C3D_FrameBegin` waited for all of its GPU time. Now every 12 draws or
6 144 vertices (and before the present, where the white-triangle fix
already split the frame) the commands so far go out with
`C3D_FrameSplit(GX_CMDLIST_FLUSH)` and citro3d's GX queue (the first
member of `__C3D_Context`, checked at init) is run: the GPU draws while
the CPU builds the rest, and the next frame begin waits for the last
piece only. Safe because within a frame the vertex arena is
append-only and the command buffer is not reused (`GPUCMD_Split`
continues after the last list) until that wait; textures are still
freed after it. The arena is flushed out of the data cache by hand
(only what was written) and `C3D_FrameEnd` no longer flushes all of
linear memory (`GX_CMDLIST_FLUSH`). The `gpu time` line's draw time is
now the GX queue's busy time per frame (citro3d's counts from the frame
end only) and it counts the `kicks`. Expected: the gpuwait part drops
to the GPU's last piece when the CPU is the slower side; where the GPU
is (the stretch before MARK 1: 43-45 ms GPU, 28 ms CPU a frame, gpuwait
42 %) a frame takes about the GPU's time instead of the sum.

**Why the GPU takes 43-65 ms** (`gshw_replay --render-stats` now counts
the GPU's work in the PICA model). Select Area, per field at the
model's 512x448: ~19 800 triangles (4 400 under a pixel), 1.82 M pixels
covered (overdraw ~8), 1.41 M past the depth test, 0.73 M textured,
0.31 M blended; the textured triangles cover 1.2 M pixels and 7.8 M
texels: 6.5 texels a pixel, ~19 at the 3DS's 320x240 (0.335 of the
pixels). With no mipmaps nearly every pixel reads its texels from
another part of a 256x256 RGBA8 texture in FCRAM -- the likeliest cause.
The game's textures of 32x32 and up now get mipmap levels down to 8x8
(the rounded mean of four, made on the CPU when the texture is made;
nearest level), while more than 6 MB of linear memory stays free;
`mip=0` turns them off (`3ds.md`, "Mipmaps"). A third more linear memory
per texture; the `gpu time` line counts the textures made with them.
Also cheap: untextured draws run with texture unit 0 unbound (it
fetched texels for nothing). Not the cause: render targets are the
picture area's 320x240 in 512x256, the only per-frame clear is the top
screen's colour, readbacks were 0 %. Unit 1 (the fog ramp, 2 KB) stays
bound: citro3d's `C3D_TexBind` reads the texture of units 1 and 2, so
it cannot be unbound with NULL.

**The clock reads.** With a profiling clock every part switch reads it
(`svcGetSystemTick`, a system call on the 3DS). On the PC replay the
switches are almost all GIF to VERTEX and back, two for each PACKED
strip (~23 000 strips a field in Select Area, ~6 vertices each), and
the clock reads were most of the "gif" part there too (x86, `--cats`):

| part (ms a field) | Select Area (3700-4300) before | after | Area 1 (4400-5100) before | after |
|---|---|---|---|---|
| switches a field | 8 095 | 1 177 | 5 408 | 851 |
| gif | 0.180 | 0.079 | 0.110 | 0.040 |
| vertex | 0.300 | 0.267 | 0.206 | 0.241 |

`gif_run` now stays in VERTEX across consecutive batched strips (the
GIFtags between two strips count as VERTEX), and entering the part
already on reads no clock. On the 3DS `prof=1` measures once what a
clock read costs (`gst: a clock read (svcGetSystemTick) takes N ns`)
and the `gst` line ends with `clock ~N`, the switches' estimated share
of the wall time. Run 10's MARK 1 "gif" of 33-45 % is therefore
probably mostly clock reads; the next run says how much.

**GIF decode** (exact): a GIFtag unpacks only the registers its loop
reads (3 for a strip, not 16), and PRE writes PRIM directly instead of
through `gs_write_reg`'s dispatch. On the PC the rest of the GIF work
(tags, A+D writes, the per-register path for sprites and lines) is
small next to the strips themselves (gprof over the whole dump: the
GIF loop with its tags ~1-2 % of the replay, `gs_write_reg` and the
per-register vertex path well under 0.1 %). Replay without
`--cats`, best of 3, interleaved: Select Area window 0.95-1.02 -> 0.88-0.92
ms a field. Hash unchanged (`56364da7abb6ad1b` to field 5100,
`0fd1575929f96871` to 4300), `--render` 4370-4420 and `--check-batch`
identical; PC runner frames and `index.txt` to vsync 4300 byte-identical
(serial and `--threads 2`).

**The log** (`3ds.md`): the file is now made 4 MB long ahead of the
text (written with newlines when the log opens, 4 MB more when the text
reaches the end), so no log write grows the file into a new cluster;
the writer writes every 5 s (or at 64 KB) instead of every second; a
clean exit, a fatal error or `svcBreak` cut the file at the text's end,
a crash leaves blank lines after it (at most 5 s of text lost).

**Next run** (same config): the `gst` line's `clock ~N` and gif part;
gpuwait and the `gpu time` line (busy ms a frame, kicks, mipmapped
textures) against run 10's 43-65 ms; the `gspica` start line and
`linear free` for the mipmaps' memory; any `no ...x... texture` line.
If the GPU time does not drop with mipmaps, `mip=0` gives the
comparison.

## Run 11: mipmaps for 3D only, the log reserve, the STATE part

**Hardware, run 11** (`hwlogs/run11A.txt` with `gscore=2`, `run11B.txt`
with `gscore=1`, not committed; `threads=2`, `prof=1`, ed46d04):

* **GPU**: the mipmaps work. The `gpu time` line's busy time is
  11.1 / 10.8 ms a frame over the runs (run 10: 43-65 ms in Area 1);
  gpuwait fell from 20-40 % to ~3 %. 16.4 vsync/s (A) and 17.3 (B) over
  the whole runs (run 10: 15.5, a different stretch of play).
* **But 2D looked wrong**: menu and save-screen text pixelated, the
  loading screen's art and the arena's dialogue text blurry, the "Choose
  Attack Order" text and cards pixelated. At 320x240 a picture drawn at
  its GS size is minified ~2x, so the GPU took level 1 for it too.
* **The log's reserve took 97-98 s at boot** (`log: file reserved to
  4096 KB (from 0 KB) in 97940 ms`): 4 MB of newlines written to the SD.
* **`gst` STATE** went from ~1.2 % of the GS thread's time (run 10) to
  9.1-9.3 % over the runs, 10-30 % in some seconds; `draw` from 1.0 to
  3.2-3.3 %, 6-24 % in a few seconds. The per-second values add up to
  the run totals, so it is time really spent while the part was STATE.
  But STATE + "other" is about run 10's "other" (run 10: 19.7 + 1.2;
  11A: 10.5 + 9.3; 11B: 11.3 + 9.1): time moved from one to the other
  rather than appeared. It comes in steps of ~5.3 % (single events of
  ~50-55 ms; the same step is in run 10, ~10x rarer), in both core
  placements, and follows the texture lookups (correlation +0.4) and
  not the kicks. Most likely the GS thread blocked or preempted inside
  the back end's batch path (`pf_batch`: state build, frame begin,
  apply, and since b92fbad the arena's segment switch with its
  `GSPGPU_FlushDataCache`, an IPC request to the GSP service, whose
  thread runs on core 1). No state is set per draw that did not change:
  `apply()` compares every group of registers with the last state, the
  combiner with a key, the texture unit only on a texture or sampler
  change; the PC replay shows no part left on at the top level (a check
  after every record over the 1 597-field dump).

**Changes** (commits after ed46d04):

* **Log**: the reserve is a size change (`ftruncate`, FSFILE_SetSize),
  1 MB at a time, timed in the log as before; each write ends with an
  end mark (`~~ log: the text ends here (crash or power-off?) ~~`) that
  the next write overwrites. The 5 s writes, the cut at exit, on a fatal
  error and in `svcBreak` stay.
* **Mipmaps for 3D draws only** (`3ds.md`, "Mipmaps"): each draw with a
  mipmapped texture sets the texture's LOD range when it goes to the
  GPU: all levels when the triangles' w differs between vertices (a
  perspective projection), level 0 only when w is constant
  (screen-space). FST is always 0 and the z test always on in this
  game, so neither tells 2D from 3D. No LOD bias. On the PC
  (`gshw_replay --render-mip`, a new Free Battle dump to field 9 600:
  title, memory card, Load Data, Select Area, Area 1, Select Stage, the
  loading screens, the arena dialogue, Choose Attack Order, the duel
  field) the draws taken as 3D are the title's rotating rings, the
  Select Area island, the arenas and the duel field; the logo, menus,
  memory-card and Load Data screens, loading art, dialogue portraits
  and text box, the attack-order cards and text are 2D. Share of the
  textured area drawn 3D: title 85 %, memory card / Load Data 0 %,
  Select Area 78 %, Area 1 65-70 %, arena dialogue 84 %, Attack Order
  ~83 % (the arena behind the cards), duel field 100 %.
  `gshw_replay --mip-stats N` prints that split, `--stream` replays a
  dump larger than memory.
* **STATE / draw**: the vertex arena and the textures leave the data
  cache by `svcFlushProcessDataCache` directly (in the exheader's list)
  instead of a GSP request (GSP's call is the fallback); the segment
  switch's flush counts as `draw`, not `state`. New diagnostic line
  under the `gst` line: `gst long stretches: state N (max N ms, at
  WHERE), ...`, the parts' single stretches of 10 ms or more and where
  the longest ended (`3ds.md`). Next run: if the long `state`
  stretches end `at prep`/`apply`/`state build` with ~55 ms, the thread
  is preempted there (then `vucore=1` should remove it); if they go
  with the flush change, it was the GSP request.
* **`vucore=1`**: the VU thread on core 1, the GS thread alone on core
  2. Core 1 is asked for `core1limit` % (default 89 with `vucore=1`,
  else 80; also used by `gscore=1`), then 80 if refused; the result is
  logged (`core 1: APT_SetAppCpuTimeLimit(N) accepted|refused`) and the
  config line names the placement.

**PC**: replay hashes unchanged (`bd667396e0b5ca17` with `--pica 256
--budget 24576 --clip`, `6e5293cee9b49504` plain, on the 1 597-field
dump); PC runner frames to vsync 4400 byte-identical before and after.

**The VU programs** (PC, `YGO_VU_PROF=1 --profile 100`, host time in the
module's code with the GS's XGKICK work left out, the new Free Battle
input). Select Area (vsync 3900-4000, 1.77 ms/vsync of VU in all):

| module | ms/vsync | % | calls/vsync |
|---|---|---|---|
| LIGHT_INFINITE_4_MC_AD | 0.481 | 29.4 | 375 |
| VIEWPORT_KICK_END_ARRAY | 0.379 | 23.2 | 374 |
| TRANS_MVP_SCALE | 0.235 | 14.4 | 323 |
| FOG_LINEAR | 0.085 | 5.2 | 378 |
| TEXGEN_SPHERICAL | 0.085 | 5.2 | 23 |
| TRANS_MP | 0.078 | 4.7 | 76 |
| EXECUTE_CONVERT_COLOR | 0.056 | 3.4 | 397 |
| the rest | ~0.23 | ~14 | |

Area 1 / Select Stage (vsync 4500-5000, ~1.30 ms/vsync, the same every
100 vsyncs): LIGHT_INFINITE_4_MC_AD 0.313 (26.6 %),
VIEWPORT_KICK_END_ARRAY 0.25 (21.3 %), TRANS_MVP_SCALE 0.157 (13.3 %),
CLIP_SHARED 0.073 (6.2 %, 1 217 calls), FOG_LINEAR 0.053, TRANS_MP
0.051, TEXGEN_SPHERICAL 0.049, EXECUTE_CONVERT_COLOR 0.037,
VIEWPORT_KICK_END_CLIP 0.036. The three hand-written modules (the first
three) are ~2/3 of VU1's time on both; the next candidates are
FOG_LINEAR, TRANS_MP and TEXGEN_SPHERICAL (~15 % together), then
CLIP_SHARED in Area 1. Not implemented.

**Next run**: `vucore=1` against the default, both with `prof=1`: the
`gst long stretches` line, `state` and `draw`; the `core 1:` line; the
`gpu time` line's `draws 3D N, 2D N`; the boot's `log: file reserved`
time; and a look at the menus, the loading screens and Choose Attack
Order.

## Azahar: the GS thread off core 2

Measured with `tools/ygo_azahar_bench.sh` (Azahar 2127.0.1, New 3DS, 100 %
clock, threads=2, `prof=1`, the Free Battle input script to vsync 5100;
emulated time, so the PC's speed does not enter). `prof=1` now also
prints `ee waits last s:`, the main thread's wait time by where it
waited (kick end, CSR/SIGLBLID read, VU1 memory, everything; the rest is
room in the queue).

With the default of 3feded2 (`gscore=2`) the main thread waited 75 % of
Select Area, all of it at kick ends (~4 a vsync; CSR reads 0.1 %), while
VU1 was busy only ~40 %: it waited for room in q2, which the GS thread
(core 2, one priority below it) drained with core 2's leftovers. Core 2
was the limit; core 0 idled. vsync/s:

| config | menus | Select Area | Area 1 |
|---|---|---|---|
| `gscore=2` (3feded2's default) | 54.6 | 4.33 | 6.74 |
| `gsthread=0` (GS stage on the main thread) | 57.9 | 7.35 | 7.69 |
| `gscore=1` | **63.2** | **8.32** | **9.62** |
| `vucore=1` | 62.3 | 8.21 | 9.54 |

On the New 3DS (run 11) `gscore=1` and `gscore=2` were about as fast, so
`gscore=1` is now the default (with `vucore=1` and no `gscore` the GS
thread goes to core 2). With it, Select Area in Azahar: main thread EE
45 %, waiting 53 % (kick ends); VU thread VU1 62 %, idle 26 %; GS thread
(core 1) 72-90 % busy (vertex 25, gif 17, tex 6-30, upload 6 %). The GS
thread is close to the limit, so overlapping the EE with VU1 at the kick
ends would now gain ~10 % at most before the GS thread caps it.

Not kept: a cache in front of `ee_lookup_func`'s binary search (as Dead
Cells' indirect-call cache): Select Area 4.33 -> 4.31, Area 1 6.74 ->
6.72, EE time 32.4 -> 31.7 %.

**Texture content compares (tried, not kept).** In Area 1 the texture
path's steady ~12 % of the GS thread is content hits: ~300 a second,
~19 MB/s compared, never failing. They are not re-uploads to the same
place (188 of ~30 000 on the PC replay of the Free Battle route): the
game streams its textures through VRAM, and every hit was exactly one
earlier host->local transfer (same place, PSM, BW and size). A hash of
each transfer's data as it arrives, with the texture recognised by its
upload's hash, removed the compares (replay hashes unchanged; Azahar
run: compares 2.1 GB -> 0.12 GB, texture path 7.8 -> 3.6 % of the GS
thread) but the hashing raised the upload part 17 -> 29 % in Area 1, and
the speed stayed the same (Area 1 9.62 -> 9.61, Select Area 8.26 ->
8.26): the GS thread still idles 11-14 % there and is not what the
frame waits for. With gscore=1 the limit in Azahar is the EE and VU1 in
turn: in Area 1 the main thread runs EE code 52 % and waits at kick ends
45 %, VU1 runs 52 %.

**The EE running on at kick ends (tried, not kept).** A `vuasync=1`
mode let the EE go on at the end of a kick that may raise SIGNAL or
FINISH (one such kick at a time) and took its interrupt when the VU
thread was done, at the latest before the EE idled; CSR/SIGLBLID reads
still waited. PC Free Battle route (threads=2) reached the same screens.
Azahar: Select Area 8.26 -> 8.52, Area 1 9.62 -> 9.72 vsync/s; the main
thread still waited ~52 % at those kicks, about once per kick left
running: the game itself waits for its frame's GS work (it idles until
the interrupt) before it goes on, so there is little EE work to overlap.
More would need virtual time to run ahead of the drawing (an automatic
frame skip, not more pictures). Not worth a non-exact mode.

**The native VU1 modules in Azahar.** With `vunative=0` (the three
hand-written modules off) Select Area runs 6.34 and Area 1 7.82 vsync/s
against 8.26 and 9.62: VU1 ~111 -> ~77 ms a vsync in Select Area. In
Azahar, which charges by instruction, the native modules pay far more
than the PC's -25 % suggested (the generated code's per-pair work).
**TRANS_MP native** (TRANS_MVP_SCALE without the colours; check mode over
the route 0 differences): menus 63.3 -> 66.2, Select Area 8.26 -> 8.52,
Area 1 9.62 -> 9.86 vsync/s. FOG_LINEAR's generated code is already lean
(17 inline helpers, no pipelines). **TEXGEN_SPHERICAL native** (tried
2026-12-11, not kept): the microcode's operations in program order with
the same helpers, the pipelines dropped; check mode 33 772 runs, 0
differences, but in Azahar no change at all (menus 66.17, Select Area
8.52, Area 1 9.86; VU 73.9 / 51.9 ms a vsync, as before). Its time is
the float work itself (rsqrt, erleng, a 4x4 transform per vertex, ~20
calls a vsync), not per-pair bookkeeping, so a literal translation saves
nothing; what the earlier natives gained came from their per-pair
overhead (pipelines, clip and flag pushes).

Texture creation (the new-area spikes, e.g. 27 % of the GS thread for a
second at vsync 4485) is 1.4 % of the GS thread over the run: smaller or
16-bit textures would shorten those moments, not raise the steady speed,
and the GPU is ~4 % busy.

## Where I am

**Latest:** run 11 on hardware ("Run 11: mipmaps for 3D only, the log
reserve, the STATE part"): mipmaps cut the GPU's frame to ~11 ms but
blurred the 2D drawing, now level 0 only for 2D draws; the log reserve
is a size change; `vucore=1` added; STATE is diagnosed, not yet
explained. Before that: run 10 ("Run 10: the GPU waits, the clock
reads, the log"): frames now go to the GPU in pieces while the GS thread
builds the rest, the game's textures get mipmaps (the GPU's 43-65 ms a
frame: ~19 texels a pixel), the profiling clock is read ~7x less often,
the log file is reserved ahead and written every 5 s. Before that: run 9
on hardware: the GS thread is now the limit (85-96 %
busy on the heavy screens); `prof=1`'s new `gst` line splits its time by
part for the next run ("Run 9: the GS thread is the limit"); the column
uploads are cheaper (PC replay Area 1 -23 %, on the ARM11 less); the tap
dump is gone. Before that: with `threads=2` the GS stage now runs on a third thread
(core 2 below the VU thread by default, `gscore=1` for core 1,
`gsthread=0` for the old split) and the strip vertex path and clipping
test are cheaper ("The GS stage on a third thread; a cheaper vertex
path"); expected +20 % in Area 1 on hardware, Select Area about the same
unless `gscore=1` helps. Earlier:

Working on Free Battle's Select Area (the island map) only, at Azahar's
100 % clock (global `cpu_clock_percentage=100`, default; the per-title
file uses the global setting). Exact: 5.94 vsync/s (the GS registers now
come from the VU thread, no speed change: EE and VU1 are serial there,
"Select Area: why it is serial"; VU1 in float locals was slower and is
not kept). Reduction options, off by default: `frameskip=1` 8.34 vsync/s
(every second game frame drawn and shown). VU1's three hottest modules
now run as hand-written C ("VU1: the hot modules in hand-written C";
PC -25 % for the three, 3DS not yet measured). Textures are now keyed by
their own VRAM blocks ("Textures by their own blocks": misses on the 3D
screens ~4 a field -> ~0, the texture path -55 to -70 % on the replay;
`prof=1`'s "tex" line shows it on hardware). Next: measure that on
the 3DS (`vunative_from`), then FOG_LINEAR / TEXGEN_SPHERICAL /
TRANS_MP the same way; further reductions (effects, fewer lights) need
the draws identified first.

## Azahar, 2026-12-11: where an Area 1 frame goes

Bench (`tools/ygo_azahar_bench.sh`), ms of Azahar time a vsync (a game
frame is 2 vsyncs), at 411746a:

| | menus | Select Area | Area 1 |
|---|---|---|---|
| vsync/s | 67.9 | 8.61 | 9.98 |
| main thread, EE+runtime | 10.6 | 50.8 | 51.9 |
| of which the VIF1 parser | 0.2 | 0.7 | 0.7 |
| VU1 | 4.4 | 73.8 | 51.7 |
| GS thread | 3.6 | 86.6 | 83.5 |

- The VU thread never waits for room in the GS queue (`VU thread waits
  for GS queue room` in the `ee waits` line: 0 %, Area 1 1 %): the GS
  thread is busy but not what sets the frame rate. The frame is the EE
  and VU1 in turn (the EE waits at kick ends, ~47 ms a vsync).
- The EE+runtime time is the game's own code (the parser is <1 ms),
  spread thin: in a gprof run the hottest function (a 4x4 matrix
  product) is ~10 % of it, 62 M calls to vsync 5100, a quarter of them
  indirect. Register caching in the generated C (regcache.py, 411746a)
  took 2.5 % off it.
- Vertices: Area 1 runs ~19 000 vertices a vsync through VU1; 39 % of
  the vertices sent are in strips wholly off the 640x448 screen, 27 % in
  whole batches (one VIEWPORT_KICK_END_ARRAY call) off it (Select Area
  10 %). The microcode's clip-code AND (qword 32.y) is never set: its
  clip test is a guard band, so a cull would test the screen itself.
- Texture uploads in Area 1: ~970 KB PSMT8 and ~320 KB PSMT4 a vsync,
  re-sent each frame (upload 20 % of the GS thread, the content compare
  11 %).
- Ceiling: with VU1 at zero the frame would still be the EE's ~104 ms
  (~19 vsync/s); 30 game fps needs the EE ~3x faster as well.

## Azahar, 2026-12-11: the light+fog VU1 chain drawn by the GPU

The VU1 chain that carries ~60 % of the vertices of Select Area and Area
1 (EXECUTE_CONVERT_COLOR, LIGHT_INFINITE_4_MC_AD, TRANS_MVP_SCALE,
[clip stage], FOG_LINEAR, VIEWPORT_KICK_END_ARRAY) is no longer run: the
VU thread captures the batch's unpacked vertices and parameters
(`vu_hle.c`), and the GS thread draws them with a PICA vertex shader
(`be_hle`, `gs.md`). On the PC the capture is checked exact: the packets
`vu_hle_build` makes from it are the chain's, bit for bit (444 751
batches to vsync 5100), and with the chain skipped the 1 390 frames are
byte-identical. The 3DS screenshots of Select Area and Select Stage
(vsyncs 4300, 4700, 5000) look as before.

| vsync/s | menus | Select Area | Area 1 |
|---|---|---|---|
| a92830a (before) | 67.9 | 8.61 | 9.98 |
| HLE, strips' tags compared whole | 67.7 | 10.62 | 10.94 |
| HLE, tags compared on the bits that count | 67.7 | 13.25 | 13.86 |

The first try drew only 2/3 of the batches: from the tenth strip on, the
templates' unused REGS word (registers 8..15) holds 1.0 from whatever
was in VU memory. In Area 1 after it (per second, ~14.5 vsync/s): main
thread EE+runtime ~73 %, waiting at kick ends ~23 %; VU thread VU ~32 %,
VIF unpacks and other ~18 %; GS thread ~76 % busy, texture uploads and
lookups the largest part (upload 7-29 %, tex 6-17 %). EE ~50 ms and GS
thread ~52 ms a vsync: both near the ~19 vsync/s ceiling.


The other VU1 chains of the game's 3D (`vu-microcode.md`, "HLE chains":
the two-step MV/MP transform, the texture matrix, TEXGEN_SPHERICAL, no
light, no fog) taken over the same way, the shader doing the sphere map
under a bool uniform; ~95 % of the 3D vertices, all drawn by the GPU
(none handed back as packets), HLE vertex arena 1 -> 2 MB (Area 1 split
frames for it):

| vsync/s | menus | Select Area | Area 1 |
|---|---|---|---|
| light+fog chain only | 67.7 | 13.25 | 13.86 |
| all six kinds | 75.4 | 16.83 | 16.69 |

(menus: run to run, the menu window's vsyncs differ.)

## Azahar, 2026-12-11: what bounds Area 1 after the VU1 chains

With the chains on the GPU (16.7 vsync/s) the three threads, per second
in Area 1 (`prof=1`): main thread EE+runtime ~89 %, of which the VIF1
parser ~27 %, waiting at kick ends ~6 %; VU thread ~40 % busy; GS thread
~84 %: IMAGE uploads 35 %, texture lookups 22 % (18 points of them the
content compare: ~500 textures a second streamed through one VRAM area
and found again by comparing their 64 KB with the cached copy).

| change | Area 1 vsync/s | kept |
|---|---|---|
| (the VU1 chains, 71e32a7) | 16.69 | |
| textures known by the hash of the transfer that wrote them (`gs.md`, Textures) | 16.75 | yes |
| an IMAGE transfer equal to the last one there not written | 16.05 | no |
| UNPACKs queued as their packed bytes, decoded by the VU thread | 16.0 | no |
| the EE skips the kick-end wait for VU1 programs that cannot signal | 16.04 | no |
| the VU thread woken once per 8 KB of q1, not per record | 16.51 | no |

* The texture hash: the replay of the Free Battle dump (`gshw_replay
  --tex-content --budget 6144`, 5 100 fields) gives the same hash and
  the same hits and misses, in 12.8 s instead of 19.3; texture lookups
  22 % -> 3.6 % of the GS thread. A first hash (FNV and a multiply-xor
  lane a word, 12 instructions) cost the uploads as much as the compares
  had (upload 35 -> 68 %); the 16-byte one, 3 a word, 35 -> 50 %. Not
  faster yet: the main thread is the bound (89 % + 6 % waiting).
* Unwritten equal transfers: the texture area's slots take turns between
  textures within a frame, so the last transfer to a rectangle is never
  the one in memory; recording them cost a 22 MB/s copy on the GS thread.
* UNPACKs as packed bytes: the EE's parser fell from 28 % to 19 %, but its
  kick-end waits rose from 6 % to 18 % -- the decode moved onto the VU
  thread's part of each sync's critical path.
* Kick-end waits: all ~105 a second are for XGKICK_GS (library 0x240,
  micro 0x230), which kicks the packet the EE unpacked at TOP -- the
  game's frame fences (SIGNAL, LABEL) as well as drawing. Predicting
  from the per-program history waits for all of them (the program has
  signalled); walking an EE-side shadow of the V4-32 unpacks finds the
  fences really there (the same ~105 waits), and the shadow's upkeep cost
  the parser 10 points.
* Wake-ups: the VIF1 parser's ~27 % is not the event signals (batching
  them changed nothing).

## Azahar, 2026-12-11: the VIF1 parser by hand

Azahar charges one tick a plain ARM instruction (20 M `subs`/`bne`: 20.1
M ticks) and ~355 a clock read; so the profile is an instruction count.
Timed by part in Area 1 (clock reads subtracted): an UNPACK cost ~1 070
instructions, ~14 vectors of ~17 each, the rest the streaming general
path -- the open record, the carry, a lane byte a vector, two divisions
by the vector size, the mask tables made afresh. 64 000 UNPACKs a second:
the parser was 27 % of the main thread.

* The quick UNPACK (`threads.md`, `R_UNPQ`): V3-32 10 instructions a
  vector, V4-8 colours 12, masked ~20 for the rows from 3 on. The parser
  27 % -> 16 %; but the main thread then waited at kick ends for the VU
  thread instead (6 % -> 14.5 %): 16.75 -> 17.31 vsync/s.
* The VU thread, by record (Area 1, per second): VU1 programs 13 %,
  vertex records 6 % (~340 ticks for 14 vectors), GIF records (the
  texture data, on to the GS thread) 6 % at ~7 000 ticks each -- mostly a
  memcpy. newlib's memcpy takes ~0.85 ticks a byte in Azahar, an 8-register
  LDM/STM loop 0.38: `qcpy` (`ps2rt/qcpy.h`) for the queues' bulk copies
  (EE -> q1, q1 -> q2, XGKICK packets, HLE batches, vertex records).
  17.31 -> 18.65 vsync/s, the screenshots byte-identical. The GS thread
  is now the bound (91 % busy, IMAGE uploads 56 % of it).

## Azahar, 2026-12-11: prepared textures, idle spinning

* Prepared textures (`gs.md`): the GS thread 91 % -> 59 % busy, Area 1
  18.57 -> 18.27 vsync/s (same build, `texpack=0` against the pack): the
  main thread is the bound (EE+runtime ~81 %, kick-end waits ~13 %). Kept.
* The VU and GS threads spinning 4 096 times before they sleep, the EE's
  waits 4 096 instead of 256: 18.14. Not kept.

## Azahar, 2026-12-11: the main thread, by function

A sampler on the PC build's main thread (Area 1; outside its waits): the
game's own code ~60 %, spread thin (the hottest, `f_001d9b90`, a VU0
macro-mode 4x4 matrix product, ~5 %); `ee_lookup_func` ~5 % (every call
through a pointer: a binary search over all the functions); the VIF1
parser and its loops ~10 % (`unp_masks` 1.7 %: the game sets the same
mask before most masked UNPACKs); DMA, interrupts, the sound mix ~3 %.

* `ee_lookup_func`: a 2 048-entry direct-mapped cache of the targets
  found (`ps2recomp.py`, the dispatch); `unp_masks`: the tables made
  again only when STMASK, STROW or STCOL change a value. Area 1 18.27 ->
  19.07 vsync/s, menus 77.7 -> 80.1; PC frames and 3DS screenshots
  identical.
* The kick-end and CSR waits foreseen (`threads.md`, "Which kicks
  wait"): the main thread's waits 13.8 % -> 0 % (Area 1), Area 1 19.07 ->
  21.71 vsync/s, Select Area 18.99 -> 23.47, menus 80.1 -> 82.1; the
  screenshots identical, nothing foreseen wrongly. Kick-end waits alone
  went to 0 but moved to the CSR reads of the game's SIGNAL handler
  (11 %); the EE's own CSR/SIGLBLID removed those as well. The main
  thread is now all EE and runtime (95 %, the VIF1 parser 23 % of it).
* `sceVu0MulMatrix` (001d9b90) in C, its 16 multiply-adds in locals
  (checked against the original on 720 896 calls, all in place: 0
  differences): Area 1 21.71 -> 21.69. Not kept then: each of its 112
  operations still went through the EE's clamp. See below for the
  version that is kept.

## The EE profile on the 3DS (PROF=1)

The PC sampler ranks the game's functions differently from the 3DS
(sceVu0MulMatrix: 4 % there, written in C, no gain here). The profile is
taken in Azahar instead:

    make -C platform/3ds-ygo PROF=1          # into build-ygo/3ds-prof
    touch ygo3ds/source/*.c
    make -C ygo3ds YGO_LIB=$PWD/build-ygo/3ds-prof/libygo.a
    make -C ygo3ds cia MAKEROM=... BANNERTOOL=...
    tools/ygo_azahar_bench.sh 5100           # writes sdmc:/ygocmc_prof.bin
    tools/ygo_prof.py ygocmc_prof.bin --edges [--under ADDR]

With EE_PROF every recompiled function pushes its address on a shadow
call stack (one per EE thread, ps2recomp/include/ee_prof.h; the generated
f_X wraps the body p_X), and the runtime sets a tag for its own work (DMA
kick, the VIF1 parser by command kind, sound). A thread above the main
thread samples both every millisecond from vsync 4450 to 5050
(platform/3ds-ygo/prof3ds.c): ~27 000 samples, each the whole guest call
chain, so time adds up per function and per function with all it calls.
Without PROF the wrappers and tags compile to nothing (PC frames
identical).

The first profile of Area 1 (main thread):

| what | share |
|---|---|
| VIF1 DMA: quick UNPACK 16.3, parser loop 8.8, chain walk 6.3, MSCAL 1.1 | 32.5 % |
| sound | 4.7 % |
| game: 002456f0 > 002462e0 > 00246090 (kicks VIF1 DMA; its time is above) | |
| game: 0022eb50, a recursive walk 0022ea60/0022ed40 under 00213700 | 17.9 % |
| game: the frame step's 002a9bb0 subtree | 10.1 % |
| game: 00322090 > 0031fdc0 | 10.8 % |
| sceVu0MulMatrix (001d9b90) by itself | 6.4 % |

Per vsync in Area 1 (PC counts): 936 VIF1 DMA chunks (503 KB), 6 kicks,
~3 700 UNPACKs (V3-32 2 427, V4-8 539, masked V3-32 280 and V2-32 279,
V4-32 149), 357 MSCAL, 603 STMASK, 344 MARK, 764 NOP.

prof=1 timed the VIF1 parser by DMA chunk: two clock reads (~710 ticks)
936 times a vsync, ~5 % of the main thread, in every bench figure before.
It is timed by kick now (rt_dma_kick): Area 1 21.71 -> 23.10 vsync/s with
the same code otherwise (a run without prof=1 was already that fast).

The VIF1 parse moved to the VU thread (raw runs, docs/ygo/threads.md,
`R_VIFRAW`): the EE scans the commands and copies a run of them in one
piece; the VU thread (57 % idle) decodes the UNPACKs into VU1 memory.
Area 1 23.10 -> 25.34 vsync/s, Select Area 25.08 -> 29.45; VIF1 DMA
23.1 -> 15.3 % of the main thread; VU thread idle 57 -> 42 %, GS thread
busy 72 -> 80 %. PC frames and 3DS screenshots identical.

`sceVu0MulMatrix` (001d9b90, ps2rt/hle_vu0.c), 6-8 % of the main thread
by itself in the 3DS profile: its 112 float operations each carried the
EE's clamp of an infinity/NaN result. With all 32 inputs below 2^62 none
can overflow, so it runs them without (one check of the inputs); ~40 %
of the calls have an unaligned matrix, where the original's QFSRV loads,
word stores and the SA/r6/r7 it leaves are reproduced with the same
helpers. Checked against the original on every call of the bench run
(1 228 800, every GPR, VF, ACC, SA and the 64 bytes stored: 0
differences). Aligned calls only: 25.34 -> 25.36; all: 26.05 vsync/s in
Area 1, Select Area 30.17.

Memory outside the inlined RAM test, Area 1 per vsync (PC counts): 6 378
accesses through RAM's accelerated uncached mirror (0x30000000: the game
writes DMA packets there), 143 through 0x20000000, 235 to hardware
registers, none to the scratchpad. A mirror access went through
ee_mem_*_slow, rt_ptr and a memcpy of variable size; mirror_ptr
(ps2rt/hooks.c) now takes it first with a copy of fixed size: Area 1
26.05 -> 26.50 vsync/s.

The kernel's thread loops (pick(), the semaphore wait queues, rotating a
ready queue) ran over all 256 thread slots, ~1 500 ticks each; pick()
runs at every reschedule and in the scheduler loop. In the profile this
showed as the stubs of ChangeThreadPriority (61 a vsync, 1.8 %) and
SignalSema (31 a vsync, 1.4 %), ~3 000-4 500 ticks a call. They stop at
rt.thread_top now (1 + the highest slot ever used; the slots above are
all free): Area 1 26.50 -> 28.44 vsync/s, menus 89.3 -> 98.8.

The poll at every EI (~530 a vsync), syscall and loop-hook event asked
soft_due(), which went over the 64 alarm slots each time; the earliest
alarm or RPC callback due is kept now (rt.soft_next, rt_soft_changed()
where they change). sceVu0MulMatrix lost its six out-of-line 64-byte
memcpy calls (~800 -> ~300 ticks a call; ~625 calls a vsync) and its
over-cautious bounds test (11 % of calls, with a matrix on the stack near
the top of RAM, had gone to the original). Area 1 28.44 -> 29.34 vsync/s,
menus 98.8 -> 102.9. The GS thread is now 92 % busy in Area 1.

Texture transfers (Area 1: ~35 MB a second, all pack hits): hashing them
was most of the GS thread's "upload" (a third of it), with the GS thread
92 % busy. The VU thread hashes each IMAGE run as it passes the GIF data
on (docs/ygo/gs.md, "Prepared textures"; a new key, so the pack is built
again). Area 1 29.34 -> 29.91 vsync/s; GS thread 92 -> 61 % busy, VU
thread 65 -> 87 %.

The SPU2 mixer (spu2_mix) runs voice by voice over blocks of 256 frames
instead of frame by frame: it went over all 48 voices every frame, silent
ones too, and made each volume again for every sample. The sums are of
integers, a voice touches only its own state, the end flags (ORed) and
SPU2 RAM (not written during a mix), and the two BGM stream channels
free a ring slot only once both are done with it: the same output.
Checked on every mix of the bench run against the frame-by-frame loop
(5 120 calls, 3.58 M frames: samples, voices, end flags and stream state
equal). Sound 6.1 -> 3.5 % of the main thread; Area 1 29.91 -> 30.60
vsync/s, menus 101.6 -> 111.6.

The 3DS profile's shadow stack kept 64 entries and dropped the deeper
ones: the scene graph's recursion goes past 64, and those samples were
charged to whatever sat at depth 64 (0022ea60, the traversal's dispatch,
showed 5.4 % self; it is 1.2 %). The stack is now 256 deep and a sample
of a deeper chain keeps its 16 outermost and 47 innermost entries with a
gap word between (tools/ygo_prof.py skips edges across it). The share of
heavy native C (the MulMatrix HLE: 5.8 %) still reads high next to what
removing it gains: measure by the bench.

Register caching (regcache.py) now also caches s0..s7 across their SQ /
LQ saves and restores (low half in the local, high half in ctx): 12 940
sites. sceVu0MulMatrix's fast path works in vf1..vf8 and locals,
unrolled, ~400 instructions from ~800. Area 1 30.60 -> 30.85 vsync/s for
both.

GPRs as 32-bit locals (ps2recomp/regcache32.py, now the default; the old
64-bit regcache.py stays as the fallback for a function the parser does not
take: none today). A dataflow over each function's C knows, per point,
whether a register is a sign-extended word held in its local alone (S),
also in ctx (B), or exactly in ctx with the local its low word (C), and
stores S registers only where a call, a return, a 64-bit use or a join
with a C path needs ctx. Metrowerks' 128-bit register moves (paddub rd,
rs, zero: 52 000 sites) are register copies here, not whole-register
uses. Checked: the bench run's 1390 PC frames and the 3DS screenshots are
identical; a function-range switch (PS2RECOMP_RC32_RANGE=lo:hi, hex)
bisects a divergence to one function. Area 1 30.85 -> 31.51 vsync/s,
menus 113.7 -> 115.5.

Callee-saved registers in C locals (ps2recomp/framesave.py; off with
PS2RECOMP_NO_FRAMESAVE=1). The first performance pass that leaves exact
emulation, by choice: a function that saves s0..s7 / fp / ra to its frame
in its prologue and loads them back from there keeps them in function
locals instead; the frame's save slots are not written and ctx->r keeps
the caller's values, so calls neither store nor reload them. It relies on
the calling convention (callees keep s0..s7 and fp; ra matters only to
the return the C already does). 6 900 of 12 000 functions. The bench
run's PC frames and the 3DS screenshots are still identical. Area 1
31.51 -> 34.84 vsync/s, menus 115.5 -> 128.1; the VU thread is now the
limit (0 % idle, the main thread waits for it 12 % of the time).

Texture hashing split between the threads: with the EE faster the VU
thread (which hashed every IMAGE run for the GS stage) became the limit,
and hashing none there makes the GS thread the limit. The VU thread now
hashes two runs of three and the GS stage the third. Area 1 34.84 (all on
VU) / 35.56 (half) / 37.06 (two thirds) vsync/s; screenshots identical.

Texture data by reference, its hashes cached by address (ps2rt/gsvu.c;
not exact, by choice). Write tracking was measured first and dropped: a
page mark on every EE store cost 3.5 % of the EE thread (Area 1 37.06 ->
36.27), more than it could save. Instead a PATH3 DMA chunk that is all
IMAGE data from EE RAM (>= 4 KB) goes on as a pointer, not copied twice
(EE -> VU queue -> GS queue), and its hash is reused when the address,
the length and a sample of the bytes (16 of every 256) are unchanged.
What could go wrong: a texture rewritten before the GS stage reads it
shows a field early; a change under 256 bytes between samples keeps the
old hash. Area 1 37.06 -> 40.43 vsync/s; PC frames and screenshots
identical (one of three runs of the reference step alone showed a 7x3
patch off by < 24 levels at 5000, likely such an early field).

Sound on a thread of its own (ps2rt/sound.c, Ps2rtThreadOps.start_snd;
the 3DS only, "sndthread=0" turns it off; the PC stays in step and
deterministic). Not exact by choice: the vblank sets how far to mix and
wakes the thread (core 2, above the VU thread's priority), which mixes in
256-frame blocks under a lock the sound RPCs take; a request takes effect
at the next block instead of at its EE cycle. Area 1 40.43 -> 41.29
vsync/s, menus 128.5 -> 133.6; the Select Area screenshot is off by at
most 2 levels in 24 pixels, the others identical.

**Tried, not kept: VIF1 raw runs by reference.** As the textures: a raw
run from EE RAM queued as a pointer instead of copied (4.3 % of the EE
thread in the last profile). On the PC no run changed while queued (1.64
million checked), but on the 3DS the VU thread runs several fields behind
the EE, records of a few bytes let q1 hold many more fields, and the game
rebuilds its packets every field or two: garbage geometry (2 million
primitives clipped), then a stall. Holding the VU thread to one field
behind fixed it but serialized the threads (Area 1 26.7, every thread
~40 % idle); three fields behind brought the garbage back. The packets
must be copied.

The VU1 batches' vertices (52 bytes each, ~516 000 a second in Area 1)
into the PICA arena with qcpy instead of memcpy: Area 1 41.36 -> 42.27
vsync/s. All three threads are now saturated (main 99.7 %, VU 100 %, GS
100 %); the GPU is busy ~14 % of the time.

VU1 batches captured straight into the GS queue (vu_hle_buf): one copy
less of each batch (its ~480 bytes of matrices and lights and 52 bytes a
vertex, ~32 MB a second in Area 1) on the VU thread, which goes from 0 %
to ~9 % idle; Area 1 42.27 -> 42.35 (the main thread is the limit). The
4300 screenshot now comes out in one of two forms from run to run (2
levels at most, 24 pixels: the sound thread's timing).

Float results no longer clamped (EE_FPU_CLAMP default 0; not exact, by
choice): each FPU and VU0 macro result was checked for an infinity or NaN
(the EE has none), a VFP-to-core transfer per result. No result
overflowed in the bench run (PC frames identical with the check off).
Area 1 42.35 -> 42.73 vsync/s, menus 128 -> 132.6; screenshots
identical. -DEE_FPU_CLAMP=1 brings the check back.

**Tried, not kept: the EE's VU1 shadow as a lazy log.** The profile put
the UNPACK scan at 5.4 % of the main thread, most of it keeping the
shadow; logging each UNPACK and looking the kicked packet up only when
foreseen (~135 a second) gained nothing (42.35 -> 42.12, noise): the
profile overstates native C here, as before.

Texture pack blocks in GS block order: each of the pack's textures, its
blocks sorted by GS block, covers one run of blocks (all 176), so the
pack is reordered at load (tp_sort) and a hit is one copy instead of a
256-byte copy per block (runs were 1.6 blocks long in the pack's order).
Exact. GS thread upload 16.0 -> 14.5 %; Area 1 42.73 -> 42.81 (noise:
the main thread is the limit). A platform hook (gs_tp_copy_hook) can
take the copy.

**Not done: the copy by the GPU's DMA (GX_TextureCopy, GS memory in
linear memory).** GSP runs GX commands one after another, so a copy
waits behind the draw command list running (~230 kicks a second), and
its completion is the PPF event citro3d's display transfers use too.
Waiting for it on the GS thread would cost more than the copy.

**Tried, not kept: VIF1 chunks parsed once.** A cache of each chunk's
parse (its command words checked, keyed by length and first words; 93 %
of chunks taken from it, PC frames identical) left Area 1 where it was
(42.73 -> 42.54) and VIF1's share of the main thread 25.3 -> 24.6 %:
the parse is not where VIF1's time goes.

00212ec0 (bounding box against the view volume, ~2.3 % of the main
thread by the profile) in C (hle_vu0.c): exact, every register and VU0
register the original leaves (PS2RT_HLE_CHECK=212ec0 runs both and
compares the whole context: 0 differences over the Free Battle run; PC
frames identical). Only 1191 ARM instructions against the generated
code's 1492, so ~0.5 % of the main thread: Area 1 42.81 -> 42.44, inside
the bench's noise (~0.4). The generated code of such functions is
already within ~20 % of hand-written C; translating the render subtree
function by function (each 1-3 % of the main thread) cannot reach the
~40 % the main thread would need for 30 fps. sceVu0MulMatrix's range
check is skipped without the float clamps (the same floats either way).

**Core 1 at 89 % (default since 2026-12-13): Area 1 42.8 -> 44.9
vsync/s.** A fixed spin added to the main thread each vsync (~1.8 % of
it in Area 1, ~5.6 % in the menus) cost nothing at 80 %: the main
thread's 99.7 % "busy" includes the game waiting in its own loops, and
the bound was the GS thread at 100 % of its 80 % of core 1. At 89 % the
GS thread has ~18 % idle in Area 1 and the same spin costs Area 1
2.7 %: the main thread is the bound again. Earlier "no gain" results
for main-thread work (the VU1 shadow as a lazy log, VIF1 chunks parsed
once, the HLE functions) were measured while the GS thread was the
bound and should be measured again. Azahar reads the limit back as 0 %
after accepting 89: real hardware may gain less. core1limit=80 for the
old share.

**The bound moves between the threads.** At 89 %: the walking part of
Area 1 (4450-5100) is main-thread bound (the spin test); the standing
view after it (to 7000) has the main thread waiting ~34 % for queue
room, with the VU thread (VU 77 %) and the GS thread at 0 % idle. The
same build benches 44.0-44.9 in 4450-5100 (spread ~1 vsync/s). With the
main thread the bound: the VIF1 parse cache again gave nothing (44.81),
and the four HLE functions of a902b85/163d4b7 gave nothing measurable
in the long window (33.38 with, 33.36 without; that window is VU/GS
bound). Reaching 30 fps needs ~33 % off all three threads.

**Learnt transfers and put-off copies (gs.md, "Prepared textures"): duel
arena 33.5 -> 42.3 vsync/s in Azahar**, Area 1 unchanged (39.8). Uploads
30.9 % -> 3.2 % of the GS thread; of 31 MB a second 0.7 MB are still
copied. The GS thread now has ~11 % idle there and the VU thread ~33 %:
in Azahar the main thread is the bound (99.7 % busy, no waits; VIF1 DMA
20 % of it). Not measured on hardware yet.

**VU HLE batches culled whole (be_hle).** In the duel arena 5 439 of
7 749 batches a second leave the target and 3 129 of those have nothing
inside it: these are now dropped after the outcodes, before any copy or
state. Of the rest only the vertices from the first to the last triangle
left are copied, the outcodes are sign bits (no float compares), and a
batch with the parameters of the one before (5 of 6) neither computes nor
compares its uniforms. Arena: hle 41.6 -> 34.0 % of the GS thread, which
is now 16 % idle (the arena's rate is the main thread's: 42.2); Area 1
39.8 -> 43.0 vsync/s. Screenshots: the same as vuhle=0 but for 28-92 of
96 000 pixels, as before.

**Palettes known by their transfer (gs_clut_load, gs_hw.c palette()).**
XGKICK_GS's register packets cost 41 us each (Azahar): a TEX0 write read
the CLUT's 256 entries through gs_mem_read, then the palette was built and
hashed. CT32 CSM1 entries are now read straight from their four blocks; a
palette sent whole is known by its transfer's hash, so the same one is not
read again and its palette hash is looked up (the palette itself is made
only for a decode). Exact (gshw_replay hashes). Arena: kick 30.8 -> 21.6 %
of the GS thread, which is then 27 % idle. Empty GIFtags (the clip stage's
end, ~10 % of the kicks) are no longer queued.

**The C library's int/float conversions (ps2rt/hle_float.c): the duel's
main thread was 17.8 % software doubles.** With the PROF=1 sampler on the
arena (vsyncs 6350-6950): 0023d600 (animation keys) calls __floatdisf twice
a key, 15.3 %. __floatdisf, __fixsfdi and __fixunssfsi in C. The PC runs
the originals beside them with PS2RT_HLE_CHECK=float: 1 769 472 calls, 0
differ (the rounding must be done in integers: the FPU is set to round
toward zero, the library rounds to nearest).

**One wake-up a sleep.** Each record published while the VU thread was
still waking signalled it again: ~10 000 kernel calls a second, 3 % of the
main thread; now ~180. The same for the GS thread.

Both together: arena 42.1 -> 49.7 vsync/s, Area 1 43.2 -> 45.2, menus 133
-> 146 (Azahar).

**Small library functions and the GS register packets in C
(ps2rt/hle_lib.c).** memcpy (2.5 % of the arena's main thread), memset, the
four 64-bit divisions, and the two functions that write the game's cached
GS registers as a GIF packet (0024d6b0, 0024db90: 3.3 %). Their loops'
cycles are counted as before and due events come at the same cycle, so the
PC run is the same to the bit: 1 391 frames of the Free Battle run, 0
differ; PS2RT_HLE_CHECK=lib: 1.18 M calls, 0 differ. Arena 49.7 -> 50.5
vsync/s, dialogue 47.8 -> 49.2, Area 1 45.2 -> 45.4 (Azahar).

**Tried: raw VIF1 runs merged across DMA chunks.** One R_VIFRAW record for
~5 runs: no gain (arena 49.4). Not kept.

**The recompiled code: registers nothing reads again are not stored
(ps2recomp/liveness.py).** The profile is flat (480 functions; the first is
3.8 %), so the recompiler's output matters more than any one function.
regcache32 stored every register changed since to ctx->r at each join, call
and return. A whole-program backward analysis (what each function reads
when it starts, what its callers read after it returns; the calling
convention only for calls through pointers and for the runtime) drops those
no one reads, and stores only the low word where no one reads the upper
half: 267 734 stores in the C -> ~167 000, .text of the EE code 14.9 ->
13.5 MB. PS2RECOMP_LIVE_POISON=1 writes garbage in place of each dropped
store: that build's frames are the same as without the pass (Free Battle
5 100 vsyncs, 1 391 frames; the duel route 6 900 vsyncs, 1 961 frames).
PS2RECOMP_NO_LIVE=1 turns it off. Arena 50.5 -> 53.9 vsync/s, dialogue 49.2
-> 52.1, Area 1 45.4 -> 46.0 (Azahar).

**Memory accesses (ps2recomp/memform.py, EE_MEMFORM in ee_ops.h).** Each
load was five instructions: the sum, the range test (two), ctx->ram read
again (a guest store may alias it), the load. Now the function keeps
ctx->ram in a local, accesses through sp are not tested (the stacks are in
RAM) and the test is on the base register, not the sum, so the compiler
does it once for the accesses that follow each other through one base; the
host's allocation is padded by the 64 KB an offset can reach. EE .text 13.5
-> 11.4 MB; the PC frames are the same. Arena 53.9 -> 55.4, dialogue 52.1
-> 55.4, Area 1 46.0 -> 46.1.

**Run 25 (New 3DS, build 03:20): the battle is not the arena's intro.** No
crash, 31 vsync/s over the run. The bench route stopped at the dialogue; in
the battle itself (vsync 9500 on, ~21 vsync/s) the VU thread was 100 % busy
(VU 75 %) and the main thread waited 25-48 % for room in q1. The packets
not from HLE batches grew from 250 to 1 500 a vsync as capsules were
summoned: each capsule is drawn twice (LIGHT_INFINITE_4 TRANS_MV ..., then
TEXGEN_SPHERICAL) through CLIP_TRIANGLESTRIP_ARRAY_CULLFACE, CULL_BACKFACE
and VIEWPORT_KICK_END_CLIP, one XGKICK a triangle.

**These chains taken over (VU_HLE_LMAT, VU_HLE_CULL; vu-microcode.md).**
The strips go to the GPU whole, which culls. Check mode, the battle route
to vsync 9800: 1 370 473 batches, 0 differ; mode 1 against 0: 3 273 frames
identical. The bench goes on to the battle now (10200 vsyncs). Azahar,
vsync/s, before -> after: battle 24.9 -> 45.5, Area 1 45.9 -> 48.6, Select
Area 33.8 -> 36.9, arena 55.7 -> 56.8, dialogue 36.9 -> 37.3 (its window
now has the loads after it).

**The 11 s freeze at vsync 15719** was the log: its file grew to 3 MB
(FSFILE_SetSize, 11.8 s) and a disc read waited behind it. The `run`
lines are printed every tenth second now, about half the text.

**citro3d's cost of a draw (platform/3ds-ygo/c3d_draw.c).** The battle has
3 000-3 700 draws a second. At each, citro3d looked at 2 x 96 uniform flags
one at a time and made 15 calls to write the draw's registers. An altered
copy of its uniforms.c and drawElements.c looks at four flags at once and
writes the registers itself; the idea is the OOT 3DS port's (c3d_fast.c),
the code is made from citro3d 1.7.1. Tied to that version: the copy knows
the start of C3D_Context. Azahar, one run each: the GS thread's draw part
24.0 -> 22.3 %, battle 45.9 -> 46.2 vsync/s, the other windows +0 to 1 %
(near the noise: the VU thread is the limit in the battle). Not measured
on hardware yet.

**The VU thread was unpacking, not computing (vifraw_apply, capture).** A
tag set at each part of the VU thread's work, sampled every half
millisecond in the battle (9550-10150): UNPACKs 41 %, the vertices' capture
11.5 %, everything the microcode does ~25 %. 26.9 M vectors there; V2-32
under STMASK f0f0f0f0 (x, y) and V3-32 under 40404040 (w from the row) are
6.6 M each and took the general way: decoded to a buffer through mask
tables made afresh at each STMASK, then copied lane by lane. They have
their own loops now, straight into VU memory, and so do V3-32 and V4-8
(ARM: load/store multiple, 2 to 8 instructions a vector); the capture loop
likewise. Checks: the ARM loops against the C ones under qemu-arm, 20 000
random cases, 0 differ (a planted fault is found); PC, battle route to
vsync 9800 with --threads 2: 3 273 frames identical (the C loops). Azahar:
battle 46.2 -> 48.1 vsync/s, Select Area 36.7 -> 45.1, Area 1 49.2 -> 50.0,
arena 56.9 -> 57.2; the VU thread in the battle 0 % -> 19-37 % idle. The GS
thread is the limit there now (under prof=1, whose clock reads it pays).

**The clipper of the HLE batches (hle_clip_tri).** Sampled the same way, the
GS thread in the battle: XGKICKs 30 % (62 000 of 119 000 only set
registers), the outcodes 11 %, cut triangles 8 % (~17 000 a second, ~1 250
ticks each), between records 14 % (mostly prof=1's clock). The polygon is a
list of pointers now, no vertex is copied from plane to plane, and a
vertex's inputs are converted only when an edge at it is cut. The same
bits as before: 1 461 709 random triangles on the PC, 0 differ. Azahar,
battle 48.1 -> 49.4 vsync/s, Area 1 50.0 -> 51.2; one run each, and runs
spread by about 1. The main and the GS thread are both nearly full there.

**The main thread on hardware: caches, not instructions (next run).** In the
battle the main thread is ~99 % busy on the console at ~30 vsync/s, where
Azahar, which counts instructions and has no caches, gets ~49. Azahar's
profile there (PROF=1, 12 640 samples): EE code 73 %, VIF1 and its DMA 27 %;
the EE part is flat (the top function 3.3 %, the 25 hottest 48 %). Three
things to measure what the rest is:

* *The hot functions together.* The recompiled code is 12 024 functions,
  11 MB, linked by address; the 492 seen running in the battle (865 KB) lay
  over 437 4-KB pages. Each function has its own section now and
  `platform/3ds-ygo/hot_funcs.txt` (addresses only) gives the linker the
  order, callees next to their main caller, the hottest groups first: 274
  pages. The list holds the 1 203 functions seen anywhere in the bench's 3D
  scenes; made by `tools/ygo_hot_order.py` from PROF=1 samples, so rerun it
  if the profile moves. `make -C ygo3ds YGO_ORDER=` links by address. Azahar
  shows no difference (battle 49.0), as it must.
* *The CPU's own counters* (pmu3ds.c, with `prof=1`): a `pmu last s` line a
  second, six pairs of events in turn (instructions, cache and TLB misses,
  stalls), for core 0. At the start it times a load that hits L1, L2 and
  memory. Azahar answers the calls with zeros.
* *Smaller queues* (`q1kb=`, `q2kb=`, 256 to 4096; defaults 4096 and 2048).
  The two rings are written end to end, 6 MB through a 2 MB L2, so every
  record written or read may be a miss. At 512 KB each they would stay in
  it, at the price of waits when a thread runs ahead. Not judged yet.
  PC, battle route with two threads and 512 or 256 KB each: the 3 273
  reference frames identical.
  Azahar is slower with 512 KB each (battle 46.3 against 48.7, Area 1 47.2
  against 51.1): the waits. Only the console can show the caches' side.

**Run 27 (hardware): neither helps; what the counters say.** A: hot functions
grouped, B: by address, C: grouped, queues of 512 KB each. At the same load
(one route's slowest part, ~530 batches a vsync) 16.8, 16.7 and 17.3
vsync/s; at 180-200 batches 40.1, 41.4, 41.1 (+-1). B was played for a
shorter time and has few battle seconds (~23 counted), so a difference of a
few % would not show. C's main thread waits for queue room in its late
part. The defaults stay: grouped, 4 and 2 MB.

Core 0 in A's seconds at 26-40 vsync/s (the counters are sampled in turn):

| | a second | a cycle |
|---|---|---|
| instructions | 175 M | 0.22 |
| cycles without an instruction | 199 M | 25 % |
| cycles waiting for data | 292 M | 37 % |
| I-cache misses | 6.8 M | one in ~26 instructions |
| data read misses | 3.7 M | one in ~14 cached reads |
| main TLB misses | 0.03 M | nothing |

A load takes 5 ns from L1, 33 from L2 and 220 from memory. The TLB was
never the cost, so fewer pages gain nothing. The instruction stalls are ~29
cycles a miss, an L2 hit's price: the code is in L2 but does not stay in
the 16 KB L1, and its order in memory cannot change that, only less code
run can. "Waiting for data" also holds waits for the results of loads that
hit and of the FPU. A vsync costs ~24 M cycles there; 60 a second allows
13.4 M.

Leaving: the limit could not be set to 0 (0xe0e01bf4, still 80 %), so
Luma's redirection was left off until a reboot, as core1_exit() intends.
All three logs end with exit (0).

**Run 27 again, by scene.** Played, A and C felt much faster than B and the
older runs in the attack dialogue and the zoom on the two monsters before
the white transition. Those scenes alone (seconds at 190 batches a vsync;
at 500-570), vsync/s:

| | 26 | 26 rerun | A | B | C |
|---|---|---|---|---|---|
| dialogue | 37.8 +-1.2 | 39.0 +-0.8 | 40.6 +-0.4 | 37.6 +-2.4 | 40.3 +-0.7 |
| zoom, the peak | 16.69 +-0.05 | 16.69 +-0.06 | 16.77 +-0.05 | 16.69 +-0.05 | 17.20 +-0.10 |

So "neither helps" above was too strong: the dialogue leans A's and C's way
(B has 3 seconds of it, some with disc reads), and the small queues give
3 % at the peak. Averages over a second do not show how evenly the frames
come, which may be what is felt; the log has no figure for that yet.

**Model data parsed once (gsvu.c, VcEnt).** The slowest scene is the zoom on
the two monsters before a fight (~535 batches a vsync; hardware ~17
vsync/s, main thread full, VU thread ~30 % idle). Counted there on the PC,
VIF1 gets 1.03 MB a vsync in 2 162 DMA tags, 95 % of it the same bytes at
the same address as the frame before. Tags of 512 bytes or more are 516 a
vsync and 86 % of the bytes: model vertices and one MSCAL each. The EE
parses and copies such a tag four times, then keeps a copy and the parse's
result and queues a pointer to the copy; it reads 64 bytes of the tag to see
that it has not changed. Over vsyncs 4300-9790, 84 tags of 512-1023 bytes
changed after four equal uses, all seen by the samples, and none of 1 KB or
more; the VU thread also compares every 32nd use. `vifcache=0` turns it off.
PC, battle route: the 3 273 reference frames identical (1.59 M tags from the
cache, 1 338 learnt). Azahar: zoom 23.6 -> 24.9 vsync/s,
dialogue 53.6 -> 56.6, arena 56.6 -> 59.0, battle 48.9 -> 50.1; VIF1 27 ->
19 % of the main thread at the end of the run. The console should gain more:
the EE no longer pulls ~880 KB a vsync from memory there.

**VIF1's small tags; q1 published in batches.** The other ~1 650 tags a
vsync go through a small parser (vif1_small) for the commands nearly all of
them have; the general one, full of spills, takes over at anything else.
Records are published 16 KB at a time, at the end of each kick, at vsyncs
and before waits, not one by one. Same frames (3 273). Azahar, `prof=0`
(prof=1's clock reads cost the GS thread ~11 % there, under 2 % on the
console, so the bench takes PROF=0 now): zoom 25.7 -> 26.4, battle 53.8 ->
55.4, arena 58.4 -> 61.4, dialogue 56.5 -> 57.6, Area 1 58.0 -> 58.5. In the
zoom the main thread alone is the limit: VU and GS thread ~35 % idle.

**A view nobody sees (hle_view.c).** The zoom costs 2.7 times the dialogue
in every function of the scene's drawing. The game draws the scene once for
each active camera view (002a9e20): there, view 0 (the whole screen) and a
panel for each character, and the two panels cover the screen: (256,0)
(640,0) (640,448) (344,448) and (0,0) (256,0) (384,448) (0,448). View 0 was
drawn in full and painted over. A view before all of the panels is marked
off for the call when they cover every line of the screen;
`hiddenviews=1` draws it as before. Azahar, `prof=0`: zoom 26.4 -> 38.0
vsync/s, the other scenes as before. The pictures are not the reference's
from vsync 7624 on: the game has less to do and its animations and text
come a little earlier; the seam and the panels are the same (PC, 193 views
skipped), and the best match in time differs at the swaying leaves.

**Culling to the strip a view shows.** The game tests its objects' boxes
against the whole screen's width, though a panel shows 640 x 448 cut at its
slanted side, and view 0 only what a panel leaves. During the scene's call
the box test (00212ec0) also drops a box wholly beside that strip (two
pixels to spare). Batches a vsync in the zoom 362 -> 349, with one panel 369
-> 351; Azahar, zoom 38.0 -> 39.0 vsync/s. Pictures matched in time: only
moving things differ.

The log has a `pictures last s` line now: the time from one picture to the
next (average, longest, the change from one to the next, how many by
length), for what a mean over a second hides.

**VIF1 parsed on the VU thread.** The main thread no longer looks into its
VIF1 packets: it copies each tag to q1 (model data: a pointer to the copy
kept) and the VU thread parses the stream (`vt_*`, gsvu.c). While copying it
looks at each word for two things: what may be an MSCAL, for the cycles a VU1
program is charged with, and what may be an A+D write to SIGNAL, FINISH or
LABEL, whose interrupts it raises at the kick's end without waiting. The VU
thread checks that against what its programs raised. A word that only looks
like an MSCAL is charged too, so the game's time shifts a little and pictures
differ from `vifthread=0`; built with `-DVT_EXACT` (a true count) the PC's
battle route gives all 3273 reference pictures, `--draw-hidden`.

Azahar, prof=0, same build, `vifthread=0` -> now, vsync/s: Area 1 58.6 ->
64.3, arena 58.9 -> 65.2, dialogue 57.3 -> 62.8, zoom 38.6 -> 42.8, battle
54.8 -> 60.4; Select Area 56.3 -> 55.9. In the battle the VU thread is 96 %
busy in some seconds now (92 % before): the next cut there has to be on both.

**Model batches without their VU1 program (vt_mdl, vt_ref, vu_hle_model).**
Nearly every kept copy of model data is one batch: STMASK, positions,
STMASK, normals, colours, S T, the header, MSCAL, all at TOP. Its program
only runs a chain vu_hle.c takes over. So the vertices as the capture would
have them, and their box, are made once, when the data is learnt; and once a
program has run as a chain with nothing else kicked and VU1's code and fixed
data (qwords 33..89 but the viewport) unchanged, a batch goes to the GS
stage as its parameters and a pointer to those vertices: no UNPACK, no
capture, no program. The GS thread tests the box first: wholly beside the
target, the batch is dropped; wholly inside, no vertex is tested
(`hle_box`). Texture matrix and normal (texgen) chains still run. `models=0`
(PC: `--no-vif-models`) turns it off.

Checks on the PC, battle route: `-DVT_CHECK` makes each batch both ways,
over 900 000 compared, 0 differ; `-DVT_EXACT`, 3273 reference pictures
identical, 961 489 batches sent this way.

Azahar, prof=0: Select Area 54-56 -> 73.9 vsync/s, Area 1 66.6, arena 66.9,
dialogue 63.0, zoom 43.5, battle 60.2: but for Select Area the main thread
is the limit and they are as before. In the zoom the VU thread is 65 % busy
(79 %), the GS thread 66-70 % (74 %). What the VU thread still does in the
battle: microcode 40 % (batches that are not such models), the other VIF1
data 25 %, GIF data 9 %, idle 22 %.

### Run 28: menus at 500 %, and the attack animation

A (model batches) against B (`models=0`), vsyncs 12000-22500 of two
different plays: 38.9 and 33.1 vsync/s. Four things the log showed:

* **The menus ran at 200-500 %.** Nothing limited the speed: the sound
  fields the DSP had no room for were dropped (5050 in A), the sound
  stuttered. `pace_wait` (game3ds.c) holds a vsync to 1/59.94 s, makes up for
  at most 3 late ones, and goes 1 % slower with the sound queue full.
  `pace=0` turns it off (the bench does).
* **The game was dozens of pictures ahead of the GS stage**: the queues hold
  that many menu pictures, and that is how late a button showed. It now
  stays at most 4 vsyncs ahead (`ps2rt_gs_ahead`; `ahead=N`, 0 no limit).
  A's garbled picture after the save file was chosen and the inverted
  monster after R1/L1 fit the same cause (data written over before the
  queued picture has read it); not reproduced, so not proven.
* **The zoom blur before an attack** draws the last picture over the new
  one: TEX0 is a render target. Each time it was downloaded, swizzled into
  the VRAM model and decoded again, ~140 ms. The GPU copies it now
  (`target_texture`, gs_hw.c; `be_target_tex`, gs_pica.c). Checked in Azahar
  with an inset of the picture drawn over the picture, each present: right
  place, way up and colours, 2479 copies, 0 downloads, no loss of speed.
* **The animation itself** ran at 11-15 vsync/s with the VU thread 94 %
  busy, 68 % of it one lighting module: native now, as BLEND_W2_NORMAL
  (vu-microcode.md, "Native modules"), a quarter of the instructions.

The log's reserve is 4 MB at boot: growing it took 12 s once, and the game's
disc reads waited (A stood still 11 s).

Azahar, prof=0, pace=0: menus 168.4, Select Area 70.9, Area 1 63.7, arena
64.3, dialogue 62.7, zoom 43.5, battle 60.2; with pace=1 (before the native
modules) menus 59.5, battle 58.4, 89 sound fields dropped instead of 2685.

**A way to a late scene**: `vu1from=V` (PC: `--vu1-from V`) does not run VU1
programs that only draw before vsync V. The PC gets to the attack animation
(vsync 47 900) in 4 minutes instead of 25. In Azahar it is still too far:
without any drawing the main thread alone does about 50 vsync/s in a battle
(with prof=1), which is also what the battle has to gain next. Not drawing
the camera views either is faster, but the game then plays differently: its
animations advance when their objects are drawn.

## Azahar, 2026-12-17: upper halves over the whole program, the scene walk in C

On the console the main thread waits for its instruction cache more than it
computes, so what helps is less code.

**Sign-extended words (`ps2recomp/signext.py`).** The recompiled functions
kept the 64-bit registers of the EE though nearly every value is an int or a
pointer: the upper half was stored at calls, copied and compared. Now a
forward pass over the whole program finds where a register holds a
sign-extended word (at function starts, after calls, at joins), and
`liveness.py` drops the upper halves nobody reads. In the generated C: whole
stores of words 103,400 -> 59,500, 64-bit copies 25,700 -> ~4,500, 64-bit
shifts 14,000 -> ~3,000. Two mistakes found by the pictures on the way, both
in the rules for what passes through a function untouched:

* a 64-bit id returned by one call through a pointer and given to the next
  (00208a40, 0020b540): an argument of a pointer call is a use of 64 bits
  where a function whose address is taken reads it so;
* an argument a function never touches but hands on (00326840 -> 00214590):
  known for a word, so nobody made its upper half. `passed()` in
  `regcache32.py` has it made there.

`PS2RECOMP_SX_CHECK=1` tests the facts as the game runs;
`PS2RECOMP_LIVE_POISON=1` writes garbage into each half left out.

**The scene walk (`ps2rt/hle_scene.c`).** The traversal of the scene graph,
the stacks of drawing state it pushes and pops, the culling around
00212ec0 and the list of states per model (002281e0): 16 functions in C,
3,000 ARM instructions for what was ~28 % + 4 % of the main thread in a
battle. Native code does not save the registers a callee keeps, so
`liveness.py` passes its callers' needs on to what it calls.

Checked on the PC: the battle route of 9800 vsyncs draws the same 3273
pictures and ends at the same cycle, also with the poison build.

Azahar, `threads=2 pace=0 prof=0`, vsync/s (60 is full speed):

| | before | now |
|---|---|---|
| menus | 168.4 | 189.9 |
| Select Area | 70.9 | 75.6 |
| Area 1 | 63.7 | 71.2 |
| duel arena | 64.3 | 74.2 |
| dialogue | 62.7 | 73.6 |
| zoom | 43.5 | 50.6 |
| battle | 60.2 | 65.5 |

## Azahar, 2026-12-17: more natives, VIF1's chain and copy

VIF1's DMA chain has a loop of its own (dma.c, `chain_vif1`); the state
stacks' reset, the search for room in the GS's memory, a matrix into the
packet, the material, DIntr/EIntr (hle_draw.c, hooks.c) and the keyframe
animations (hle_anim.c) are C.

The copy of VIF1's data (`vt_copy`) looks at each word. The zoom copies 147
KB a vsync in 1 650 tags; 72 % of the quadwords have a small word (a GS
register's number), so a quick test that only excludes most words mostly
fails. On the 3DS it is now an assembler loop with the exact test, ~19
instructions a quadword (compared with plain C under qemu-arm: 40 000 random
buffers, no difference).

| vsync/s (`prof=0`, `pace=0`) | before | now |
|---|---|---|
| menus | 189.9 | 178.1 |
| Select Area | 75.6 | 74.5 |
| Area 1 | 71.2 | 73.6 |
| duel arena | 74.2 | 81.3 |
| dialogue | 73.6 | 78.5 |
| zoom | 50.6 | 53.2 |
| battle | 65.5 | 66.1 |

PC, 9800 vsyncs (a battle): 0 of 3273 pictures differ, the same end cycle.

Learnt: straight-line functions gain nothing from C (the matrix and the
material take as many samples as before); loops and chains of calls do. In
the battle's first part (9500-9850) the VU thread is the limit (0 % idle).

## Azahar, 2026-12-17: the zoom at 60

| vsync/s (`prof=0`, `pace=0`) | before | now |
|---|---|---|
| menus | 178.1 | 197.6 |
| Select Area | 74.5 | 74.1 |
| Area 1 | 73.6 | 83.4 |
| duel arena | 81.3 | 90.2 |
| dialogue | 78.5 | 88.0 |
| zoom | 53.2 | 59.7 |
| battle | 66.1 | 65.3 |

One run each; the same build varies by about 1. PC, 9800 vsyncs (a
battle): 0 of 3273 pictures differ, the same end cycle.

Counted in the zoom, a vsync: 1 190 nodes visited, 1 500 states pushed and
popped, 531 matrix products and 230 box tests in the walk. The walk's own
time was mostly the last two, which left VU0's registers as the originals
do; nothing reads them.

- Matrix products and box corners use the VFP's short vectors (FPSCR's LEN
  4): 45 and 60 instructions (hle_vu0.c). Against plain C under qemu-arm:
  20 000 random cases, the same bits.
- A pushed state is popped by its place; an object's type is known by its
  class's table; the traverser's time is read directly (hle_scene.c).
- Keyframe paths (0022d8e0): the last answer is kept, for the next view at
  the same time (hle_anim.c). Fewer than half of the asks in the zoom are
  such repeats.
- VIF1's tags below 512 bytes go straight on to the open record, or into a
  new one (gsvu.c, `rt_vif1_put`).
- Matrix copy and identity with LDM and STM.

A build with `-DPATH_CHECK` compares each kept path and each box answer with
the original's: 300 000 and 540 000 in the run, none different.

Open: the zoom has no reserve (main thread 99.6 % busy, the VU and GS
threads ~20 and ~10 % idle), and the console is bound by its caches, which
Azahar does not show. In the battle's first part the VU thread is the limit.
Half of the main thread is spread over ~375 recompiled functions, none above
2.2 %.

### Run 29 (hardware): the GS thread is the limit; core 1's 80 %

Against run 28A, at the same batches a vsync, vsync/s (medians): 180-200
38.9 -> 41.8, 200-250 34.9 -> 35.5, 300-400 30.0 -> 32.6; battle seconds
under 22: 33 of 960 -> 8 of 1311. In battle the GS thread is never idle (28
ms a vsync: "other" 7.5, draw 7.1, gif 3.5, tex 3.4, vertex 2.6, upload 1.1),
the main thread waits 11-22 %, the VU thread is 16-24 % idle, the GPU ~70 %.
So what the main thread gained in Azahar does not show.

The console refused 89 % of core 1 in every run, and Azahar does not. Two
causes:

* app.rsf had `MaxCpu: 80`. pm reads that byte at launch: the low 7 bits are
  the maximum, and bit 7 the scheduling mode. Without bit 7 core 1 is shared
  in the mode 3dbrew's KResourceLimit calls borked (12.5 ms slices) instead of
  the usual one (2 ms periods). Now 0xD9 = 0x80 | 89.
* APT refuses by itself: 89 and 0 both give 0xe0e01bf4, while pm's refusal is
  0xd8e05bf4. After an APT refusal the game now asks pm directly (`pm:app`,
  PMAPP_SetAppResourceLimit), then 80 if that fails too.

Sources: Luma3DS sysmodules/pm/source/reslimit.c;
3dbrew NCCH/Extended Header, KResourceLimit, PMApp:SetAppResourceLimit.

### Run 30 (hardware): 89 % granted, and slower

`pm:app` gave the 89 % APT refused (APT: 0xe0e01bf4), with `MaxCpu: 0xD9`.
At the same batches a vsync the game was slower: 180-200 41.8 -> 34.4
vsync/s, 200-250 35.5 -> 30.9, 300-400 32.6 -> 24.9. The same draws and kicks,
but, medians:

| | run 29 | run 30 |
|---|---|---|
| battle: GPU queue busy, ms a frame (14 kicks) | 16.1 | 32.8 |
| battle: present, ms a frame | 0.9 | 8.2 |
| menus at 55-60 vsync/s: GPU queue busy, ms a frame | 7.6 | 16.2 |
| battle: draw, GS thread, ms a vsync | 7.1 | 11.6 |

Most likely GSP's service: it runs on core 1 too, starts each command list
and answers its end, and gets 0.22 ms of each 2 ms period while the GS thread
is never idle: ~1.2 ms more a kick. (The counted GPU time holds that wait.)
Two things changed at once, the mode and the share, so which one costs is not
known. Now `MaxCpu: 0x59` (the mode of run 29) and 80 % by default;
`core1limit=89` tries the share alone.

## The GS thread, 2026-12-17 (Azahar; not yet on the console)

* **Kept models stay with the GPU** (gs_pica.c, `pool_at`): their vertices are
  copied once, behind the per-frame arena in the same buffer, so 16-bit indices
  reach both and clipped batches mix them. Begun anew when full, at a frame
  begin. `gpumodels=0`: copied every frame as before.
* **A batch's parameters only when they change** (vu_hle.c, `par_put`): 450
  bytes of matrices and lights, the same for 5 batches of 6.
* **Pieces of 32 draws**, not 12 (`kick=N`): each costs GSP's service time on
  core 1.
* **A register written with the value it has is no new state** (gs_gif.c,
  `set_reg`): 307 975 -> 262 502 state builds in 7 300 fields. The rest are
  real: TEXFLUSH left out of it as well gave 262 417, not kept.
* **Texture lookups scan packed keys** (`ht_sig`, `tk_bp`), 192 textures and
  26 MB instead of 96 and 20: in 7 % of run 29's battle seconds more than 10
  textures were made, and those ran 22 % slower.
* **Two more chains**: one strip alone (VU_HLE_ONE: 20-28 a vsync), and lit
  sphere-mapped models whose light runs into the normals (7 a vsync, ~77 kicks
  as single triangles); drawn with the right normals on the 3DS
  (`vu_hle_exact` 0).

PC: 3273 pictures identical, the same end cycle; 1 115 542 batches checked
against the microcode, 0 differ; the replay's hash the same with 96 textures.

Azahar, core 1 at 80 %, before -> after, vsync/s: Area 1 70.8 -> 80.3, arena
87.7 -> 89.7, zoom 53.3 -> 57.4, battle 62.0 -> 73.0. Busy ms a vsync in the
battle: GS 15.4 -> 13.5, VU 15.1 -> 9.8. `vucore=1` (the GS thread on core 2):
Area 1 87.1, arena 85.2, zoom 54.1, battle 71.5; to be judged on the console,
where the GS thread waits for memory.

### Run 31 (console, build of 3f53dae)

The battle at the same load (200-250 HLE batches a vsync), vsync/s median:
run 29 35.5, 31A 38.6, 31B (`vucore=1`, the GS thread on core 2) 39.4;
250-300: 31.8, 34.6, 35.8. The GS thread no longer waits for nothing (31A 2 %
idle, 31B 20 %), but the GPU's busy time a frame went 16 -> 41 ms (GX queue
not empty: 29 % -> 80 % of the time), in every 3D scene, about 9 ms a kick
against 1.6. The cause, seen first as grainier greenery: the texture budget raised to
26 MB left linear memory under MIP_RESERVE, so textures came without
mipmaps (run 29 3451 made with them, run 31A 311; linear memory free at the
end 17.6 -> 8.7 MB), and minified textures without them make the GPU read
all over FCRAM (as in run 10). Back to 20 MB; the log counts textures left
without mipmaps for want of memory. Azahar: 0 such, the arena pictures as
before 81b4a0f. `abtest=N` switches between the other suspects (kept models in
the GPU's memory, 32-draw kicks, the new chains) every N seconds in one run.

### Run 32, run 33 (console, `abtest=8`)

Run 32 (the 26 MB build): battle 48.8 vsync/s and the GPU 14.9 ms a frame in
the first two minutes, while textures still got mipmaps; then 20-36 vsync/s
and 47-78 ms, in all eight settings alike.

Run 33 (20 MB, 7d82a83): mean over the run 45.2 vsync/s (run 29 36.9, 31A
40.7); the battle at 200-250 HLE batches a vsync, median 49.3 (run 29 35.5);
the GPU 15-19 ms a frame throughout; 7 textures without mipmaps in 11
minutes. Per setting, battle median vsync/s: models copied 44.8 / 44.0 /
42.5 / 48.2, from the GPU's copy 51.4 / 49.2 / 48.1 / 51.6 (k12 old, k32
old, k12 new, k32 new). Kept: all three on (the default). Slow still: one
scene of ~2 minutes (also in runs 29-32) at ~25 vsync/s, where 10-12 MB a
second of put-off transfers are copied after all and texture compares read
12 MB; the GS thread's upload 26 %, gifref records 25 %.

### Select Monster (after run 33)

The screen the user found slow (run 33: ~25 vsync/s for its 2 minutes). Every
frame the game sends a PSMT4 image 1024x1023 (bw 16, 512 KB) that is not in
the pack, and learning took only transfers of whole blocks: 1023 rows are
63 block rows and 15 rows. So it went by pixels each frame, after copying the
put-off blocks under it. Now (gs_texpack.c, shape_get, gs_texpack_blit's 2)
the whole blocks are learnt and the rows below written by pixels; and a
transfer forgets the put-off blocks it writes whole instead of copying them
(gs_lazy_over). The log says why transfers are not learnt ("not learnt last
s"). Azahar, the route's Select Monster (vsync 10400-12000): 30 -> 44.7
vsync/s (19.6 with texlearn=0 texlazy=0); its menu identical to that.


### Run 34 (console, 239f2e9), and the texture stalls

Mean 43.7 vsync/s (run 29 36.9; run 33 45.2, other scenes); the battle at
200-250 HLE batches a vsync, median 44.6; the GPU 14-15 ms a frame there. The
user's marks: dialogue ~39, Select Monster 34 then 47-55, the flooded stage
42-50, the attack scene 15-25, the last dialogue 48.

* **The attack scene** (vsync 60030-60320): the GS thread 65 % in "upload",
  ~45 stretches a second of up to 17 ms. Some 6 MB a second of transfers are
  in neither the prepared nor the "not prepared" count, so they are in a
  format the pack does not take, or come in pieces; which one the log did not
  say. All formats but CT32, T8 and T4 went through gs_mem_write a pixel at a
  time; now all go by rows (gs_mem.c, trx_row32x, trx_row16). "by pixels last
  s" in the log names the formats. Not measured: no route gets to the attack.
* **Battle pictures of 130-460 ms**: up to 30 textures made in a second,
  20-50 ms each. "at mipmaps" in the log is only the last label set: the time
  is the whole of reading, filling and mipmaps. Now the mipmaps and the fill
  go in the tiled order, the halving and the clear texels' colours without
  divisions (the ARM11 has none), and T8/T4 are read out by rows. Azahar, the
  route to the battle, ns a texel: raw 72 -> 53, create 301 -> 177; stretches
  from the arena on, mean of the seconds' longest 41 -> 28 ms. Mean speed as
  before. The screenshots are identical to the old build's.
* Left: SD reads of 100-360 ms on the main thread (vsync 33200-34300), and
  the log's own writes, 270-340 ms on average, which may slow those reads.

### Run 35 (console, 8de4b7c): the main thread is the limit

A: `prof=1`, 391 s, mean 48.0 vsync/s; B: `prof=0`, 356 s, mean 49.4. No
marks, and no second like run 34's attack scene (there ~6 MB/s of transfers
neither prepared nor counted as not prepared; here at most 2), so its speed
is still not known. The battle, median vsync/s:

| HLE batches a vsync | run 34 | 35A | 35B |
|---|---|---|---|
| 200-250 | 44.6 | 45.4 | 53.0 |
| 250-300 | 41.7 | 40.1 | 40.1 |
| 300-400 | 39.5 | 40.0 | 42.2 |

* In the slow stretches the main thread takes 23-26 ms a vsync (16.7 is full
  speed) and waits 0-1 %. Without the profiler the GS thread is 10-25 % idle
  and the VU thread 20-30 %; the GPU is busy ~40 % of the time.
* Pictures of 100 ms or more: 32 seconds in A, 33 in B, so the log's
  writes are not their cause (4 of A's 32 had a slow write in the same second).
  In A about half of those seconds had 80-280 ms of disc reads; most of the
  others made textures.
* The disc: 444 reads, 13.7 s, all on the main thread, 31 ms each on average.
  The music alone is a 64 KB read (~30 ms) every second or two.

**The disc thread (`cdasync=1`, the default).** sceCdRead only starts the read
now, as on the PS2: a thread reads 256 KB at a time into a buffer of its own
and copies it, and the call's end function runs once all of it is there
(cdvd.c, sif.c, sched.c). The game's request queue (002b1b10) asks once a
frame, so it needs nothing else. `cdasync=0`: on the main thread as before.
On the PC `--cd-delay N` hands the data over N EE cycles a sector late.

**The profile by taps.** In a PROF=1 build `profmark=N` samples N seconds of
the main thread from each tap of the bottom screen, to
sdmc:/ygocmc_prof1.bin, 2, ...; `profat=V` taps at vsync V.

Checked: on the PC the battle route (9800 vsyncs) with no delay draws the
pictures of the build before, 0 differ; with the data at the PS2 drive's speed
(`--cd-delay 111000`) and at a slow card's (400000) it gets to the same
battle, loading screens and animations a little shifted. Azahar, the same
route with the profiler on, `cdasync=0` -> 1: seconds with a picture of 100 ms
or more 40 -> 34, the whole route 160 -> 145 s, the battle 46.4 -> 47.1
vsync/s; with `cdasync=0` the 11 screenshots are the old build's. Not yet
measured on the console.

### Run 36 (console, 35ead9c): the attack scenes are the VU thread

A: the normal build, 1171 s, mean 44.7 vsync/s; B: the profiling build with
23 marks (21 files: marks 14 and 18 fell inside the recordings of 13 and 17).
Both ended with exit code 0, B in the middle of an attack.

* **Attacks**: 17-45 vsync/s. The VU thread is 80-91 % busy, the main thread
  waits for it 25-69 % of the time, the GPU is 10-20 % busy. Of VU1's cycles
  in the recorded scene 95 % are one chain that vu_hle.c did not take over:
  LIGHT_LOCAL_N_INFINITE_4_NOSPEC_SHARED with two local lights
  (`YGO_VU_CHAINS=1` in a VU_PROFILE build lists the chains). The main
  thread's own work there is the skinning, 0023f780 17 % and 0023fc10 4 %.
* **Text as grey boxes** (B): malloc failed for the texture's copy in main
  memory, and the text was drawn without it. The profiling build has ~5 MB
  less to give.
* **Music stutter in the area selection**, at 94 % speed: a field of sound is
  mixed a vsync, so below 100 % the DSP ran dry every few fields.
* **Monster selection starts with a picture of 400-500 ms**: 10 MB of
  textures in two seconds. A megabyte made costs 41 ms on the console (read
  10, convert 5, fill and mipmaps 25-27).

Changes:

* The chain with local lights goes to the GPU (`VU_HLE_LOCAL`,
  vu-microcode.md; four lights at most in gs_pica_hle.v.pica). Under qemu-arm
  with the 3DS's settings the 6000 recorded programs take 0.37 s in place of
  0.84 s, reading the file included; 4997 of them go to the GPU, 323 did.
  `hletest=7` draws two infinite lights of the other chains as local ones:
  the screenshots differ by 3 of 255 at most. Not seen: the real chain on a
  GPU, as no route gets to an attack.
* The skinning in hle_skin.c, VFP vectors, bones of weight 0 left out.
  `PS2RT_HLE_CHECK=skin` compares with the originals; 60 000 random calls and
  2.6 M vertices, 0 differ.
* Out of memory for a texture: the least recently used go and it is tried
  again. The battle route with every third allocation refused draws the
  same 3279 pictures. "out of memory for textures" in the log counts it.
* The sound is stretched when the game is slow (snd_stretch.h;
  `sndstretch=0` turns it off): 10-30 ms repeated where they match, the same
  pitch. Azahar, the battle route at real pace: fields that found the DSP
  without sound 1725 -> 46, the same speed and pictures.
  At full speed the samples pass unchanged.

Checked: the PC's battle route, 3279 pictures as before; Azahar, 11
screenshots as the old build's, battle 46.1 vsync/s as before (it has no such
chain). Not yet measured on the console.

### Textures straight from the palette's indices (2026-12-20)

A T8 or T4 texture was read out, written as RGBA8 in full size, halved when
over 256, and tiled. Now the back end takes the indices and the palette
(`tex_create_pal`, gs_pica_tex_fill_pal). By kind (Azahar, the battle route),
75 % of the fill's time went to pictures that are halved and have one alpha
besides clear texels, 106 instructions a texel made; 85 % of their
neighbouring texels are equal, so they are read two texels (a word) at a
time, and the edges' colours are looked for only in tiles that have some.
gs_tc_get reads a page's row behind one pointer.

| ms a MB made (Azahar) | read | convert | fill, mipmaps | all |
|---|---|---|---|---|
| before | 18.5 | 10.5 | 64.8 | 95 |
| now | 10.2 | 0 | 47.9 | 59 |

Seconds with a picture of over 100 ms on that route: 40 -> 32; the mean speed
is the same. Checked: gs_hw_tests compares 1200 random textures with the old
way, 0 differ; 600 random reads against raw_texel, 0 differ; the PC's 3279
pictures and Azahar's 11 screenshots as before. The mipmaps are a third of
what is left. Not yet measured on the console, where the memory saved should
count for more.

### Three fields a frame (2026-12-20)

Where the main thread's time goes in a battle (run 36B, profiles 10-12): 73 %
under 002a9e20, the scene's draw call (28 % the scene walk, 31 % the render
list), 19 % the frame step. A count on the PC: of what the render list sends to
VIF1, ~85 % of the DMA tags and ~96 % of the bytes are the same as the frame
before. No single function to fix: ~150 objects a frame, each through the same
material, matrix and texture calls.

The main loop (002b70f0) calls the frame step (002b6c80), the draw call, and
waits for the flip (0025b2e0; the flip itself is done in the vblank handler,
0025b670). The step reads the time passed since the last one, up to 50 ms, and
~50 functions scale by it. So a game frame may take three fields instead of
two: the game runs at its full speed, with 20 pictures a second and a third
less work for all threads. `rt.step_fields` holds the next step until that many
vsyncs have passed (the main thread sleeps, TW_FIELD).

On the 3DS `step=auto` (default, game3ds.c step_auto) goes to three when the
game is 1.5 fields behind, and back to two when every thread is idle 40 % of
the time. `step=0` is the game's own two, `step=N` a fixed number; on the PC
`--step-fields N[:VSYNC]`.

| vsync/s (Azahar, battle route, `pace=1 prof=1`) | step=0 | step=auto |
|---|---|---|
| Select Area | 47.7 | 59.4 |
| Area 1 | 48.3 | 58.2 |
| duel arena | 53.7 | 59.1 |
| dialogue | 52.8 | 59.1 |
| zoom | 33.8 | 52.2 |
| battle | 46.0 | 59.4 |

Pictures a second go down for it: ~20 instead of ~24 in the battle.

Not everything goes by the time. Loading screens load so much a game frame
(held at three all the way, the fly-over began ~250 vsyncs late, then ran at
the right speed); the way back to two by idle time is for them. The cards of
the attack order and the first moves of the battle come 1-2 s later on this
route. Attack scenes are not on it, so not checked.

Checked on the PC: with it off, 3279 pictures as before; on, 3218 steps
instead of 4821 in 9800 vsyncs, no errors. Not yet measured on the console.

### More room for textures (2026-12-20)

The game's textures share what the frame buffers leave of the GS's 4 MB: 1.3 MB
from block 0x2bc0. A battle picture needs ~1.6 MB of them, so the allocator
(0025f2c0) goes round the area about twice a picture: ~90 of ~116 binds send
their texture again, 82 % of which the picture before had sent too. Every send
costs all three threads: the search and the DMA, the hash, the transfer and the
lookup by contents.

The GS's memory here is ours, so it has 8 MB (`GS_VRAM_SIZE`) and the area goes
on to block 0x8000 (`rt.vram_end`; hle_draw.c). The 15th bit of a block address
goes into register bits the PS2 leaves unused (`gs.md`, "Local memory"). On by
default on the 3DS, `texroom=0` turns it off; off on the PC, `--vram-end 0x8000`
turns it on. The 4 MB more are .bss out of memory nothing else used.

With every texture staying where it is, a picture the game has in two places was
compared byte by byte at each change from one to the other (12 175 compares in
the route, 346 MB). The lookup (gs_hw.c, `pl`) now remembers several places for
one texture: 7 compares.

| vsync/s (Azahar, battle route, `step=0 pace=0 prof=1`) | 4 MB | 8 MB | + places |
|---|---|---|---|
| Select Area | 48.2 | 56.3 | 56.5 |
| Area 1 | 49.8 | 62.4 | 64.2 |
| duel arena | 63.1 | 80.6 | 82.1 |
| dialogue | 56.8 | 72.3 | 75.7 |
| zoom | 33.5 | 39.5 | 41.7 |
| battle | 46.3 | 51.7 | 55.4 |

Those are with the bench's usual `prof=1`, whose clock reads (two a record and a
part) weigh on the GS thread, the limit here. Without them (`PROF=0`), the same
CIA:

| vsync/s, `step=0 pace=0 prof=0` | `texroom=0` | default | |
|---|---|---|---|
| Area 1 | 83.6 | 105.4 | +26 % |
| duel arena | 104.4 | 122.3 | +17 % |
| dialogue | 95.0 | 112.1 | +18 % |
| zoom | 58.7 | 65.6 | +12 % |
| battle | 76.6 | 82.0 | +7 % |

(`texroom=0` has the new lookup too.) So in Azahar every 3D scene of the route
runs above 60 without the three-field step, and speeds are to be compared with
`PROF=0`; `prof=1` is for the split between the parts only.

Transfers in the route: 3 979 -> 11 MB. With `step=auto pace=1 prof=1` the zoom
goes from 52.2 to 58.7; the others were at full speed already, and the battle
still holds at 20 pictures a second. (One run each.)

Checked: PC with it off, 3279 pictures as before. With it on the game gets
through its loads a few vsyncs apart from before, so most pictures after
vsync 2813 have no exact twin; those compared by eye, and Azahar's screenshots,
show the same scenes with the right textures. The lookup change alone: two
9800-field GS dumps replayed (6 and 24 MB budgets), same hash of everything the
back end gets. Not yet measured on the console; attack scenes are not on the
route.

### Run 37 (console, 304f04f's code): playable

`threads=2 prof=1`, 15 minutes with attack scenes: 59 vsync/s nearly all the
way (882 of 892 seconds at 50 or more; run 36's battle: ~45), no garbled
textures, sound without a fault, heap 23 MB and linear 12 MB free at the end.
Held at three fields a picture 727 of 892 seconds; in half of those the VU and
the GS thread were both more than 40 % idle.

What is left is uneven pictures, not speed: in 176 seconds one picture came 75
ms or more after the last, in 25 of them 160 ms. The lag felt before mark 1
(vsync ~30000, an attack begins): the main thread waits 38 % of a second for
room in q1 while the VU thread runs an effect's programs (kicks 3 900 ->
11 200, HLE batches 9 600 -> 5 600), pictures up to 131 ms apart; then the
attack scene's textures are made (mipmaps 10-20 ms each on the GS thread).

### The whole top screen (`wide`, on by default)

The cameras see 1.25 times as wide and the picture fills 400 x 240 instead of
320 x 240: more of the scene at the sides, nothing stretched.

* The game (hle_view.c, 002b3060): a view's projection is made from its field
  of view (the width's) and aspect; both are changed for that call, so that the
  x scale alone is 1.25 times smaller. The culling takes the matrix: it follows.
* The back end (gs_pica.c, `wide_2d`): 640 GS pixels to 400. What is 2D (w = 1,
  one depth) is drawn at 0.8 of its width about the middle, as it was; but
  untextured areas of the whole width or height (fades, the clears' strips),
  clears of the depth and the last picture laid over the new one go to the
  sides. A menu whose backdrop is opaque tiles filling the 4:3 picture
  (`backdrop`) clears no colour: black sides. A sky is drawn the same way; with
  200 3D batches or more over it (a menu's model: under 100) it is widened
  instead. Blended quads from the picture's left edge exactly to its right one
  over a scene (`full_width`: the victory's black bands and white flash) keep
  the whole width, and tiles drawn over them are not taken for a backdrop. The log says which (`gspica: picture N: ...`).

| vsync/s, Azahar, `step=0 pace=0 prof=0` | `wide=0` | wide |
|---|---|---|
| Area 1 | 105.1 | 94.9 |
| duel arena | 123.2 | 119.6 |
| zoom | 65.5 | 62.7 |
| battle | 81.7 | 78.8 |

5 % more 3D draws. (One run each.) PC with it off: 3279 pictures as before.
Not checked: labels the game places over a 3D point (it finds the place in the
640 pixels; as 2D they are then drawn nearer the middle), attack scenes, the
console.

### The Condemned Warehouse, and every stage's corners (2026-12-28)

The user saw it lag at the flower in the top left corner. The VU thread was
busy all the time: `YGO_VU_CHAINS=1` gives half of VU1's cycles there to
CLIP_TRIANGLE_CULLFACE (loose triangles) and 17 % to chains that start with
EXECUTE_SET_CONVERT_COLOR, neither of which vu_hle.c took over. Now both go
to the GPU, and CLIP_TRIANGLESTRIP_CULLFACE (`VU_HLE_TRI`, `VU_HLE_SETC`;
vu-microcode.md). `--vu-hle check` on the PC in that stage: 1 431 151 chains
compared, 0 differ (another 36 000 reach the clip stage, which the GPU does).

| vsync/s, Azahar, `pace=0 prof=1` | before | after |
|---|---|---|
| the flower | 20-25 | 85-113 (56 the second it is reached) |
| the start | 36 | 75-81 |

With `prof=0` a second or two at 54-57 is left just after the stage opens. All 25
stages, the cursor put to the four corners of the board (Stage Details,
Verify; `pace=0 prof=0`), means over 240 vsyncs: 84 or more everywhere
(the worst second 78, both in the Warehouse), the other stages 94 or more
(83). Not measured on the console.

The duel arena is as fast as before (111 vsync/s, both builds the same day).

### A piece of another portrait in a dialogue (2026-12-28)

The hash of texture data kept by its address (gsvu.c, `gif_run_hash`) looked
at 16 bytes of every 256, always the same column. After a battle the
portraits' memory is used again, and two 4 KB pieces looked the same to the
sample (their left columns are empty): the old texture was drawn in the hair
and the body. Now the column changes from sample to sample, a run not drawn
for 16 vsyncs is hashed whole, and so is one in 16. The same route: 2 wrong
pieces before, 0 now.
