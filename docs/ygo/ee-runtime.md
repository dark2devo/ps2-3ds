# Yu-Gi-Oh! CMC -- what the EE HLE runtime must implement

The plan for SLUS-20940 is a static recompilation of the EE ELF to C plus a
high-level-emulation runtime that stands in for the EE kernel, the IOP (via
its SIF RPC interface), DMA/VIF/GIF, VU1 and the GS. This is the survey that
sizes that runtime. Every address below is evidence from `SLUS_209.40` and
can be reproduced with

    python3 -I tools/ygo_elf_scan.py                 # all sections, ~820 lines, ~1 s
    python3 -I tools/ygo_elf_scan.py syscalls iop    # some of them
    python3 -I tools/ygo_elf_scan.py --func 0x002fddb0   # calls/strings/hw of one function
    python3 -I tools/ygo_elf_scan.py --args 0x0028f598   # constant arguments at every call
    python3 -I tools/ygo_elf_scan.py --xref 0x00440c40   # who builds an address
    python3 -I tools/ygo_elf_scan.py --dis 0x002790b8 --count 60

The ELF has no symbols (see `formats.md`), so the scanner finds functions
from `jal` targets and `jr ra` boundaries and reads constants with a linear
register walk from the function start to the call. That walk does not
follow branches: a `?` means the value is computed or comes from another
path, not that it is unknown to the game. Names in this document are
evidence-based unless marked **(guess)**.

Two compiler habits matter when reading listings: Metrowerks/Konami code
moves registers with `paddub rd,rs,zero` (an MMI op) as often as with
`daddu`, and saves registers with `sq` (128-bit). The recompiler must
support MMI for these even where no SIMD is intended.

## 1. EE kernel syscalls

