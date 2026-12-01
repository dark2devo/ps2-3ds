# Yu-Gi-Oh! Capsule Monster Coliseum -- disc survey and formats

SLUS-20940 (NTSC-U, Konami 2004). The disc is extracted locally to
`PS2 Files/YGO-CMC/` and is never committed. The tools that read it:

| tool | what it does |
|---|---|
| `tools/ygo_disc.py` | the containers' tables of contents (read out of the ELF), the pack splitter, type guessing; imported by the others |
| `tools/ygo_extract.py` | `--list` / extract entries to `extracted-ygo/<CONTAINER>/NNNN.<ext>`, `--split` packs, writes `summary.csv` |
| `tools/ygo_tex.py` | Q_/q_ sprite sheets and PS2 memory-card .ico textures to PNG |
| `tools/ygo_audio.py` | D_AUDIO.BIN music to WAV (and `--stats`) |
| `tools/ygo_c_check.py` | builds the 3DS app's C ports of the three above (`ygo3ds/source/ygo_disc.c`, `ygo_tex.c`, `ygo_adpcm.c`) on the PC and checks them against the Python, byte for byte |
| `tools/irxdis.py` | IOP module (IRX) parser/disassembler for the sound driver -- `sound.md` |
| `tools/ygo_elf_scan.py` | the EE survey for the recompiler's HLE runtime: syscalls, libraries, SIF RPC servers, hardware registers, VU microcode, threads and interrupts -- written up in `ee-runtime.md` |
| `tools/ygo_vu.py`, `tools/vuemu.py`, `tools/ygo_vu_check.py` | the VU microcode library (module table, decoder, hazard survey), the reference VU interpreter, and the differential tests of the VU -> C recompiler in `ps2recomp/vu/` -- written up in `vu-microcode.md` |

