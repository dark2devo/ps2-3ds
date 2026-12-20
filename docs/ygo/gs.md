# gs -- a Graphics Synthesizer model

`gs/` is a portable C99 model of the PS2 Graphics Synthesizer. It has two
jobs in the Yu-Gi-Oh! port:

1. the **PC reference renderer**: the PC runner (`platform/pc-ygo/`) feeds
   it the GIF packets and privileged-register writes the recompiled game
   and the VU1 microcode produce, and shows `gs_readback_display()`;
2. the **semantic reference for the 3DS back end**: the PICA200
   translation must produce what this produces. The last section maps the
   GS features onto the PICA200.

The core (`gs_mem.c`, `gs_gif.c`, `gs_draw.c`, `gs_display.c`) uses the C
library only (string, stdlib, math) and assumes a little-endian host. There
is one GS, as on the hardware: the state is a global.

## Use

    make -C gs                 # build/libgs.a, the tests, the tools
    make -C gs test            # unit tests + the swizzle cross-check
    make -C gs bench           # fill rates
    python3 -I gs/tests/smoke_scenes.py [OUTDIR]  # the game's art, end to end
    gs/build/gsdump_render DUMP OUTDIR [--frames A-B] [--weave] [--final] [--vram FILE]

API (`gs/gs.h`):

| call | |
|---|---|
| `gs_init()` | reset everything, clear the 4 MB |
| `gs_write_priv(reg, v)` / `gs_read_priv(reg)` | PMODE, SMODE1/2, SRFSH, SYNCH1/2, SYNCV, DISPFB1/2, DISPLAY1/2, EXTBUF/DATA/WRITE, BGCOLOR, CSR, IMR, BUSDIR, SIGLBLID; `reg` is the offset from `0x12000000` (a full address works too) |
| `gs_gif_transfer(path, q, n)` | GIF qwords on PATH1/2/3; a packet may be split over calls (state is kept per path) |
| `gs_gif_kick(path, mem, size, start)` | one whole packet (to the EOP tag) from a ring of qwords: XGKICK on VU1 data memory |
| `gs_write_reg(addr, v)` | one general-register write (what A+D does) |
| `gs_vsync()` | per field: toggles CSR.FIELD, raises VSINT |
| `gs_set_irq_callback(fn, user)` | called with the CSR bits (SIGNAL, FINISH, VSINT, HSINT) that were raised and are not masked by IMR |
| `gs_readback_display(rgba, &w, &h)` | the displayed picture, always 640x448 RGBA8 |
| `gs_set_deinterlace(weave)` | half-height interlaced displays: line doubling (0) or field weave (1) |
| `gs_read_transfer(q, n)` | local->host transfer data after TRXDIR=1 |
| `gs_mem_read/write/addr(psm, bp, bw, x, y)` | direct, swizzled access (tools, tests) |

The VU1 side glues on with one line:

    void vu_xgkick(VUState *vu, uint16_t addr)
    { gs_gif_kick(1, (const gs_u128 *)vu->mem.b, 1024, addr & 0x3ff); }

(`VUState.mem` is a `uint32_t` union; on the ARM11 make sure it is 8-byte
aligned, or copy the packet, before reading it as `uint64_t`s.)

## The dump format (`gs/gs_dump.h`)

A recording of everything the GS receives, replayed by
`gs/tools/gsdump_render`. The header has `static inline` writers
(`gsdump_open`, `gsdump_priv`, `gsdump_gif`, `gsdump_vsync`,
`gsdump_record`) and a reader (`gsdump_check_header`, `gsdump_read`) so
the runner can adopt it as is. Little endian throughout.

    header   char magic[8] "PS2GSDMP", u32 version 1, u32 flags 0
    record   u8 type, u8 path, u16 pad, u32 len, u8 payload[len]

| type | name | payload |
|---:|---|---|
| 0 | `GSDUMP_PRIV` | 16 bytes: u32 reg (offset from 0x12000000), u32 pad, u64 value |
| 1 | `GSDUMP_GIF` | `len/16` GIF qwords sent on `path` (1, 2 or 3; packets may span records) |
| 2 | `GSDUMP_VSYNC` | 0 or 4 bytes (u32 field): a field ends; the replayer reads the display, writes `frame_NNNNN.png`, then calls `gs_vsync()` |
| 3 | `GSDUMP_VRAM` | 4 194 304 bytes: a local-memory snapshot (to start a dump mid-game) |
| 4 | `GSDUMP_REG` | 16 bytes: u32 general-register address, u32 pad, u64 value (a write outside GIF) |

Unknown types are skipped by `len`.

## Local memory

The PS2 has 4 MB; here it is 8 (`GS_VRAM_SIZE`), the upper half for the game's
textures (`perf.md`, "More room for textures"). Block addresses have 15 bits,
the last in bits the PS2 leaves unused: TEX0 bit 19 for TBP (TBW's top bit, 32
and more) and bit 53 for CBP, BITBLTBUF bits 14 and 46. A stream that leaves
them 0 works as before, but for addresses past 4 MB, which no longer wrap to 0.
Dumps hold the first 4 MB (`GS_VRAM_PS2`).

4 MB = 512 pages of 8 KB; a page is 32 blocks of 256 bytes; a block is 4
columns of 64 bytes. The layouts are written from the GS manual's
description (the same arrangement GSdx/PCSX2 encode; this is an independent
implementation):

