# Porting to the New 3DS: what we learnt

From the Yu-Gi-Oh! CMC port (PS2, static recompilation). [HW] measured on the
console, [AZ] in Azahar only. Details: `docs/ygo/perf.md`, `3ds.md`, `gs.md`,
`threads.md`.

## The machine
- The caches are the limit, not the instructions [HW]: 0.22 instructions a
  cycle; 25 % of cycles without one, 37 % waiting for data.
- A load: 5 ns from L1 (16 KB), 33 from L2 (2 MB), 220 from memory [HW].
- 60 vsync/s = 13.4 M cycles a vsync at 804 MHz.
- CIA exheader: `SystemModeExt: 178MB`, `CpuSpeed: 804MHz`, `EnableL2Cache`,
  `CanAccessCore2`, service `ptm:sysm` (without it the clock call fails
  silently).

## Look out for
- **Azahar counts instructions: no caches, no GPU time.** 49 vsync/s there was
  30 on the console. Use it to compare builds (runs vary by ~1), not to
  predict speed.
- **Luma can move core 1 threads to core 2** ("Redirect app. syscore
  threads"). Check `svcGetProcessorID()`, not the core you asked for.
- Core 1 needs a CPU time limit. APT refuses more than 80 %; `pm:app` gives up
  to the rsf's `MaxCpu` [HW]. **More is not faster**: the GPU service (GSP)
  runs on core 1 too. 89 % with `MaxCpu` bit 7 (2 ms periods) was ~15 % slower
  than 80 % without it [HW].
- **SD card**: can stall ~10 s; growing a file took 12 s. Write logs from a
  thread of their own into a file reserved at boot. Disc reads wait behind
  log writes.
- **Profiling costs**: `svcGetSystemTick` is a system call; thousands a frame
  distort the result. Bench with profiling off.
- **Pace the game** to 59.94 Hz, or menus run at 500 % and the sound stutters.
- **Sound made per game frame runs dry whenever the game is slow**, at 94 %
  too. Stretch it at the same pitch (snd_stretch.h): repeat 10-30 ms where it
  matches, cross-faded.
- **malloc fails late in a session**: every texture path needs a "free the
  oldest and try again", or text turns into grey boxes [HW].
- **Limit how far it runs ahead** of the drawing (4 vsyncs here): deep queues
  mean late buttons, and data overwritten before it is drawn.
- FPSCR is per thread: set RunFast (and the rounding) in each.
- Flush only the vertices written, not all of linear memory.
- Old pointers into game memory: what is queued for another thread must be
  copied or never written again.

## What made it fast (roughly by gain)
1. **GPU for the drawing** instead of a software rasteriser: 12-27x [AZ].
2. **Three threads**: game core 0, geometry core 2, GPU front end core 1.
   Lock-free rings; spin 256 times, then sleep; publish in batches (16 KB), as
   each wake-up is a kernel call.
3. **Do not do it at all**: a camera view fully covered by others was drawn
   (zoom 26 -> 38 vsync/s [AZ]). Count what is drawn before tuning it.
   If the game moves by measured time, let a frame take one vsync more when
   behind: full speed, fewer pictures (battle 46 -> 59 vsync/s [AZ]). Not on
   loading screens, which load per frame.
4. **Do it once**: 95 % of the vertex data was the same each frame. Keep the
   parsed copy, queue a pointer, check samples.
   Give caches of the original machine more room than it had: with 8 MB of
   "GS memory", not 4, textures stay instead of being sent again each frame
   (battle +7 %, other 3D scenes +12 to 26 % [AZ]).
5. **Replace hot chains in C**: whole vertex programs, the scene walk, parsers.
   Loops, call chains and repeated work gain; straight-line recompiled code
   gains nothing.
6. **Drop exactness nobody reads**: leftover registers, upper halves, flags.
   Matrix product ~400 -> 45 instructions.
7. **VFP short vectors** (FPSCR LEN=4) for matrices and box corners; LDM/STM
   for copies.
8. **Textures**: mipmaps for 3D draws only (with draws sent in pieces: GPU
   43-65 -> 11 ms a frame [HW]; 2D goes blurry with them); render at 320x240;
   never read a render target back (140 ms), copy it on the GPU.
   Keep linear memory free for the mipmaps: a bigger texture cache that
   eats it loses them silently (run 31: GPU 16 -> 41 ms a frame, grainy).
9. **Send draws in pieces** (every 12 draws): the GPU works while the CPU
   builds the rest.
10. citro3d: set only state that changed; its per-draw cost shows at 3 000
    draws a second.

Little or no gain [HW]: ordering functions in memory, smaller queues (3 % at
the peak).

## How to work
- Find the limiting thread first (idle % of each); tuning another gains
  nothing.
- Profile by function *with callers*; then count calls and bytes. Guesses were
  often wrong.
- Keep a PC build with the same code: fixed input, compare every picture and
  the end cycle with a reference. Each speed-up must give 0 different, or the
  reason must be known.
- Build check modes that run old and new side by side; test ARM assembler
  under `qemu-arm` against plain C with random data.
- Give every optimisation a config switch: one log answers "is it this?".
- Log one line a second (speed, busy/idle per thread, GPU ms); it is the only
  view into the console.