Run them with `python3 -I`. They find the disc at `$YGO_DISC`, or at the
first `PS2 Files/YGO-CMC` above `tools/` (so a git worktree finds the main
checkout's copy).

## The ELF

| | |
|---|---|
| file | `SLUS_209.40`, 3 598 896 bytes, ELF32 LE MIPS, `eabi64 mips3` flags (R5900) |
| compiler | `.comment`: `MW MIPS C Compiler (2.4.1.01)` / `PlayStation2` -- Metrowerks CodeWarrior |
| entry | `0x002790b8` |
| layout | one `PT_LOAD`: file 0x80, vaddr `0x00100000`, 0x36e800 bytes on file, 0x40ab80 in memory (so .bss is `0x0046e800`..`0x0050ab80`). Text and data share one unnamed section; a second unnamed, empty section sits at `0x0050ab80` |
| symbols | none. `.symtab` and `.strtab` are present but empty; there is no `.mdebug`, no stabs, no DWARF. Unlike NFSHP2 there is nothing to name functions by |
| middleware | `Intrinsic Alchemy  v3.0 -0614 (Static/Release)`; 551 `ig*` class-name strings (igTextureInfo, igImageMipMapList, igPsx2VertexStream...) from Alchemy's meta-object system, and the full VU1 microcode entry table (`vu1_entry_TRANS_MVPS`...). Alchemy reads `cdrom0:\ALCHEMY.INI;1`; the IGB loader error text (`igIGBFile::readFile`) is there too |
| other libraries | libpng 1.0.6, zlib (both inside Alchemy), `PsIIlibsdr 2700`, `PsIIlibmc 2710`; IOP image `cdrom0:\IRX\IOPRP271.IMG` |
| sound driver | `cdrom0:\IRX\SNDCTLTX.IRX;1`, which calls itself `WinkySoundDriver` (Konami); with MODHSYN/MODMIDI/MODSEIN/SDRDRV/LIBSD |

### Functions found so far

| address | what |
|---|---|
| `0x002b1470`..`0x002b169c` | file-system init: for each of the 32 slots, builds `\NAME;1` from the name table and looks the file up (`0x0028cb78`, sceCdSearchFile-shaped), keeping LSN/size at `0x00486fd8 + 4*slot` / `+0x88` |
| `0x002b16c0` | `(slot, index) -> size`: `(off[index+1] - off[index] + 2047) & ~2047`, bit 31 of both masked off |
| `0x002b1720` | `(slot, index) -> aux[slot][index]` (the second, run-time table) |
| `0x002b17d0` | queue a read of `(dest, slot, index)` in a 64-entry request table (28-byte records at `0x004870d8`) |
| `0x002b2300` | the same for a partial read `(dest, slot, index, offset, size)`; the music streamer calls it with slot 27 (D_AUDIO) and 64 KB chunks |
| `0x002fd1b0` | music stream tick: 2 stream records of 76 bytes at `0x0049be9c`; byte +1 is the D_AUDIO entry |
| `0x002fe590` | push a 32-bit sound command (top byte = command, low bytes = arguments) into the ring at `0x0049bd90` (64 words, at most 63 queued; count byte `0x0049bd87`) |
| `0x002f6e00`, `0x003ba8c0` | script opcodes that start music (track byte < 0x80 is a D_AUDIO entry) |
| `0x00416040` | a script opcode dispatch table (code at `0x002f6640` copies 12 entries of it) |

## The containers

The D_*.BIN files carry **no header**. Their tables of contents are
in the ELF, next to the name table the loader uses:

    0x00414fb0  char *name[32]      slot -> "D_MAP.BIN", ... ("" = unused)
    0x00415030  u32  *offset[32]    slot -> offset table, or -1
    0x004150b0  u32  *aux[32]       slot -> second table, or -1 (zeros on disc)

An offset table is a list of u32 byte offsets, one per entry, closed by
a sentinel equal to the container's exact file size; entry *i* is
`[off[i], off[i+1])`, equal neighbours are empty slots. Offsets are byte
exact (a few entries end off-sector), the reader rounds sizes up to 2048.
Nothing is compressed: no zlib streams, no LZ.

| slot | name | entries (used) | contents |
|---|---|---|---|
| 0 | D_MAP.BIN | 211 (145) | packs of IGB scenes (maps) |
| 1 | D_MAPUNI.BIN | 3288 (1395) | IGB |
| 2, 17 | D_CHAR.BIN | 198 (173) | Q_ 8-bit character portraits (352x448, 672x448...) |
| 3 | D_SYS.BIN | 219 (167) | system/UI: Q_ and q_ sheets, full-screen 640x448 art, IGBs, memory-card icons -- see below |
| 4 | D_SCE.BIN | 36 (30) | scenario/script data (unknown) |
| 5 | D_BTTFAC.BIN | 94 (94) | Q_ 8-bit battle face sheets |
| 6 | D_EFF.BIN | 368 (72) | IGB effects (+1 q_ sheet) |
| 7 | D_FACE.BIN | 1013 (583) | Q_ 8-bit faces, 144x168 (+ packs of them) |
| 10 | D_BTTUNI.BIN | 401 (315) | IGB battle units |
| 11 | D_MODEL.BIN | 67 (22) | packs: IGB + CSV-like text (`13,1...`) |
| 12 | D_MOJI.BIN | 1 (1) | font, 2 bits/pixel glyph cells (unknown layout) |
| 14 | D_MESS.BIN | 101 (64) | text (unknown encoding) |
| 20 | D_ANM.BIN | 2048 (410) | packs of IGB animations |
| 22 | D_BTTDAT.BIN | 1000 (1000) | packs: unknown records (`11 43 04 a9`...) + IGB |
| 24 | D_CAM.BIN | 184 (69) | packs of IGB cameras |
| 26 | D_BTTF~1.BIN | 2 (2) | IGB |
| 27 | D_AUDIO.BIN | 64 (64) | music, stereo PS-ADPCM, see below |
| 30 | D_SE.BIN | 832 (832) | sound banks: packs of [HD, BD, HD] (Sony `IECSsreV`/`IECSdaeH` = "SCEIVers"/"SCEIHead" header, raw ADPCM body; the third is a copy of the first), or [HD, BD, SQ] for entries 1, 2, 80, 81 (82: two SQs) -- `sound.md` section 6 |
| 31 | VOICE.BIN | 3328 | no offset table in the slot tables, but its own index at `0x0040c810`: 26 groups x 128 clips of mono PS-ADPCM, 37800 Hz, each ended by a flag-1 and a flag-7 frame -- see `sound.md` section 6 |

Slots 15, 16, 18, 19, 28, 29 name D_BTUNIT, D_RBG, D_BITM, D_EVENT,
D_MOVIE and D_BGM, which are not on the disc and have no table; slots
8, 9, 13, 21, 23, 25 are empty strings.

### Packs

Many entries are packs. A pack starts with a table of u32 *self-relative*
offsets: word *k* (at byte 4*k*) points at `4k + word[k]`. Word 0 is the
table's own size and so the first sub-file's offset. The table ends at
that size or at the first zero word. The last target is the end of the
last sub-file; equal targets are empty. Packs nest (D_ANM: pack, pack,
IGB). D_SYS 0 for example is `10 00 00 00 | f4 59 07 00 | 38 7a 0d 00 | 00`:
sub-files at 0x10 and 0x759f8 (= 0x759f4 + 4), ending at 0xd7a40.

`ygo_disc.unpack()` / `walk()` implement this. With it every D_SYS,
D_CHAR, D_FACE, D_BTTFAC and D_CAM leaf has a known type.

### Other magic numbers (not decoded)

* **IGB** (Alchemy binary scene): no magic at 0; the 12-word header is
  entry-buffer size/count, meta-object size/count, object size/count,
  memory size/count, meta-field size/count, then `0x0000fada`, then
  version 6 with flags `0xa0000000`/`0xe0000000`. Self-describing (meta
  object names inside).
* **PSS** movies (MOVIE/MOV000-016): MPEG-2 program stream (`00 00 01 ba`),
  Sony PSS.

## Q_ and q_ sprite sheets (textures)

All 2D art is in one small format, "Q_" for 8 bits per pixel and "q_"
for 4. Decoded by `tools/ygo_tex.py`; verified visually.

    +0x00  "Q_" or "q_"
    +0x02  u16   n images
    +0x04  n x { u32 pixel offset (from the sheet start)
                 u32 placement: low byte = palette number; the rest is
                     the image's place in GS memory / the atlas
                 u16 width, u16 height
                 s16 anchor x, s16 anchor y   (320,224 = centre of a
                     640x448 screen; big pictures split into strips use
                     it to put them back together) }
    then   u32   colour count
           u16[] palettes, PSMCT16: R = bits 0-4, G = 5-9, B = 10-14
    then   pixels, linear rows. Q_: one byte per pixel, one 256-colour
           palette. q_: 4 bits, low nibble = left pixel; palette n is
           colours 16n..16n+15.

Colour 0 of each palette is the key colour (pure green `0x03e0`, or cyan
`0x7fe0` / blue `0x7c00` in some 4-bit palettes); `--key` makes it
transparent. Wide or tall pictures are split: the main-menu buttons are
256x16 top and bottom strips (anchor y 16 and 0).

## Memory-card icon

`IRX/ICON.SYS` is **not** the game's: it is Sony's network-configuration
icon.sys (title `あなたのネットワーク設定ファイル`, icon `SYS_NET.ICO`),
shipped with the IOP modules. The game builds its own save at run time
(`/BASLUS-20940/icon.sys`, ELF strings `yugi1.ico`, `yugi2.ico`,
`yugi3.ico`; no `PS2D` template in the ELF). The three .ico files are
**D_SYS.BIN entry 31**, a 3-file pack; the three are byte-identical
(0x13a40 bytes each): magic `0x00010000`, 4 animation shapes, texture
type 0x0f (RLE-compressed), 1203 vertices. Their 128x128 RGB5A1 texture
(a Millennium Puzzle atlas) decodes with `ygo_tex.py --ico`.

## Music: D_AUDIO.BIN

64 entries; each is one headerless track of raw SPU2 ADPCM.

* **Stereo, 16-byte interleave** (one frame left, one frame right). Every
  track's loop-start flag (6) and end flag (3) sit on two consecutive
  frames, one per channel. Decoding with the predictor carried per
  channel, the jump at frame boundaries is the same as inside frames
  (ratio 1.00) only for this split; mono, or 0x800..0x4000 blocks, give
  1.10.
* **44100 Hz.** SNDCTLTX.IRX programs the stream voices with
  `sceSdSetParam(..|SD_VP_PITCH, 0x0eb3)` (`.text` 0x1918; VOLL/VOLR are
  14080 at 0x18d4/0x18f4). The nine identical placeholder tracks
  (19-21, 54, 55, 59-63) come out at exactly 10.00 s at this rate.
* All data frames carry flag 2; the loop-start frame pair carries 6 and
  the end pair 3. Loop starts are sector-aligned. The non-looping cues start with
  at least 64 all-zero frames. The tail after the end flag is zero padding.
* The game streams 64 KB at a time (`0x002b2300` from `0x002fd5e0`),
  de-interleaves it on the EE and pushes 32 KB per channel to the IOP;
  `sound.md` section 3.

`ygo_audio.py --all --stats`: every track is non-silent with sane levels
(RMS 3200-7900, peaks near full scale), 6.9 s to 181 s. Tracks 0, 4 and
36 are byte-identical (117.7 s, loop 5.04 s..end), as are the nine
10-second placeholders (RMS 228).

## D_SYS.BIN catalogue (identified entries)

| entry | contents |
|---|---|
| 0, 10 | q_ monster-name plates (156 images, 192x32) |
| 1, 2, 7, 11, 12, 14, 15 | q_ UI: attribute/type labels, symbol creation, etc. |
| 3 | q_ fusion/evolve menu labels |
| 13 | Q_ small icons |
| 24 | **title logo**, Q_ 640x448, keyed (logo + "(c) 1996 KAZUKI TAKAHASHI") |
| 25 | **"Push the START button"** + glint, q_ (272x48, 224x48) |
| 26, 27 | Konami boot logos, 640x448 |
| 28, 29, 59, 61, 64 | full-screen backgrounds 640x448 |
| 31 | memory-card icons (3 x .ico) |
| 32 | logo on black, bottom-left (640x448) |
| 33-54 | loading screens: one character each with logo, 640x448 |
| 58 | Japanese copyright screen (Shonen Jump / Yu-Gi-Oh! kanji logo) |
| 62 | "Coming 2004" advert |
| 63 | warning/notice text screen |
| 66 | q_ "Intermission Entrance Hall" menu (Manage Monsters, Shop, Config, Save Data, Next Area, Return to Title Screen) |
| 69 | blue hieroglyph wall, 512x512 + 256x512 strips (768x512 together) |
| 71 | q_ Manage Monsters screen |
| 74 | blue band 512x160 |
| 79 | Yugi portrait with mouth sprites (640x448 + 16x16s) |
| 112 | **main menu buttons**, q_, 48 images. 0-15: the normal buttons as top/bottom strip pairs (256x16, anchor y 16 then 0) in the order Campaign Mode, Free Battle Mode, Versus Mode, Sound Mode, Options, Load, New Game, Continue (the last two 192 wide); 16-31: the same highlighted (a wider, brighter plate, palette 2); 32-39 and 40-47: the labels alone, small and large, glowing on black (palettes 1 and 3) |
| 113 | Config screen labels |
| 115 | Shop screen |

## Open questions

* Which D_AUDIO entry the title screen plays: **24**, from the boot
  script's main flow (`sound.md` section 4, "Which track is the title
  music"); 25 is most likely the menu. Static reading, to be confirmed
  in an emulator.
* Which background the title and main menu draw behind the sprites (the
  title may be a 3D IGB scene: D_SYS 23 is a pack of IGBs just before
  the logo). Candidates for the menu: 59, 61, 64, 69.
* Bits of the Q_ placement word other than the palette number.
* D_MOJI (font), D_MESS (text), D_SCE (scripts), D_BTTDAT records,
  the D_MAP pack tails (`0xffffffff`, `0x9897173f`...).
* What fills the aux tables at `0x004150b0` at run time.
