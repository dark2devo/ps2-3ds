# Yu-Gi-Oh! CMC -- the GS side on a second core

VIF1, VU1, the GIF, the GS model and the platform's GS back end (citro3d
on the 3DS) can run on a second host thread -- core 2 of the New 3DS --
while the EE thread runs the recompiled game. The game sees exactly what
it sees in serial mode. Code: `ps2rt/gsvu.c` (the queue and the waits),
`platform/3ds-ygo/game3ds.c` (libctru thread and LightEvents),
`platform/pc-ygo/main.c` (pthreads, for debugging). Measurements:
`perf.md`, "The second core".

## Switching it on

| host | serial (default) | threaded |
|---|---|---|
| 3DS | `threads=1` or nothing in `sdmc:/ygocmc_config.txt` | `threads=2` (GPU GS only; `gs=sw` stays serial) |
| PC runner | `--threads 1` or nothing | `--threads 2` |

`Ps2rtConfig.gs_thread` carries the platform's thread start/join and
auto-reset event callbacks; NULL is serial, and the serial code path is the
one from before (same calls, same order).

## The split

The **EE thread** runs the game, the kernel HLE, the DMAC, timers, IOP,
SPU2, VIF0/VU0 (macro mode and VU0 microprograms share the EE's COP2
state), input and the speed report.

The **GS thread** owns VIF1's state, VU1 (data and micro memory, the
recompiled microcode), the GIF paths, the GS model (`gs/`: registers,
CSR/IMR/SIGLBLID, VRAM, the PICA200 front end `gs_hw.c`) and, on the 3DS,
every citro3d call after `gs_pica_init` (draws, render targets, the
present). `gs_pica_init`/`gs_pica_exit` stay on the main thread, before
the GS thread starts and after it is joined.

The EE thread hands work over through one single-producer single-consumer
ring (4 MB of 16-byte aligned records, at most 64 KB of data each):

| record | from | GS side does |
|---|---|---|
| VIF1 data (+ EE address, for MPG of the VU library) | DMA ch1 (also each TTE tag), VIF1 FIFO | the VIF parser: UNPACK, MPG, MSCAL/MSCNT (VU1 runs, XGKICK to PATH1), DIRECT to PATH2 |
| GIF data (+ path) | DMA ch2, GIF FIFO | PATH3 |
| privileged register write | `rt_gs_write`, GsPutIMR, cdvd's display setup | `gs_write_priv` |
| vsync | vblank start | FIELD, VSINT in CSR (and the gsdump vsync record) |
| VU1 start | `ctc2 vi31` (CMSAR1) | `vu_exec` |
| call (function + copied data) | the platform (`ps2rt_gs_call`) | the 3DS present and screenshots |

Everything is copied when queued, so the EE may reuse its buffers at once
(the DMA chain is walked on the EE side, as before). Positions are 32-bit
byte counters; the EE publishes `head`, the GS thread `tail`, both with
sequentially consistent atomics. A side that finds nothing to do sets a
"waiting" flag, re-checks, then blocks on its event; the other side
signals only when it sees the flag (Dekker-style, so no wake-up is lost).
The EE spins 256 times before it blocks.

## What the EE keeps on its side

So that the common reads cost no wait:

* **Privileged registers** written only by the EE (PMODE, SMODE1/2,
  DISPFB1/2, DISPLAY1/2, BGCOLOR, IMR, BUSDIR): a shadow, returned the way
  `gs_read_priv` returns them (IMR masked to 0x7f00, unreadable ones 0).
  DISPFB flips are counted from it.
* **VSINT**: raised at vblank from the shadow IMR, as `gs_raise` would.
* **VIF1 MARK and the EE cycles of VU1 programs**: a length-only scan of
  every VIF1 chunk (STCYCL and the command lengths, the same
  `unpack_words` as the parser) sets `rt.vif_mark[1]` and adds 2 000 EE
  cycles per MSCAL/MSCALF/MSCNT when the data is queued -- exactly where
  serial mode adds them, so DMA completion times and all virtual time stay
  the same. The GS side's parser skips both.