| PSM | page | block | blocks in a page |
|---|---|---|---|
| CT32, CT24, T8H, T4HL, T4HH | 64x32 | 8x8 | `0 1 4 5 16 17 20 21 / 2 3 6 7 ... / 8 9 12 13 ... / 10 11 14 15 ...` |
| CT16 | 64x64 | 16x8 | 4 wide, 8 high: `0 2 8 10 / 1 3 9 11 / 4 6 12 14 / 5 7 13 15 / 16 ...` |
| CT16S | 64x64 | 16x8 | `0 2 16 18 / 1 3 17 19 / 8 10 24 26 / 9 11 25 27 / 4 6 20 22 / ...` |
| T8 | 128x64 | 16x16 | as CT32 |
| T4 | 128x128 | 32x16 | as CT16 |
| Z32, Z24, Z16, Z16S | as CT32, CT32, CT16, CT16S | | block number XOR 0x18 |

Inside a column the 16 words sit like CT32's 8x2 pixels
(`0 1 4 5 8 9 12 13 / 2 3 6 7 10 11 14 15`). CT16 splits each word into two
16x2 halves (x bit 3 picks the half). T8 and T4 columns are 4 rows: on rows
2-3 of an even column and rows 0-1 of an odd one the word order turns by
half a row, x bit 3 (T8) or bits 3-4 (T4) and y bit 1 pick the byte/nibble.
`gs_mem.c` builds one table per layout (offset inside a page), so an address
is `bp*unit + page*pagesize + table[y][x]`; BP is *added* (a BP that is not
page aligned shifts every block), coordinates wrap at 2048, and T8/T4 have
`BW/2` pages per row. T8H/T4HL/T4HH are bits 24-31/24-27/28-31 of the CT32
word; CT24/Z24 writes keep bits 24-31, which is what lets a game keep an
8H/4H texture in a 24-bit frame buffer's spare byte.

Transfers: host->local in every PSM (24-bit takes 3 bytes a pixel, 4-bit
low nibble first, partial pixels carry over between HWREG/IMAGE qwords);
local->local per TRXPOS.DIR (the copy order matters when the rectangles
overlap); local->host into a buffer `gs_read_transfer` drains, padded to a
qword.

CLUT: a 512-halfword buffer like the hardware's (a CT32 entry is its low
half at `i` and its high half at `i+256`). Loaded at the TEX0/TEX2 write
per CLD (0 none, 1 always, 2/3 always and set CBP0/CBP1, 4/5 when CBP
differs from CBP0/CBP1), for indexed PSMs only. CSM1: 8-bit CLUTs are
16x16 with index bits 3 and 4 swapped, 4-bit ones 8x2, read at the block
CBP; CSM2: one line at (COU*16, CBV) of a CBW-wide buffer. CSA picks one of
16 (CT32) or 32 (CT16) sets of 16 for 4-bit textures; CT16 entries get
TEXA's TA0/TA1/AEM when looked up.

## Prepared textures (`gs/gs_texpack.c`)

The game sends its textures to VRAM again every frame: the Free Battle
run sends 1 372 MB in 68 924 transfers, of 178 different ones (5 MB);
Area 1 ~1.2 MB a vsync. A texture pack holds, for each transfer seen on
PC, the 256-byte blocks it leaves in VRAM, keyed by the hash of its bytes
(the transfer key, `tk_hash`). Every GS address is BP * 256 plus an
offset that depends only on (PSM, BW, x, y), so a transfer's blocks are
the same at any BP. A host->local transfer that comes whole (from 0, 0,
all its bytes in one `gs_trx_write`: `GIF_CHUNK`, 512 KB, in
`ps2rt/gsvu.c`) in CT32, CT16, CT16S, T8 or T4, whose key is in the pack,
is a copy of whole blocks (`qcpy`) and their generations, instead of the
write by pixels; anything else is written as before. VRAM ends up the
same either way.

* Capture: `ygo_pc --tex-capture FILE` appends each such transfer not
  seen yet in the run, checking that it wrote each of its blocks in full
  (formats that leave bytes alone, 24-bit and T8H/T4HL/T4HH, are never
  taken).
* Pack: `tools/ygo_texpack.py OUT CAPTURE...` merges captures by key (a
  key with two different contents is dropped). Game-derived: never
  committed.
* Use: the 3DS loads `sdmc:/ygocmc_texpack.bin` whole at boot if it is
  there (`texpack=0` in the config: not; `texpack=check`: written by
  pixels as well and compared); PC: `--texpack FILE [--texpack-check]`.
  The "gs transfers" line counts the transfers taken from the pack and
  those not.
* Checked: the Free Battle run with the pack: 59 213 transfers taken
  (1 372 MB), none missed, 0 check failures, the frames byte-identical
  (PC); the 3DS screenshots byte-identical. Azahar Area 1: the GS thread
  6 % -> 41 % idle (uploads 56 % -> 24 % of it: the hash and the copy);
  not faster yet, the main thread is the bound (`perf.md`).

