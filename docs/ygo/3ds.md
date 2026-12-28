# Yu-Gi-Oh! CMC on the New 3DS

The recompiled `SLUS_209.40` (ps2recomp) on the HLE runtime (`ps2rt/`), the
GS software model (`gs/`) and the recompiled VU microcode, built with
devkitARM into the `ygo3ds` app. In Azahar it boots, shows the memory-card
screens, creates the system save data, and reaches the Konami logo, the
title screen and the main menu (Load / Campaign Mode / Free Battle Mode),
pictures matching the PC runner's. Everything is correct and very slow:
the software GS is 85-94 % of the time. Sound plays through ndsp (in
bursts, at this speed).

## Build

    tools/build_ygo_cia.sh          # libygo.a, the .3dsx and the CIA

or by hand (`DEVKITPRO=/opt/devkitpro DEVKITARM=$DEVKITPRO/devkitARM`):

    make -C platform/3ds-ygo -j16   # build-ygo/3ds/libygo.a
    make -C ygo3ds                  # links it when it exists
    make -C ygo3ds cia MAKEROM=... BANNERTOOL=...

`platform/3ds-ygo/Makefile` regenerates the C like the PC runner's
(ps2recomp needs `PS2 Files/YGO-CMC/SLUS_209.40`; the generated C and the
objects stay in `build-ygo/`, never committed) and archives the generated
EE and VU code, `ps2rt/`, `gs/`, the VU runtime and the platform layer
into one `libygo.a`. `ygo3ds/Makefile` adds it (and `-DYGO_HAVE_GAME`) when
the archive exists; without it the app is the old title-screen viewer.

| | |
|---|---|
| compiler | devkitARM GCC 16.1, `-march=armv6k -mtune=mpcore -mfloat-abi=hard`, ARM mode |
| flags | EE code `-O2` (recomp_010.c: 323 KB of .text at -O2, 320 KB at -O1, 283 KB at -Os -- -O2 costs nothing in size); VU code `-O2` (3.9 MB vs 1.5 MB at -Os; it is per-vertex work and the memory mode has room); `gs/` `-O3` (5 % faster than -O2 on the PC); runtime `-O2` |
| clean build | 3 min 10 s with 16 jobs (generation, 74 EE files, 145 VU files, runtime) |
| size | libygo.a .text 23.0 MB; ELF .text 24.3 MB, .data 7.6 KB, .bss 10.8 MB (8 MB of it the GS VRAM); .3dsx 24.3 MB; CIA 11.6 MB (makerom compresses the code) |

The code fits: the CIA's exheader asks for the 178 MB mode
(`SystemModeExt: 178MB`, `meta/app.rsf`), which loads the whole 29 MB image
and leaves ~100 MB for the heap. P3P3DS shipped 44 MB of code as a .3dsx
(98 MB region under Azahar); this build is half that, and a single
`bl` reaches across all of it (+-32 MB), so no long-call veneers are needed.

`SELECT` held at boot starts the title-screen viewer instead of the game.

## Platform layer (`platform/3ds-ygo/`)

* **Coroutines** (`coro_arm.s`, `coro_3ds.c`): one per EE thread, as
  `ps2rt/rt_platform.h` asks. A hand-written ARM switch stores r4-r11, sp,
  lr and d8-d15 (26 words) of one context and loads the other's; a fresh
  coroutine starts in `rt_coro_start` with its `rt_coro` in r4. No kernel
  call per switch: libctru threads with handoff semaphores would cost two
  SVCs and a reschedule each time, and ps2rt never runs two coroutines at
  once anyway. Stacks: 4 MB for the main EE thread, 512 KB for the others.
* **FPU**: VFP "RunFast" with round toward zero (FPSCR RMode=3, FZ, DN,
  no traps) -- the EE FPU's chopping and denormal flush, and no VFP11
  operation bounces to support code (Horizon has none).
* **Files**: the disc's files from `sdmc:/YGOCMC/` (ps2rt's stdio/dirent
  code works on `sdmc:/` paths unchanged); the memory card in slot 1 is the
  directory `sdmc:/ygocmc_save/mc0` (ps2rt/memcard.c through rt_fs; beside
  the disc folder, not in it, because cdvd.c maps every file under
  `YGOCMC/` onto the virtual disc). An empty card makes the game offer to
  create its system save data; A answers yes.
* **Log**: stdout goes to `sdmc:/ygocmc_log.txt` (ps2rt's log, the
  memory report, a speed line per second) through a 256 KB ring in memory
  that a thread of its own writes to the SD card every 100 ms
  (`log3ds.c`): printf never waits for the card. stderr stays the
  bottom-screen console. Only with `log=1` in the config file; without
  it there is no log at all (the text is dropped, the SD card is not
  written), because making the file 4 MB long at boot took 12-18 s on the
  console every time (runs 35-37).
* **Clock**: `svcGetSystemTick` (268 111 856 Hz), handed to ps2rt as
  `Ps2rtConfig.clock` for the time split.
