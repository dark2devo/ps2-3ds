# Yu-Gi-Oh! CMC -- the sound HLE contract

What the EE expects from the IOP sound side, read from the IOP modules on
the disc and from the EE code that talks to them, and a design for doing
the same natively (PC first, 3DS ndsp later) instead of emulating the IOP.
The EE survey is `ee-runtime.md` section 3; data formats are in
`formats.md`. Addresses are EE virtual addresses unless they say IOP; IOP
addresses are offsets in the module (load base 0), as printed by

    python3 -I tools/irxdis.py SNDCTLTX                 # imports/exports
    python3 -I tools/irxdis.py SNDCTLTX --func 0x0      # the RPC dispatch
    python3 -I tools/irxdis.py SNDCTLTX --all > /tmp/claude-1000/snd.s
    python3 -I tools/ygo_elf_scan.py --dis 0x002fd1b0 --count 200   # EE side

`tools/irxdis.py` parses an IRX (relocatable R3000 ELF, type 0xff80):
`.iopmod`, REL relocations, import stub tables (`0x41e00000` ...) named
`library.function` from the Sony ordinal tables, export tables
(`0x41c00000` ...), and disassembles with lui/addiu constants, strings and
`lui at ; addu at,at,reg` table indexing resolved. Names marked `?` (the
modular-synth libraries, which ps2sdk does not cover) are readings of the
code, not records.

Confidence: **(sure)** = read in both the IOP and EE code; **(read)** = read
in one side; **(guess)** = inferred.

## 1. The modules

| module | name / version | what it is | used by |
|---|---|---|---|
| `LIBSD.IRX` | `Sound_Device_Library`, `PsIIlibsd 2710` | Sony libsd: SPU2 registers, voice/block DMA, effects. Exports 34 entries (standard ordinals, verified against its table) | everything below |
| `SDRDRV.IRX` | `sdr_driver`, `PsIIsdrdrv 2400` (4.0.1) | libsd remote: RPC server `0x80000701`, `sceSdRemote(cmd, args)` -> libsd call. Dispatch on `cmd & 0xfff0`: `0x8000` Init, `0x8010` SetParam, `0x8020` GetParam, `0x8030` SetSwitch, `0x8040` GetSwitch, `0x8050` SetAddr, `0x8060` GetAddr, `0x8070` SetCoreAttr, `0x8080` GetCoreAttr, `0x8090` Note2Pitch, `0x80a0` Pitch2Note, `0x80b0` ProcBatch, `0x80c0` ProcBatchEx, `0x80d0` VoiceTrans, `0x80e0` BlockTrans, `0x80f0` VoiceTransStatus, `0x8100` BlockTransStatus, ... `0x8130` SetEffectAttr, `0x8150` ClearEffectWorkArea **(sure: the compare tree at SDRDRV 0x410 lands on the libsd stubs in that order)** | the EE directly (section 5) |
| `MODHSYN.IRX` | `SPU2_Synthesizer_Module`, `PsIImodhsyn 2700` | Sony "hardware synthesizer": plays HD/BD sound banks on SPU2 voices, driven by CSL messages (MIDI channel messages from MODMIDI, SE messages from MODSEIN) | SNDCTLTX |
| `MODMIDI.IRX` | `Midi_Sequencer_Module`, `PsIImodmidi 2700` | Sony SQ sequencer (`SCEIVers`/`SCEISequ`/`SCEIMidi` chunks); error strings `playSong unknown status`, `loop table overflow` | SNDCTLTX |
| `MODSEIN.IRX` | `SE_Sequence_Input_Module`, `PsIImodsein 2700` | SE message input: turns "play sound effect" calls into hsyn SE messages | SNDCTLTX |
| `SNDCTLTX.IRX` | `WinkySoundDriver` (Konami), iopmod version `0x0400` | the game's driver: RPC server `0x80006500`, hosts the CSL contexts, the two BGM stream engines and the voice-clip channel | the EE (section 2) |

SNDCTLTX imports (all via the stub tables): libsd (SetParam, Get/SetSwitch,
SetAddr, SetCoreAttr, VoiceTrans, VoiceTransStatus, ClearEffectWorkArea,
SetTransIntrHandler, SetSpu2IntrHandler, StopTrans), modhsyn 4/5/6/8/10/
12-15/18, modsein 7/11/12/16, modmidi 4/5/6/14/15, sysmem, intrman, loadcore
(FlushDcache), sifcmd, sifman, stdio, thbase, thsemap, timrman. It does
**not** import cdvdman or ioman: **the IOP never reads the disc for sound.**
Everything (music, banks, voice clips) is read by the EE and pushed over
SIF DMA.

### Driver internals (IOP)

* `_start` 0x51c: CreateThread(0x48c, prio 30) -> sceSifRegisterRpc(
  `0x80006500`, handler 0x0, receive buffer 0x2a10) -> sceSifRpcLoop.
* Two CSL contexts (Sony Component Sound Library): `0x2a58` for the input
  modules (modmidi + modsein, 33 ports of 1032-byte input buffers at
  0x2db0) and `0x2a70` for modhsyn (33 ports, 1368-byte port records at
  0xfbf8; byte +0/+1 of a record = the config pair from the init request,
  +2 = bank type 0/1, see 0x10/0x16).
* Tick: a hardware timer (timrman AllocHardTimer(4,16,1), compare 66, mode
  344) wakes thread 0x1568, which calls `sceMidi_ATick(0x2a58)` then
  `sceHSyn_ATick(0x2a70)`. sceHSyn_Init/sceMidi_Init get interval 4167 us,
  i.e. a **240 Hz** sequencer tick.
