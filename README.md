# Yu-Gi-Oh! Capsule Monster Coliseum for the New 3DS

An unofficial homebrew port of the PS2 game **Yu-Gi-Oh! Capsule Monster
Coliseum** (SLUS-20940, the North American disc) to the New Nintendo 3DS.
It is the PS2 game itself, not a remake: the game's EE program is
statically recompiled to C (`ps2recomp/`), and a runtime (`ps2rt/`) and a
GS model drawn by the 3DS's GPU (`gs/`) stand in for the PS2. It needs your
own disc: the app, the recompiled code and the files on the SD card are all
made from it, and none of them come with this repository.

What you get is the whole game: the story, Free Battle, the Entrance Hall
(Manage Monsters, Build Unit, the collection), the saves, the music and
the voices. On top of the PS2 game:

- The **top screen** shows the game in widescreen, with the monsters' info
  panels moved to the screen's edges. 2D menus keep their 4:3 picture with
  black sides.
- The **bottom screen** shows the battle's board as a map. Tap a square to
  move the cursor there; tap it again to choose it. Attack and SPA targets
  show only the squares they can reach. Tap an empty square twice to bring
  up the menu where you end the turn. The battle's menus (Manual / Random,
  the placement list, the turn menu, Yes / No) show up there too, to be
  tapped. The chart button shows the Attributes' chart.
- Dialogs, the turn banner and the blue messages that wait for A show a
  **Next** button: tap it or press A.
- The game's button pictures show the 3DS's letters.

## What you need

- A **New 3DS, New 3DS XL or New 2DS XL** with custom firmware (Luma3DS)
  and FBI. On an Old 3DS or 2DS it shows a message at boot and stops.
- **Your own PS2 disc** of Yu-Gi-Oh! Capsule Monster Coliseum, SLUS-20940,
  or a disc image (`.iso`) of it. Other discs are untested.
- About **2.1 GB** free on the SD card.
- For sound, `sdmc:/3ds/dspfirm.cdc` (made by the DSP1 homebrew; most
  custom-firmware guides already had you make it).
- A PC with **Windows 10 or 11** (64-bit) and about 5 GB free, to make the
  app from your disc. (On WSL or Linux: "Building by hand" below.)

## Installing

1. Download `YGO-CMC-3DS-Builder-<version>.zip` from this repository's
   **Releases** page and unpack the whole zip into a folder of its own.
2. Start `ygo-builder.exe`. It isn't signed, so Windows may warn about an
   unknown program: choose *More info*, then *Run anyway*.