* **GS on the GPU** (default; `gs.md`, "The PICA200 back end"): the
  primitives are drawn by citro3d into off-screen targets and, once per
  game frame, composed onto the top screen (`gs_pica.c`); no readback.
  R held at boot, or `gs=sw` in `sdmc:/ygocmc_config.txt`, keeps the
  software GS below. The config file also takes `vsyncs=N` (stop there)
  and `shots=V1,V2,...` (`sdmc:/ygocmc_shot_VVVVV.ppm` of the presented
  picture, either GS), for unattended runs. The vertex arena has two
  segments of 1.5 MB (49 152 vertices each; 16-bit indices address one):
  when the first fills, the vertex buffer is switched to the second in
  the same frame. Only when both are full, or the index arena or the 1 MB
  GPU command buffer is nearly full (a screen of ~5 500 batches a frame
  overflowed it once), is the citro3d frame ended early and a new one
  begun ("splits" in the speed log): the GPU finishes what was drawn,
  and everything after is set up again from scratch (target and depth
  buffer, scissor, depth/alpha test, blending, combiner, textures). The
  first 16 splits are logged with their cause,

      gspica: frame split (vertex arena full: 98301 vertices, 140022 indices, command buffer 51234 of 262144 words)

  On hardware, splits (one segment then) came in the heavy 3D frames
  between Entrance Hall and the Area 1 arena, where the user once saw the
  screen blink white with a white triangle on a dark background. Not
  reproduced: the split path keeps all the state as far as can be seen,
  and the game itself fades that scene through white (vsync ~6340-6370 on
  the PC: a white 640x448 strip of two triangles, alpha rising to 0x80,
  over the arena). If it comes back, whether the log shows a
  `frame split` there tells the two apart.
  Run 8 caught it with the tap dump: not a split but the present
  (`gs.md`, "The white triangle").
* **Render resolution** (`res=native`, the default): the render targets
  are 512x256 and the GS's 640x448 frame is drawn into them at
  0.5 x 240/448, i.e. at the 320x240 the picture area shows, pixel for
  pixel (the present samples texel centres; no scaling). `res=full` is the
  earlier 512x512 at 0.8 x 1 (~3.4x the pixels, downsampled at the
  present). The depth buffers are the targets' size. At native size lines
  and points are drawn two GS pixels wide (`gs_hw_set_min_size`) so that
  they still cover a target pixel; sprites are not widened (a column of
  1-pixel sprites then covers each target pixel exactly once).