* VIF1 STAT/FBRST/ERR, GIF_STAT and VPU_STAT are constants or EE-only
  state already.

## Synchronisation points (the EE waits for the GS side to finish all queued work)

| when | why |
|---|---|
| read of GS CSR or SIGLBLID (the game's GS interrupt handler every vblank, `SetVSyncFlag`'s CSR copy) | the GS stream sets SIGNAL, FINISH and LABEL |
| EE load/store to VU1 data or micro memory (0x1100_8000..0x1100_FFFF) | the GS side owns it (VU0's memories are the EE's) |
| VIF1/GIF data or a VU1 start queued while SIGNAL or FINISH is unmasked in (shadow) IMR | in serial mode the interrupt would be raised inside the same DMA kick, before `rt_update_next_event`; after the wait the EE raises what the GS side recorded |
| `ps2rt_gs_sync()`: the PC runner's frame PNGs, the 3DS `on_frame` before `aptMainLoop` (citro3d's APT hook saves GPU state on HOME/sleep) | the platform reads or touches GS-side state |
| per-field GIF counters, only with `--dump-dir` | `index.txt` |
| end of the run | the queue's QUIT record, then join |

Not sync points: DMA channel completion (virtual time, computed on the EE
side from the chain length), D_STAT/CHCR polling, VIF1 STAT/FBRST, GIF
STAT, VPU_STAT, MARK, the display registers, vsync itself, the frame
buffer (nothing reads it back: the 3DS presents on the GS thread; local ->
host transfers land in the GS model, not in EE memory).

Interrupts: SIGNAL and FINISH reach the GS model's callback on the GS
thread, which only records them (VSINT is ignored there). The EE raises
INTC 0 after a wait. Because work queued with either interrupt unmasked is
waited for at once, and IMR writes are queued in order (the GS side sees
the same IMR for each piece of work as the EE's shadow did when queueing
it), the interrupt is raised at the same point as in serial mode.

## Where the game waits

Measured on the PC runner at the title and menu (vsyncs 1300..2000): one
DMA ch1 kick per game frame (two fields), from the GS interrupt handler at
the vblank (IMR all masked then), carrying the whole frame's VIF1 chain;
SIGNAL/FINISH interrupts (all from PATH1, i.e. VU1 XGKICK packets) occur
only during the boot screens (up to vsync 1271), none at the title or menu;
no EE access to VU1 memory; IMR read ~once a frame (shadowed).

The one wait that matters is the CSR read in the GS interrupt handler at
the *next* vblank: the frame's VU1 and GS work must be done one field
after its kick. So the EE work done in the field after the kick (the game
logic of the next frame, ~47 % of the EE time on the PC) overlaps the GS
side; the work in the other field does not. With E1, E2 the EE time in
the two fields and W the GS side's time per frame, a frame costs
max(E1, W) + E2 instead of E1 + E2 + W.

## Risks and races (known)

* `rt_unimpl`'s table of messages already printed is not locked; the GS
  side calls it only for unknown VIF codes, MPG outside the VU library and
  VU programs that stop early (none in the runs so far). Worst case: a
  message twice or lost.
* Statistics (`rt.prof_vu/gs`, gs_hw/gs_pica counters, presents) are
  written by the GS thread and read unlocked by the EE thread's speed
  report: a torn or stale value in a report line, nothing else.
* `YGO_VU_REC` and `YGO_VU_PROF` (PC profiling) read `rt.vsync_count` or
  share counters across threads: use them in serial mode.
* `rt_trace` output from both threads interleaves.
* `rt_fatal` on the GS thread exits from that thread.
* The PC threaded mode is for finding races; its frames are checked equal
  to serial ones (`perf.md`), its timing is not meaningful (the PC's
  software GS dominates).
