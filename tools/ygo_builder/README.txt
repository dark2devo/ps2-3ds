Yu-Gi-Oh! Capsule Monster Coliseum for the New 3DS: the builder, @VERSION@

This makes the 3DS app from YOUR OWN PS2 disc (SLUS-20940, the US release).
No game data is in this package.

You need
  - Windows 10 or 11, 64-bit, and about 5 GB free
  - your disc as an .iso, or a folder with its files
  - a New 3DS / New 2DS XL with custom firmware (Luma3DS) and FBI

How to
  1. Unpack the whole zip into a folder of its own.
  2. Start ygo-builder.exe.
     Windows may warn about an unknown program, because it isn't signed:
     "More info", then "Run anyway".
  3. Choose your .iso (or the folder), choose where to save the result,
     and press Build.
  4. Copy the YGOCMC folder to the top of the SD card and install
     YGO-CMC-3DS.cia with FBI.

Without the .exe, with Python 3.8 or newer from python.org:
  python ygo_builder.py
  python ygo_builder.py build --disc game.iso --out folder

The CIA and the YGOCMC folder hold data from your disc. Keep them for
yourself; don't share them.

Free software under the GNU GPL version 3 (LICENSE.txt). Source code:
https://github.com/dark2devo/ps2-3ds, branch yugioh, commit @REV@.
Parts by others: THIRD-PARTY.txt.