* **Texture size cap** (`texmax=N`; default 256 with `res=native`, 0 =
  none with `res=full`): a decoded texture wider or taller than N texels
  is box-filtered to half that way before it goes into linear memory
  (once only: 1024 texels stay 512; at 256 the monster names of Select
  Monster, a 1024x512 texture, were unreadable)
  (a 512x512 one takes 256 KB instead of 1 MB). The front end's UVs are
  normalised, so nothing else changes. At native resolution a 512-texel
  texture drawn at its GS size is minified at least 2x anyway (the PICA
  path had no mipmaps then), so the box filter mostly removes shimmer; the cost
  is detail on textures drawn magnified. It is aimed at the Entrance Hall,
  where real hardware ran out of linear memory ("gspica: no 512x512
  texture"). The first four are logged (`texture stored as`).
* **Mipmaps** (on; `mip=0` turns them off): the game's textures of 32x32
  texels and up get mipmap levels down to 8x8 (each texel the rounded
  mean of the four below it, made on the CPU when the texture is made;
  the nearest level is sampled, no blend between two), while more than
  6 MB of linear memory stays free; a third more memory per texture. At
  320x240 the 3D screens' textures are minified a lot (Select Area on
  the PC replay: ~19 texels a pixel over the textured area): without
  mipmaps each pixel reads its texels from a different part of the
  texture in FCRAM, and the GPU took 43-65 ms a frame there on hardware
  (run 10). The GS itself samples level 0 only, so far-away surfaces are
  smoother than on the PS2 and there is less shimmer. Since run 11 only
  3D draws use the smaller levels: each draw with a mipmapped texture
  sets the texture's LOD range (citro3d's `maxLevel`) when it goes to
  the GPU -- all its levels when the triangles' w (1/Q) differs between
  vertices (a perspective projection), level 0 only when w is the same
  at every vertex (screen-space drawing: menus, text, cards, the loading
  screens' art, the dialogue portraits), and the unit is bound again
  only when that changes. No LOD bias. Run 11 had level 1 for the 2D
  drawing too (pixelated menu and save-screen text, blurry art). The
  `gpu time` line counts the textures made with mipmaps and the draws of
  each kind (`mipmapped textures N (draws 3D N, 2D N)`). Untextured draws
  now run with texture unit 0 off.
* **Frames in pieces**: the draws go to the GPU every 12 draws or 6 144
  vertices and before the present (`kicks` in the `gpu time` line), so
  the GPU draws while the GS thread builds the rest of the frame; the
  next frame's begin waits only for the last piece. The `gpu time`
  line's draw time is the GPU's busy time per frame (from citro3d's GX
  queue).
* **Three fields a frame** (`step=auto`, default): when the console falls
  behind, a game frame takes three vsyncs instead of two, so the game keeps
  its speed at 20 pictures a second; `step=0` turns it off (`perf.md`,
  "Three fields a frame").
* **The bottom screen** (on by default, `bottom3ds.c`; v2: only these, the
  game's menus, messages and panels stay on the top screen): in a battle a
  map of the board (terrain, the higher the lighter, blocked squares dark;
  the player's pieces blue, the opponent's red, the Symbols diamonds, the
  cursor a yellow frame), from the game's memory (`board.md`); the memory
  card screens' wall (D_SYS 59) otherwise and behind the map. As the 3D
  board layers them: the square, a move's square (blue) a little smaller on
  it, an attack's (orange) smaller still, so the move's shows round it; an
  SPA's range violet while its target is chosen; the player's start area
  tinted blue-violet while the pieces are placed (`board.md`). The wall is
  at half brightness. **It turns with the 3D view** (L2, R2: `bm_quarter`), so
  the D-pad's up is the map's up; taps follow. **The opponent's reach:** with
  the cursor on a summoned monster of the opponent's, the squares it can go
  to (blue) and attack (orange), worked out as the game does for the player's
  (`board_map.h`). Killed pieces and those of a finished battle are not drawn
  (piece +0x98 bit 0), and with none left, or a Symbol killed, there is
  no map: in the closing talk, at Select Stage and in the Entrance Hall the
  wall. **Menus opened by touch:** when a battle's choice
  (a piece's commands, the turn's menu with End Turn: an empty square
  tapped twice; a Yes/No) opens within 240 vsyncs of a
  tap's A (the cursor's square, or a line of such a menu) or B, it is drawn
  on the bottom screen too, in its middle over the darkened map, as the game draws it
  (`ps2rt_menu_labels`: the lines named from the word sprites of the
  windows made since it opened; text from the messages' buffer). A tap on
  a line writes the game's cursor there (`ps2rt_choice_goto`) and presses
  A; beside the menu, B. Opened by the buttons, it stays on the top screen
  only. **Capability card:** while
  a list of monsters is up on the top screen (Select Monster, Select Enemy
  after a victory, the Shop's Buy and Sell, Build Unit's deck and Capsule
  Stock, the Monster Collection; `ps2rt_card_word`) the highlighted monster's
  card, as the game's Capability page, over the wall, with a smaller chart
  button at its top left. `bottom=0`: the text console. Screenshots write it too, `..b.ppm`.
  **Touch:** a tap on a square moves the cursor there (`ps2rt_cursor_jump`,
  `hle_view.c`, "The battle's cursor": only where the game itself listens to
  the stick, and only to a square a piece may stand on); a tap on the
  cursor's own square presses A while the game listens to the cursor
  (`ps2rt_cursor_live`: no menu over the board). **Attributes' chart:** a
  button at the top left (the Light and Dark icons) shows which Attribute is
  strong against which (Grandpa's words in D_MESS, the icons from D_SYS 13);
  a tap anywhere puts it away. **Test taps:** `taps=V:X:Y,...` in the config.
* **The info panel at the wide screen's edges** (`hle_view.c`, "The info
  panel"): with the whole top screen the highlighted piece's panel moves 80
  to the left (the player's) or right (the opponent's), out of the 4:3 middle.
* **The 3DS's buttons** (on by default, `buttons.c`): the game's pictures of
  the face buttons are redrawn with the letter of the 3DS button that does
  that job, as D_SYS.BIN is read: CROSS A, CIRCLE B, TRIANGLE X, SQUARE Y
  (the disc's rim and face kept, the letter in the picture's lightest colour).
  35 pictures: lone icons and three with their words ("= Map", "= Capability",
  "= Next ... = Close"). `buttons=0`: the PS2's; `--buttons3ds` on the PC.
* **The whole top screen** (on by default): the 3D scenes 400 x 240 with 1.25
  times as wide a view, menus and text 4:3 in the middle; `wide=0` is the 4:3
  picture (`perf.md`, "The whole top screen").
* **More room for textures** (on by default): the GS's memory is 8 MB and the
  game's textures stay in it; `texroom=0` gives them the PS2's 4 MB (`perf.md`,
  "More room for textures").
* **Frame skip** (off by default): `frameskip=1` in the config file
  draws and shows every second game frame; the game itself runs
  unchanged (`perf.md`, "Frame skip").
* **Panics**: the app links with `--wrap=svcBreak`, so a libctru panic
  (`svcBreak`, e.g. a full GPU command buffer) first writes its reason,
  caller, the command buffer's fill and the vsync to the log.
* **Second core** (`threads.md`): `threads=2` in the config file runs
  VIF1 and VU1 on a thread on core 2 (core 1 if core 2 is refused); the
  GIF, the GS front end, citro3d and the present -- the GS stage -- run on
  a third thread (`gsthread=1`, the default): `gscore=1` (default since
  2026-12-11) puts it on core 1 (the system core), `gscore=2` on core 2
  below the VU thread's priority. `vucore=1` puts the VU thread on core 1
  instead and the GS thread (unless `gscore` is given) alone on core 2 (each falls back to the other core if its
  own is refused). Core 1 is the system core: whenever a thread goes
  there the app first asks for `core1limit` % of it
  (`APT_SetAppCpuTimeLimit`; default 80, 89 from 2026-12-13 to
  12-17; 5-89), then 80 if that is refused, and logs `core 1:
  limit N % accepted|refused (0x...), now N %`. More than 80 needs
  `MaxCpu: 0x59` (89) in app.rsf and `pm:app` (perf.md, "Run 29", "Run 30").
  The config line names the placement: `config: gsthread N, gscore N,
  vucore N, core1limit N (VU thread on core N first, GS thread on core
  N first, below the VU thread|alone)`. `gsthread=0` runs the GS stage on the
  main thread while the EE waits for the GS side, as before. With the GS
  thread the speed line reads "main thread: EE+runtime, sound, wait
  (asleep); VU thread (core N): VU, VIF+other, idle; GS thread (core N):
  GS, present, other, idle". The game sees exactly the serial results (the
  screenshots are byte-identical). GPU GS only. Default: `threads=2`
  (run 37 on the console: smooth); `threads=1` is serial, and the speed line then shows
  both: main thread (EE+runtime, sound, GS, present, other wait, idle) and
  VU thread (VU, VIF+other, idle). The serial line's VU and GS columns
  and the VU thread's VU column need `prof=1` in the config file (two
  `svcGetSystemTick` per VU program, GIF transfer and XGKICK, ~1 %
  slower); without it they read 0 and their time is in EE+runtime
  (serial) or VIF+other (VU thread). The main thread's GS column is its
  time in the GS stage less the present either way (with `prof=1`,
  measured; the rest is "other wait"). With the GPU GS, `prof=1` also
  adds a "tex" line: the texture lookups of the second (one per state
  build with a texture), hits at the same place (of them, by block
  generations) and by content, misses by why (new / stale / palette),
  the compares that confirm content hits (count, KB, failed), texels
  converted for the GPU, KB of textures created, and the texture path's
  time by part (lookup, hash, compare, raw VRAM read, convert, create,
  copy) as % of wall time (`gs_hw_set_clock`; `perf.md`, "Textures by
  their own blocks"). `prof=2` adds a "pica" line: the
  PICA back end's callbacks (texture creation, batches, draws, uploads,
  downloads, present) as shares of wall time with their counts, and the
  frames ended early (two clock reads per batch: several per cent), and
  a "gsfe" line: the VIF1 parser on the main thread (threads=2; part of
  EE+runtime), and in the GS front end the IMAGE uploads into VRAM
  (`trx`), the batched PACKED vertex path (`stq`, which includes
  `tex` when it rebuilds the state) and the texture lookups (`tex`,
  including the back end's texture creation) -- `gs_set_prof_clock`.
* **Display (software GS)**: once per game frame (the first DISPFB flip after a frame
  step) `gs_readback_display_scaled` samples the displayed picture at
  320x240 (4:3, pillarboxed) and the host writes it into the top screen's
  BGR8 framebuffer (columns of 240 pixels, bottom-up). No vsync wait: the
  game runs on virtual time.
* **Input**: each vblank, `Ps2rtConfig.pad_read`: A CROSS, B CIRCLE,
  X TRIANGLE, Y SQUARE, START, SELECT, D-pad, L/R L1/R1, ZL/ZR L2/R2,
  Circle Pad the left stick, C-Stick the right stick. START+SELECT quits.
  `sdmc:/ygocmc_input.txt` (ps2rt/pad.c script format) is played on top,
  for unattended runs.
* **Sound**: the SPU2 mixer's 800/801 frames a field (`sound_out.h`) go to
  a ring of four ndsp wave buffers, one field each; a field is dropped
  when the ring is full. No `sdmc:/3ds/dspfirm.cdc`: silent, logged. **Dialogs and the turn's banner:** while a message box,
  a scene's dialog or the turn's banner ("Player Turn", "Enemy Turn": the
  battle's phase, 0x47a8c8, is 5) is up, the bottom screen is shown half
  dark with "Next" in its middle, and a tap anywhere is A (on with the
  talk; the banner skipped). So are a battle's blue messages that wait
  for A: Select Monster's (window at 96, 168: "Select monsters for the
  sortie.", "Select more than 1 monster.") and the battle's (at 80, 100:
  "Select a spot to place your Symbol.", "Select a method of monster
  placement." with Manual / Random place: the tap's A the line under the
  cursor), while the cursor is not read and no choice is open.
* Manual / Random place is drawn on the bottom screen whenever it is open,
  and so is the question that opens by itself when none of the player's
  pieces can do more ("No more of your pieces can accept commands! Do you
  want to end your turn?"); other choices only when opened by a tap there. After Manual place the
  battle's Select Monster list (a choice's controller with lines 56 high,
  ps2rt_place_list) is drawn there too, a line a monster: the line's slot
  (0x4933b0) of the battle's monsters (0x48ff7e, 10 bytes each, the
  monster in bits 6-14 of +0, as 002bd450 reads them; slot 0 the Symbol),
  dim once the slot's piece (the same number) is on the board. (Not the
  collection at 0x492790 / 0x4900b8: that one only matched while the
  sortie was the first monsters owned.) A tap on a line puts the cursor there and is A. The question of a Yes/No ("OK?", "Do you want
  to end your turn?") is shown above its lines; a word sprite left in a
  reused window from the last menu gives way to the newer one. **The
  chart's button** is art/chart_button.jpg (tools/ygo_button_art.py ->
  chart_btn.h: the white taken away, the frame in the dialog edge's
  colours, 18 pixels, on the wall as on the card). **The OK? box** (an
  attack's "Attack OK?", YES, NO: window kind 0x13, no choice controller)
  is mirrored too when a tap's A opened it: ps2rt_okbox reads its rows and
  its cursor (the ▼ sprite's row); a tap on the line under the cursor is
  A, on the other UP or DOWN then A. **The names' bars** at the top (kinds
  0x28 the player's, 0x29 the opponent's) go to the wide screen's edges,
  80 to the left and to the right, as the panels. **Select Area into Select Stage:** the new
  backdrop fades in over the island's scene, its tiles at the 4:3 edges
  with black beside them as transparent as they (gs_pica.c side_black), so
  the scene fades out at the sides too. **The Entrance Hall and its pages**
  (Manage Monsters, Build Unit, Monster Collection) have a scrolling
  backdrop whose tiles go past the screen's edges: the backdrop check
  counts the part of each tile on the screen, so these are 4:3 backdrops
  too, black beside them, and the menus' lines and cards sliding in or
  out stop at the 4:3 edge. **A battle is on** (ps2rt_in_battle: the
  map, the battle's choices, the turn's banner; not the "Next" of a
  scene's talk) only once 002c81e0, the cursor's, has run since Select
  Area's sky last came up (gs_pica_skies): the board and the pieces stay
  in memory after a battle, and 002c81e0 is not called for up to half a
  minute within one (the opponent's turns, a turn's banner).

## Importing a PS2 save (.PSV)

A PS3-format PS2 save goes onto the SD card's memory card with the same
tool as for the PC runner (`bringup.md`, "Memory card"):

    python3 -I tools/ygo_psv.py SAVE.PSV <sdmc>/ygocmc_save/mc0 --force

`<sdmc>` is the SD card's root (Azahar, from WSL:
`/mnt/c/Users/<user>/AppData/Roaming/Azahar/sdmc`). It writes the save's
directory (`BASLUS-20940/`: icon.sys, the icons, `BASLUS-20940`, file0,
file1) with its `.mcmeta` attributes; `--force` replaces a
`BASLUS-20940/` already there, e.g. the empty system data the game
creates on a blank card, so back that up first if it matters. The game
then lists the save under Free Battle -> slot 1 -> Load Data.

## Memory

Measured at boot (`ygo_game_report_memory`, Azahar, New 3DS, CIA):

| | |
|---|---|
| APPLICATION region | 182 272 KB (178 MB mode) |
| image (code+data+bss) | 29 369 KB |
| heap (libctru) | 98 272 KB, 97 122 KB free before ps2rt allocates |
| linear heap | 40 MB (`__ctru_linear_heap_size`), 35.6 MB free |
| left unallocated by libctru | ~15 MB |

ps2rt then takes 32 MB of EE RAM, 2 MB of IOP RAM, the scratchpad, two VU
states, 4 MB + n x 512 KB of coroutine stacks, the SPU2 (2 MB) and the
display buffer; the GS's 8 MB of VRAM is in .bss; the decoded-texture cache
is capped at 8 MB, the GPU texture cache's page copies (`gs_hw.c`) at
8 MB. About 45 MB of the heap stays free at the title. The normal heap is
capped by its 96 MB of address space, so the linear heap (GPU textures:
a 24 MB budget; the vertex arena, the command buffer, the frame buffers)
takes 40 MB out of what libctru would otherwise leave unallocated.

## Running it in Azahar (from WSL)

**Speed bench**: `tools/ygo_azahar_bench.sh [vsyncs] [config lines...]`
installs `ygo3ds/YGO-CMC-3DS.cia`, runs the Free Battle input script
(the imported save, Load Data, Area 1) with threads=2 and `prof=1`, and
prints the mean vsync/s of the menus, Select Area and Area 1 (8400
vsyncs: also the duel). Azahar's tick counter is emulated time, so the
numbers do not depend on the PC. The card's own config, input script,
log and save are moved aside for the run and put back afterwards; the
run's log is `build-ygo/bench/log.txt`. 3feded2, 5100 vsyncs (7.5
minutes): menus 54.5, Select Area 4.33, Area 1 6.75 vsync/s. A cache in
front of `ee_lookup_func`'s binary search was measured with it and not
kept: 4.31 and 6.72 (EE time 32.4 -> 31.7 %).

    azahar.exe -i 'C:\...\YGO-CMC-3DS.cia'        # installs title 0004000009AE9A00
    azahar.exe 'C:\...\content\XXXXXXXX.app'       # boots the installed content