The key is the transfer's bytes hashed from fixed seeds (tk_steps), with
the width, height, PSM and BW mixed in at the end (tk_key): any thread
that has the bytes can hash them. The VU thread does, for every IMAGE run
of 256 bytes or more as it passes the GIF data on (R_TKHINT ahead of the
R_GIF record in q2); the GS stage takes that hash for a transfer that run
holds exactly (gs_trx_hint) instead of hashing it on the GS thread. Packs
made before this key (commit e358516's) no longer match: build them again.
A pack hit whose blocks are still in place since the same texture was
put there is not copied again (gs_texpack_unchanged); in Area 1 that is
rare (463 of 59 213: textures take turns in a shared VRAM area).

**Learnt transfers** (`gs_texlearn`, 3DS default 6144 KB, `texlearn=KB`,
0 off). The pack only has what was captured; the duel was not, and sent
~1 900 transfers (27 MB) a second by pixels. A transfer not in the pack is
kept the second time it comes: its blocks are copied out of VRAM after the
write, and it is prepared from then on. The least recently used go first,
but never one used in the last 4096 transfers (a scene larger than the
budget would only copy them round and round). Only shapes that write whole
blocks, each once. The duel's whole run learns 283 transfers; 4 MB hold it.

**Put-off copies** (`gs_lazy`, 3DS default on, `texlazy=0` off). Most
prepared transfers are found in the texture cache by their key, and nothing
ever reads their blocks in VRAM. So a prepared transfer only notes, per
block, where its bytes are (and the generation, as a write would). Whoever
needs the block in VRAM copies it first: `gs_mem_read`/`gs_mem_write`, a
transfer over part of it, a raw texture decode, the display readback. The
texture cache's hash and compare read it where it is. Only with the GPU
back end: the software rasteriser reads VRAM without asking. The "gs
transfers" line gives the KB put off and the KB copied after all.

Checked with `gshw_replay --stream --learn MB --lazy` on the duel (PC dump,
7500 fields): everything handed to the back end hashes the same with
neither, learning, and both, at 3, 4 and 8 MB and two texture budgets.

## Rasterizer

Coordinates are the GS's: XYZ X/Y unsigned 12.4, minus XYOFFSET; pixel
(px, py) is sampled at window point (px, py). Fill rules:

* triangles (and strips, fans): inside, or on a top or left edge (an edge
  is *left* when the interior is to its right, *top* when it is horizontal
  with the interior below); exact 64-bit edge functions, span clipping per
  row;
* sprites: `ceil(x0) <= px < ceil(x1)`, the same for y; UV interpolated in
  32.32 fixed point (the step rounded up, so a 1:1 or 2:1 mapping hits
  texel boundaries exactly); flat, with the second vertex's colour/Z/F;
* lines: the major axis over the same half-open range (the last vertex is
  not drawn), minor axis rounded;
* points: `(ceil(x), ceil(y))`.

Vertex queue: XYZ2/XYZF2 kick, XYZ3/XYZF3 (and PACKED ADC=1) only queue;
strips keep the last two, fans the first and last; PRIM resets it. Flat
shading uses the last vertex. PRMODECONT/PRMODE select the attributes.
PACKED ST stores Q for the next RGBAQ.

Per pixel, in hardware order: texture -> TFX/TCC -> fog -> alpha test
(8 functions, AFAIL KEEP/FB_ONLY/ZB_ONLY/RGB_ONLY) -> depth test
(NEVER/ALWAYS/GEQUAL/GREATER against Z32/Z24/Z16/Z16S, Z clamped to the
format) -> destination alpha test (DATE/DATM on bit 31 or 15) -> blend
`((A-B)*C>>7)+D` (A/B/D from Cs/Cd/0, C from As/Ad/FIX; PABE skips it when
As bit 7 is clear) -> dither (DIMX, 16-bit frames) -> COLCLAMP (clamp or
wrap) -> FBA -> FBMSK -> write; Z written when ZMSK=0 and the tests allow.
Ad of a 24-bit frame is 0x80; of a 16-bit one, bit 15 ? 0x80 : 0.

Textures: every PSM including the Z formats and T8H/T4HL/T4HH; CT24 and
CT16 alpha through TEXA (AEM makes black transparent); wrap REPEAT, CLAMP,
REGION_CLAMP, REGION_REPEAT (`(u & MINU) | MAXU`); nearest or bilinear
(8-bit weights, filtered after the CLUT) chosen by MMAG/MMIN from the LOD
(LCM=1: K; else `log2(1/|Q|)*2^L + K`); mip levels 1-6 from MIPTBP1/2,
nearest level. STQ is perspective-correct (S, T, Q interpolated, divided
per pixel); UV is affine, as on the hardware. TFX: MODULATE `tex*vtx>>7`,
DECAL, HIGHLIGHT `+ vtx.a` (alpha `tex.a + vtx.a`), HIGHLIGHT2; TCC=0 keeps
the vertex alpha.

## Display (PCRTC)

Each enabled circuit (PMODE.EN1/EN2) reads `DW/(MAGH+1)` x `DH/(MAGV+1)`
from DISPFB (FBP, FBW, PSM CT32/24/16/16S, DBX/DBY). They are placed by
DISPLAY.DX/DY relative to each other and merged: circuit 1 over circuit 2
(or BGCOLOR with SLBG=1 or circuit 2 off), alpha = circuit 1's pixel alpha
(MMOD=0, 0x80 = 1.0) or ALP (MMOD=1). Interlaced FIELD mode (SMODE2 INT=1,
FFMD=0) reads a full-height buffer (each field takes alternate lines);
FRAME mode (FFMD=1) a half-height one, line-doubled or woven per CSR.FIELD.
The picture is scaled (nearest) to 640x448. The game uses mode 4 (640x448
NTSC interlaced) with either buffer height (ee-runtime.md section 6).

CSR: SIGNAL (SIGLBLID.SIGID updated through IDMSK), FINISH, LABEL
(LBLID), VSINT from `gs_vsync`; writing 1 clears; RESET clears the paths;
IMR masks the callback.

## Tests

`make -C gs test`: 560 checks in `gs/tests/gs_tests.c`, 1269 in `gs_hw_tests.c`, and
`gs/tests/swizzle_ref.py`.

* swizzle: every layout is a bijection on its page; for every PSM pair
  (169), random data written as A, read and rewritten as B over 4 pages,
  leaves memory unchanged and reads back as A; hand-derived known answers
  (PSMT4 (8,0) is bits 8-11 of PSMCT32 (0,0); T4 (0,2) is bits 4-7 of
  CT32 (4,0); T4 (32,0) is CT32 block 2 = (0,8); T8 (0,4) is CT32 (4,2);
  CT16 (8,0) is the high half of CT32 (0,0); CT16 vs CT16S block order; Z32
  (0,0) is CT32 (32,16); T4HL/HH/T8H/CT24 sharing one word; page and BP
  arithmetic). `swizzle_ref.py` writes the block/column tables out
  literally (as the manual draws them) and compares every address of
  every PSM at three BP/BW combinations with the C, which derives them from
  the rule above;
* GIF: PACKED with PRE and a packet split mid-way, ADC, REGLIST (with the
  odd-count padding), IMAGE, `gs_gif_kick` on a wrapping ring;
* transfers: CT24 upload, T4 upload and local->host back, local->local;
* coverage: a two-triangle square covers exactly its 4x4 pixels; sprites
  at integer and half-pixel edges and reversed; XYOFFSET + scissor; 200
  random convex quads split on a diagonal (no pixel twice, every strictly
  inside pixel once, none outside); tristrip; line; point;
* shading: Gouraud vertex and mid values, flat = last vertex;
* blending: `(Cs-Cd)*As+Cd`, the negative product, FIX, COLCLAMP clamp and
  wrap, C=Ad, subtraction, PABE, FBA, FBMSK;
* tests: ATST + AFAIL KEEP/RGB_ONLY, ZTST GEQUAL/GREATER, ZMSK, Z16 clamp,
  DATE;
* CLUT: CSM1 CT32 with T8 (the bit 3/4 swap), CLD 2/4 (no reload when CBP
  matches) and 1, CSM1 CT16 + TEXA, CSM2, T4 with CSA;
* texture: MODULATE, HIGHLIGHT, DECAL with TCC=0, bilinear (clamped corners,
  mid value), STQ with Q=2, REGION_REPEAT; 16-bit frames (5551, FBA,
  blending with 16-bit Cd); display readback (FIELD, FRAME doubling, ALP
  merge over BGCOLOR), SIGNAL/FINISH/LABEL/CSR clear.

**Smoke scenes from the game's art** (`gs/tests/smoke_scenes.py`, writes
dumps and PNGs to `/tmp/claude-1000/gs-check/`):