168 sites of `addiu v1,zero,N ; syscall`. 138 are the 16-byte stubs of
libkernl's table at `0x00282840..0x002830dc` (numbers 0..130 and 252/253;
the `i*` forms are negative, down to -255); 24 more one-function stubs sit
in libkernl's TLB and kernel-patch code (`0x0028b200..0x0028c0e4`) and in
libgraph (`0x00279590`); 6 are inline (crt0's SetupThread, SetupHeap and
ExitThread, two iGetThreadId, the trampoline at `0x0028b754`). 78 stubs
have direct `jal` callers. Calls through function pointers are not counted (e.g. the `ExitThread`
stub at `0x002792e0` is the main thread's `root` argument to SetupThread).

Used syscalls, with stub address and direct call sites / calling functions:

| v1 | name | stub | calls / funcs | notes |
|---:|---|---|---:|---|
| 60 | SetupThread | inline `0x00279278` | crt0 | gp `0x00476670`, stack -1 (top of RAM), size `0x30000`, args `0x0047ec80`, root `0x002792e0` |
| 61 | SetupHeap | inline `0x00279294` | crt0 | start `0x0050ab80` (= end of .bss), size -1 |
| 35 | ExitThread | inline `0x002792e0` | (root) | |
| 4 | Exit | via `0x00299708` | main returns | |
| 7 | ExecPS2 | `0x002828b0` | 1/1 | `0x0028bf50` (libkernl LoadExecPS2 path, reset) |
| 13, 14 | SetVTLBRefillHandler, SetVCommonHandler | `0x00282910`, `0x00282920` | 4/2, 1/1 | libkernl TLB/kernel patch (`0x0028b118`, `0x0028b178`) |
| 16 | AddIntcHandler | `0x00282940` | 3/2 | see section 6 |
| 17 | RemoveIntcHandler | `0x00282960` | 6/3 | |
| 18 | AddDmacHandler (two stubs, `AddDmacHandler2`) | `0x00282970`, `0x00282980` | 4/2, 2/2 | see section 6 |
| 19 | RemoveDmacHandler | `0x00282990` | 6/4 | |
| 20..23 | _EnableIntc, _DisableIntc, _EnableDmac, _DisableDmac | `0x002829a0..0x002829d0` | 1 each | wrapped by `0x002837a8`, `0x00283740`, `0x00283878`, `0x00283810` |
| -26..-29 | _iEnableIntc .. _iDisableDmac | `0x00282a00..0x00282a30` | 1 each | |
| 252 | SetAlarm | `0x002829e0` | 2/2 | installed by the kernel patch (below) |
| 32 | CreateThread | `0x00282a60` | 4/4 | section 6 |
| 33 | DeleteThread | `0x00282a70` | 3/3 | |
| 34 | StartThread | `0x00282a80` | 4/4 | |
| 36 | ExitDeleteThread | `0x00282aa0` | 2/2 | |
| 37 | TerminateThread | `0x00282ab0` | 3/3 | |
| 41 / -42 | (i)ChangeThreadPriority | `0x00282af0` / `0x00282b00` | 12/8, 1/1 | |
| 43 | RotateThreadReadyQueue | `0x00282b10` | 1/1 | libkernl helper thread `0x00283960` |
| 47 / -47 | GetThreadId / iGetThreadId | `0x00282b50`, inline `0x00283b10`, `0x00283c28` | 13/12, 3 | |
| 48 | ReferThreadStatus | `0x00282b60` | 6/6 | |
| 50 | SleepThread | `0x00282b80` | 3/3 | |
| 51 / -52 | WakeupThread / iWakeupThread | `0x00282b90` / `0x00282ba0` | 2/2, 1/1 | |
| 55 / -56 | SuspendThread / iSuspendThread | `0x00282bd0` / `0x00282be0` | 2/2, 1/1 | |
| 57 / -58 | ResumeThread / iResumeThread | `0x00282bf0` / `0x00282c00` | 1/1, 1/1 | |
| 62 | EndOfHeap | `0x00282c40` | 1/1 | sbrk `0x00283360` |
| 64 | CreateSema | `0x00282c60` | 50/39 | |
| 65 | DeleteSema | `0x00282c70` | 87/33 | |
| 66 / -67 | SignalSema / iSignalSema | `0x00282c80` / `0x00282c90` | 65/45, 15/13 | |
| 68 | WaitSema | `0x00282ca0` | 56/47 | |
| 69 / -70 | PollSema / iPollSema | `0x00282cb0` / `0x00282cc0` | 23/23, 1/1 | |
| 71 / -72 | ReferSemaStatus / iReferSemaStatus | `0x00282cd0` / `0x00282ce0` | 1/1, 3/3 | |
| 74, 75 | SetOsdConfigParam, GetOsdConfigParam | `0x00282d00`, `0x00282d10` | 2/1 each | `0x0028bcd0` (language/aspect) |
| 97 | EnableCache | `0x00282eb0` | 1/1 | Alchemy display init `0x00242060` |
| 100 / -104 | FlushCache / iFlushCache | `0x00282ee0` / `0x00282f10` | 23/18, 1/1 | 0 = writeback D, 2 = invalidate I |
| 107 | sceSifStopDma | `0x00282f30` | 1/1 | IOP reboot |
| 113 | GsPutIMR | `0x00282fa0` | 1/1 | sceGsResetGraph |
| 115 | SetVSyncFlag | `0x00282fd0` | 1/1 | sceGsSyncV's other mode (`0x00283180`) |
| 118 | sceSifDmaStat | `0x00283000` | 7/6 | |
| 119 / -119 | sceSifSetDma / isceSifSetDma | `0x00283020` / `0x00283030` | 11/9, 1/1 | includes the game's own uploads (`0x002fd830`) |
| 120 / -120 | sceSifSetDChain / isceSifSetDChain | `0x00283040` / `0x00283050` | 1/1 each | SIF0 receive chain |
| 121, 122 | sceSifSetReg, sceSifGetReg | `0x00283060`, `0x00283070` | 7/2, 7/5 | |
| 124 | Deci2Call | `0x00283090` | 10/10 | debugger I/O only; can return failure |
| 127 | GetMemorySize | `0x002830c0` | 1/1 | |
| 130 | InitTLB | `0x002830d0` | 1/1 | |
| 86 | SetTLBEntry | `0x0028b350` | 5/2 | libkernl TLB setup (`# TLB over flow` strings) |
| 90 | Copy (kernel memcpy) | `0x0028b200`, `0x0028ba48`, `0x0028bc78`, `0x0028bde8`, `0x0028c098` | | kernel patch install |
| 91 | GetEntryAddress | `0x0028b248`, `0x0028bcc0`, `0x0028c0e0` | | |
| 116 | SetSyscall | `0x0028b258`, `0x0028bc18`, `0x0028bc68`, `0x0028be28`, `0x0028c088` | | |
| 128, 131 | GetGsDxDyOffset **(guess)**, FindAddress **(guess)** | `0x00279590`, `0x0028bad0` | 1, 4 | |

**The kernel patch.** `0x0028b268` (no direct callers; reached from
`_InitSys` `0x0028bc28` through a pointer) copies 816 bytes from
`0x003fe5a8` to kernel RAM `0x80075000` with syscall 90, flushes caches and
installs new syscalls with SetSyscall. The table at `0x003ffaf0` maps
`0xfc, 0xfe -> 0x80076440` (SetAlarm / iSetAlarm), `0xfd, 0xff ->
0x800762a0` (ReleaseAlarm / iReleaseAlarm), `0x12c -> 0x80076488`, `0x08 ->
0x800766c0`. The HLE runtime should **not** run this code (it is
kernel-mode MIPS for a kernel that does not exist): make syscalls 90/91/116
no-ops that succeed, and implement 252..255 (alarms) natively. The code
block `0x003fe5a8..0x003ffac8` is listed as region `kpatch` only so the
recompiler can skip it.

## 2. Libraries

Version strings (all Sony runtime 2.7.x, i.e. `IOPRP271.IMG` era):

| string | address | library |
|---|---|---|
| `PsIIlibgraph2700` | `0x003fe1f0` | libgraph |
| `PsIIlibdma  2700` | `0x003fe230` | libdma |
| `PsIIlibipu  2700` | `0x003fe440` | libipu (+ libmpeg: `[MPEG ERROR]%s` `0x0043e158`) |
| `PsIIlibkernl2710` | `0x003fe4c0` | libkernl (SIF cmd/RPC, fileio, loadfile, iopheap, TLB/alarm patches) |
| `PsIIlibcdvd 2710` | `0x003ffbc0` | libcdvd (incl. `sceCdSt*` stream functions) |
| `PsIIlibpad  2710` | `0x00401780` | libpad |
| `PsIIlibsdr  2700` | `0x004017c8` | libsdr (sceSdRemote) |
| `PsIIlibmc   2710` | `0x00401808` | libmc |
| `libmtap: bind failed` | `0x0043ead8` | libmtap (linked, dormant -- see 3) |

No libvu0 version string; the code has only 19 functions with COP2
instructions (340 VU ops, 169 `lqc2/sqc2`) and **no `vcallms`** at all, so
VU0 macro mode is a small concern and VU0 micro mode is only reached through
VIF0 DMA (section 5). Intrinsic Alchemy v3.0 (`0x00429490`) brings libpng
and zlib.

Identified entry points (`python3 -I tools/ygo_elf_scan.py libs` prints the
full list with caller counts):

| address | function | evidence |
|---|---|---|
| `0x002790b8` | crt0 `_start` | ELF entry |
| `0x0028bc28` | libkernl `_InitSys` | crt0, before main |
| `0x002b70f0` | `main` | crt0 |
| `0x002792e8` | sceGsResetGraph | GS CSR reset `0x200`, GsPutIMR, 16 call sites (all in `0x00242060`) |
| `0x00279478` | sceGsGetGParam | returns `0x0040e200` |
| `0x00279488` | sceGsResetPath | VIF1_FBRST, GIF_CTRL, VIF1_FIFO, `ctc2 vi28` |
| `0x00279918` | sceGsPutDispEnv | PMODE, SMODE2, DISPFB1/2, DISPLAY1/2, BGCOLOR |
| `0x002799d8` | sceGsSyncV | polls I_STAT bit 2 through `0x002830f0`, returns CSR.FIELD |
| `0x00279a70` | sceGsSyncPath | `D1_TADR=%08x` debug strings, VIF1/GIF waits |
| `0x00279ee0` | sceDmaGetChan | channel table `0x003fe240` |
| `0x00279f08` | sceDmaReset | D_CTRL/D_STAT/D_PCR; called by Alchemy IOP/DMA init |
| `0x0027a07c`, `0x0027a1f8` | sceDmaPutEnv **(guess)**, sceDmaPutStallAddr **(guess)** | D_CTRL..D_RBOR, D_STADR |
| `0x0027a5d0..0x002825e8` | libmpeg + libipu | MPEG-2 decoder error strings; IPU regs, IPU DMA |
| `0x00284dd8` | sceSifInitCmd | sceSifSetDChain, AddDmacHandler(5, `0x002852d0`) |
| `0x002854a8` | sceSifInitRpc | 16 callers |
| `0x00285250` | sceSifSendCmd | sceSifSetDma |
| `0x00285be8` | **sceSifBindRpc** | SIF command `0x80000009`, 20 callers |
| `0x00285db8` | **sceSifCallRpc** | SIF command `0x8000000a`, 139 callers |
| `0x00285fa8` | sceSifCheckStatRpc | 50 callers, the busy loop before calls |
| `0x0028ab08` | **sceSifLoadModule** | loadfile fno 0 through `0x0028a8e0` |
| `0x0028b008` | sceSifRebootIop | builds `rom0:UDNL ` + image |
| `0x0028afd0` | sceSifSyncIop | sceSifGetReg |
| `0x00289bb8` / `0x00289c40` / `0x00289d30` | sceSifInitIopHeap / AllocIopHeap / FreeIopHeap | server `0x80000003` fno 1/2 |
| `0x00286b30`, `0x00286e00`, `0x00287088`, `0x00287440`, `0x00287208`, `0x002876a0`, `0x00287960` | fileio bind, sceOpen, sceClose, sceRead, sceLseek, sceWrite, sceIoctl | server `0x80000001` fno 0/1/2/4/3/5 |
| `0x0028d0d0` | **sceCdInit** | bind `0x80000592` |
| `0x0028c860` | **sceCdSearchFile** | bind `0x80000597`, 300-byte request |
| `0x0028d7b0` | **sceCdRead** | NCMD `0x80000595` fno 1, 24-byte request, no-wait |
| `0x0028de70` | sceCdSt command (fno 9) | used by `sceCdStInit` `0x0028daf8` (cmd 5), `StStart` `0x0028db28` (1), `StRead` `0x0028dbf8` (2), `StStop` `0x0028dbc0` (3), `StSeek` `0x0028db90` (4), `StStat` `0x0028de28` (6), `StPause` `0x0028dd80` (7), `StResume` `0x0028ddd0` (8) |
| `0x0028da28` | sceCdMmode **(guess)** | SCMD; Alchemy passes 1/2 |
| `0x0028e0f0` | **scePadInit** | binds `0x80000100`/`0x80000101`, version check vs padman |
| `0x0028f858` | **sceMcInit** | bind `0x80000400`, fno `0xfe` |
| `0x0028f458` / `0x0028f598` | sceSdRemoteInit / **sceSdRemote** | bind `0x80000701`; 86 callers |
| `0x00291070` | sceMtapInit | binds `0x80000901..905` |

scePadRead itself makes no RPC (it reads the buffer padman DMAs into EE
RAM), so it does not show in the RPC list; the HLE must fill the pad
buffers the game hands to scePadPortOpen (one of the fno-1 wrappers at
`0x0028e230..0x0028f3f0`).

## 3. IOP side: modules and the RPC contract

### Boot order (static call order)

1. `main` `0x002b70f0` -> game IOP boot `0x002b13d0`: sceSifInitRpc,
   sceCdInit, **sceSifRebootIop("cdrom0:\IRX\IOPRP271.IMG")** (retried),
   sceSifSyncIop, sceSifInitRpc, sceCdInit, `0x0028da28`, sceSifLoadFileInit
   `0x0028a298`, sceSifInitIopHeap, fileio init `0x00286dc8`, CD ready
   `0x0028d5a8`, then the D_*.BIN table lookups (`formats.md`).
2. `main` loads `cdrom0:\IRX\CDVDSTM.IRX;1` through the game's retrying
   loader `0x002b1f70` (CD streaming for the PSS movies).
3. Alchemy core init `0x00134cd0` -> `0x00188ec0` (sets ALCHEMY.INI path and
   CD mode 2) -> `0x00188d50`: reboots the IOP only if Alchemy was given an
   image (it is not here), then sceSifInitRpc, fileio, sceCdInit,
   `0x0028da28`, sceSifInitCmd.
4. Alchemy's PS2 input driver `0x00190380` (virtual) loads `SIO2MAN.IRX`
   and `PADMAN.IRX` through `0x00188c40`, which builds
   `cdrom0:\IRX\<NAME>;1` from `sonyModulePath = IRX`; `mtapman.irx` only if
   `supportMultitap` (not on the disc -- so libmtap stays unbound).
5. Game subsystem init `0x002b6b30`: `MCMAN.IRX`, `MCSERV.IRX` (`0x003d3290`),
   then sound init `0x002fddb0`: `LIBSD.IRX`, `SDRDRV.IRX`, `MODMIDI.IRX`,
   `MODSEIN.IRX` (no `;1` in its path, `0x004415f0`), `MODHSYN.IRX`,
   `SNDCTLTX.IRX`, then binds `0x80006500`.

Alchemy's host-file driver `0x00189830` would also load `libsd.irx` and
`igFileIO.irx` and bind a server id read at run time (`0x001891e0`); it is
only reached through a vtable, `igFileIO.irx` is not on the disc, and it
deals in `host0:` -- treat it as dead.

For the HLE, "loading" an IRX is: recognise the name, return a module id
`>= 0` from loadfile fno 0, and register the RPC servers that module would
have registered. `IOPRP271.IMG` is accepted and ignored (sceSifRebootIop /
sceSifSyncIop just succeed).

### RPC servers bound by the EE

`sceSifCallRpc(cd, fno, mode, send, ssize, recv, rsize, endfunc, endparam)`
-- mode 1 = no-wait (asynchronous; the caller polls sceSifCheckStatRpc).

| server | module | bind site | functions called (fno: send / recv bytes) |
|---|---|---|---|
| `0x80000001` | FILEIO (IOP kernel) | `0x00286bec` | `0xff` init 8/8; 0 open 0x418/4; 1 close 0x14/4; 2 read 0x20/4; 3 write 0x30/4; 4 lseek 0x1c/4; 5 ioctl 0x420/4; a computed fno with 0x40c/4 (6 callers, `0x00287eb8`); 0xa dclose, 0xb dread (3 callers each), 0xc getstat (2); 7, 0xd..0xf, 0x11, 0x13, 0x14, 0x16..0x1a have wrappers nobody calls directly. Opened files: `rom0:ROMVER` (`0x002794f0`), `cdrom0:\ALCHEMY.INI;1` (Alchemy `0x00186db0`/`0x00188930`) and the movies (`0x003d7eb0`: open/ioctl/lseek/close, for the size) |
| `0x80000003` | IOP heap (IOP kernel) | `0x00289c04` | 1 alloc 4/4 (19 callers: the sound driver uploads and the movie ring buffer), 2 free 4/4; 3..9 linked, unused |
| `0x80000006` | LOADFILE | `0x0028a13c` | `0xff` init; 0 load module (via `0x0028a8e0`, 0x200/8); 6 0x200/8 (2 callers); 7..0xa, 2, 3 have wrappers nobody calls directly |
| `0x80000592` | CDVD init | `0x0028d1a4` | 0: 4/16 |
| `0x80000593` | CDVD S-command | `0x0028cfa4` | 4 (sceCdGetError? 0/4, from the D_*.BIN reader `0x002b1b10`); a variable fno from `0x0028da28` |
| `0x80000595` | CDVD N-command | `0x0028cc8c` | 1 sceCdRead 24/0 no-wait; 9 stream command 20/4 (sceCdSt*); `0xe` 0/4 (status poll inside sceCdRead's wrapper) |
| `0x80000597` | CDVD search file | `0x0028c944` | 0: 300/4 |
| `0x8000059a`, `0x8000059c` | CDVD disk-ready / (guess) | `0x0028d47c`, `0x0028d668` | 0: 4/4 |
| `0x80000100`, `0x80000101` | PADMAN | `0x0028e154`, `0x0028e1a8` | fno 1 only, 128/128 (12 wrappers: port open/close, mode, actuators...) |
| `0x80000400` | MCSERV | `0x0028f920` | `0xfe` init 0x30/0xc; then (likely ps2sdk's xmcserv numbering) 1 GetInfo, 2 Open, 3 Close, 4 Seek, 5 Read, 6 Write (all 0x30/4), 0xa Flush, 0xc ChDir, 0xd GetDir, 0xe SetFileInfo (0x414/4), 0xf Delete, 0x10 Format, 0x11 Unformat, 0x12 GetEntSpace, 0x14 ChangeThreadPriority, 0x15, 0x35 (CheckNewCard?). Read/Write move data by SIF DMA, not in the RPC buffer |
| `0x80000701` | SDRDRV (libsdr remote) | `0x0028f48c` | one wrapper `sceSdRemote(1, cmd, args...)` `0x0028f598`, 64/64 or 64/16 bytes. Commands seen: `0x8000` init, `0x8010` SetParam (MVOL L/R `0x0980/0x0a80/0x0981/0x0a81`, EVOL `0x0b80/0x0c80`, `0x0f80/0x1080`), `0x8030` SetSwitch (`0x1800..0x1b00`), `0x8050` SetAddr (`0x1d00`), `0x8070` SetCoreAttr, `0x8130` SetEffectAttr, `0x80d0` VoiceTrans, `0x80e0` BlockTrans, `0x8100` BlockTransStatus (the last three from the movie audio `0x003d7700..0x003d7a20`) -- numbering per Sony's sdrcmd order **(names likely)** |
| `0x80000901..905` | MTAPMAN | `0x002910c4..` | fno 1, 128/128 -- dormant (no mtapman on disc) |
| `0x80006500` | **SNDCTLTX "WinkySoundDriver"** (Konami) | `0x002fde30` | see below |

### The sound driver (WinkySoundDriver, SNDCTLTX.IRX)

Everything goes through `cd = 0x0049d700`, receive buffer `0x0049d6c0`
(64 bytes of status back on every call), mode 0 (synchronous). The function
number is a **packed command**: bits 31..24 = request length in 16-byte
units, bits 23..16 = command id, bits 15..0 = an argument. A length of 1
sends the 16-byte header at `0x0049d6c0`; 4 (64 bytes) or 12 (192 bytes)
send a separate block. The generic sender is `0x002fdbd0(cmd, data,
flag)`.

| command | length | sent from |
|---|---:|---|
| `0x01` | 192 | init `0x002fddb0` (driver configuration) |
| `0x0a` | 16 | init |
| `0x05`, `0x06`, `0x07`, `0x09` | 16 | `0x002feab0`, `0x002ffc60`, `0x00300310`, `0x003026b0`, `0x00302900` |
| `0x08` | 64 | `0x00302530`, `0x00302900`, `0x00303620`; `0x002fcb60`/`0x002fcc80` via the sender |
| `0x0b` | 64 | `0x00300430` |
| `0x0c`, `0x0d` | 64 | music stream tick `0x002fd1b0` (D_AUDIO streaming) |
| `0x0f` | 64 | `0x002feb30`, `0x002fec40`, `0x00300430`, `0x00302fc0`, `0x00303620` |
| `0x12`, `0x13`, `0x15` | 64/16/16 | `0x002fed90` |
| `0x14` | 16 | `0x002ff0f0`, `0x002ff220`, `0x00300fb0`, `0x00301730` |
| `0x18`, `0x19` | 64 | `0x002ff370`, `0x002ff500`, `0x002ff680`, `0x002ff750` (from the per-frame `0x003041b0`) |
| `0x1a`, `0x1b`, `0x1d`, `0x1e` | 64/16/16/16 | `0x00301db0`, `0x002ff960`, `0x002ffac0`, `0x00302530`, `0x00302fc0` |
| `0x20` | 64 | `0x00302fc0` |
| (variable) | | `0x002fd830`: after **sceSifSetDma of sample/stream data into IOP memory** (addresses from sceSifAllocIopHeap) |

Per frame the game calls the sound tick `0x002fe4d0` (from `0x002b6c80`):
`0x003041b0` (voice/SE logic), `0x002fca90`, the music stream
`0x002fd1b0` (64 KB D_AUDIO chunks, `formats.md`), the upload
`0x002fd830`, and a state machine `0x002fe630` that drains the 64-entry
command ring at `0x0049bd90` (pushed by `0x002fe590`, 63 call sites)
through the command functions above. libsdr is driven directly as well
(master/effect volume, `0x002fcf60`, `0x002fdcb0`).

**HLE contract:** implement server `0x80006500` as a mixer of the game's
own data (D_AUDIO stereo ADPCM, D_SE banks of `IECSsreV/IECSdaeH`
headers + ADPCM bodies, VOICE.BIN), interpreting those ~20 command ids; give
an IOP RAM model (2 MB array + bump allocator for fno 1 of `0x80000003`)
so sceSifSetDma uploads land somewhere the driver can read; answer every
call with a plausible 64-byte status. The command semantics are not yet
decoded -- that needs SNDCTLTX.IRX itself (16145 bytes, MIPS R3000, its
export/RPC dispatch is the next thing to read).

## 4. Hardware registers

Direct accesses (lui-formed addresses; `hw` section). Grouped by user:

| area | registers | functions |
|---|---|---|
| libgraph | GS PMODE, SMODE2, DISPFB1/2, DISPLAY1/2, EXTDATA, BGCOLOR, CSR | `0x002792e8`, `0x00279918`, `0x002799d8`; GIF_CTRL, VIF1_FBRST/ERR, VIF1_FIFO (`0x00279488`) |
| Alchemy GS | **all GS privileged regs** written by id through `0x0024de90` (a switch on 0x40..0x48...), dumped by `0x0024dd50`; called from the **INTC_GS handler `0x0024d270`** | the flip happens in the GS interrupt |
| Alchemy DMA | D0 VIF0 CHCR/QWC/TADR, **D1 VIF1** CHCR/QWC/TADR (MADR), D2 GIF CHCR/QWC/TADR | kick `0x00246090`; waits/resets `0x00246910` (VIF1_STAT, GIF_STAT, VIF1_FIFO, D_PCR); GIF_MODE `0x0024e050`; D_STAT `0x0024d430` |
| libdma | D_CTRL, D_STAT, D_PCR, D_SQWC, D_RBSR, D_RBOR, D_STADR; channel table `0x003fe240` | `0x00279f08`, `0x00279fe8`, `0x0027a07c`, `0x0027a1f8` |
| libgraph sceGsSyncPath | D1/D2 CHCR/MADR/QWC/TADR, VIF1_STAT, GIF_STAT | `0x00279a70` |
| libipu/libmpeg | IPU_CMD/CTRL/BP/TOP, IPU_in_FIFO, **D3 fromIPU**, **D4 toIPU**, D8 fromSPR, D9 toSPR, D_ENABLER/W | `0x0027c318..0x002825e8`, `0x0027ea48`, `0x0027f158` |
| game movie player | D4 toIPU MADR/QWC (`0x003bba50`), T0_COUNT/T0_MODE, PMODE, DISPLAY1/2, **D2 GIF chain kick `0x003d8720`** (TADR, QWC=0, CHCR=`0x105`) | `0x003bb040`, `0x003baec0`, `0x003bbbd0` |
| Alchemy timers | T0 (INTC 9), T1 (INTC 10) COUNT/MODE/COMP | `0x00260900`, `0x00260b90`, `0x00260c20`, `0x00260e50`, `0x00261070`, `0x002611a0` |
| libkernl | I_STAT (vsync spin) `0x002830f0`, `0x00283180`; T3_MODE `0x0028c0f0`; SIO_ISR/SIO_TXFIFO `0x002843c0` (TTY) | |
| SIF | D5 SIF0 CHCR, D_STAT | `0x00284dd8` |

Which paths the game uses:

* **VIF1 chain DMA** (D1, Alchemy) carrying VIF code: MPG uploads of the
  microcode modules (the templates in section 5) and, as Alchemy's VU1
  renderer works, UNPACKs into VU1 data memory, MSCAL/MSCNT and the
  XGKICK'd GIF packets of PATH1 (36 `xgkick`s in the library). Whether
  PATH2 (VIF1 DIRECT) is used too is not established yet.
* **VIF0 DMA** (D0, Alchemy): VU0 micro mode for vertex blending (section 5).
* **GIF PATH3** (D2): Alchemy's own GIF packets (texture uploads,
  `IG_GFX_INTERNAL_STRUCT_DMABUFFER_GIF_PSX2 = 512`, `lockDMAGif`), and the
  movie player's chain kick at `0x003d8720`.
* **IPU** (D3/D4 + IPU regs): libmpeg decoding PSS movies
  (`cdrom0:\MOVIE\MOV000..016.PSS`), output via fromIPU to RAM, then
  uploaded by GIF.
* **Scratchpad DMA** (D8/D9) in libmpeg.

## 5. VU microcode

**One library, 81728 bytes = 10216 instruction pairs, at
`0x003d8780..0x003ec6c0`**, raw (not wrapped in VIF MPGs), right after the
last function of `.text`. Its symbol table is the string at `0x003f98f0`
(`vu1_entry_X;offset;vu1_end_X;offset;...`, byte offsets from
`UCODE_BEGIN`): 177 entry symbols, 175 modules with an end, 20 of them
`*_SHARED` blocks that several modules enter. A second string at
`0x003f6d60` gives 172 module records `NAME;stage mask;;slot word;;;;SHARED`
(e.g. `TRANS_MVPS;33818624;;524593`). The manager is initialised at
`0x00240d00`: 384 module records of 64 bytes at `0x00474420`, and the
capacities **512 (VU0) and 2048 (VU1) instructions**. VIF packet templates
with an MPG (`MARK; MPG num=0 addr=0`) sit at `0x003f8c48` and `0x003fcbe8`
and are patched per upload.

So the microcode is **not** a fixed program: the library is 5x larger than
VU1's micro memory, and Alchemy uploads the modules a render state needs
(transform, lighting variant, texgen, fog, clip, cull, kick) and links them
by a jump table in VU data memory. The first module, `EXECUTE_PATH`
(VU address `0x10`, 16 instructions), is exactly that dispatcher:

    00010  nop   xtop vi03
    00018  nop   ilw.x vi04,78(vi00)
    00020  nop   ilw.x vi09,74(vi00)      ; ilw.y/z/w vi10..vi12,74(vi00)
    00040  nop   iadd vi09,vi09,vi03      ; .. relocate 4 pointers by TOP
    00060  nop   isw.x vi09,1(vi03)       ; .. store them into the batch header
    00080  nop   jr vi04                  ; jump to the next stage's module
    00088  nop   iaddiu vi01,vi00,0x4f

Encoding check: all 10216 pairs decode with `tools/vu1dis.py` (the micro-mode
decoder written for NFSHP2) with no unknown opcode; 12 E-bits; the lower
words are dominated by `lq/lqi/sqi`, integer address arithmetic, `div`,
`waitp/mfp` and EFU ops (`eleng`, `erleng`, `ercpr` -- VU1-only), and 36
`xgkick`s. The `BLEND_W1..W4(_NORMAL)` modules (offsets 78096..81728, 3632
bytes = 454 instructions) use no EFU and no XGKICK and fit VU0's 512
instructions: they are the "VU0 vertex blending" path (`VU0UcodeLoad`,
`VU0 / VU1 percentage` strings), run in VU0 micro mode through VIF0.

Module families and sizes (instructions): EXECUTE_* control 6..42;
TRANS_* transforms 28..100; LIGHT_* 4..372 (LIGHT_SHARED 372, spot/local
variants 94..194); VIEWPORT_KICK_END* 42..62; CALC_*, TEXGEN_*, FOG_*;
CLIP_* (CLIP_SHARED 334, CLIP_SPRITE 198); CULL_*; TRANS_SPRITE*;
PARTICLE_UPDATE 122; MULTIPASS_* 32..66; DECOMPRESSION / COMPRESS_* 66..118;
BLEND_* 50..66. The complete list: `ygo_elf_scan.py vu`.

**Done since (option 1):** `vu-microcode.md` -- the module table, the
execution model, the recompiler in `ps2recomp/vu/` and its differential
tests against `tools/vuemu.py`.

**3DS consequence (the biggest risk):** the runtime needs a VU1
implementation that runs *whatever composition of these modules Alchemy
uploads*. Options, in order of preference:

1. **Static recompilation of the 175 modules to C**, keyed by the module's
   library offset: each module is a straight piece of VU code whose
   entry/exit is a `jr` through the jump table, so a recompiled module is a
   C function and the jump table becomes a function-pointer dispatch. The
   upload path (VIF MPG from the library) only has to record which library
   offset sits at which micro address. 10216 instructions is a tractable
   amount of code to translate once, and the pipelining semantics (FMAC
   latency, Q/P registers, `waitq/waitp`, `mfp`) are fixed per module.
2. A VU1 interpreter as the fallback for anything not matched (must be
   cycle-agnostic but honour Q/P/flag latencies).
3. HLE of Alchemy's renderer above the VU (`igPsx2VertexStream` ->
   PICA200 directly). Most work, best speed; only after 1 works.

Whatever runs the code, its output is GS primitives via XGKICK, so a GS
emulator (or a GS-packet -> PICA200 translator) is required regardless.

## 6. Threads, interrupts and the frame

Threads (`CreateThread` sites; entry, stack, size, gp, priority):

| site | creator | entry | stack / size | prio | what |
|---|---|---|---|---:|---|
| `0x00283aa4` | libkernl `0x00283a38` (from `_InitSys`) | `0x00283960` | `0x0047f000` / 0x400 | 0 | libkernl helper: WaitSema -> WakeupThread / RotateThreadReadyQueue / SuspendThread on behalf of interrupt code |
| `0x00261f9c` | Alchemy `0x00261f30` (display init) | `0x002621d0` | `0x0047dc40` / 0x1000 | 1 | Alchemy stats/profile thread (prints the `Average VU1 Dma time` list) -- template `0x003fcc50`; the creator first sets itself to priority 2 |
| `0x0028c4ac` | libkernl `0x0028c360` | `0x0028c360` | args | args | run-time parameters (libkernl service) |
| `0x0018b778` | Alchemy `igThread` `0x0018b6b0` | `0x0018ae60` (trampoline) | run time | run time | `_loadThread`, `_serviceThreads` (async file loading) |

Main thread: SetupThread in crt0, stack 0x30000 at the top of RAM; Alchemy
lowers it to priority 2. Many semaphores (CreateSema 50 sites): Alchemy's
thread/queue sync and every libkernl SIF client.

Interrupt handlers:

| registration | cause / channel | handler | owner |
|---|---|---|---|
| AddIntcHandler `0x0024e0dc` | INTC 0 **GS** | `0x0024d270` | Alchemy: writes the GS display registers (flip), `iSignalSema` through `0x0025b670`/`0x0025bab0` -- **this is how a frame ends** |
| AddIntcHandler `0x0026098c` / `0x002609c0` | INTC 9 TIM0 / 10 TIM1 | `0x00260c20` / `0x00260b90` | Alchemy timers (frame timing / profiling) |
| AddDmacHandler `0x00245b10/40/70` | DMAC 1 VIF1, 2 GIF, 0 VIF0 | `0x00245550`, `0x002456f0`, `0x002454f0` | Alchemy DMA-complete -> next packet / semaphores |
| AddDmacHandler `0x00284f60` | DMAC 5 SIF0 | `0x002852d0` | SIF command dispatch (libkernl) |
| AddDmacHandler `0x0027f658` / `0x0027f95c` | DMAC 3 fromIPU / 4 toIPU | `0x0027f478` / `0x0027f780` | libmpeg |
| SetAlarm `0x0028c22c`, `0x0029025c` | alarm | `0x0028c1c8`, `0x00290238` | libkernl (delay), libmc |

There is no INTC VBLANK handler: vsync is either the GS interrupt (CSR
VSINT, unmasked through GsPutIMR) or the **busy-wait in sceGsSyncV**
(`0x002799d8` -> `0x002830f0`, clears I_STAT bit 2 and spins on it).
sceGsSyncV is called by Alchemy's display init (`0x00242060`,
`0x00243060`) and four times by the movie player `0x003bb040`. The runtime
must therefore expose I_STAT/GS CSR as a register model and turn the spin
into a block-until-next-vblank.

