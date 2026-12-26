# The builder: a Windows program that makes the app from a disc

`tools/ygo_builder.py` builds the CIA and the SD card's `YGOCMC` folder from
an `.iso` or a folder with the disc's files, in a window or on the command
line, on a Windows PC with nothing installed. It is given out as a package
without any game data; the CIA it makes is never given out.

## A release

Push a tag `v*` that is on this branch, with its notes in
`docs/releases/<tag>.md`:

```
git tag -a v0.2 -m "Version 0.2" && git push origin yugioh v0.2
```

`.github/workflows/release.yml` compiles the runtime in devkitPro's own
container, adds the `.exe` on Windows, tries the package
(`ygo-builder-cli.exe selftest`: every tool starts, the compiler compiles)
and publishes the zip. It has no disc, so before tagging make a package here
and build with it once.

## Making the package here

```
python3 -I tools/ygo_builder_pack.py --gcc <xpack win32-x64 zip> \
    --python <Windows python.exe> --work <folder on a Windows drive> --zip
```

- `--gcc`: xPack GNU Arm Embedded GCC 15.2.1-1.1, `win32-x64` zip, from
  github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack.
- `--python`: a Windows Python with tkinter and `pip install pyinstaller`
  (python-build-standalone's `install_only` 3.12 will do, unpacked anywhere).
  Without it there is no `.exe`, only `ygo_builder.py`.
- Commit first: the README and the app's log name the commit.

It compiles the runtime by itself. The result is
`build-ygo/builder/YGO-CMC-3DS-Builder` and its `.zip`.

## What is in it

| Part | What |
| --- | --- |
| `ygo-builder.exe`, `ygo-builder-cli.exe`, `_internal/` | the window, the command line (which the window runs), PyInstaller's Python |
| `ygo_builder.py` | the same program for an installed Python |
| `app/` | the recompiler's and the disc's scripts, and the runtime's sources (the recompiler reads which functions they call) |
| `sdk/gcc` | the compiler, trimmed to what compiling C needs, and its licences |
| `sdk/lib` | the runtime, the app and the 3DS libraries, compiled, without debug information |
| `sdk/sdk.json` | the flags, from `platform/3ds-ygo/Makefile` (`make print-builder`), and the link's order |

devkitPro asks people not to pass its toolchain on, so the compiler is
another GCC build. Our own code and the libraries are compiled by devkitARM
when the package is made; only the game's generated C is compiled on the
user's PC. A change of flags in the Makefile reaches the package by itself; a
change of the link in `ygo3ds/Makefile` has to be made in
`ygo_builder_pack.py` as well.

The pack script ends with a check that nothing of the disc is in: no such
file names, and no 64 bytes of the game's program in what is ours.

## How it builds

1. Reads the disc (`tools/ygo_iso.py`, no bsdtar), checks the 19 files and
   the program's SHA-256 (`--any-version` goes on with another one).
2. Copies the disc's files to `<output>/YGOCMC` (files already there with the
   same size and time are left alone).
3. Runs `ps2recomp.py`, `vurecomp.py --fast` and `ygo_make_banner.py`.
4. Compiles the generated C, cores less one at a time, at a low priority.
5. Links, packs, and moves the finished CIA into the output folder.

It works in a temporary folder that it removes. The window starts
`ygo-builder-cli.exe build --watch-stdin`; closing that input is how it
cancels, so a window that goes away takes its build with it.
`--keep DIR` leaves the work folder there, for debugging.
