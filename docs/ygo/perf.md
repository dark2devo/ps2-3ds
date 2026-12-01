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

## What is left, and the next steps

With the GS on the GPU, the title and menu are **VU1, 73 %**: the
recompiled Alchemy microcode with every FMAC lane in double precision and
exact flags (`vu-microcode.md`). EE code and the runtime are 13 %, the GS
front end and citro3d 12 %. So the next step is the **VU float32 fast
path / flag liveness**: at the title it alone bounds the speed-up (6.7 ->
~20 vsync/s if VU1 got 4x cheaper). Then moving the VU1/GIF side to the
second core (it overlaps with the EE once the VU is cheap enough not to be
the critical path), and after both, recompiler register caching for the
EE (13 % now; 70 % on the 2D memory-card screen, where the game spins in
its own loops and the VU barely runs). The SPU2 mixer stays off the list.