Main loop: `main` -> `0x002b6c80` (game frame step: game logic, the sound
tick `0x002fe4d0`, then `0x00329340`, `0x0035b070`, `0x0032e440`, ... --
game and Alchemy update/draw, not yet told apart); Alchemy builds the VIF1 chain, kicks D1/D2, and the GS
interrupt handler swaps and signals.

Display: Alchemy's display init `0x00242060(mode, colour bits, z bits)` is
a table of 16 sceGsResetGraph setups (256..640 x 224/448 NTSC and PAL,
VESA `0x1a..0x1c` 640x480, `0x2a`, `0x3c`, DTV `0x53` 1920x1080). The game
calls it from `0x001b4840` with **mode 4 = 640 x 448 NTSC interlaced**
(`sceGsResetGraph(0, 1, 2, ffmd)`), **32-bit colour, 16-bit Z** (args
`4, 0x20, 0x10` at `0x001b500c`; the second call, mode 9, is the PAL/other
alternative). ffmd is `!flag(0x0048a4c8)`: with the flag clear the buffers
are 640x224 in FRAME mode, set it is 640x448 FIELD -- decided at run time.
The full-screen art in D_SYS (640x448) fits either.

## 7. Memory layout

| range | size | what |
|---|---:|---|
| `0x00100000..0x003d8748` | 2 983 752 | `.text` (crt0 `0x002790b8`) |
| `0x003d8780..0x003ec6c0` | 81 728 | VU microcode library |
| `0x003ec6c0..0x0046e800` | ~530 K | `.data`/`.rodata` (incl. kernel patch `0x003fe5a8..0x003ffac8`, static ctors `0x0045a300..0x0045bbd0`, gp `0x00476670` points into the small-data area) |
| `0x0046e800..0x0050ab80` | 639 872 | `.bss` |
| `0x0050ab80..0x01fd0000` | 28 071 040 | heap (SetupHeap(_end, -1); sbrk `0x00283360` checks EndOfHeap) |
| `0x01fd0000..0x02000000` | 196 608 | main thread stack (SetupThread size 0x30000, stack -1) |