* BGM streams: two records of 128 bytes at IOP 0x1cff8 (section 3), each
  with its own thread (0x1c88) and semaphore.

## 2. RPC server 0x80006500 (WinkySoundDriver)

### Function number and transport

EE side: generic sender `0x002fdbd0(fno, data, mode)` and ~40 inline
`sceSifCallRpc` sites, all on client `0x0049d700`, receive buffer
`0x0049d6c0`, rsize 64, mode 0 (synchronous) except the upload engine's
0x0c (mode 1). Every call first spins on sceSifCheckStatRpc.

    fno = (len16 << 24) | (cmd << 16)          -- low 16 bits always 0

* `len16` = request size in 16-byte units: 1 (16 bytes), 4 (64), 12 (192).
  **(sure)** The IOP dispatch (0x0) compares the *whole* fno against
  constants `0x0LCC0000`, so the length byte is part of the command and
  a non-zero low half would not match (it answers -1). `ee-runtime.md`'s
  earlier "low 16 bits = argument" was wrong.
* 16-byte commands: the EE stores its 32-bit argument as word 0 of the
  receive buffer `0x0049d6c0` and sends those 16 bytes (`0x002fdbd0` with
  len 1: `*(u32*)0x49d6c0 = data`). The handler reads `req[0]`.
* 64-byte commands: a request block in EE `.bss` (`0x004fd740`...). The
  handlers index the 33 ports / 2 streams by **`req[8]`** (byte 0x20).
* Reply: the handler returns `v0`; the dispatcher stores it at IOP 0x2a00
  and returns the pointer 0x2a00, so the EE receives 64 bytes from IOP
  0x2a00..0x2a3f:

| reply bytes | contents |
|---|---|
| 0..3 | **result** of the command (the only field the EE reads: `lw v0,0x49d6c0` at the end of 0x002fdbd0, and the per-command polls) |
| 4..7 | IOP pointer to the string `"WinkySoundDriver"` (module + 0x2960) |
| 8..11 | `0x400` (driver version 4.00) |
| 12..15 | 0 |
| 16..63 | bytes 0..47 of the request just received (the receive buffer at IOP 0x2a10 starts right after `.data`, and the handlers never write it) |

  The HLE only has to produce word 0; filling 16..63 with the request echo
  and 4..11 with constants makes it byte-exact. Command `0x011f` returns
  without storing, i.e. word 0 keeps the previous result.

### Command table

`req[n]` = 32-bit word n of the request. "port" = modhsyn/modmidi CSL
port (0..32). Results are 1 = OK / 0 = failed unless noted.