3. In its window, choose your disc (**Choose .iso...**, or **Choose
   folder...** for a folder with the disc's files) and where to save the
   result, then press **Build**. It takes about 5 minutes, longer on a
   slower PC. **Cancel** stops it at any time.
4. The output folder then holds
   - `YGOCMC/`: copy this folder to the top of the SD card;
   - `YGO-CMC-3DS.cia`: install it with FBI, and start the game from the
     HOME Menu. Its title ID is `0004000009AE9A00`.

For an update of the port, untick **Also make the YGOCMC folder**: the files
on the card stay as they are, and only the CIA is new.

The same without the window, or with an installed Python 3.8 or newer
instead of the `.exe`:

```
ygo-builder-cli.exe build --disc game.iso --out folder [--no-card]
python ygo_builder.py build --disc game.iso --out folder [--no-card]
```

If something goes wrong:

| Message | What to do |
| --- | --- |
| "not the version this builder was made for" | it needs the US release, SLUS-20940, unmodified |
| "the image is cut short" | the `.iso` is incomplete: copy it or make it again |
| "An antivirus may have blocked it" | unpack the zip again and allow its folder in the antivirus |

The CIA holds code made from the disc: keep it for yourself, don't share it.

At boot the app checks that the disc's 19 main files are in
`sdmc:/YGOCMC/`. If one is missing it lists it and waits for START.

### Saves

The game saves to a PS2 memory card kept in `sdmc:/ygocmc_save/mc0`, with
its own Save and Load screens, as on the PS2. To carry on from a PS2 save
exported as a `.PSV` file (PS3 format):

```
python3 -I tools/ygo_psv.py BASLUS-20940.PSV <SD card>/ygocmc_save/mc0
```

## Controls

| 3DS | PS2 | In the game |
| --- | --- | --- |
| A | Cross | select, next |
| B | Circle | back |
| X | Triangle | |
| Y | Square | |
| L / R | L1 / R1 | |
| ZL / ZR | L2 / R2 | |
| D-pad, Circle Pad | D-pad, left stick | move |
| C-Stick | right stick | |
| START / SELECT | START / SELECT | |
| Touch screen | | the board's squares, the menus, Next, the chart |

START and SELECT together quit to the HOME Menu.

## The config file

Players need none: without `sdmc:/ygocmc_config.txt` the game runs with the
settings it was tested with. Each line is `name=value`, and a line the game
doesn't know does nothing. The ones a player might want:

| Line | What it does |
| --- | --- |
| `log=1` | writes `sdmc:/ygocmc_log.txt`, for a bug report (it adds about 15 s to the start) |
| `wide=0` | the 4:3 picture in the middle of the top screen, not widescreen |
| `bottom=0` | a text console on the bottom screen instead of the map |
| `buttons=0` | the PS2's button symbols in the game's pictures, not the 3DS's letters |
| `threads=1` | everything on one CPU core (slower; only to rule threads out in a bug report) |

`docs/ygo/3ds.md` lists the rest, which are for testing and measuring.

## Known issues

- A short stutter as an attack scene starts, and about a second's pause as
  Select Monster opens.
- The game sometimes draws a picture every third frame instead of every
  second to keep the game at full speed, in the heaviest scenes.

## Building by hand

For working on the port, on **WSL or Linux** with **devkitPro**'s 3DS tools,
**Python 3.8** or newer and `bsdtar` (for an `.iso`):

```
mkdir -p "PS2 Files/YGO-CMC"
bsdtar -xf <disc>.iso -C "PS2 Files/YGO-CMC"     # the disc's files
tools/build_ygo_cia.sh                           # ygo3ds/YGO-CMC-3DS.cia
python3 tools/ygo_make_card.py --card /mnt/e     # YGOCMC/ on the SD card
```

`ygo_make_card.py --disc <disc>.iso` copies straight from the image; files
already there are skipped, and `--dry-run` lists what would be copied.
[docs/ygo/builder.md](docs/ygo/builder.md) tells how the Windows builder's
package is made.

## Building from source and the project's layout

`tools/build_ygo_cia.sh` builds everything (WSL or Linux with devkitPro;
`makerom` and `bannertool` are the Windows programs in `tools/3ds-bin`, run
through WSL interop). Without `PS2 Files/YGO-CMC/SLUS_209.40` it builds
only a viewer of the title screen.

- `ps2recomp/` -- the static recompiler from the game's R5900 code to C,
  and the VU1 microcode's native and HLE versions
  ([docs/ygo/recomp.md](docs/ygo/recomp.md),
  [docs/ygo/vu-microcode.md](docs/ygo/vu-microcode.md)).
- `ps2rt/` -- the PS2 runtime: memory, syscalls, threads, DMA, VIF, the
  pad, the memory card, sound and the game-specific hooks
  ([docs/ygo/ee-runtime.md](docs/ygo/ee-runtime.md),
  [docs/ygo/threads.md](docs/ygo/threads.md)).
- `gs/` -- the Graphics Synthesizer model and its PICA200 back end;
  `make -C gs test` runs its tests ([docs/ygo/gs.md](docs/ygo/gs.md)).
- `platform/3ds-ygo/` -- the 3DS side: the main loop, input, the bottom
  screen ([docs/ygo/3ds.md](docs/ygo/3ds.md),
  [docs/ygo/board.md](docs/ygo/board.md)); `platform/pc-ygo/` -- a PC
  runner of the same code, for tests.
- `ygo3ds/` -- the 3DS app that boots it, checks the files and builds the
  CIA.
- `tools/ygo_*.py` -- the disc, texture, sound and save tools.
  `docs/ygo/formats.md` describes the disc's files,
  [docs/ygo/perf.md](docs/ygo/perf.md) the speed work.
- `PS2 Files/`, `build-ygo/`, `extracted-ygo/` -- your disc's files and
  what is made from them, never in the repository.

## About

A fan project, not made, endorsed or supported by Konami. Yu-Gi-Oh! and
Capsule Monster Coliseum are trademarks of their owners. The repository
holds no game data and no code from the game: the port runs only with what
is made from a disc you own.

This repository began as a port of Need for Speed: Hot Pursuit 2, which
stays on the `master` branch.

## License

The port's own code is under the GNU General Public License, version 3
(`LICENSE`). It covers the code alone: the game, its data and its art stay
their owners'. The vendored `makerom` and `bannertool` keep their own
licenses.

## AI Disclosure

Claude Opus 5.5 was used to help make this project possible. Specifically,
it wrote the recompiler and the runtime and ported the game to the 3DS, and
helped me debug in Azahar; then I tested it myself on real hardware (a New
Nintendo 3DS XL).
