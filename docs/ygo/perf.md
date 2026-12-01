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

## What is left, and the next steps

The GS is still ~94 % on the 3DS and ~94 % on the PC at the title: a
software GS cannot run this game at full speed on an ARM11 (the PC itself
needs 37 ms of GS per field). The next step is the PICA200 back end
(`3ds.md`, "Performance plan"; mapping in `gs.md`); after it, VU1 (now
1.9 ms of a title field on the PC) and then EE code (0.6 ms) are the costs,
which is where the VU float32 fast path / flag liveness and the
recompiler's register caching come in. The SPU2 mixer (0.04 ms per field
on the PC, 0.1-0.2 % on the 3DS) does not need the second core.