Alchemy takes its pools straight from sbrk (`0x0018adf0`, two calls); libc
malloc's morecore (`0x0029e198`) is the only other sbrk user. ALCHEMY.INI
`defaultPoolPreSize = 27839744` (0x1a8cd00, 26.55 MB) leaves **231 296
bytes** of heap for everything else -- the game is designed to use all of
the 32 MB, so the EE RAM model must be the full 32 MB with the stack at
`0x01fd0000..0x02000000` exactly as on hardware (and `GetMemorySize` must
say 32 MB).

**3DS fit.** EE RAM is emulated as one flat 32 MB block regardless of how
the pool is used, so the pool costs nothing extra. Budget in the New 3DS's
large app-memory mode (~178 MB, per the brief): 32 MB EE RAM + 16 KB
scratchpad + VU0/VU1 memories (8 KB + 32 KB) + 4 MB GS VRAM model + 2 MB IOP
RAM model (for the SIF DMA uploads) + SPU2-like sample memory 2 MB +
recompiled code (2.98 MB of MIPS = ~746 k instructions; at 4-8 ARM
instructions each, roughly 12-25 MB of code) + recompiled VU modules (<1
MB) + PICA200 texture/vertex buffers (linear heap, ~10-20 MB) + audio
buffers. That is ~70-90 MB: it fits with room to spare; code size is the
item to watch (do not inline the 128-bit MMI helpers).