Copy the CIA (and the content .app) to the Windows side first. The disc's
files go to `sdmc/YGOCMC/`; the log appears as `sdmc/ygocmc_log.txt`.
A `timeout` on the WSL side does not stop azahar.exe: end it with
`taskkill.exe /PID n /F`. Azahar's per-title settings
(`config/custom/0004000009AE9A00.ini`) can raise `cpu_clock_percentage`
to get further within a time limit; it changes every speed number.

## What runs (Azahar 2127.0.1, New 3DS mode)

Screenshots: `/tmp/claude-1000/ygo-3ds/` (not committed).

| vsync | screen |
|---|---|
| 1..237 | black (IOP module loads, sound/memory-card init) |
| 238 | "MEMORY CARD slots 1 and 2 / Checking memory card..." on the hieroglyph background |
| ~450 | without a card: "Unable to find a memory card..."; with an empty one: create the system save data (A) -- `BASLUS-20940/` appears on the SD card |
| ~990 | Konami logo |
| ~1300 | title: "Yu-Gi-Oh! Capsule Monster Coliseum / Push the START button" (the black box behind the text is the same GS issue as on the PC) |
| ~1510 | main menu after START: Load / Campaign Mode / Free Battle Mode |

## Measured speed

Azahar is not a 3DS: its tick counter advances with the instructions it
executes (runs are deterministic to the tick), so "seconds" below are
*emulated* ARM11 time, and how much ARM11 work Azahar assumes per second
is a setting (`cpu_clock_percentage`): at 400 % the same build reaches the
title in a quarter of the emulated time. Only the shares and the ratios
between builds carry over to hardware; the absolute numbers do not. No
real New 3DS has been measured.