| fno | IOP handler | request | semantics | result | EE senders |
|---|---|---|---|---|---|
| `0x0c010000` | 0x610 | 192 B: `req[0]` max VoiceTrans chunk (0x10000), `req[1]` 5, `req[2]` port count (5), `req[4]` SPU address of the stream area (`0x175010`); `req[16+2i]`, `req[17+2i]`: SPU base and config word of port i | init: copies the config, libsd Init, CSL init of modhsyn/modmidi with the 240 Hz tick, starts the tick timer | 1 | init `0x002fddb0` |
| `0x010a0000` | 0x1780 | - | init the two BGM stream engines (section 3) | 1 | init |
| `0x04020000` | 0x76c | `req[4]` IOP addr of an HD, `req[5]` SPU addr of its BD, `req[8]` port | `sceHSyn_Load(port, HD, BD)` for a sequenced (MIDI) bank, + voice-status buffer | `req[5]` / 0 | upload queue (ring cmd 0) |
| `0x04030000` | 0x10cc | `req[1]` total size, `req[2]` bytes done, `req[4]` IOP src, `req[5]` SPU dst | `sceSdVoiceTrans(ch 1, write, src, dst, min(req1-req2, req0_init) rounded up to 64)` and wait: one chunk of a BD upload | `req[5]` | upload queue |
| `0x04040000` | 0x828 | `req[4]` IOP addr of an SQ, `req[8]` = port \| (sub << 8) | `sceMidi_Load(port)` with the SQ as port input, route MIDI channels, `sceMidi_SelectMidi(port, 0)` | 1 / 0 | upload queue (ring cmd 0) |
| `0x01050000` | 0x115c | - | `sceMidi_MidiPlaySwitch(port 0, 1)`: start the MIDI BGM | 1 / 0 | ring cmd 1 `0x00300310`, `0x003026b0` |
| `0x01060000` | 0x1188 | - | `MidiPlaySwitch(0, 0)` (pause) | | `0x003026b0` |
| `0x01070000` | 0x11b4 | - | `MidiPlaySwitch(0, 0)` (stop) | | `0x002feab0`, `0x002ffc60`, `0x003026b0`, `0x00302900` |
| `0x04080000` | 0x11e0 | `req[1]` volume 0..127 | `sceHSyn_SetVolume(port 0, req1*255/127)`: MIDI BGM volume | 1 / 0 | `0x002fcb60`, `0x002fcc80` (MIDI fades), `0x00302530`, `0x00302900`, `0x00303620` |
| `0x01090000` | 0x123c | `req[0]` = port \| (core << 8) | AllNoteOff, AllSoundOff, ResetAllControler on the port; `sceSdClearEffectWorkArea(core)` | 0 | `0x002ffc60` |
| `0x040b0000` | 0x1b64 | `req[4]` IOP addr of the first L block, `req[5]` R block, `req[1]` block size, `req[8]` stream (0/1) | (re)start stream: key off, set SSA of its voices, interrupt handlers, state = start; the thread primes the SPU ring and keys on | 1 | ring cmd 2 `0x00300430` |
| `0x040c0000` | 0x2134 | `req[4]` IOP addr of an L block, `req[5]` R block, `req[1]` block size (0x8000), `req[8]` stream | queue one block pair in the stream's 4-entry ring | 1 = queued, 0 = ring full | stream tick `0x002fd1b0` (no-wait) |
| `0x040d0000` | 0x21e4 | `req[8]` stream | poll: 1 = the next ring slot is free (also kicks the stream thread every 13 polls, a watchdog) | 1 / 0 | stream tick |
| `0x040e0000` | 0x2250 | `req[4]` IOP buffer, `req[1]` size, `req[8]` stream | one-buffer mode: L = buf, R = buf + size/2, block size = size/2; restarts the stream if idle | 1 | no EE sender found (unused) |
| `0x040f0000` | 0x22cc | `req[8]` stream | stop stream: key off, StopTrans, IRQ off, state = idle | 1 | `0x002feb30`, `0x002fec40`, ring 2, ring 21, ring 22 |
| `0x04100000` | 0x958 | as `0x0402` | `sceHSyn_Load` for an SE bank, type 0 | `req[5]` / 0 | upload queue (ring cmd 8) |
| `0x04110000` | 0x12c4 | as `0x0403` | BD chunk upload (same code as 0x03) | `req[5]` | upload queue (ring cmd 8) |
| `0x04120000` | 0x0b04 | `req[1]` vol, `req[4]` SQ, `req[6]` HD, `req[7]` SPU, `req[8]` = port \| (sub << 8) | stop the port if playing, hsyn Load(HD, SPU), midi Load(SQ), SelectMidi, SetVolume: load a sequenced SE/jingle | 1 / 0 | `0x002fed90` |
| `0x01130000` | 0x1354 | `req[0]` port | (re)start MIDI play on the port | 1 / 0 | `0x002fed90` |
| `0x01140000` | 0x13cc | `req[0]` port | stop MIDI play on the port | 1 | `0x002ff0f0`, `0x002ff220`, ring 8/9 |
| `0x01150000` | 0x1438 | `req[0]` port | query: 1 = the port's sequence is playing (modmidi env flag 2) | 0 / 1 | `0x002fed90` |
| `0x04160000` | 0xa2c | as `0x0402` | `sceHSyn_Load` for an SE bank, type 1 | `req[5]` / 0 | upload queue (ring cmd 9) |
| `0x04170000` | 0x12c4 | as `0x0403` | BD chunk upload | `req[5]` | upload queue (ring cmd 9) |
| `0x04180000` | 0xd70 | `req[0]` mode, `req[1]` program, `req[2]` instance id, `req[3]` pan (64 = centre), `req[4]` velocity 0..127, `req[5]` note (section 8), `req[6]` IOP HD, `req[7]` SPU BD, `req[8]` port | **play SE.** mode 0: hsyn Load(port, HD, BD) then a modsein note-on message `{0xa0, prog, note, vel}` + pan for `id`; mode 1: the same message with note 0x3c, no load; mode 2: modsein 16 = stop the SE `id` | the modsein result | `0x002ff370` (mode 0), `0x002ff500`, `0x002ff680`, `0x002ff750` -- all from the per-frame SE logic `0x003041b0` |
| `0x04190000` | 0x146c | `req[0..5]`, `req[8]` port | SE parameter change for `id = req[2]` (modsein 12 and 11: time-volume / time-pan style messages, 12 = message length) **(read; exact field split a guess)** | 0 | `0x002ff750` |
| `0x041a0000` | 0x23d0 | `req[1]` pitch, `req[5]` volume | voice clip: core 0 voice 19 VOLL = VOLR = `req[5]`, PITCH = `req[1]`, KEY ON | 1 | `0x00301db0` (pitch `0x0c99`, volume 12900) |
| `0x011b0000` | 0x2434 | - | voice-clip status: bit 1 = a VoiceTrans is still running, bit 0 = voice 19 is sounding (VOLL != 0 and ENDX bit 19 clear) | bits | `0x002ff960`, `0x00301db0` |
| `0x041c0000` | 0x2498 | `req[1]` size, `req[2]` offset, `req[4]` IOP src, `req[5]` SPU dst | voice clip upload: wait, VoiceTrans(src -> dst, size), SSA of voice 19 = `req[5] - req[2]` | 1 | upload queue (ring cmd 12) |
| `0x011d0000` | 0x24fc | - | voice clip stop: VOLL = VOLR = 0, KEY OFF voice 19 | 1 | `0x002ffac0` |
| `0x011e0000` | 0x1734 | `req[0]` flag | modhsyn 18 with `flag != 0`: a global hsyn mode bit (stereo/mono output **(guess)** -- the EE sends it together with volume changes and the options' mono bit at `0x00492640`) | 1 / 0 | `0x002fcb60`, `0x002fcc80`, `0x00302530`, `0x00302fc0` |
| `0x011f0000` | 0x5a8 | - | debug: printf of IOP memory sizes | (unchanged) | none |
| `0x04200000` | 0x2340 | `req[8]` stream | pause toggle: pause = feed silence from the next block; resume = continue with the queued blocks | 1 | ring 21, ring 22 |

Ports used: 0 = MIDI BGM (dormant, see 4), 0..4 = bank slots whose SPU
regions come from the init table, 6..10 = SE playback ports (the EE sends
`port = bank + 6`, reloading the bank's HD/BD addresses on each mode-0
play), 3 = the MIDI BGM set's bank.

Init configuration (`0x002fddb0`, tables at `0x00441470` / `0x004414b0`):

| port | SPU base | config word | SPU size |
|---|---|---|---|
| 0 | `0x005010` | `0x3040` | 512 KB |
| 1 | `0x085010` | `0x3041` | 160 KB |
| 2 | `0x0ad010` | `0x3041` | 160 KB |
| 3 | `0x0d5010` | `0x3041` | 320 KB |
| 4 | `0x125010` | `0x3041` | 320 KB |
| streams | `0x175010` | | stream n: L ring at `0x175010 + 0x4000 n`, R ring at `+0x1000`, 4 KB each |
| voice clips | `0x175010` | | the clip upload uses the same base (the stream ring of stream 0 is not used while a clip plays, or the clip sits past it; **(guess)**) |

## 3. BGM streaming

**Mechanism: the EE reads D_AUDIO.BIN itself and pushes it.** There is
no CDVDSTM/sceCdSt use for music (CDVDSTM is the movie player's).

EE side, per frame (`0x002fe4d0` -> `0x002fd1b0`, two stream records of
76 bytes at `0x0049be9c`; `0x0049bf34` points at the "current" one):

1. Read: `0x002b2300(dest, slot 27, track, offset, 0x10000)` -- 64 KB of
   D_AUDIO entry `track` (record byte +1) into the stream's EE buffer
   (`0x0049d740 + 0x20000 n`, uncached alias `| 0x20000000`).
2. De-interleave `0x002fd6e0`: the track is **16-byte interleaved stereo**
   (one ADPCM frame L, one R); 32 bytes at a time it copies frame L to
   the L half-buffer and frame R to the R half-buffer (`+0x10000`), 32 KB
   each per 64 KB read. On the way it rewrites the loop flags: a frame
   with flag bit 2 (6 = loop start) is stored with flag & 2 and the read
   offset is remembered as the loop point (record +28); a frame with flag
   bit 0 (3 = end) ends the read so the next read restarts at the loop
   point. **Looping is done by the EE**, by re-reading from the loop
   start; the IOP just plays whatever blocks arrive.
3. Push: when `0x040d` says a slot is free: two `sceSifSetDma` of 0x8000
   bytes (L, then R) from the EE buffer into the next of **four 64 KB IOP
   heap blocks** (allocated by ring cmd 2 with sceSifAllocIopHeap: L at
   block+0, R at block+0x8000), wait for the DMA, then `0x040c` with
   `req[4]` = L, `req[5]` = R, `req[1]` = 0x8000, `req[8]` = n, and
   `0x002fdcb0(0x3fff)` (master volume, every push).

IOP side (thread 0x1c88 per stream, record at IOP 0x1cff8 + 128 n):

| record | meaning |
|---|---|
| +0..+15 / +16..+31 | IOP addresses of the queued L / R blocks (4-entry ring) |
| +32 | flags: bit i = slot i full; 0x10 playing from blocks; 0x20 stop requested; 0x40 first block pending; 0x80 paused |
| +36 / +40 / +44 | write index, queued count, read index |
| +48 / +52 | block size (bytes per channel) / read position in the block |
| +68 | state: 0 idle, 0x1000 init, 0x2000 start, 0x5000 running |
| +72 | SPU half (0/1) being refilled; +76 phase 0x8000 transfer / 0x9000 re-arm |
| +84 / +88 | SPU ring addresses L / R; +92 / +96 voices (20 / 21); +104 DMA channel = core = n |

* Start (`0x040b`): voices 20/21 of core n get SSA = ring, VOL 0x3700,
  PITCH `0x0eb3` (44100 Hz), ADSR 0, the first 4 KB per channel are DMA'd
  in (silence or the first block), the IRQ address is set to the ring's
  middle, KEY ON.
* Each SPU IRQ (handler 0x254c -> semaphore): copy the next 2048 bytes of
  the current block (or of the 4 KB silence buffer at IOP 0x1bff0 when
  nothing is queued) into the half of the 4 KB ring the voice just left,
  patching ADPCM flags so the ring loops (first frame 6/2, last frame of
  the second half 3), move the IRQ address to the other half. When a block
  is used up its slot bit is cleared (the EE's `0x040d` then sees a free
  slot).
* So: 2048 bytes per channel per IRQ = 3584 samples = 81 ms; a 0x8000
  block lasts 1.3 s; the EE keeps up to 4 blocks (5.2 s) queued.

Two streams exist (core 0 and core 1 voices 20/21); ring cmd 24 selects
which record the BGM commands act on. Stream volume (record +4, 0..127)
and the fades (`0x002fcdd0` fade in / `0x002fce80` fade out, states 130 /
131 at record +14) are applied by the EE with `sceSdRemote(SetParam,
VOLL/VOLR of voices 20/21)`, honouring the mono option bit.

## 4. EE command ring and the game actions

Game code does not call the RPC directly: it pushes 32-bit words into a
63-entry ring (`0x002fe590`, ring at `0x0049bd90`, count byte
`0x0049bd87`, `0x002fe610` = free entries) and the per-frame state machine
`0x002fe630` runs one at a time through the 26-entry table at `0x00416350`
(command = top byte; a handler returns when done and pops the word, so
multi-step handlers -- uploads, waits -- span frames; step counter
`0x0049be94`).

| ring cmd | handler | word | action -> RPC |
|---|---|---|---|
| 0 | `0x002ffc60` | `00 00 TT PP` | load a MIDI BGM set: D_BGM.BIN (slot 29) entry `TT & 0x7f` -> HD/BD/SQ uploads (`0x0403`, `0x0402`, `0x0404` on port 3); `0x0107`, `0x0109` first. **Dormant: D_BGM.BIN is not on the disc**, so tracks >= 0x80 never play |
| 1 | `0x00300310` | `01 00 00 PP` | start the MIDI BGM -> `0x0105` |
| 2 | `0x00300430` | `02 00 TT PP` | **start streamed BGM**: D_AUDIO track `TT`, param `PP` (saved at record +0; 0 in every script). Steps: `0x040f`, free and re-allocate the 4 IOP blocks, MVOL 0x3fff, upload silence, `0x040b` |
| 3 | `0x00300b60` | `03 00 TT PP` | stream volume setup after start (libsd remote SetParam on voices 20/21) |
| 4 | `0x00300eb0` | `04 00 00 VV` | BGM volume `VV` (0..127): MIDI -> ring 16 (`0x0408`, `0x011e`); stream -> ring 20 (voice volume via libsd remote) |
| 5 | `0x00300ef0` | `05 ...` | BGM pause / resume (`0x05000002`, `0x05000003`, `0x05000400`): MIDI -> ring 17 (`0x0106`/`0x0105`/`0x0107`); stream -> ring 21 (`0x0420`, `0x040f`, `0x011e`) |
| 6 | `0x00300f30` | `06 00 FF xx` | BGM stop with fade over `FF` frames (`0x06003c00` = 60 frames, pushed before every new BGM): MIDI -> ring 18; stream -> ring 22 (fade, then `0x040f`) |
| 7 | `0x00300f70` | `07 00 00 00` | wait until the fade has finished (record state not 130/131) |
| 8 | `0x00300fb0` | `08 BB II II` | load SE bank: D_SE entry `IIII` into bank slot `BB` (type 0): read [HD, BD, HD], allocate IOP heap for the HD, upload BD in 64 KB chunks (`0x0411`), `0x0410` |
| 9 | `0x00301730` | `09 BB II II` | the same with bank type 1 (`0x0417`, `0x0416`) |
| 10, 11, 13, 14 | | | no-ops (return 1) |
| 12 | `0x00301db0` | `0c 00 GG II` | **voice clip**: VOICE.BIN clip `GG`/`II` (section 6): read, upload (`0x041c`), play (`0x041a`), poll (`0x011b`), lip-sync timers |
| 15 | `0x00302410` | `0f 00 NNNN` | wait `NNNN` frames |
| 16-19 | | | MIDI variants of 4-7 |
| 20-23 | | | stream variants of 4-7 |
| 24 | `0x00303a40` | `18 00 00 0S` | select stream record `S` (0/1) for the following commands |
| 25 | -- | | (table end) |

Who pushes what:

* Script opcode `0x20 0x00 TT PP VV xx` (`0x002f6e00`): BGM. `TT` < 0x80:
  pushes `0x06003c00`, `0x07000000`, `0x0200TTPP`, `0x0300TTPP`,
  `0x040000VV`; `TT` >= 0x80: ring 0/1 instead (dormant). `TT = 0xff`,
  `PP = 0xff` = resume the previous track (saved at `0x0049d6ba`). It also
  marks the track as heard for the Sound Mode (`0x003187d0(0x980 + TT)`).
* Script opcode `0x20 0x04 BB II II` (`0x002f71b0`): load SE bank (ring 8
  for `BB` < 0x80, ring 9 with `BB & 0x7f` otherwise).
* Timeline events (`0x003b9450`, from animation data): type 30 -> BGM
  (`0x003ba8c0`, same pushes, default volume 63 stream / 70 MIDI), types
  16-28 -> SE (`0x003ba610`), 31 -> voice (`0x003baab0`, ring 12).
* Sound Mode menu (script opcode 0xf5, `0x002e7df0`): ring 6, 2, 3, then
  `0x04000064` (volume 100).
* Voice clips: `0x0030cc60`, `0x0039ff70` (ring 12, gated by the voice
  option bit at `0x00492640`).
* SE play / stop / update: `0x002ff330`, `0x002ff500`, `0x002ff0f0`,
  `0x002fed90` (many game call sites) record requests that the per-frame
  `0x003041b0` turns into `0x0418` / `0x0419` / `0x0114`.

### Which track is the title music

The script engine (`0x002de070`, opcode lengths at `0x00415cf0`, handlers
at `0x004158f0`) starts from the script table in the ELF at `0x0044d070`
(30 u32 offsets). Boot takes **entry 1** (`0x002de2ac`: `lw v1,4(v0)`).
Entries 0 and 1 load the first SE banks (`20 04 80 00 00` = bank 0 <- D_SE
0 as type 1; `20 04 03 01 00` = bank 3 <- D_SE 1) and then jump (`01 ab
00` / `01 6a 00`: relative jump) to offset `0x178`, the main flow. The
first music opcode in that flow, after the logo/screen opcodes (0x50,
0x51), is at script offset `0x245`:

    20 00 18 00 3f 00      -> BGM D_AUDIO 24, volume 63

**D_AUDIO 24** (118.2 s, loop 41.16 s..end) is therefore the title music
**(read: static script walk; confirm in an emulator by breaking on
`0x002fe590` with `a0 >> 24 == 2`)**. The same flow alternates 24 and 25
(offsets 0x46f, 0x4b9, 0x641: 25; 0x56d, 0x6ce: 24), so 25 (105.7 s,
quieter) is most likely the main-menu/mode-select music. Track 0 (stored
three times) is played by the campaign scripts in D_SCE (entries 0, 1, 35).
Each D_SCE chapter script plays its own track twice and track 53 (0x35).

## 5. libsd remote (0x80000701) use by the EE

One wrapper, `sceSdRemote(1, cmd, args...)` `0x0028f598`, after
`sceSdRemoteInit` `0x0028f458`. Uses:

| where | calls | purpose |
|---|---|---|
| init `0x002fddb0` | `0x8000` Init; per core: `0x8050` SetAddr(EEA `0x1d00`, `0x1fffff - core*0x20000`), `0x8130` SetEffectAttr(core, mode `0x104` = hall + clear work area, depth 0), `0x8070` SetCoreAttr(EFFECT_ENABLE, 1), `0x8010` EVOL L/R = 0, `0x8030` VMIXEL/VMIXER = `0x7ffff` (voices 0-18 to the effect), VMIXL/VMIXR = `0xf80000` (19-23 dry); then MVOL L/R of both cores = `0x3fff` | mixer setup |
| `0x002fe6b0` / `0x002fe770` | EVOL = 5160 (core 0) / 10320 (core 1) and the VMIX masks above; or EVOL 0 and all 24 voices dry | reverb on / off (scene dependent) |
| `0x002fdcb0(v)` | MVOL L/R of both cores = v | master volume (called with 0x3fff on every stream push) |
| `0x002fcf60` | SetParam VOLL/VOLR of the stream voices 20/21 on core n | stream volume and fades |
| `0x003d7700..0x003d7a20` | `0x80d0` VoiceTrans, `0x80e0` BlockTrans, `0x8100` BlockTransStatus | movie (PSS) audio, outside this driver |

For the HLE these are mixer settings: master volume, per-voice volume of
the stream voices, a reverb send on/off with return level. Everything
else (the VMIX masks, EEA) can be accepted and ignored.

## 6. Data the IOP consumes

* **HD/BD banks (D_SE.BIN).** Every D_SE entry is a pack `[HD, BD, HD]`
  (827 entries) or `[HD, BD, SQ]` (entries 1, 2, 80, 81; 82 has two SQs).
  The third HD is a byte-identical copy of the first (all 827). HD is
  Sony's sound-bank header: chunks `SCEIVers` (16 B: size 0x10, version
  2.0), `SCEIHead` (0x40 B: HD size, BD size, offsets of `Prog`, `Sset`,
  `Smpl`, `Vagi` chunks, 0xffffffff = absent SE-timbre chunk), `SCEIVagi`
  (max index, offsets, then 8-byte records `{u32 BD offset, u16 sample
  rate, u8 loop, u8 0xff}` -- e.g. 32000, 30000, 27000, 24000, 12000 Hz),
  `SCEISmpl` (per-sample: VAG index, velocity range/curves, ADSR1/2,
  pitch/fine tune, pan, volume), `SCEISset` (sample sets: velocity
  splits), `SCEIProg` (programs: split blocks by key range -> sample set,
  program volume/pan). BD = raw PS-ADPCM bodies (starting with a 16-byte
  zero frame). This is the format vgmstream reads as "HD+BD"; modhsyn
  consumes it directly (`sceHSyn_Load(port, HD in IOP RAM, BD address in
  SPU RAM)`).
* **SQ (`SCEIVers` + `SCEISequ` + `SCEIMidi`)**: Sony's MIDI sequence for
  modmidi (format-0/1 MIDI events + loop markers). Only D_SE 1, 2, 80-82
  carry one, loaded with `0x0412` as sequenced SE/jingles; the MIDI BGM
  path (D_BGM.BIN) is dormant.
* **SE play message** (modsein, mode 0 of `0x0418`): program, key,
  velocity, pan, instance id -> modhsyn picks the program's split block
  for the key, its sample set and sample, and starts a voice at the
  sample's pitch (key - root + tune, sample rate / 48000), ADSR from the
  sample, volume = program x sample x velocity x port volume.
* **D_AUDIO.BIN**: section 3.
* **VOICE.BIN** -- now settled:
  * **Index** in the ELF at `0x0040c810`: `u16 groups` (26), `u16
    first[groups + 1]` (0, 128, 256, ... 3328), padding, then at
    `0x0040c850` 3328 records of 8 bytes `{u8 item, u24 size in bytes,
    u32 LSN}`: clip `(g, i)` is `size` bytes at `LSN * 2048` in VOICE.BIN.
    All 26 x 128 = 3328 slots are filled, every clip ends inside the file
    (last end 209 116 480 of 209 117 184) with the flag-1 / flag-7 frame
    pair. Reader: `0x002b1fe0` (valid?), `0x002b20a0` (size), `0x002b2130`
    (read). Clip id = `(g << 8) | i`; the ring-12 word carries it.
  * **Sample rate 37800 Hz** (mono PS-ADPCM): the play command sets voice
    19's pitch to `0x0c99` = 3225 -> 3225 / 4096 x 48000 = 37 793 Hz, and
    the lip-sync timer computes the clip length as `size * 60 / 21680`
    frames, i.e. 21 680 bytes/s = 37 940 samples/s. (37 800 Hz is the PS1
    XA rate; the voice is probably converted from that.)
  * Playback volume 12900 (of 0x3fff) both sides, single voice (19 on
    core 0): a new clip replaces the previous one.

## 7. Native implementation design

The runtime implements server `0x80006500` (and `0x80000701`) as plain C
on top of a small software SPU, and keeps an **IOP RAM model** so the
EE's uploads land where the commands point:

* IOP RAM: a 2 MB byte array. `sceSifAllocIopHeap` (`0x80000003` fno 1)
  = bump/free-list allocator in it; `sceSifSetDma` to an IOP address =
  memcpy into it (the EE side already does this for the sound uploads,
  `0x002fd830`, and the stream pushes).
* SPU RAM: a 2 MB byte array. BD uploads (`0x03`/`0x11`/`0x17`/`0x1c`)
  are memcpy IOP -> SPU. Keeping a real SPU RAM image means the HD's
  `Vagi` offsets (relative to the BD base) and the SSA arithmetic of the
  clip command work unchanged.
* Mixer: 48 voices (2 cores x 24), each `{SSA, current address, PS-ADPCM
  decoder state (s1, s2), pitch (4.12 fixed, 0x1000 = 48 kHz), ADSR
  envelope state, VOLL/VOLR, key-on flag, ENDX flag}` -- exactly the SPU2
  voice model, decoded at 48 kHz with simple (linear or 4-tap) pitch
  interpolation, ADPCM loop flags honoured (flag 6 sets the repeat
  address, 3 jumps to it, 1/7 end the voice). Output 48 kHz stereo; on
  3DS, one ndsp channel fed by a callback (or 32 kHz to save CPU).
  Reverb: optional; a cheap send/return (or none) matches the
  "effect on/off" calls closely enough.
* Streams: do **not** emulate the 4 KB ring and IRQs. Per stream keep the
  4-entry block queue; `0x0c` copies (or references) the L/R blocks out
  of IOP RAM and returns 1 if a slot was free; `0x0d` returns 1 when the
  queue has a free slot; the stream voice pair decodes straight from the
  queued blocks at pitch 0x0eb3 and frees a slot when a block is used up;
  when the queue runs dry it plays silence (as the IOP does). `0x0b` =
  reset queue + start, `0x0f` = stop + flush, `0x20` = pause toggle.
  Volumes come from the libsd remote SetParam on voices 20/21 (the EE's
  fades) and MVOL.
* SE: parse HD (`Prog`/`Sset`/`Smpl`/`Vagi`) once per `0x10`/`0x16` load
  (from IOP RAM at `req[4]`, BD at SPU `req[5]`); `0x18` mode 0/1 = pick
  program `req[1]`, split by key `req[3]`, start a voice with the sample's
  ADSR, pitch from key/tune/rate, volume from velocity `req[5]` and pan
  `req[4]`, tagged with id `req[2]` and port; mode 2 = key off all voices
  with that id. Voice allocation: lowest-priority/oldest steal within 0-18.
* MIDI (`0x02`/`0x04`/`0x05`-`0x08`/`0x12`-`0x15`): needed only for the
  five SQ jingles in D_SE; a minimal SMF-style player at 240 Hz on top of
  the same voice start code. Can be stubbed first (answer 1 to loads,
  0 to "is playing") -- the game polls `0x15` and proceeds when it says
  stopped.
* Voice clips: `0x1c` = memcpy IOP -> SPU and remember SSA; `0x1a` = start
  voice 19 at the given pitch/volume; `0x1b` returns bit 0 while it plays
  (the game's lip-sync and "next line" logic waits on it), bit 1 never
  (transfers are instant); `0x1d` stops it. A native path can bypass SPU
  RAM and decode the clip directly from VOICE.BIN by id.

### What the status word must say

| command | the EE's use of word 0 | HLE answer |
|---|---|---|
| `0x0c01`, `0x0a` | init success | 1 |
| `0x02`, `0x10`, `0x16` | non-zero = loaded (the upload engine stores it) | `req[5]` |
| `0x03`, `0x11`, `0x17` | chunk done | `req[5]` |
| `0x0c` | 1 = block accepted; on 0 the stream tick retries next frame | 1 if a queue slot was free |
| `0x0d` | 1 = may push now | 1 iff a slot is free |
| `0x15` | 1 = MIDI still playing (jingle waits) | 0 when the sequence ended/stopped |
| `0x1b` | bit 0 = clip playing, bit 1 = transfer busy | `playing ? 1 : 0` |
| `0x18` | SE handle / success | non-zero |
| others | ignored or only checked for != 0 | 1 |

Fill bytes 4..63 as in section 2 for byte-exactness.

## 8. Implementation status (ps2rt, 2026-12-01)

Files: `ps2rt/spu2.c/.h` (software SPU2), `ps2rt/sound.c` (servers
`0x80006500` and `0x80000701`), `ps2rt/sound_out.h` (platform sink), hooks
in `boot.c` (init/close), `hw.c` (`rt_sound_vblank` at each vblank) and
`sif.c` (IOP heap with frees). PC: `ygo_pc --wav FILE`.

**Time.** The SPU2 is rendered up to `rt_cycles * 48000 / 294912000` at
every sound RPC and at every vblank; the vblank hands the field's frames
(800/801) to the sink. Commands therefore take effect at their EE cycle,
not at the next field. No host clock: two runs give byte-identical WAVs.

**SPU2 model** (`spu2.c`): 2 MB RAM, 2 x 24 voices; PS-ADPCM decode (the
same arithmetic as `tools/ygo_audio.py`), 4.12 pitch with linear
interpolation (the hardware's 4-tap Gaussian is not modelled), block
flags (bit 2 sets LSA, bit 0 ends: with bit 1 jump to LSA, else the voice
stops and ENDX is set), ADSR with the SPU2 rate rules (one tick per
sample; sustain rate 0x7f holds), fixed VOLL/VOLR (sweep = 0x3fff), MVOL
per core (core 0 into core 1). Not modelled: reverb (EVOL/EEA/effect
attributes are accepted and ignored -- every voice is dry), noise, pitch
modulation, IRQ addresses, VMIX masks.

| part | status |
|---|---|
| `0x0c01`, `0x010a` init | VoiceTrans chunk size from `req[0]`; streams stopped |
| BD uploads `0x03/0x11/0x17`, clip upload `0x1c` | memcpy IOP -> SPU RAM (`min(req1-req2, chunk)` rounded to 64); `0x1c` sets voice 19's SSA = `req5 - req2` |
| bank loads `0x02/0x10/0x16` | remember (HD in IOP, BD in SPU) per port; answer `req[5]` |
| SE `0x18` | mode 0: reload the port's bank, then the modsein note-on. **Field split settled from the IOP code (0xd70) and the traffic**: the message is `{0xa0, prog = req1, note = req5, velocity = req4}` plus `pan = req3` (the boot/decide SE: note 60, velocity 127/119, pan 64); mode 1: note 0x3c (velocity/pan 0, read as 127/64); mode 2: key off the voices tagged with (port, `req[2]`). The HD is read from IOP RAM at play time: program -> every split whose key range (bytes 2..4) holds the note (multi-split programs are layers, e.g. stereo L/R pairs) -> sample set -> samples (velocity range when the set has several) -> Vagi (BD offset, rate). Pitch = rate/48000 x 2^((note - base + prog/split transpose + detunes/128)/12); volume = 0x3fff x vel x prog x split x sample x port volume / 127^5; pan = sum of the four pans around 64, linear L/R; ADSR1/2 from the sample. Voices: 0..18 of both cores, free first, else the oldest |
| `0x19` SE parameter change | ignored (logged once); field split still open |
| BGM streams `0x0b/0x0c/0x0d/0x0f/0x20` | as SNDCTLTX: `0x0b` resets the 4-slot ring and keys voices 20/21 of core n (pitch 0x0eb3, ADSR 0/0) playing silence; `0x0c` fills the slot at the write index (0 if full); `0x0d` = that slot is free; the voices decode straight from the IOP blocks (flags ignored) and free a slot when both channels used it up; empty ring = silence; `0x0f` flushes and stops; `0x20` toggles pause (silence, ring kept). The 0x0b block itself is not played (the IOP primes with silence too). Volumes: libsd remote VOLL/VOLR of voices 20/21 (the EE's fades) |
| voice clip `0x1a/0x1b/0x1d` | voice 19 core 0: VOLL = VOLR = `req5`, pitch `req1`, ADSR 0/0, key on; status bit 0 = VOLL != 0 and ENDX bit 19 clear, bit 1 (transfer busy) never; stop = volume 0 + key off |
| MIDI / SQ `0x04/0x05-0x08/0x12-0x15` | **stubbed**: loads answer 1 (`0x12` still records the port's bank/volume), `0x15` "playing" answers 0. The SQs of D_SE 1/2 (loaded at boot on port 1 by `0x0412` + `0x0113`) are 118-byte controller/NRPN setup sequences with no note-on status byte; **D_SE 80/81 (32 note-ons) and 82 (3) are real jingles** and would need a small SQ player (240 Hz tick on top of `se_note_on`) |
| `0x09` all off, `0x1e` output mode | key off the port's voices / ignored |
| libsd remote | SetParam VOLL/VOLR/PITCH/ADSR1/ADSR2 (entry `core \| voice<<1 \| reg<<8`) and MVOLL/R (`0x0980/0x0a80 \| core`); GetParam (ENVX = envelope); SetSwitch KON/KOFF (`0x15xx/0x16xx`); GetSwitch ENDX; SetAddr SSA/LSA (`0x20xx/0x21xx`). Packet: `fno` = command, word 1 = entry, word 2 = value (`0x0028f598`). Everything else (EVOL, VMIX*, effects, Init, movie VoiceTrans/BlockTrans) answers 0 |

**IOP heap.** `sceSifFreeIopHeap` (server `0x80000003` fno 2) used to be
ignored by the bump allocator, so the streamer's per-track re-allocation
of its four 64 KB blocks ran out of IOP RAM at the second BGM start;
`sif.c` now allocates first-fit over a sorted block list and frees.

**Verification** (`500 4000 / 510 0 / 1600 0008 / 1610 0`, DOWN at
1900/2000, UP at 2100/2200, fresh `--savedir`, 2 400 vsyncs):

* Title BGM: the stream starts at 21.0 s (vsync ~1259). Against
  `ygo_audio.py 24` resampled with the SPU2's own step (3763/4096,
  linear), aligned to the sample and sub-sample (phase 0.56): residual
  **42.3 dB** (24.0 s) and **41.5 dB** (34.5 s) below the signal over
  0.5 s windows, gain **0.4958** = VOLL `0x1fbf`/0x4000. Whole 18 s with
  integer alignment only: correlation 0.984.
* SE: after removing the fitted BGM, 50 ms RMS bursts at exactly the
  press vsyncs: vsync 503 (CROSS on the save prompt) and 1600 (START) =
  D_SE 0 prog 1, ~2 600 RMS decaying over ~400 ms; 1900/2000/2100/2200
  (DOWN/UP in the main menu) = prog 0, ~1 400 RMS for ~150 ms; the
  background between them stays at 10-20 RMS.
* Two runs: byte-identical WAVs (md5 equal).
* Pacing: 18 `0x040c` pushes in 2 400 vsyncs (4 at once, then one per
  ~1.37 s block), with sceSifCheckStatRpc's end-function busy rule.

### Open questions

* `0x19` (SE parameter change) field split and the modsein ordinals 11/
  12/16 -- read the MODSEIN bodies (`irxdis.py MODSEIN --func 0x1254`).
* modhsyn 18 / `0x011e`: confirm it is the stereo/mono switch (it sets a
  global byte at MODHSYN 0xf150 read by its export 27).
* The bank "type" byte (0 for `0x10`, 1 for `0x16`): what modhsyn does
  differently (SE-timbre vs program banks?).
* Ring cmd 3 and the exact fade curves (`0x002fcdd0` / `0x002fce80`):
  linear in 16.16 over N frames; the start/target values come from the
  record (+4 current, +10 target, +8 frames left).
* Where the voice-clip SPU address `0x175010` sits relative to stream 0's
  ring at the same address (both cannot sound at once; check whether the
  game stops stream 0 or uses stream 1 while clips play).
* The title-track answer is from a static script walk; one emulator break
  would confirm it.