## 8. HLE implementation checklist

### (a) First vsync / first frame

1. Load the PT_LOAD into a 32 MB EE RAM array; zero `.bss`; enter the
   recompiled `_start` (`0x002790b8`) or replicate it: SetupThread (gp
   `0x00476670`, sp `0x02000000`), SetupHeap (`0x0050ab80`), FlushCache.
2. Kernel syscalls (section 1): threads (Create/Start/Exit/Delete/
   Terminate/ChangeThreadPriority/GetThreadId/ReferThreadStatus/Sleep/
   Wakeup/Suspend/Resume, the `i*` forms), semaphores (Create/Delete/
   Signal/Wait/Poll/Refer), Add/RemoveIntcHandler, Add/RemoveDmacHandler,
   _Enable/_DisableIntc/Dmac, FlushCache (no-op), GsPutIMR, SetVSyncFlag,
   EndOfHeap, GetMemorySize, OSD config (NTSC/English), SetAlarm/
   ReleaseAlarm (252..255). No-ops: syscalls 13/14 (vector handlers), 85..91,
   116, 130/131 (kernel patch + TLB), Deci2Call (fail), ExecPS2.
   A cooperative thread scheduler with priorities is enough (the EE kernel
   is non-preemptive between equal priorities; interrupts preempt).