Default clock (100 %), memory-card check screen (the GS drawing the
full-screen background and the text boxes every frame). "vsync 350" is
the game frame (two fields) after vsync 350; "300..400" the average over
those 100 fields:

| build | vsync 350: s per frame | vsync/s 300..400 | boot to vsync 400 | split at vsync 350 (EE+runtime / VU / GS / readback / present / sound) |
|---|---|---|---|---|
| first boot (run 1) | 2.58 | 0.78 | 277 s | 1.4 / 0.5 / 88.6 / 9.3 / 0.2 / -- % |
| + memory card, sound (run 3) | 2.60 | 0.84 | 269 s | 1.4 / 0.5 / 88.5 / 9.3 / 0.2 / 0.1 % |
| + texture cache, gs/ -O3 (run 4) | 2.06 | 1.06 | 221 s | 1.7 / 0.7 / 87.3 / 10.0 / 0.2 / 0.1 % |
| + early Z, scaled readback (run 5) | 1.99 | 1.11 | 201 s | 1.8 / 0.7 / 94.4 / 2.8 / 0.1 / 0.1 % |

In 293 s of emulated time run 3 reached vsync 425, run 5 vsync 531.

400 % clock, title screen (vsync ~1350, first build): 1.30 vsync/s, EE 0.7-1.6 %,
VU 3.5 %, GS 93-94 %, readback 1.8 %. The whole boot to the main menu
(vsync 1590) took 552 s of emulated time at 400 %.