* `title`: D_SYS.BIN entry 24 (the 640x448 title logo, 8-bit indices + a
  256-colour PSMCT16 palette) uploaded with IMAGE packets as PSMT8 and a
  CSM1 16x16 PSMCT16 CLUT, drawn by one PACKED SPRITE (PRE, RGBAQ/UV/XYZ2)
  with a game-like XYOFFSET, displayed through a 640x448 interlaced
  DISPFB1/DISPLAY1. The frame buffer, read back through the Python swizzle
  model, is **pixel-exact** against `tools/ygo_tex.py`'s CPU decode. (The
  green is palette entry 0, the colour key: DECAL with TCC=0 draws it.)
* `scene3d`: the same logo minified with bilinear filtering and
  alpha-blended over the clear colour; two Gouraud triangles that cross in
  depth with a Z24 buffer and GEQUAL; a translucent Gouraud tristrip band
  with per-vertex alpha; a PSMT4 checker with a CT32 4-bit CLUT.

## Accuracy notes and gaps

* Not compared against hardware or a real game dump yet: the runner does not
  write dumps yet. The swizzle checks are two independent models of the
  documented layout plus a real-art end-to-end test (a wrong CLUT swizzle
  or T8 layout would scramble the title).
* AA1 (antialiasing) is treated as alpha blending on, no coverage alpha.
* Lines are a simple DDA, not the GS's exact line rule.
* Mipmapping is nearest-level only (no trilinear blend for MMIN 3/5);
  MTBA (automatic mip addresses) is not implemented. LOD uses `log2f`.
* Bilinear uses 8-bit weights (the GS uses fewer bits): last-bit
  differences in filtered colours.
* ZTE=0 (prohibited on hardware) means no Z test and no Z write.
* 8-bit CLUTs ignore CSA. CLUT loads happen at the TEX0/TEX2 write.
* SCANMSK, PRIM.FIX, SMODE1/SYNC timing, EXTBUF/EXTWRITE feedback,
  the GS FIFO and SIGNAL stalls (a second SIGNAL before the CPU clears the
  first) are not modelled. HSINT is never raised.
* Display: DX/DY only position the circuits relative to each other.

Performance (PC, one core, `make -C gs bench`, full-screen 640x448,
process CPU time on a loaded machine): flat sprite with Z write 2.8 ms; T8
sprite nearest 4.2 ms; T8 sprite bilinear + blend 9 ms; Gouraud + Z
tristrip 4.5 ms; textured bilinear tristrip 11 ms; readback 1.4 ms; a
640x448 PSMT8 upload 1.4 ms. A typical 2D frame (two or three textured
layers) fits in a 60 Hz field; heavy full-screen bilinear overdraw does
not. The next steps would be a decoded-texture cache (the same cache the
3DS needs, below) and per-state specialised span loops.

## Mapping to the PICA200 (the 3DS back end)