3. SIF: sceSifSetDma/DmaStat/SetDChain/SetReg/GetReg at the syscall level
   **or**, simpler, HLE `sceSifBindRpc` `0x00285be8`, `sceSifCallRpc`
   `0x00285db8`, `sceSifCheckStatRpc` `0x00285fa8`, `sceSifInitRpc`,
   `sceSifRebootIop`/`SyncIop` as native functions (replace the recompiled
   bodies). A bind must leave a non-zero server pointer in the client
   data (`cd+0x24`): the libraries re-bind in a loop until it is set
   (e.g. `0x00286bfc`).
4. IOP servers needed before the first frame: LOADFILE (`0xff`, fno 0 by
   name -> success), IOP heap (fno 1 bump allocator into a 2 MB IOP RAM
   model), FILEIO for `rom0:ROMVER` (return a 2004-ish ROM string, the
   check at `0x0027956c` compares with 0x01315670) and
   `cdrom0:\ALCHEMY.INI;1`, CDVD init/search-file/read/disk-ready.
5. Hardware model: I_STAT bit 2 (vblank) and GS CSR (VSINT/FIELD/FINISH),
   delivered at 60 Hz; INTC_GS handler `0x0024d270` called with the CSR
   bits set and IMR honoured; TIM0/TIM1 counters (Alchemy reads COUNT; the
   movie player writes T0_MODE).
