# Yu-Gi-Oh! CMC -- the GS side on other cores

VIF1 and VU1 can run on a second host thread -- core 2 of the New 3DS --
while the main thread runs the recompiled game; what they send the GS (the
GIF, the GS model and the platform's GS back end, citro3d on the 3DS) --
the **GS stage** -- runs on a third thread (by default; "The GS stage on a
thread of its own" below), or with `gsthread=0` back on the main thread
while the EE waits for the GS side. The game sees exactly what it sees in
serial mode. Code: `ps2rt/gsvu.c` (the queues and the waits),
`platform/3ds-ygo/game3ds.c` (libctru thread and LightEvents),
`platform/pc-ygo/main.c` (pthreads, for debugging). Measurements:
`perf.md`, "The second core" and "Making the GS thread cheaper".

## Switching it on

| host | serial | threaded |
|---|---|---|
| 3DS | `threads=1` in `sdmc:/ygocmc_config.txt` | `threads=2` or nothing (the default since run 37 played smoothly with it; GPU GS only; `gs=sw` stays serial); with it `gsthread=0` (GS stage on the main thread) or `gsthread=1` (default, its own thread), `gscore=1` (default) or `gscore=2` |
| PC runner | `--threads 1` or nothing | `--threads 2`, with `--gs-thread 0` or `1` (default) |

`Ps2rtConfig.gs_thread` carries the platform's thread start/join and
auto-reset event callbacks; NULL is serial, and the serial code path is the
one from before (same calls, same order). `start_gs`/`join_gs` in it and
`Ps2rtConfig.gs_stage_thread` start the GS stage's thread.

## The GS stage on a thread of its own

On the 3D screens the main thread was the limit on hardware (run 7:
Area 1 EE+runtime 61 %, GS stage 35 %; Select Area 43 % and 36 %) while
core 2 idled 37-55 %. Splitting the GS stage at the back end (the GS
model and the vertex work on core 2, only citro3d on the main thread)
would have needed a queue of GPU operations, a vertex arena shared
across frames with GPU-retire tracking, textures made without
`linearAlloc` (libctru's linear allocator has no lock) and synchronous
round trips for render-target creation and downloads. Nothing in
citro3d or libctru ties it to the thread that called `C3D_Init`, though
(its state is global, GX commands go through GSP's shared queue), so the
whole GS stage -- citro3d included -- moves instead:

* **q2's consumer is a thread** (`gs_stage_main`): it runs q2's records
  exactly as the main thread's waits did (`q2_run`), sleeps on its own
  event when q2 is empty (`gss_sleeping`, `ev_gs`; the VU thread's
  `q2_publish` wakes it), and frees room for the VU thread as before.
  A QUIT record passes through to it at the end of the run.
* **The main thread's waits** (`ee_wait_own`) run nothing: they wait for
  the VU thread (q1's tail), and a full wait also for q2 to be empty
  (the GS thread signals `ev_done` when it empties q2 while the EE
  waits). Spin 256 times, then block, as before.
* **Where**: 3DS `gscore=1` (default since 2026-12-11) on core 1, the
  system core, with `APT_SetAppCpuTimeLimit(80)`; `gscore=2` on core 2
  at a priority one below the VU thread's, so VU1 -- which the EE waits
  for at every GS interrupt check -- takes the core whenever it has work
  and the GS stage gets the rest. Either falls back to the other core.
  On a New 3DS (run 11) the two were about as fast; in Azahar `gscore=2`
  starves VU1 (it waits for room in q2 while the GS thread gets only
  core 2's leftovers) and Select Area runs at half speed (`perf.md`,
  "Azahar: the GS thread off core 2").
* **APT**: citro3d now runs on the GS thread, and the application must
  not touch the GPU while it is suspended. An APT hook (registered after
  `C3D_Init`, so it runs before citro3d's) does a full sync on suspend,
  sleep and exit: the GS thread has done everything queued and waits for
  work, and nothing new comes while the EE is in `aptMainLoop`. The
  check before `aptMainLoop` stays.
* **Platform calls** (`ps2rt_gs_call`: the present, the tap's
  `gs_pica_mark`, screenshots) run on the GS thread, in order with the
  GS work, as they ran in the main thread's waits. The PC runner's frame
  PNGs and `--dump-dir` counters read the GS model after a full sync,
  as before.
* **FPU mode**: the GS thread sets the main thread's FPSCR (3DS) / rounding
  mode (PC), so the GS front end's floats are the same bits.

Nothing the EE sees changes: the register shadow, the waits for VU1 and
the interrupt checks are those of `threads=2` before; only who runs q2
moved. PC: frames and `index.txt` of the Free Battle script to vsync 5100
byte-identical to the serial build's (`--threads 2`, GS thread on).

## The split

The **main (EE) thread** runs the game, the kernel HLE, the DMAC, timers,
IOP, SPU2, VIF0/VU0 (macro mode and VU0 microprograms share the EE's COP2
state), input and the speed report -- and, inside its waits for the GS
side, the **GS stage**: the GIF paths, the GS model (`gs/`: registers,
CSR/IMR/SIGLBLID, VRAM, the PICA200 front end `gs_hw.c`) and, on the 3DS,
every citro3d call (draws, render targets, the present). So citro3d is
used from one thread only, the one that ran `gs_pica_init`.

The **VU thread** owns VU1 (data and micro memory, the recompiled
microcode). VIF1's state (STCYCL, MASK, ROW/COL, STMOD, BASE/OFFSET/TOPS,
ITOP, MARK) and its parser stay on the main thread: it parses each VIF1
chunk as the DMA hands it over and queues only finished work -- the
vectors an UNPACK writes, MPG pieces, VU1 starts with their TOP/ITOP,
DIRECT data.

Two single-producer single-consumer rings of 16-byte aligned records (at
most 64 KB of data each) connect them. **q1** (4 MB), main -> VU thread:

| record | from | VU thread does |
|---|---|---|
| UNPACK (`R_UNP`): the first vector's address and position in the WL/CL cycle, then each vector, finished (ROW/COL, STMOD, MASK applied), and the lanes it writes | the main thread's VIF1 parser | stores the lanes into VU1 data memory (`unp_apply`; write-protected lanes and V3's w are left alone, the only part that needs VU memory) |
| UNPACK, the quick form (`R_UNPQ`): STMOD 0, WL <= CL, all its data in the DMA chunk (every UNPACK of Area 1 but ~1 %): the address, WL and CL - WL, the lanes written per row (4 bits each, in the header), then the vectors | the parser (`unp_quick`: the record reserved at its size, one loop per format with no address arithmetic, the masked rows 3 on with their table in registers; mask tables made again only when STMASK, STROW, STCOL or STMOD 2 changed them) | `unp_qapply`: one copy when every lane of every row is written and CL = WL, else per vector |
| A raw run (`R_VIFRAW`): the commands that need no answer from the EE (NOP, STCYCL, STMASK, STROW, STCOL, STMOD, ITOP, MARK, MSKPATH3, FLUSH*, and the UNPACKs the quick form takes) as they came: the VIF state at the run's start (CYCLE, MASK, TOPS, ROW, COL), then the bytes. Since then the quick form is used only where a run cannot be (in practice never in Area 1) | the parser scans the commands only (`unp_scan`: the EE's V4-32 copy kept, nothing decoded) and copies the run in one piece; MSCAL, MPG, DIRECT, OFFSET, BASE and the other UNPACKs end it | `vifraw_apply`: runs the commands again on its own VIF state, the vectors decoded straight into VU1 data memory when CL = WL and unmasked, else through `unp_qput` |
| MPG (`R_MPGMAP`: VU library offset; `R_MPGCOPY`: the code) | the parser | `vu_map_code` / copy and `vu_unmap_code` |
| VU1 start (`R_VU1`: address or "where it stopped", TOP, ITOP) | MSCAL/MSCALF/MSCNT in the parser, `ctc2 vi31` (CMSAR1) | `vu_exec` (each XGKICK copies its packet into q2) |
| GIF data (+ path) | DMA ch2, GIF FIFO, VIF1 DIRECT/DIRECTHL | passes it on to q2 |
| privileged register write | `rt_gs_write`, GsPutIMR, cdvd's display setup | passes it on |
| vsync | vblank start | passes it on |
| call (function + copied data) | the platform (`ps2rt_gs_call`) | passes it on |

**q2** (2 MB), VU thread -> GS stage, in the order the GS would have seen
it serially: XGKICK packets (PATH1), DIRECT data (PATH2), GIF data
(PATH3), privileged writes (`gs_write_priv`), vsyncs (FIELD, VSINT), calls
(the 3DS present and screenshots). An XGKICK packet's length is found on
the VU thread by walking its GIFtags as `gs_gif_kick` will (a copy of the
PATH1 tag state, reset with the GS's paths by a CSR RESET write; a tag's
data is skipped in one step, not qword by qword); the GS
stage then runs `gs_gif_kick` on the copy, which takes exactly that many
qwords.

Everything is copied when queued, so the EE may reuse its buffers at once
(the DMA chain is walked on the EE side, as before) and VU1 may overwrite
a packet it kicked. Positions are 32-bit byte counters; each producer
publishes `head`, each consumer `tail`, with sequentially consistent
atomics. The VU thread publishes q2 at the end of each q1 record (and every
8 KB within one), always before it moves q1's tail, so "q1 consumed up to
X" means everything that came of it is visible in q2. A side that finds
nothing to do sets a "waiting" flag, re-checks, then blocks on its event;
the other side signals only when it sees the flag (Dekker-style, so no
wake-up is lost).

**The main thread's waits** (`ee_wait`): until the VU thread has consumed
q1 up to a target -- room in q1, or all of it for a sync -- the main thread
runs q2's records; for a sync it also empties q2 after that. It spins 256
times before it blocks, and only when q2 is empty and q1 not consumed. The
VU thread blocks when q1 is empty or q2 is full; q2 is drained by any wait
of the main thread (even one for room in q1), so neither can stall the
other for good. The GS stage only runs in the main thread's waits: in this
game the EE waits at the CSR read in its GS interrupt handler every vblank
(below), so a frame's GS work is done one field after its DMA kick at the
latest, as before.

## What the EE keeps on its side

So that the common reads cost no wait:

* **Privileged registers** written only by the EE (PMODE, SMODE1/2,
  DISPFB1/2, DISPLAY1/2, BGCOLOR, IMR, BUSDIR): a shadow, returned the way
  `gs_read_priv` returns them (IMR masked to 0x7f00, unreadable ones 0).
  DISPFB flips are counted from it.
* **VSINT**: raised at vblank from the shadow IMR, as `gs_raise` would.
* **VIF1 MARK and the EE cycles of VU1 programs**: the parser runs on the
  main thread, so it sets `rt.vif_mark[1]` and adds 2 000 EE cycles per
  MSCAL/MSCALF/MSCNT exactly where serial mode does; DMA completion
  times and all virtual time stay the same.
* VIF1 STAT/FBRST/ERR, GIF_STAT and VPU_STAT are constants or EE-only
  state already.

## Synchronisation points

Waits for the **VU thread** (`ee_wait` until q1 is consumed: VU1 done; the
GS stage runs meanwhile on the EE thread, but its tail is left for later):

| when | why |
|---|---|
| read of GS CSR or SIGLBLID (the game's GS interrupt handler every vblank, `SetVSyncFlag`'s CSR copy) | the GS stream sets SIGNAL, FINISH and LABEL: the value comes from the VU thread's register shadow (below) |
| EE load/store to VU1 data or micro memory (0x1100_8000..0x1100_FFFF) | the VU thread owns it (VU0's memories are the EE's) |
| the end of a DMA kick (or VIF1/GIF FIFO write) that queued GIF data writing SIGNAL or FINISH, or a VU1 start, while SIGNAL or FINISH is unmasked in (shadow) IMR (below, "Which kicks wait") | in serial mode the interrupt would be raised inside the same DMA kick, before `rt_update_next_event`; after the wait the EE raises what the shadow recorded (`rt_gsvu_irq_check`, called by `dma.c` just before `rt_update_next_event`) |

Waits for the **whole GS side** ("all of q1, then q2 empty": the VU
thread's work and the GS stage's both done):

| when | why |
|---|---|
| `ps2rt_gs_sync()`: the PC runner's frame PNGs; the 3DS `on_frame` before `aptMainLoop` only when APT has something to do (HOME, close, not active: citro3d's APT hook saves GPU state) | the platform reads or touches GS-side state |
| per-field GIF counters, only with `--dump-dir` | `index.txt` |
| end of the run | q1's QUIT record, q2 emptied, then join |

**The register shadow.** CSR (SIGNAL, FINISH, VSINT, FIELD), IMR and
SIGLBLID as the GS model will have them, kept by the VU thread
(`vs_csr`, `vs_imr`, `vs_siglblid`): q1's order is the order the GS stage
sees the stream in, and the VU thread walks every GIFtag of it anyway
(PATH1 for the packet lengths, PATH2/PATH3 in `gif_data_apply`, with its
own copies `v2s`, `v3s` of the tag state), applying the A+D writes to
SIGNAL, FINISH and LABEL, the EE's CSR/IMR/SIGLBLID writes and the vsyncs
as `gs_write_reg`/`gs_write_priv`/`gs_vsync` do. When q1 is consumed up to
a point, the shadow is the GS's registers at that point; SIGNAL/FINISH
unmasked in the shadow's IMR are recorded for the EE (`pend_irq`). A full
wait compares the shadow with the GS model and reports a difference
(`rt_unimpl`, "GS register shadow"): none in any run so far.

Not sync points: DMA channel completion (virtual time, computed on the EE
side from the chain length), D_STAT/CHCR polling, VIF1 STAT/FBRST, GIF
STAT, VPU_STAT, MARK, the display registers, vsync itself, the frame
buffer (nothing reads it back: the 3DS presents in the GS stage; local ->
host transfers land in the GS model, not in EE memory).

Interrupts: SIGNAL and FINISH are taken from the register shadow (the GS
model's callback ignores everything in threaded mode; VSINT is raised by
the EE at vblank). The EE raises INTC 0 after a wait. Because work queued
with either interrupt unmasked is waited for at once, and IMR writes are
queued in order (the shadow sees the same IMR for each piece of work as
the EE's shadow did when queueing it), the interrupt is raised at the
same point as in serial mode.

## Which kicks wait

A GS interrupt can only come from a write to SIGNAL (0x60) or FINISH
(0x61), and the only way GIF data writes either is a PACKED A+D qword
with that address: REGLIST and the other PACKED descriptors reach
registers 0x00..0x0f only. Work that writes neither raises nothing, in
serial mode or on the GS side, so the EE need not wait for it at the end
of the kick; it is done later, and still in order.

* **PATH2 and PATH3** (`rt_gif`: GIF DMA and FIFO, VIF1 DIRECT/DIRECTHL):
  the EE walks the GIFtags of the data it queues with its own copy of
  each path's tag state (`p2s`, `p3s`; reset with the GS's paths by a
  CSR RESET write, which is queued in the same order), skipping a tag's
  data in one step unless the tag is PACKED with an A+D descriptor, and
  then reading the address byte of each A+D qword. Known before the wait.
* **PATH1** (XGKICK): the packets are built by VU1 on the VU thread, so
  nothing on the EE side can tell. After a kick with a VU1 start the EE
  waits until the VU thread has consumed q1 (VU1 done; the GS stage runs
  meanwhile, as in any wait): the register shadow then holds whatever its
  packets raised (`kick_len`'s walk, the same step function).

* **PATH1, foreseen** (`ee_kick_irq`, since 2026-12-11): most VU1 starts
  need no wait after all. XGKICK_GS (library 0x240: `xtop`, `xgkick`)
  kicks the packet the EE itself has just unpacked at TOP -- the game's
  frame fences (SIGNAL, LABEL) and plain drawing alike, ~135 waits a
  second in Area 1. The EE keeps which library code its MPGs put at each
  micro address (`ee_ulib`) and the V4-32 vectors it unpacked since the
  last VU1 start (`ee_sh`, valid per qword: a VU1 program may write its
  memory; forgotten at a VU1-memory sync and at an UNPACK of the general
  path), walks such a packet and, if all of it is known, raises at the
  kick's end the interrupts its SIGNAL/FINISH writes raise (IMR as the
  EE wrote it), without waiting. Any other program that has run and never
  written SIGNAL, FINISH or LABEL (`fs_skippable`: the drawing chains) is
  foreseen to raise nothing. The R_VU1 record carries the foresight (bit
  31, and 29/30: SIGNAL/FINISH expected); the VU thread keeps CSR and
  SIGLBLID as before for that run but raises nothing, and counts a run
  that raised other than foreseen (`rt.vu_sig_late`, "interrupts not as
  foreseen"; then raised at the next sync). Whether the VU thread has
  marked a program's first run yet decides only whether the EE waits.
* **CSR and SIGLBLID, foreseen**: the game reads them in its SIGNAL
  handler right after the kick, and each read waited for the VU thread
  instead. The EE keeps both as the GS will have them once everything
  queued has run (`ee_csr`, `ee_siglblid`): taken from the VU thread's
  shadow at each sync, then its own CSR/SIGLBLID writes and vsyncs and
  the foreseen packets' SIGNAL/FINISH/LABEL writes applied as `vs_*` does;
  a VU1 run not foreseen or GIF data writing SIGNAL, FINISH or LABEL
  leaves them unknown until the next sync, and a read then waits as
  before. `YGO_CSR_CHECK=1` (PC): every read waits all the same and
  compares. Free Battle, PC: the main thread's waits 40 881 -> 10 202
  (4 in the Azahar run), 0 foreseen wrongly, 0 CSR/SIGLBLID differences in
  the compare mode, frames identical.

So the wait is exact: every record that may raise SIGNAL or FINISH is
still followed by a wait for the VU thread at the end of its kick, and
only those. (Before the register shadow, a raise also waited for the GS
stage's tail.)
Free Battle, PC runner, threads=2, vsyncs 3330-4349 (NOW LOADING and
Select Area): of 23 552 checks with SIGNAL unmasked, 19 578 need no wait
(no VU1 start, no SIGNAL/FINISH in the GIF data), 894 wait for VU1 only,
3 080 for the whole GS side (before: all of them, ~23 a vsync).

## Where the game waits

**The campaign's waits.** On the PC runner the campaign script waited
211 158 times in 3 000 vsyncs (`--dump-dir` adds one per field). By caller:
198 038 were the "SIGNAL or FINISH unmasked" check, 7 120 CSR reads. The
game leaves SIGNAL unmasked (IMR bit 8 clear) during the boot screens
(56 250 waits before vsync 1300) and from the campaign's loading on (141 761
after vsync 1800), but none at the title and menu (27); actual SIGNAL and
FINISH interrupts are rare (~700 in the 3 000 vsyncs). The check ran after
every queued VIF1/GIF record, i.e. per DMA tag, ~100 a vsync: in effect
serial execution with the queue's overhead on top. Serially, though, a GS
interrupt raised while a DMA chain is walked only sets INTC's status bit
and asks for a poll, which `rt_update_next_event` at the end of the kick
then overrides; nothing in between reads either. So the check now runs
once per kick, just before `rt_update_next_event` (and after each FIFO
write), which raises the interrupt at the same point: 14 603 waits in the
campaign's 3 000 vsyncs, 9 249 for the title/menu script's 2 000 (from
66 961), frames byte-identical. In Azahar the boot to vsync 2000 waited
6 515 times instead of 29 096.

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
* Statistics (`rt.prof_vu`, `rt.prof_gs_idle`) are written by the VU
  thread and read unlocked by the main thread's speed report: a torn or
  stale value in a report line, nothing else. With the GS thread the GS
  stage's counters (`rt.prof_gs`, `gs_pica_stats`, `gs_hw_stats`, the
  present's time) are that thread's, read the same way;
  `gs_pica_stats_reset_max` from the speed report may race with it (a max
  lost).
* GS thread (3DS): untested on hardware so far. If citro3d or GSP turn
  out to mind the thread (a hang or garbage at the first draw, or around
  HOME/sleep), `gsthread=0` gives the previous split. Core 2 is shared
  with the VU thread at a lower priority: where VU1 keeps core 2 busy
  (Select Area: VU+VIF 62 %), the GS stage gets only the rest, and q2
  fills until the VU thread waits for it; `gscore=1` (the system core) is
  the alternative there.
* `YGO_VU_REC` and `YGO_VU_PROF` (PC profiling) read `rt.vsync_count` or
  share counters across threads: use them in serial mode.
* `rt_trace` output from both threads interleaves.
* `rt_fatal` on the VU thread exits from that thread.
* The PC threaded mode is for finding races; its frames are checked equal
  to serial ones (`perf.md`), its timing is not meaningful (the PC's
  software GS dominates).