| GS | PICA200 | how |
|---|---|---|
| triangles, strips, fans | same | direct; X/Y = (XYZ - XYOFFSET)/16 in a 640x448 (or scaled) viewport; Z mapped by the ZBUF format |
| sprites | two triangles | expand on the CPU (4 vertices, UV at the corners) |
| lines, points | none | thin quads; low priority (Alchemy draws triangles) |
| flat shading | none | duplicate the last vertex's colour into all three |
| Gouraud, perspective STQ | yes | STQ: pass S/Q, T/Q per vertex with W=1/Q, or use the PICA's perspective-correct UV with W; UV (affine on the GS) as plain UV |
| scissor | yes | direct |
| depth test GEQUAL/GREATER/ALWAYS/NEVER, ZMSK | yes | Z24 -> D24S8 exact; Z16 -> D16 exact; Z32 loses the low 8 bits |
| alpha test (8 functions) | yes | AFAIL KEEP direct; FB_ONLY = depth write off; ZB_ONLY = colour mask off; RGB_ONLY = two passes (pass: all; fail: RGB mask only) |
| blending `(A-B)*C+D` | `src*sf +/- dst*df` | the common cases map: `(Cs-Cd)*As+Cd` = SRC_ALPHA / ONE_MINUS_SRC_ALPHA, `(Cs-0)*As+Cd` = additive, `(Cd-Cs)*..` = reverse subtract, FIX = constant alpha. GS alpha 0x80 = 1.0: double As in the texture combiner (scale x2) before the blender; Ad cannot be rescaled in the blender, so keep the render target's alpha stored doubled (and halve it when it is read back or sampled) |
| COLCLAMP=0 (wrap) | no | clamp (rare) |
| PABE | no | two passes split by an alpha test at 0x80 |
| DATE | no | stencil: keep a stencil bit equal to frame alpha bit 7 (write it with every colour write), test it instead of the alpha |
| FBA | no | combiner: `a + 0x80` clamped is exact for a < 0x80 (the common case) |
| FBMSK | colour write mask per channel | byte-wise masks direct; other bit masks need a software fallback |
| 16-bit frames (CT16/16S) | RGBA5551 | direct; dithering (DIMX) dropped |
| 24-bit frame + 8H/4H textures in the top byte | no | keep the alpha channel as the 8H store; 4HL/4HH need CPU conversion |
| TFX | texture combiner | MODULATE = tex*vtx with scale x2; DECAL = tex; HIGHLIGHT = tex*vtx*2 + vtx.a (2 stages); HIGHLIGHT2; TCC selects the alpha source |
| fog (per-vertex F) | fog LUT is depth-based | carry F in a spare attribute and lerp in the combiner, or compute on the CPU for sprites |
| CT32/CT24 textures | RGBA8/RGB8 | re-tile (GS swizzle -> PICA 8x8 Morton) on upload |
| CT16 textures | RGBA5551 | TEXA TA0/TA1 not 0/0xff -> RGBA8 |
| **T8/T4/T8H/T4HL/T4HH + CLUT** | no paletted textures | **decode on upload** into RGBA8 through the CLUT; a texture cache keyed by (TBP, TBW, PSM, TW, TH, CLUT contents or a CLUT version, CPSM, CSA, TEXA) and invalidated per 8 KB page by VRAM writes (transfers *and* render-target writes) |
| REPEAT / CLAMP | REPEAT / CLAMP_TO_EDGE | direct |
| REGION_CLAMP / REGION_REPEAT | no | decode the region into its own texture (REGION_REPEAT: `(u & MSK) | FIX`, decoded per texel) |
| nearest / bilinear, mipmaps | yes | MIPTBP levels uploaded as the PICA mip chain |
| texture sizes 2^TW x 2^TH (<= 1024) | 8..1024, powers of two | direct (pad below 8) |
| 4 MB local memory, FBP/TBP aliasing | separate VRAM buffers | the GS VRAM model stays as the backing store for uploads; render targets are PICA buffers keyed by (FBP, FBW, PSM); sampling a render target uses it directly when the formats agree, else downloads it into the model (slow; render-to-texture effects) |
| PCRTC merge, interlace | GX display transfer | circuit 1 only in practice; 640x448 -> 400x240 by the display transfer's downscale (or a 2x horizontal downscale and a crop) |

The model here is the oracle for all of these: a 3DS frame can be compared
against `gsdump_render`'s PNG of the same dump.

## The PICA200 back end (built)

`gs/gs_hw.c` (portable front end, `gs/gs_hw.h`, unit-tested with a mock
back end in `gs/tests/gs_hw_tests.c`) and `platform/3ds-ygo/gs_pica.c`
(citro3d). The 3DS runs the GS on the GPU by default; R held at boot or
`gs=sw` in `sdmc:/ygocmc_config.txt` keeps the software GS, and the PC
runner never installs a back end (its output is unchanged).

* **Where it hooks in**: `gs_vertex_kick` hands each primitive to
  `gs_hw_kick` instead of rasterising; GIF parsing, registers, local
  memory, transfers, the CLUT and the raw decoded-texture cache stay in
  the model. `gs.regs_gen` (bumped by every register write but vertex
  data, and by transfer data) tells the front end when to rebuild its
  `GSHwState`.