6. GS privileged registers written by `0x0024de90`/libgraph: keep a shadow;
   PMODE/DISPFB/DISPLAY define what to show.
7. DMA D1/D2 kicks (`0x00246090`): run the chain synchronously and raise
   the DMAC interrupts (`0x00245550`, `0x002456f0`) on completion. For a
   first frame the GIF PATH3 packets (clears, sprites) suffice.

### (b) The title screen

8. VIF1 interpreter: DMA tags (CNT/NEXT/REF/REFE/CALL/RET/END), VIF codes
   (NOP, STCYCL, OFFSET, BASE, ITOP, STMOD, MSKPATH3, MARK, FLUSHE/FLUSH/
   FLUSHA, MSCAL/MSCALF/MSCNT, STMASK, STROW, STCOL, MPG, DIRECT/DIRECTHL,
   UNPACK in all formats Alchemy uses) and the double-buffered TOPS/ITOP.
9. **VU1**: recompiled modules or interpreter (section 5), XGKICK -> GS.
10. GS: a PICA200 back end for the primitives Alchemy emits (sprites,
    tri-strips, textures in PSMCT32/PSMT8/PSMT4 + CLUT upload via
    BITBLTBUF/TRXDIR, alpha/test/z state). The title screen is 2D (D_SYS
    Q_/q_ sheets) plus possibly an IGB scene.
