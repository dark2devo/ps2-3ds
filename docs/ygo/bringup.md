# Yu-Gi-Oh! CMC -- bring-up log of the PC runner

The recompiled `SLUS_209.40` (ps2recomp) on the EE HLE runtime (`ps2rt/`)
with the PC platform layer (`platform/pc-ygo/`):

    make -C platform/pc-ygo -j16
    timeout 600 build-ygo/pc/ygo_pc --disc "PS2 Files/YGO-CMC" \
        [--frames N] [--vsyncs N] [--input SCRIPT] [--dump-dir DIR] \
        [--trace syscalls,rpc,dma,gs,irq,thread,hw,file,call|all] \
        [--probe HEXADDR,...|all]

`--frames N` stops after N calls of the game's frame step `0x002b6c80`,
`--vsyncs N` after N vblanks (59.94 Hz virtual time). `--dump-dir` gets
`gs.gsdump` (everything the GS received, gs/gs_dump.h format, replayable
with `gs/tools/gsdump_render`), `index.txt` (per vsync: frame steps, flips,
GIF qwords per path) and `frame_NNNNN.png` whenever the displayed picture
changes. `--probe` logs entries of chosen guest functions (ra, a0..a2,
thread) through the recompiler's `EE_FUNC_ENTRY` hook. A deadlock, an
unresolved indirect call (`ee_unresolved_call`, then add the address to
`ps2rt/entries.txt`) or a fatal error prints every thread with a heuristic
stack backtrace (return addresses found on its stack).

Runs are deterministic: virtual time only (loop back edges 32 cycles,
syscalls 200, idle jumps to the next event), no host clock. Two runs give
byte-identical logs and GS dumps (checked with `--trace
syscalls,rpc,dma,irq,thread`, 300 vsyncs, 232 718 log lines).

## Runtime design in one paragraph

Every EE thread is a host coroutine (ucontext on the PC; the 3DS needs an
ARM context switch behind `ps2rt/rt_platform.h`) with its own `EECtx`, so
the generated C's call stack is the guest's. Switches happen in blocking
syscalls and at poll points (loop back edges when an event is due,
syscalls, EI). Interrupt handlers, alarms and SIF RPC end functions run as
nested calls on the current host stack with a separate interrupt `EECtx`
(sp in kernel RAM at `0x00078000`). DMA runs synchronously at the CHCR
write and completes (STR clear, D_STAT, DMAC interrupt) after a short
virtual delay. VIF1/VIF0 feed the recompiled VU microcode
(ps2recomp/vu, `vu_exec` at MSCAL/MSCNT and CMSAR1); XGKICK, VIF DIRECT and
the GIF channel feed the GS model (gs/), whose FINISH/SIGNAL/VSINT
callback raises INTC 0. SIF RPC is answered by native servers at the
library level (`ps2recomp --hle`: `ps2rt/hle_funcs.txt`).

The host rounding mode is set to round-toward-zero for the whole run
(`fesetround(FE_TOWARDZERO)` in the PC main): cheap, and it gives the EE
FPU's chopping to every float op of the generated code (the VU model does
its own exact rounding and is unaffected).

## Milestones

| date | milestone |
|---|---|
| 2026-12-01 | crt0, `_InitSys`, static constructors, main: IOP boot, CD file table (32 slots), ALCHEMY.INI, IRX loads, Alchemy display/DMA/GS init, threads 2-4 |
| 2026-12-01 | **first frame step** `0x002b6c80` at vsync 68; GS interrupt handler `0x0024d270` flipping DISPFB1/2 |
| 2026-12-01 | **main loop running**: 118 frame steps in 300 vsyncs (the game waits 2 fields a frame), 236 flips, 3 165 VU1 programs (none failed), 91 PATH1 qwords a frame through XGKICK into the GS model; the displayed picture is black so far |
| 2026-12-01 | **first rendered image** at vsync 238: the memory-card check screen ("MEMORY CARD slots 1 and 2 / Checking memory card...", hieroglyph background), then "Unable to find a memory card" from vsync ~450 (MCSERV answers zeros = no card); D_MOJI/D_MESS/D_SYS read through sceCdRead; 64 407 VU programs in 1 800 vsyncs, none failed; 1.9 s wall for 30 s of game time |
| 2026-12-01 | **title screen** (with `--input`: CROSS at vsync 500, UP at 600, CROSS at 650 = "Start the game anyway? Yes" without a memory card): Konami logo from vsync ~990, the opening movie skipped at vsync 1246, "Yu-Gi-Oh! Capsule Monster Coliseum / Push the START button" fading in from vsync 1295; 1 465 frame steps and 208 507 VU programs in 3 000 vsyncs, none failed |

## Blockers