On the PC (`ygo_pc --profile 100`, -O1, one core of a desktop x86) the
same title screen costs 44.6 ms per vsync before this work: EE 0.6,
VU 1.7, GS 42.2, SPU2 0.04 ms. See `docs/ygo/perf.md`.

## Hot spots

1. **GS rasterisation, 85-94 %** everywhere a picture is drawn. The title
   and menu are Alchemy 3D: 1.5 M primitives in the first 1 700 fields,
   the textured triangles 11.5 pixels each on average, most of them bilinear PSMT8 with Gouraud, fog, alpha
   blend and a Z test; the clears are full-screen sprites (464 M of the
   1.15 G pixels). Per pixel the model interpolates in double precision,
   divides by Q, samples four texels through the swizzle and the CLUT,
   then runs the generic pipeline (alpha test, Z, blend) with two
   swizzled address computations.
2. **Display readback, 2-12 %**: fixed by sampling at 320x240.
3. **VU1, 3.5 %** at the title (every FMAC lane in double precision with
   exact flags).
4. **EE code and runtime, 1-2 %** once the boot is over; boot itself
   (ELF load, IOP modules, file scans) is ~3 s.
5. **SPU2 mixer, 0.1-0.2 %** (1.9 % when nothing else runs): it does not
   need the second core.

## Performance plan

The software GS cannot reach real time on an ARM11: on one desktop x86
core it already needs 37-42 ms for a title-screen field (budget 16.7 ms),
and in Azahar a field of the memory-card screen takes 0.9 s of emulated
ARM11 time. In order of payoff:

0. **Done**: the GS on the PICA200. Boot to the main menu in 176 s of
   emulated time instead of ~2 200 s; the title 6.7 vsync/s (was ~0.33),
   the memory-card screen 29.9 (1.1). VU1 is now 73 % at the title, EE
   13 %, the GS front end and citro3d 12 % (`perf.md`). Next: 3., then 2.
   **3. done** (the VU fast mode, `perf.md`): title and menu 16.4 vsync/s
   (was 6.7), boot to the menu 85 s; VU1 35 %, EE 32 %, GS 28 %.
   **2. done** (`threads.md`, `perf.md` "The second core"): with
   `threads=2` the GS side runs on core 2; title and menu 18.1 vsync/s
   (serial 16.2, same build), +12 %. The GS thread is now saturated (VU1
   37-39 %, GS front end 31-36 %, VIF1 parser 23 %) while the EE waits
   ~83 %: next, split the GS thread (GS front end on the waiting main
   core) and a cheaper UNPACK.
   **Done** (`perf.md`, "Making the GS thread cheaper"): streamed,
   specialised UNPACK; VU registers in C locals; a cheaper GS front end;
   threads=2 now runs VIF1/VU1 on core 2 and the GS front end with citro3d
   on the main thread inside its waits. Title and menu: serial 23.7,
   threads=2 41-42 vsync/s; the main thread is now the busy one.
1. **GS -> PICA200** (the mapping table in `gs.md`): triangles, strips and
   sprites become citro3d draws into PICA render targets keyed by
   (FBP, FBW, PSM); the decoded-texture cache now in `gs_draw.c` (raw
   values, page generations for invalidation) becomes the upload path to
   PICA textures (tiled RGBA8 decoded through the CLUT; T8 is what the
   game uses); depth GEQUAL/GREATER, alpha test, the `(Cs-Cd)*As+Cd` and
   additive blends and fog map directly. The display is then a GX
   display transfer of the front buffer (no readback). Render-to-texture
   and CPU reads of VRAM (local->host transfers, CLUT loads from render
   targets) need a download of the target into the GS model, done only
   when the page generations say a target page is read. This removes
   ~90 % of the time; everything else is then within a factor ~2-3 of
   real time.
2. **Second core**: with the PICA doing the pixels, the GIF/VU side
   (vertex work in the recompiled VU1 code) moves to core 2 (the rsf has
   `CanAccessCore2`), overlapping with the EE.
