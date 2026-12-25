# Yu-Gi-Oh! CMC -- bring-up log of the PC runner

The recompiled `SLUS_209.40` (ps2recomp) on the EE HLE runtime (`ps2rt/`)
with the PC platform layer (`platform/pc-ygo/`):

    make -C platform/pc-ygo -j16
    timeout 600 build-ygo/pc/ygo_pc --disc "PS2 Files/YGO-CMC" \
        [--frames N] [--vsyncs N] [--input SCRIPT] [--dump-dir DIR] \
        [--trace syscalls,rpc,dma,gs,irq,thread,hw,file,call|all] \
        [--probe HEXADDR,...|all[@VSYNC]] [--savedir DIR] [--memcard DIR|none]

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
| 2026-12-01 | **memory card**: an empty formatted card in slot 1 (`<savedir>/mc0`): "System save data could not be found. Create new system save data?" at vsync ~440, CROSS (`500 4000 / 510 0`) creates `BASLUS-20940/` with icon.sys, yugi1/2/3.ico, file0 and the system data; the next boot reads the system data, and title START -> UP -> CROSS (Load, `1500 0008 / 1510 0 / 1600 0010 / 1610 0 / 1650 4000 / 1660 0`) -> CROSS on slot 1 (`2100 4000 / 2110 0`) shows "Load Data, MEMORY CARD slot 1, 01..03 NO DATA, 1/9". The old "no card, start anyway" script needs `--memcard none` now |
| 2026-12-01 | **sound**: native WinkySoundDriver + libsd remote on a software SPU2 (`ps2rt/sound.c`, `ps2rt/spu2.c`, `--wav FILE`; docs/ygo/sound.md section 8). With `500 4000 / 510 0 / 1600 0008 / 1610 0` and DOWN/UP at 1900/2000/2100/2200: D_AUDIO 24 starts at 21.0 s (vsync ~1259) and matches `ygo_audio.py`'s decode to 41-42 dB residual at gain 0.4958 (= the EE's VOLL 0x1fbf); the boot/decide SE (D_SE 0 prog 1) at vsync 503 and 1600, the cursor SE (prog 0, ~200 ms) at 1900/2000/2100/2200; two runs give byte-identical WAVs |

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
| 2026-12-01 | the second BGM start would get IOP address 0 | the IOP heap was a bump allocator that ignored sceSifFreeIopHeap; the streamer frees and re-allocates its four 64 KB blocks per track (first start already ended at 0x1f2a00) | `rt_iop_alloc`/`rt_iop_free`: first fit over a sorted block list, fno 2 frees |
| 2026-12-01 | stream volume half the EE's VOLL | the stream voices had ADSR1 0x000f: SPU2 decay rate 0 drops the level to 0x4000 in its first step, then sustain (SL 15) holds it | ADSR1 = ADSR2 = 0 as SNDCTLTX sets them (0x1780): decay to 0x800, then sustain "increase, rate 0" back to full |
| 2026-12-01 | libmc init answered zeros | sceMcInit checks MCSERV >= 0x20a and MCMAN >= 0x20e in reply words 1, 2 | 0x20e for both |
| 2026-12-01 | unresolved call to 0 from `0x0033c078` in Alchemy's loader thread | `igThread` stores the **return of StartThread** as the thread's id (`0x0018b7f4`) and finds the current thread by GetThreadId later; StartThread returned 0 | StartThread (and Delete/Terminate/Suspend/Resume) return the thread id |
| 2026-12-01 | buttons from `--input` ignored | scePadInfoMode (`0x0028ebe8`) answers only when the pad area's currentTask (byte 114) is 1 and modeConfig (byte 100) differs from it, so Alchemy's pad state machine never left mode setup | both set in the refreshed pad areas |
| 2026-12-01 | MCSERV answered zeros after init ("UNIMPL MCSERV fno 1", "fno 14"): "Unable to find a memory card" | no card model | `ps2rt/memcard.c` (section "Memory card"): the full xmcserv command set on a host directory |
| 2026-12-01 | GetInfo's type/free/format would be read before they arrive | the end function (`0x00290358`) that copies them out of the end-parameter block ran a little after the call, but sceSifCheckStatRpc already said "not busy", so sceMcSync (`0x00290278`) completed first | sceSifCheckStatRpc reports a client busy while its end function is pending (as libkernl clears pkt_addr only after it) |
| 2026-12-01 | the opening movie never ends (`0x003bbc94` polls the CD stream) | PSS playback needs CDVDSTM streaming (N-command 9) and the IPU | the player loop `0x003bb040` replaced (hle): the movie counts as played; init (`0x003baec0`) and cleanup (`0x003bad20`) still run |
| 2026-12-01 | the title's "Push the START button" on a black box, the whole picture slightly soft | not the GS model: the movie player's init (`0x003baec0`) writes PMODE = 1 (circuit 1 alone, MMOD=0: blended by each pixel's alpha over black) and the player itself restores PMODE 0x8063 / DISPLAY1/2 at its end (`0x003bb78c`); with the player skipped the movie's PMODE stayed, so the text glow quad's alpha (0x30, ALPHA Cs*As+Cd writes As) darkened its rectangle. Found with the gs.gsdump: the frame-buffer pixel was right, the display merge was not | the movie skip (`hle_003bb040`) does the player's tail: PMODE 0x8063, DISPLAY1/2 `0x001be9ff0183327c` |

## Memory card

**Importing a real save.** `tools/ygo_psv.py SAVE.PSV <savedir>/mc0` unpacks a PS3-format PS2 save into the host card (files plus `.mcmeta` attributes and dates). With the user's `PS2 Files/BASLUS-20940.PSV` (file 01 "Tico", 10:21:18) and `platform/pc-ygo/scripts/freebattle_psv.txt`, Free Battle selects slot 1, lists the save, loads it (NOW LOADING) and reaches the "Select Area" island map at vsync ~4200; CROSS on Entrance Hall gives its menu (Manage Monsters / Config / Return to Title Screen) and Manage Monsters the Build Unit card grid, all drawn correctly. UP on the map gives Area 1; CROSS three times goes through the opponent screens to the duel loading screen (vsync ~5315) and the 3D duel arena (vsync ~6300, the intro camera over the stone field), the first duel reached. The 6300-vsync run takes 5 min 12 s on the PC. The "Checking memory card" stall seen with a freshly created card does not happen with this save.

The game (`0x003d3290..0x003d4b00`) uses libmc 2.7.1 (`PsIIlibmc   2710`)
on MCSERV/MCMAN from the disc; `ps2rt/memcard.c` answers server
`0x80000400` at the library level and keeps the card in a host directory.

**Runner.** `--memcard DIR` is the card in slot 1, default
`<savedir>/mc0` with `--savedir DIR` (default `save` in the current
directory), created on start as an empty formatted card; `--memcard none`
leaves slot 1 empty (the old "no memory card" screen). Slot 2 is never
present. File I/O goes through `ps2rt/rt_fs.h` (stdio/dirent/stat in
`rt_fs.c`, which devkitARM newlib also has, with `sdmc:/` paths).

**The library side** (all from the disassembly, `tools/ygo_elf_scan.py
--dis 0x0028f858 --count 1400`). Every call but init, GetSlotMax and
`0x35` is `sceSifCallRpc(0x00484d40, fno, mode 1 (no wait), send, ssize,
0x00486300, 4, end, endparam)` with semaphore `0x0040181c` held; on success
the wrapper stores its command number in `0x00401818` and returns 0.
`sceMcSync(mode, *cmd, *result)` (`0x00290278`) returns -1 if no command
is pending, polls `sceSifCheckStatRpc(0x00484d40)` (mode 0 sleeps 60
hsyncs between polls through SetAlarm), and when it is idle stores the
command number and **reply word 0** (`0x00486300`) as the result, clears
the command and signals the semaphore. So the result is word 0 of a 4-byte
reply, and data travels in EE memory (the IOP's SIF DMA): the HLE writes it
straight into the EE before the end function runs, and the client counts
as busy until the end function has run.

Two request layouts:

    desc (48 bytes at 0x00484dc0): fd 0, port 4, slot 8, size 12, offset 16,
         origin 20, buffer 24, endparam 28, data[16] 32
    name (1044 bytes at 0x00484df0): port 0, slot 4, flags 8, maxent 12,
         table 16, name[1024] 20

| fno | wrapper | call | request -> result / data |
|---|---|---|---|
| 0xfe | `0x0028f858` | sceMcInit | sync, reply 12 bytes: result, MCSERV version (>= 0x20a), MCMAN version (>= 0x20e) |
| 0x01 | `0x002903b0` | sceMcGetInfo(port, slot, *type, *free, *format) | desc port/slot; flags 20/16/12 say which pointers are wanted (kept at `0x00484d68..70`); endparam `0x00485240` (192 bytes): word 0 type (2 = PS2), word 1 free clusters, word 36 (byte 144) formatted; end function `0x00290358` copies them. Result 0 same card, -1 new formatted card, -2 new unformatted card, <= -10 no card |
| 0x02 | `0x0028fc28` | sceMcOpen(port, slot, name, flags) | name; result fd. Flags 1 RDONLY, 2 WRONLY, 3 RDWR, 0x200 CREAT; **sceMcMkdir** (`0x0028fd50`) is Open with 0x40 (command 11) |
| 0x03 | `0x0028fd88` | sceMcClose(fd) | desc fd |
| 0x04 | `0x0028fe40` | sceMcSeek(fd, offset, origin) | desc fd, offset 16, origin 20; result the new position |
| 0x05 | `0x0028ffa8` | sceMcRead(fd, buf, size) | desc fd, buffer 24, size 12, endparam `0x00485240`; result bytes read. The IOP DMAs the 64-byte-aligned middle and returns the unaligned head/tail in the end-parameter block (sizes words 0/1, EE addresses 2/3, data at 16 and 80), copied by end function `0x0028ff18`; the HLE writes the whole buffer and sizes 0 |
| 0x06 | `0x002900c0` | sceMcWrite(fd, buf, size) | desc fd; size <= 16: all bytes in data[], count in origin; else data[] holds the unaligned head (origin bytes, 16 if aligned) and buffer 24/size 12 the rest; result bytes written |
| 0x0a | `0x00290a98` | sceMcFlush(fd) | desc fd |
| 0x0c | `0x00290770` | sceMcChdir(port, slot, newDir, curDir) | name; table = `0x00485300` gets the current directory, end function `0x002906e8` copies it to curDir |
| 0x0d | `0x002905a0` | sceMcGetDir(port, slot, name, flags, maxent, table) | name (pattern with `*`/`?` in the last component); flags 0 starts, non-zero continues; 64-byte sceMcTblGetDir entries to table; result the count |
| 0x0e | `0x00290b50` | sceMcSetFileInfo(port, slot, name, info, flags) | name, flags & 7 (1 create, 2 modify, 4 attr), the 64-byte info copied to `0x00484d80` (table) |
| 0x0e | `0x00290d18` | sceMcRename(port, slot, old, new) | same call with flags 0x10, the new name at info+32 (command 19) |
| 0x0f | `0x00290980` | sceMcDelete(port, slot, name) | name, flags 0; -6 for a non-empty directory |
| 0x10 / 0x11 | `0x002908b0` / `0x00290e70` | sceMcFormat / sceMcUnformat(port, slot) | desc port/slot |
| 0x12 | `0x00290f40` | sceMcGetEntSpace(port, slot, path) | name |
| 0x14 | `0x0028faa8` | sceMcChangeThreadPriority(prio) | desc word 5; called once after init |
| 0x15 | `0x0028fb60` | sceMcGetSlotMax(port) **(guess)** | sync, desc port; answered 1 |
| 0x35 | `0x00290530` | ? (no arguments, sync) | never called |

The game calls Init, ChangeThreadPriority, GetInfo, Open, Mkdir, Read,
Write, Close, Delete, Format, Unformat and Sync (`ygo_elf_scan.py
--callers`); Seek, Flush, ChDir, GetDir, SetFileInfo, Rename and
GetEntSpace are implemented from the wrappers alone.

**Storage.** Card path `/A/B` is `<card dir>/A/B` on the host, names
exactly as the game wrote them (up to 31 characters), `.`/`..` resolved,
relative names against the port's ChDir directory. GetDir lists `.` and
`..` first, then the entries sorted by name (deterministic on any host);
attributes 0x8427 (directory) / 0x8497 (file), dates from the host
mtime in JST (the PS2 clock's zone), a directory's size is its entry
count. What sceMcSetFileInfo sets goes to a sidecar `<dir>/.mcmeta`
(one line per entry: name, attr hex, create and modify sceMcStDateTime as
16 hex digits, `-` for "not set"); `<card>/.mcunformatted` marks an
unformatted card. Host names starting with `.mc` are not shown on the card.

**Space.** An 8 MB card has 8192 clusters of 1 KB (16 384 pages of 512
bytes); 41 hold the superblock, the indirect FAT and the FAT, and the two
backup erase blocks (2 x 8 clusters) are reserved, which leaves 8135
allocatable clusters (the superblock's `alloc_end`, 8 330 240 bytes). Used
clusters are counted like MCMAN does: a file takes ceil(size / 1024), a
directory ceil((entries + 2) / 2) for its 512-byte entries. A new card
reports 8134 free (the root directory's cluster); with the game's save it
reports 7857: 272 for the six files, 4 for `BASLUS-20940/` (8 entries)
and 1 more for the root (3 entries). Writes and Mkdir that would not fit get -3.

**The save** (`BASLUS-20940/`, 276 KB): `icon.sys` (964 bytes, `PS2D`),
`yugi1.ico`, `yugi2.ico`, `yugi3.ico` (80 448 bytes each), `file0`
(31 040) and the system data `BASLUS-20940` (2 312). At boot the game opens
`/BASLUS-20940/BASLUS-20940` (RDWR); -4 gives "System save data could not
be found. Create new system save data? Yes/No"; CROSS on Yes makes the
directory and writes the six files.

## Next blockers

* Movies: libmpeg/IPU + CDVDSTM streaming (or a native PSS decoder) to
  play them instead of skipping.
* Sound: SQ jingles (D_SE 80-82) are not played (no modmidi sequencer),
  no reverb, `0x0419` SE parameter changes ignored -- docs/ygo/sound.md
  section 8. The 3DS layer needs an ndsp sink (`ps2rt/sound_out.h`).
* Memory card: slot 2 is always empty (the game polls it with GetInfo
  and is happy); a card full of other games' saves, card removal and
  sceMcGetEntSpace's exact value are untested (see "Memory card").
* CDVD: N-command fno 0xe (status poll in sceCdRead's wrapper) answers 0.

**Steering the game by hand.** `ygo_pc --explore VSYNC:DIR` stops at the vsync
and forks a copy for each command of `tools/ygo_explore.py`, which plays some
buttons (after setting bytes of the memory, with `poke:`: a monster with 1 PP,
say) and leaves a picture and the EE's memory; comparing those finds what
the game keeps where (`board.md` was made so). The copies share two processors
at the lowest priority and end by themselves.