| date | symptom | cause | fix |
|---|---|---|---|
| 2026-12-01 | generated C does not compile: `redefinition of 'jr'` | `FuncEmitter.emit(f, name)` -- the new name parameter was shadowed by the loop's `name` (the mnemonic) | renamed to `cname` |
| 2026-12-01 | endless `syscall 131` from `0x0028bb74` | `_InitSys` (`0x0028bb18`) installs FindAddress (131) through SetSyscall and searches kernel memory for the syscall table until two searches agree | `0x0028bb18` replaced (hle): stores a plausible table address in `0x003febf8` |
| 2026-12-01 | unresolved call to `0x0045a300` from `0x00100ae4` | the static constructors are code placed among the data (`0x0045a300..0x0045bbd0`, table `0x0045bbd0..0x0045bc20`, run by crt0's `0x00134c70`) | ps2recomp `--extra-text LO:HI` (`ps2rt/recomp.args`), the 20 table entries in `ps2rt/entries.txt` |
| 2026-12-01 | `sceSifLoadModule` retried forever (`0x002b1f70`) | loadfile's init reply is compared with libkernl's version string (`0x0028a208`, `"2710"`) | LOADFILE fno 0xff answers `"2710"` |
| 2026-12-01 | Alchemy binds server `0x00012114` | `IGFILEIO.IRX` (not on the disc) "loaded" | modules not on the disc fail with -203 (KE_NOFILE); Alchemy retries 10 times and goes on |
| 2026-12-01 | unresolved call to `0x00000000` from `0x002aae70` in frame step 1 | the controller list held no pad object: padman's replies were zeros, so libpad's version check (`0x0028e1c8`: version >> 8 must be 4) failed | PADMAN server (`ps2rt/pad.c`): version 0x0400, open, port/slot max, the pad areas refreshed each vblank (DualShock, STABLE, buttons from `--input`) |
| 2026-12-01 | after frame step 1 the main thread waits on the vsync semaphore forever (`0x0025b2e0`) | Alchemy flips only after the frame's GS FINISH: the FINISH is in the GIF packets VU1 XGKICKs, and VU1 was a stub | VIF1 parser (UNPACK with cycle/mask/mode, MPG -> `vu_map_code` of the library, MSCAL/MSCNT -> `vu_exec`, DIRECT), XGKICK -> `gs_gif_kick`, the GS model owns CSR/IMR and raises INTC 0 |

| 2026-12-01 | sceCdDiskReady polled every frame, nothing loads | server `0x8000059c` fno 0 is sceCdDiskReady (`0x0028d5a8` returns reply word 0) and was answered 0 | 2 (ready), like `0x8000059a` |
| 2026-12-01 | the first D_MOJI read repeated forever | S-command fno 4 (sceCdGetError) answered 1 | 0 (no error); fno 0x22 (Mmode) stays 1 |
| 2026-12-01 | sound init: WinkySoundDriver/libsdr answered zeros | | `ps2rt/sound.c`: status words per docs/ygo/sound.md section 7 (silent) |
| 2026-12-01 | libmc init answered zeros | sceMcInit checks MCSERV >= 0x20a and MCMAN >= 0x20e in reply words 1, 2 | 0x20e for both |
| 2026-12-01 | unresolved call to 0 from `0x0033c078` in Alchemy's loader thread | `igThread` stores the **return of StartThread** as the thread's id (`0x0018b7f4`) and finds the current thread by GetThreadId later; StartThread returned 0 | StartThread (and Delete/Terminate/Suspend/Resume) return the thread id |
| 2026-12-01 | buttons from `--input` ignored | scePadInfoMode (`0x0028ebe8`) answers only when the pad area's currentTask (byte 114) is 1 and modeConfig (byte 100) differs from it, so Alchemy's pad state machine never left mode setup | both set in the refreshed pad areas |
| 2026-12-01 | the opening movie never ends (`0x003bbc94` polls the CD stream) | PSS playback needs CDVDSTM streaming (N-command 9) and the IPU | the player loop `0x003bb040` replaced (hle): the movie counts as played; init (`0x003baec0`) and cleanup (`0x003bad20`) still run |

## Next blockers

* The title's "Push the START button" sits on a black box: a GS
  blending/alpha detail to check against the gs.gsdump of that frame
  (gs/tools/gsdump_render).
* Movies: libmpeg/IPU + CDVDSTM streaming (or a native PSS decoder) to
  play them instead of skipping.
* Sound: `ps2rt/sound.c` answers the status words silently; the mixer of
  docs/ygo/sound.md section 7 replaces it.
* Memory card: MCSERV `0x80000400` answers zeros after init (GetInfo
  fno 1 included), so the game reports no card; past that screen needs
  pad input (`--input`) or a memory-card model.
* CDVD: N-command fno 0xe (status poll in sceCdRead's wrapper) answers 0.