3. **VU float32 fast path / flag liveness** (`vu-microcode.md`): VU1 is
   the next cost once the GS is gone (3.5 % now, ~35 % after 1.).
4. **Recompiler register caching** (`recomp.md`): EE code is ~1-2 % now;
   it matters only after 1.-3.
5. Smaller software-GS steps if the PICA path is late: float32 or
   fixed-point interpolation (not bit-exact against the PC model, so
   behind a switch), span functions specialised per state, a second core
   splitting scanlines.

## Testing on a real New 3DS (speed logs)

Put `threads=2` and `prof=1` in `sdmc:/ygocmc_config.txt`. Every second
`sdmc:/ygocmc_log.txt` gets a `speed last s` line (vsync/s, the main
thread's and the VU thread's time split), a `gpu last s` line (draw
calls) and a `gpu time last s` line from citro3d's frame timers: GPU
drawing time per frame (average and the slowest), the CPU time between
frame begin and end, and "GPU busy" (drawing time over wall time). On
Azahar the GPU numbers are the emulator's own timing; read them on a
console only. A `hw:` line at the start names the console and its free
memory. Tapping the bottom screen outside the map (or with no map: the
logo) writes `MARK n at vsync v`, to tie the numbers to what was on screen;
taps on the map move the cursor.

With `prof=1` a `gst last s` line splits the time of the thread that runs
the GS stage (the GS thread with `threads=2`, else the main thread's
waits) by part, in % of wall time:

    gst last s: gif N upload N vertex N clip N state N tex N draw N gpuwait N present N readback N other N idle N (%; N switches)

`gif` GIF tag parsing and register writes (and the per-register vertex
kicks), `upload` IMAGE data swizzled into the GS memory model
(`gs_trx_write`), `vertex` the batched strip path (`gs_hw_packed_stq`:
the conversion into the arena) and the back end's `draw()`, `clip`
`gs_pica_clip`, `state` state builds (`gs_hw.c`) and the back end's
state apply (citro3d state calls, `be_batch`), `tex` texture lookups,
decoding, conversion and creation, `draw` citro3d draw calls and frame
submission, `gpuwait` `C3D_FrameBegin` waiting for the GPU, `present`
the present, `readback` render-target downloads and uploads, `other` the
rest of the GS thread's busy time (q2 records, platform calls), `idle`
its sleep. The parts are exclusive (one tick read at each switch between
them, at coarse boundaries: a GIF transfer, a strip run, a state build,
a back-end call; never per vertex); `switches` says how many there were
(each costs one `svcGetSystemTick`). Since run 11 the line is followed,
when there were any, by the parts' single stretches of 10 ms or more
(`other` left out: the thread sleeps there):

    gst long stretches: state N (max N ms, at WHERE), draw N (max N ms, at WHERE), ...

`WHERE` is the last of a few labels the code sets (`state build`,
`prep`, `frame begin`, `apply`, `draw`, `kick`, `segment`, `mipmaps`,
`target create`, `depth create`) as it was when the longest one
ended. Steady work is many short stretches; a few long ones are a
blocking call or the thread preempted (run 11's `state` came in steps
of ~55 ms). `prof=2` keeps the per-callback
`pica` line.

The tap used to also write the last 16 presented pictures and per-frame
records to the SD card (the "tap dump", for the white triangle: `gs.md`);
with that fixed and confirmed on hardware it is removed, and the `ring=`
and `bigtri=` keys with it. Run 9 had shown its cost: the 3.6 MB PPM
took ~40 s to write in the background, and the game's own disc reads
(audio streaming from `D_AUDIO.BIN`, 32 sectors) waited 14-23 s behind
it twice (`stall: no vsync`, `slow io: cd read ... 22616 ms`): the SD
card does one request at a time, whichever thread sends it.

Disc and memory-card I/O (`rt_io_begin`/`rt_io_end` in ps2rt/cdvd.c,
timed with the console clock whatever `prof` says): any single call that
takes 100 ms or more writes one line (the first 200),

    slow io: cd read \D_MAP.BIN +0x1a2b000, 1299 sectors: 412 ms at vsync 4180
    slow io: cd open \D_AUDIO.BIN: 130 ms at vsync 4000
    slow io: mc GetInfo : 150 ms at vsync 4100

(`cd read FILE +OFFSET, N sectors`, `cd open FILE`, `sceOpen`/`sceRead`
for files opened by name, `mc OP NAME` for memory-card calls). With
`prof=1` each speed report also gets, when there was any I/O,

    io last s: disc 12 calls 704 KB 35.2 ms (3.1%), memory card 2 calls 0 KB 4.0 ms (0.4%)

(host time in the calls, and its share of wall time). If the application
is held inside `aptMainLoop` for 100 ms or more (HOME, sleep, a system
applet), `APT: suspended N ms at vsync V` is logged: that time otherwise
shows only as EE+runtime in the speed line.

The disc's host files stay open (up to 8) and unbuffered, so a read of n
sectors is one read call on the SD card (`cdvd.c`). Before, every read of
a different file than the last one reopened it, and stdio's 1 KB buffer
split a 2.6 MB read into ~2 600 file-system requests: free on a PC and in
Azahar, slow on a console's SD card.

