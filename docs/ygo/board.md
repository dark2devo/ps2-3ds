# The board in memory (read from ygo_pc --explore states)

All little-endian, static addresses (SLUS-20940).

* `0x4fe920`: cursor, s16 column, s16 row. World position = 10 units a square
  (a piece on (11,13) is at x 115, z 135).
* `0x4fe968`: s16 slot of the highlighted piece, -1 none.
* `0x4fea10 + 0x240 * slot`: the pieces. Slots 0-15 the player (0 = Symbol),
  16-31 the opponent (16 = Symbol).
  * `+0x20`: f32 x, y (height), z
  * `+0x94`: s16, -1 = not on the board
  * `+0x150`: pointer to its 0x28-byte source record
  * `+0x154`: u8 attribute, `+0x157`: u8 0 = slot empty
  * `+0x158`: s16 PP, `+0x15c`: s16 PP at full as a capsule
  * `+0x160`: s16 AP, `+0x164`: s16 DF
  * `+0x174`: s16 MP
  * `+0x176`: s16 +AP (70 Happy Lover, 62 Kuriboh, 10 Fire Reaper)
  * `+0x180`: s16 PP once summoned

## Squares

`*(0x5033a0)` is the board object (0 or stale outside a battle): `+0x24` u32 i,
`+4 + 4*i` pointer to a header (u8 columns, u8 rows), `+0x30` pointer to the
squares, 16 bytes each, row by row:

* `+1` u8 terrain (Forgotten Capital: 0 none, 1 and 2 stone, 3 grass, 7 water;
  what they mean elsewhere is not checked), `+2` u8 0x20 = blocked
* `+12` s8 height, 1.25 units each

## 2D sprites and windows

* A sprite: `+0` x, y, z; `+0x34` pointer to its window's node; `+0x44` itself;
  `+0x4c` its 4 corners on the screen (x, y, z, w), made by `0031c6e0` when
  something changed.
* A window, from its node: `-0x40` x, y, z, `-8` u32 shown, `-4` u32 id. The
  records are reused, the id says what it is: its top byte counts the windows
  as they open, the rest is the kind: 3 the player's piece's panel (at 8,
  248), 4 the opponent's (at 320, 248), 1 Advantage/Disadvantage (at 328,
  336 or 128, 336), 0xa the command menu, 2 the turn's menu.