11. Pad: PADMAN servers `0x80000100/0x80000101` fno 1, and the per-port DMA
    buffer scePadRead reads (fill it from `hidKeysHeld` each vblank).
12. Sound to keep the game from waiting: WinkySoundDriver `0x80006500`
    returning a valid 64-byte status; libsdr `0x80000701` accepting
    everything; a real implementation of the music commands (`0x0c/0x0d`
    stream, D_AUDIO is already decodable by `tools/ygo_audio.py`).
13. Memory card: MCSERV `0x80000400` -- `0xfe` init and GetInfo (report "no
    card" or a card backed by an SD file) so the title/continue logic does
    not stall.
14. Movies (they play before the title): either libmpeg/IPU HLE (IPU
    commands, toIPU/fromIPU DMA, CSC) plus CDVD streaming (CDVDSTM: N-cmd 9
    st commands into the IOP-heap ring) -- or skip: make `0x003bb040`'s
    caller see "movie finished" immediately. Skipping is the right first
    step.

### (c) A duel

15. Full Alchemy 3D path: every VU1 module family used by the battle
    scenes (TRANS/LIGHT/CLIP/FOG/TEXGEN/MULTIPASS/BLEND), VU0 BLEND modules
    through VIF0 (or force Alchemy's VU1 blending -- the
    `VU0 / VU1 percentage` stats suggest it can choose), GS z-buffer and
    alpha blending fidelity.
16. Async loading threads (`igThread`), sceCdRead through the D_*.BIN
    request queue (`0x002b17d0`, `formats.md`), semaphores under load.
17. Sound effects and voices: D_SE banks uploaded to the IOP heap, the SE /
    voice commands (`0x08`, `0x0f`, `0x14`, `0x18`, `0x19`, ...), VOICE.BIN.
18. Performance: the EE at 294 MHz vs the New 3DS ARM11 at 804 MHz is about
    the budget of a straight recompilation; the VU1 modules and GS
    translation must be native code, not interpreted, for a duel to run at
    speed.

### Risks, most serious first

1. **VU1 microcode** (section 5): dynamic module composition from a
   10216-instruction library; correctness needs the VU pipeline semantics.
   Recompiling the 175 modules is the plan; an interpreter alone will be too
   slow on the ARM11.
2. **GS emulation on PICA200**: PS2 blending/alpha-test/CLUT/texture
   formats and 640x448 interlaced output vs the 400x240 top screen
   (scaling, and the 4 MB of GS VRAM addressed by page/block layouts).
3. **WinkySoundDriver** is undocumented Konami code: its ~20 commands must
   be decoded from SNDCTLTX.IRX before sound effects work.
4. **Interrupt/thread timing**: the frame is paced by the GS interrupt
   handler signalling semaphores and by the I_STAT spin; a wrong ordering
   deadlocks rather than glitches.
5. **Movies** (IPU MPEG-2): heavy on the ARM11; skip first.