**The 17-21 s stalls were the log.** Two stalls with one vsync,
EE+runtime 100 %, sound, GS and the VU thread idle and nothing drawn were
seen on hardware in four of five runs (`hwlogs/`, not committed), around
Free Battle's Select Area, and no `slow io` line came with them. The vsync
and the speed report cannot tell a busy EE from a blocked main thread:
vsyncs come from the EE's virtual clock (`rt_cycles`: 32 cycles per loop
back edge, 200 per syscall, `RT_VSYNC_CYCLES` per field; `sched.c`
`rt_events`), and the report is written from the vsync callback
(`on_frame`) once a wall second has passed, so anything that holds the
main thread outside the GS waits and the sound shows as one vsync and
EE+runtime 100 %. Each of the eight stalls began with the report whose
text took the log file past a 32 KB boundary (offsets 33 515, 65 549 /
33 436, 65 877 / 65 783, 98 566 / 66 114, 98 450 bytes in runs 1, 2, 3
and 5): the write that made the file grow into a new cluster blocked the
main thread for 17-21 s (not every boundary did: the first two to four
after ~40 s of play did, later ones not). Azahar and the PC runner show
nothing like it (Azahar's 3.3 s interval is the first report, the boot).
The log is now written by its own thread (above), and that thread logs any
write of 100 ms or more:

    log: SD write of 812 bytes at offset 32504 took 18120 ms

If the ring (256 KB, ~4 minutes of speed reports) fills while a write
waits, text is dropped and counted (`log: N bytes dropped (ring full)`).
A disc read on the same card may still wait behind such a write: it would
then show as a `slow io` line. Every SD write request costs ~60-110 ms on
the user's card whatever its size (run 9: 48 log writes of 100 ms or more
in ~3 minutes), so the writer now writes every 5 s (or when 64 KB are
waiting) instead of every 100 ms, and with its own offset instead of
`O_APPEND` (libctru's `sdmc_write` asks the file's size before every
append, a second request): at most one log request every 5 s for the
disc reads to wait behind. Once a minute it reports what its writes
cost:

    log: N SD writes in the last 60 s, avg N ms, max N ms, N of them 100 ms or more; file N KB

Since run 10 the file is also made long ahead of the text, so no log
write makes the file grow into a new cluster: when the log opens
(before the game boots) it is made 1 MB longer than the text, and 1 MB
more whenever the text reaches the end. Since run 11 that is a size
change (`ftruncate`, FSFILE_SetSize), not data written (run 11: the
first 4 MB of newlines took 97-98 s); the time is logged (`log: file
reserved to N KB (from N KB) in N ms`). Each write ends with an end
mark, `~~ log: the text ends here (crash or power-off?) ~~`, that the
next write overwrites. The writer writes every 5 s (or at 64 KB)
instead of every second. A clean exit, a fatal error and `svcBreak` cut
the file at the text's end (`ygo_log_sync`, `ygo_log_close`); after a
crash or a power-off the log ends with the end mark, then whatever the
reserved clusters held (at most the last 5 s of text are lost). The
once-a-minute line gives `file N KB (N KB reserved)`. Run 10's one long
stall (a 1.8 KB log write of 9978 ms while a disc read took 9597 ms) was
the card itself stalling, not the log's file growing.

**Leaving core 1 (run 26).** A rerun of run 26 ended in an exception after
`exit (0)`: a kernel panic (BKPT fffe in SVC mode, core 1, the `mcu` module
the process at the time), not in our code. What the exit did wrong: it put
Luma3DS's thread redirection back with the 80 % time limit still set, and
with the redirection on Luma's pm ignores every change of the limit, its own
reset before the next application too. Now the limit is set to 0 first, and
the redirection put back only if it reads back 0 (else it stays off until a
reboot). The log says which (`core 1: at exit ...`). That this was the cause
is likely, not shown: runs 24 to 26 left the same way without a panic.

**Stall watchdog.** A thread above the main thread on core 0 wakes every
250 ms. When there has been no vsync for 1.5 s (outside `aptMainLoop`) it
has ps2rt count every recompiled function entry for one 250 ms period
(`ps2rt_sample_begin`/`_end`: `rt_probe`, which every generated function
already tests on entry, so it costs nothing until then) and logs

    stall: no vsync, 1750 ms since vsync 4385 (now 4385): EE cycles +0, syscalls +0 (last 60 at 002803a0), GS syncs +0, function entries 0; thread 1, pc 0028c860 ra 0018aac8 sp 01ffbe40
    stall:   001a2b40 x51234 (ra 001a2c10)
    ...
    stall: over at vsync 4386, 19340 ms without a vsync

-- the EE's progress during the period (virtual cycles, syscalls and the
last one's number and address, GS-side syncs, function entries), the
running EE thread's last known pc (set at indirect calls only), ra and
sp, the eight most entered functions each with one caller, and (the first
time in a stall) return addresses found on the thread's stack; again every
4 s while the stall lasts (5 per stall, 40 per run). Reading it: function
entries and cycles moving = the EE is busy in game code (the functions
say where); everything at +0 = the main thread is held in host code (the
last syscall, and `slow io` or `log:` lines, say which).

The memory card's `sceMcGetInfo` walked the card's directory (an
opendir and a stat per entry) on every call; the game polls it, ~25 times
around Load Data alone, and each call took ~380 ms of emulated time in
Azahar. memcard.c now keeps the free-cluster count and the formatted
flag until a call that may change the card (open, write, delete,
rename, mkdir, format...). The PC runner's frames, GS dump and card are
byte-identical before and after both changes (Free Battle route to
vsync 4400).