* **Targets**: a 512x256 RGBA8 texture in VRAM per (FBP, FBW, PSM), the
  GS's 640x448 drawn at 0.5 x 240/448 -- the 320x240 the top screen's
  picture area shows (`res=native`, the default; `res=full`: 512x512 at
  0.8 x 1.0, three 1 MB buffers in the 6 MB of VRAM beside the top
  screen's target; `3ds.md`), a D24S8 buffer of the same size per ZBP
  attached to whichever target draws with it (with `C3D_FrameBufDepth`,
  which also turns on the frame buffer's depth reads and writes: writing
  `frameBuf.depthBuf` by hand leaves them off, and then every depth test
  passes and nothing is written). The game uses two frame buffers (FBP 0
  and 0x8c, 640x448 CT32, flipped every field) and one Z16S buffer (ZBP
  0x118).
* **Vertices**: window x, y after XYOFFSET, Z / 2^bits -> depth (the
  float24 shader path keeps 17 bits: exact for Z16, close for Z24/Z32),
  STQ as w = 1/Q with S/Q, T/Q (the PICA's perspective-correct
  interpolation gives the GS's per-pixel division; colours become
  perspective-correct too, the GS's are affine), UV as texels. Sprites
  are two triangles, lines and points thin quads, flat shading the last
  colour. Triangles are batched per state: ~22 draw calls a frame.
* **Clipping**: the GS has none -- every vertex lies in its 4096x4096
  primitive space (12.4 X/Y minus XYOFFSET, so the game's window is
  -1728..2368 x -1824..2272 around the 640x448 frame) and the rasteriser
  just scissors -- and the PICA clips only against w and z: x and y go
  to its rasteriser's fixed point as they come (Azahar's software
  rasteriser notes that hardware takes window positions modulo a wrap
  value, and Azahar itself clips x/y exactly, so it cannot show the
  effect). Seen on hardware: a large white triangle blinking during the
  Select Area camera pan (Area 1, then on), one edge a horizontal line
  across the screen, on a dark background. The PC stream of that route
  (`gshw_replay --scan`) has nothing broken in it -- no NaN, no w <= 0,
  no wrapped or saturated coordinate in the pan, every vertex inside the
  primitive space -- but the island's ground is drawn with vertices up to
  ~1 700 GS pixels outside the frame (~1 000 target pixels at
  `res=native`), every frame, so the triangle is the PICA's handling of
  those. Fix (`gs_pica_clip`, `gs/gs_hw_pica.c`, called by `gs_pica.c`
  for every batch and draw): a triangle with a vertex outside the render
  target (|x| > w or |y| > w in clip space) is clipped to it on the CPU
  (Sutherland-Hodgman against the four planes, every attribute
  interpolated in clip space, so the PICA's perspective-correct
  interpolation gives the same values along the cut), the polygon drawn
  as a fan in the triangle's place (draw order kept); triangles wholly
  outside are dropped. What reaches the GPU then lies inside the target,
  as on the GS after the scissor. On the Free Battle route (6 600
  fields, `gshw_replay --clip`): 1.12 M triangles clipped (0.60 M added
  by the fans), 6.48 M of 25.6 M dropped as wholly outside, none left
  unclipped for want of arena room, and no vertex left outside the
  target (`--scan`). The 3DS log counts them on the `gpu time` line
  (`clipped N (dropped N, no room N)`). **The clipping did not remove
  the white triangle** (hardware run 7, below).
* **The white triangle (fixed: the present, see below; confirmed on hardware)**. Run 7 (CIA with the clipping): the same
  white triangle twice in the Area 1 camera pan (the island zoom after
  Area 1 is chosen in Select Area, just before the Select Stage
  backdrop) -- on the darkened scene, one edge a horizontal line across
  the whole width at about mid-height, the third vertex left of centre
  and lower. The log: 0 frame splits, clipping `no room 0`, ~6 800
  triangles clipped and ~43 800 dropped a second. What the PC knows
  about the stream says the triangle is not in it:
  * `gshw_replay --render DIR` (new; `gs/tools/pica_sim.h`) rasterises
    what `gs_pica.c` submits -- the clip-space vertices after
    `gs_pica_clip`, the scissor as `apply()` sets it, the combiner (TFX,
    TCC, the doubled alpha, HIGHLIGHT's second stage, fog from F, the
    `Cs*(1+X)` stage), the alpha test against the doubled reference, a
    float depth buffer per ZBP with the state's test and write, the
    blender's factors and equations, the write mask -- into one target
    per frame buffer, and composes the circuits per present like
    `be_present` (`pica_NNNNN.png`, 640x448). Nearest texels from the
    front end's RGBA8 pictures; the PICA's fill rule and precision are
    not modelled. On the Free Battle route (`freebattle_psv.txt`) its
    frames 4 396-4 530 (the Select Area island, the Area 1 pan and its
    fade, the Select Stage backdrop and the stage model flying in)
    match the PC runner's software-GS frames: mean absolute difference
    2.3 levels (of 255) at 40x28, no 16x16 block more than 40 levels
    brighter than the PC's (one-field offset: `pica_N` is the PC's
    `frame_(N-1)`).
  * `--big FRAC` lists the triangles over FRAC of the scissor area as
    drawn: in the pan (fields 4 380-4 445, FRAC 0.06) only the sky
    backdrop (a 512x256 textured strip) and the black fade quad (alpha
    0..0x80, z GEQUAL); the island is small triangles only.
  * `--render-stats`: per field, w from 1 to ~400, at most 1.36 between
    the vertices of one triangle, |s|, |t| at most ~4 -- nothing near
    float24's range or precision limits.
  * `--check-batch`: no batch index (6 500 fields, 25 M triangles)
    refers to a vertex the front end did not write in that batch.

  So `gs_hw.c` and `gs_pica.c` hand the GPU a well-formed island in
  small triangles; the triangle is made on the GPU side (or by a path
  the PC route does not take). Not explained yet. For the next hardware
  run, the 3DS kept the last 16 presented pictures and logged every
  triangle over 10% of its scissor with its state and GS registers; a
  tap on the bottom screen wrote both out (the "tap dump", since
  removed with the fix confirmed).
  **Run 8 caught it** (tap dump, `hwlogs/run8`, Area 1 duel arena,
  board view, vsyncs 8312-8342): pictures f10, f12 and f14 -- every
  other game frame -- are the whole picture at 0.48-0.49 of its
  neighbours' brightness, plus one flat-coloured translucent triangle
  (top edge horizontal at y = 90 of 240 across the width, third corner
  off the left edge near the bottom). What it is, from the pictures and
  the PC:
  * The game composes the picture from both read circuits: `PMODE 8063`
    (EN1, EN2, MMOD=1, ALP=0x80) on the PC route's 3D scenes, circuit 2
    opaque and circuit 1 (DBY one line lower) at 0x80 over it, the same
    target -- its flicker filter. `be_present` draws them as two quads,
    the opaque one first (`gshw_replay --present-info`, new: each
    present's circuits and display registers).
  * Half brightness everywhere = circuit 1 alone over the black clear:
    the opaque quad is missing.
  * The triangle is the frame's last game draw, the black fade quad
    (`ALPHA 44`, alpha 0, full frame, logged on the next frame: clip
    space x -0.999 / 0.2509, y -0.998 / 0.877, s = t = 0), as the top
    screen's viewport maps it: x 0.2509 -> y 90, x -0.999 -> y 240, y
    0.877 -> 15 pixels left of the picture: its second triangle exactly.
    Its colour (twice the excess over the half picture: (120,120,110),
    (108,108,85), (79,88,64) in f10/f12/f14) is flat and follows the
    target's corner texel (s = t = 0) frame to frame.
  So on those frames the GPU drew the present's first quad with the
  previous draw's vertices -- clip-space positions and texture
  coordinates of a draw into the other framebuffer, with the present's
  state. The CPU wrote the quad's vertices and indices where they belong
  (same arena, after the fade quad; C3D_FrameEnd flushes the whole
  linear heap before the queue runs; C3D_FrameBegin waits for the GPU;
  citro3d clears the post-vertex cache after each draw), and the PC
  model of what `gs_pica.c` submits draws it right, so the carry-over is
  on the GPU at the framebuffer change from a target to the top screen
  in the middle of a command list, the only place where a draw follows
  draws into another framebuffer without the GPU idling in between (a
  frame's first draw comes after a wait). It depends on timing or on
  where the vertices fall, hence every other frame and only for a while.
  **Fix** (`be_present`): the targets' draws are sent as a command list
  of their own before the present (`C3D_FrameSplit`; the GX queue runs
  them to the end before the next list starts), and the circuits' quads
  (and the upload's) are drawn without indices (`C3D_DrawArrays`), out
  of reach of index fetch and post-vertex cache. Neither changes what is
  drawn on the PC (frames and `gshw_replay` hashes unchanged; the present
  is the back end's). **Confirmed on hardware** (run 9: no half-dark
  frames, no triangle). The diagnostics that found it -- the 3DS's ring
  of the last 16 presented pictures written to the SD card on a tap,
  and the per-frame records of draws, circuits and big triangles
  (`ring=`, `bigtri=`) -- are removed (3 MB of linear memory and a
  per-frame cost); the PC tools (`gshw_replay --render`, `--big`,
  `--present-info`, `--check-batch`) stay.
* **VU1 chains drawn by the GPU** (`be_hle`, `gs_pica_hle.v.pica`):
  the batches of a VU1 render chain the VU thread took over
  (`ps2recomp/vu/vu_hle.c`; `docs/ygo/vu-microcode.md`, "HLE chains")
  reach the back end through `gs_hw_hle_hook` as the vertices the VIF
  unpacked (position, normal, colour bytes, S/T/R) plus the chain's
  parameters. `gs_hw_hle_begin` writes PRIM as the strips' GIFtag would
  and makes the state current (`GSHwHleInfo`: XYOFFSET, the Z scale);
  the back end then copies the vertices into an arena of their own (2
  MB), makes strip indices, and draws them with DVLE 1 of the same DVLB
  (no shader code upload on a switch): the position is one 4x4 uniform
  matrix -- the game's (qwords 4..7, or MP * MV from 12..15 and 0..3)
  with the GS viewport (44, 45), XYOFFSET, the target's mapping and the
  Z scale folded in, so clip space is what `be_batch` would have written
  -- the colour is the four infinite lights, ambient, emissive and the
  colour scale (a chain without LIGHT: lights 0, ambient 1), S/T the
  texture matrix (identity without TRANS_MT_NONPROJECTIVE) or, under
  the bool uniform `texgen`, TEXGEN_SPHERICAL's sphere map from the eye
  position and normal; the fog F from the clip w (0 without FOG_LINEAR;
  texcoord1 as for the CPU's vertices). Uniforms are compared with the
  last set: consecutive batches of one object are one draw (Area 1:
  ~4 800 batches a second in ~240 uniform sets). The GPU clips (no
  `gs_pica_clip`), so the clip stage's batches are all taken
  (`vu_hle_clipcheck` 0). Handed back to `gsvu.c` (drawn as the packets
  the chain would have made): strips whose GIFtags differ in the bits
  that count (PRE, PRIM, FLG, NREG, REGS 0..2), not PACKED ST/RGBAQ/
  XYZF2 triangle strips, a parameter the chain reads of exponent 255, or
  a state `gs_hw_hle_begin` refuses (flat shading, UV coordinates, no
  target). Not reproduced: the GS's RGBAQ/ST/FOG registers keep their
  values from before the strips (the packets would leave the last
  vertex's), the 12.4 and integer truncation of X/Y/Z/F, the Z clamp to
  the format's maximum, and the PS2's float rounding (the sphere-mapped
  domes of Select Area differ in a few pixels). `vuhle=0` in
  `sdmc:/ygocmc_config.txt` turns it off.
* **Textures**: `gs_tc_get` (the raw cache, page generations) -> the
  palette or TEXA -> RGBA8 tiled into linear memory, cached per (TBP,
  TBW, PSM, size, a hash of the palette or TEXA); 24 MB budget on the
  3DS, LRU, freed only after the GPU finished the frame. An entry is
  valid at its place while none of the 256-byte blocks the texture
  reads was written since it was made: the transfers and `gs_mem_write`
  keep a write generation per block (`gs_blk_gen`) beside the page ones,
  writes that know only their pages (the software rasteriser, a VRAM
  reset) mark the whole page (`gs_page_cgen`). Otherwise the texture's
  blocks are hashed (two words a block) and compared word for word with
  each candidate's copy of its blocks: every swizzle adds BP to an
  offset that depends on (PSM, BW, x, y) only, so equal blocks decode to
  equal texels wherever they lie -- the game streams its textures
  through the same VRAM every frame, and those re-uploads are found
  again instead of decoded (any PSM; textures up to 4096 blocks, 1 MB).
  Before that hash and compare, a texture whose rectangle (BP, BW, PSM,
  0, 0, its size) the last host->local transfer to BP covered exactly,
  none of its blocks written since, is known by that transfer's bytes:
  `gs_mem.c` hashes each transfer as it comes (`tk_hash`: two lanes of
  multiply-add and xor-shift over 16 bytes, ~3 instructions a word) and
  keeps the last 128 by BP (`gs_trx_key`); an entry decoded from (or
  found again by) such a transfer carries its key, and an equal key is a
  hit with no compare (Area 1: all ~450 content hits a second, 29 MB of
  compares a second gone, the GS thread ~18 % less busy).
  Only the texture's own blocks count: before (whole 8 KB pages) a
  64x64 PSMT8 at a BP that is not page-aligned was keyed by 16 KB, most
  of it other textures uploaded beside it, so it missed every frame
  (`perf.md`, "Textures by their own blocks"). The CPU conversion for
  the PICA (downscale, transparent-texel colours, Morton tiling) is
  `gs/gs_hw_pica.c`, shared with `gshw_replay --pica`. Sizes below 8 are stretched,
  sizes above `texmax` (256 by default) box-filtered down (`3ds.md`),
  alpha-weighted. Fully transparent texels (alpha 0) get the average
  colour of their non-transparent neighbours (8-neighbourhood; alpha
  unchanged): the PICA filters straight colour, and at `res=native`
  most sprites are drawn at half size, so bilinear samples fall between
  texels and an opaque edge texel was mixed with the transparent one's
  own RGB (often a blue colour key in the CLUT) -- a blue fringe on the
  button icons. The alpha test and the blend weights see the same
  alpha as before.
* **Colour and alpha**: the GS's 0x80 = 1.0 alpha is stored doubled in
  the targets; the combiner outputs alpha x2 (MODULATE with TCC x4), so
  SRC/DST_ALPHA and the alpha test (reference doubled) work on GS values.
  TFX: MODULATE tex*vtx x2, DECAL tex, HIGHLIGHT/HIGHLIGHT2 a second stage
  (tex*vtx + a/2) x2. Fog: one stage, c*F + fogcol*(1-F) (GPU_INTERPOLATE),
  F per pixel from a 256x8 ramp on texture unit 1 sampled at texcoord1 =
  (F + 0.5)/256, F a vertex attribute: F changes need no new draw.
* **Blend** `((A-B)*C>>7)+D`, C = As/Ad/FIX as SRC_ALPHA/DST_ALPHA/
  CONSTANT_ALPHA: every (A, B, D) maps onto src*f +/- dst*f except two
  (below); `Cs*(1+X)` (A=Cs, B=0 or Cd, D=Cs) is a combiner stage before
  the blender. The game uses `(Cs-Cd)*As+Cd`, `Cs*FIX+Cd`, `Cs*As+Cd`,
  `Cd-Cs*FIX`, all exact.
* **Display**: PMODE/DISPLAY/DISPFB give one or two textured quads from
  the targets onto the top screen's 320x240 picture area, circuit 2 first,
  circuit 1 blended by ALP (MMOD=1) or its alpha (MMOD=0) -- the game's
  flicker filter (circuit 2 one line down at ALP 0x80) included. No CPU
  readback of the picture.

**What the GPU cannot do (approximated, logged once with `gshw:
approximated:` and counted per primitive in `gs_hw_stats`)**:

| GS | on the PICA |
|---|---|
| `(Cd-Cs)*X+Cd`, `(Cd-0)*X+Cd` (a destination factor above one) | `Cd - Cs*X` / `Cd`: the `+X*Cd` is dropped |
| `Cs*(1+Ad)` (A=Cs, D=Cs, C=Ad) | `Cs` |
| COLCLAMP=0 (wrap; the campaign map uses it with additive blends) | clamped |
| PABE, DATE, FBA | ignored |
| AFAIL FB_ONLY/ZB_ONLY/RGB_ONLY with a real alpha test | KEEP (exact when ATST is NEVER) |
| FBMSK bits that are not whole bytes | the byte is written |
| frame alpha above 0x80 (stored doubled, saturates) | 0x80 |
| 16-bit frame buffers, dithering | RGBA8 target, no dither |
| REGION_CLAMP/REPEAT, mipmaps (MXL > 0) | CLAMP/REPEAT, level 0 |
| F varying across a primitive | F of the last vertex |
| colours across a perspective triangle | perspective-correct |
| rasterisation | the PICA's rules at 0.5 x 240/448 (`res=full`: 0.8 x 1), not the GS's exact top-left rule; lines and points two GS pixels wide at native size |

**Frame-buffer readback.** A target the GPU drew is "dirty": its pages in
local memory are stale. Before the CPU side reads such pages -- a texture
(render to texture), a CLUT load, a local->host or local->local transfer
-- the target is downloaded (GPU finished, then read out of VRAM, scaled
back to GS size, alpha halved); a host->local or local->local transfer
into a target's pages is uploaded into it before the next draw or
present; a target's first contents are uploaded from local memory. Every
case is counted and logged (`gshw: ... read ... download`). **Seen in the
game**: none. From boot through the memory-card screens, the Konami logo,
the title, the main menu and the campaign's first map (PC runner to
vsync 3 400, `gs.gsdump` scanned; 3DS to vsync 2 000): no local->host or
local->local transfer at all, every host->local transfer goes to texture
and CLUT memory above the frame and Z buffers (blocks 0x2bc0 up), no
texture or CLUT is read from FBP 0/0x8c or ZBP 0x118, and the display
only ever shows the two drawn buffers. The 3DS log of that run: 0
downloads, 2 uploads (the two targets' initial, zeroed contents).
