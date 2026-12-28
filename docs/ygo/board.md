# The board in memory (read from ygo_pc --explore states)

All little-endian, static addresses (SLUS-20940).

* `0x4fe920`: cursor, s16 column, s16 row. World position = 10 units a square
  (a piece on (11,13) is at x 115, z 135).
* `0x4fe968`: s16 slot of the highlighted piece, -1 none (kept on an empty
  square).
* The cursor function 002c81e0 (each frame of a battle): f32 x, y, z at
  `0x4fe940`; a glide from square `0x4fe926` (s16 col, row) to `0x4fe92c`,
  u8 state `0x4fe96b` (1 gliding, 2 ending); the stick's direction, f32 at
  `0x493638` and `0x493640`, cleared only where the game reads the stick (the
  cursor jump's test that the game is listening); the ring effect's handle at
  `*(0x4fe910)`; the camera's own cursor at `0x4fe9c0`. A square a piece may
  stand on (0036a670): u16 `0x421610[terrain]` + its first byte indexes bytes
  at `0x421630 + 4k`, low nibble not 0.
* The board object's byte +69: 11 normal, 13 input ignored, 5 cutscene or
  attack scene, 16 a piece moving.
* `0x4fea10 + 0x240 * slot`: the pieces. Slots 0-15 the player (0 = Symbol),
  16-31 the opponent (16 = Symbol).
  * `+0x20`: f32 x, y (height), z
  * `+0x94`: s16, -1 = not on the board
  * `+0x98`: u32, bit 0: on the board and alive. This is what the game's
    rules ask; +0x94 and +0x157 stay as they were when a piece is killed
    and when the battle is over
  * `+0x150`: pointer to its 0x28-byte source record: `+2` u16 the monster
    (0x115 the Symbol), `+4` u8 0 the player's, 1 the opponent's, `+16` bit
    3 a capsule still, `+17` bit 0 done for this turn
  * A piece can take a command (00396ac0) when it is alive, not done and
    costs no more AP (+0x160) than its side has left (u16 at `0x4906a8` +
    84 a side); whose turn: u8 `0x48ff30`. The game draws the others dark on
    the board (00396850); the bottom map too, the player's (`bm_spent`)
  * `+0x172`, `+0x173`: u8 the patterns it moves and attacks by (below)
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
  what they mean elsewhere is not checked), `+2` u8 bits: 0x01 a piece may
  go (or be placed) there, 0x10 attack there, 0x20 blocked, 0x40 an SPA's
  range; 0x01 and 0x10 count only while the board's +0 has 0x04 (a move) or
  0x40 (placing), 0x40 while it has 0x80 (an SPA's target); while it has
  0x08 (an attack's target) 0x10 alone counts (the bottom screen's map
  shows only those, the move's 0x01 left from before). `+3` u8 0x02:
  the player's start area, lit blue while placing (it stays after).
  `+14` u8: whose start area, 0x10 the player's, 0x20 the opponent's
* `+12` s8 height, 1.25 units each

## Where a piece can go and attack

A pattern is a list of 4 bytes a square, `*(0x417050 + 4 * pattern)`, as many
as `0x4170b0[pattern]`: s8 columns and s8 rows from the piece (the row away
from its owner: up the board for the player, down for the opponent), u8 flags
(0x40 a square of its own, 0x80 passed where the terrain's bit 2 is set), u8
the square of the list that must be open before it (0xff none). 00362380 marks
the squares of the player's move, 00362bf0 those of the attack, from the
terrain's bits (0036be80, 0036bec0, 0036bf10), with the other side's
pieces in the way (an attack marks their squares, and stops there). The opponent's are never marked by the game; `ps2rt/board_map.h`
works out either side's the same way (`bm_range`), and
`tools/ygo_board_check.c` compares it with the game's marks in states of
`ygo_pc --explore`.

## The view

`*(0x4877f0)` is the views' manager, its first word the 3D board's view: the
direction it looks at `+0x54` (f32 x, y, z), yaw at `+0x14`. (`0x4877f8`, the
view in use, is at times a 2D one.) L2 and R2 turn it by a quarter, always
onto a diagonal of the board; while a move is chosen it looks along the rows,
from the player's side or the opponent's. The D-pad's up is row - 1 at first
and after each L2 column + 1, row + 1, column - 1; right is the next one of
these (`bm_quarter`).

## 2D sprites and windows

* A sprite: `+0` x, y, z; `+0x34` pointer to its window's node; `+0x44` itself;
  `+0x4c` its 4 corners on the screen (x, y, z, w), made by `0031c6e0` when
  something changed.
* A window, from its node: `-0x40` x, y, z, `-8` u32 shown, `-4` u32 id. The
  records are reused, the id says what it is: its top byte counts the windows
  as they open, the rest is the kind: 3 the player's piece's panel (at 8,
  248), 4 the opponent's (at 320, 248), 1 Advantage/Disadvantage (at 328,
  336 or 128, 336), 0xa the command menu, 2 the turn's menu, 0x28 the
  player's name (0, 16), 0x200-0x27f the tutorial's glows over them (they
  move to the screen's edges with the panels).
* The lists of monsters: 0x98-0x9a Select Enemy, 0xd4-0xd7 the Shop, 0xe9
  Capsule Stock, 0xed/0xef/0xf0 the deck, 0xf4 the Collection. The cursor in
  each: u16 `0x4934d2`; the deck's page and place `0x4934e6`, `0x4934e7`.
  Which monster it is on: `card_word` in hle_view.c, as the Capability page
  (00345820) finds it.

## The stages' boards (columns x rows)

Read in each battle's loading (`ygo_pc --explore`, a save with every
stage open; the stage lists in the order Select Stage shows them):

| Area | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|
| Area 1 | 16x16 | 10x12 | 13x17 | 9x10 | 14x14 |
| Area 2 | 15x13 | 13x17 | 16x10 | 12x15 | 13x16 |
| Area 3 | 15x14 | 12x18 | 13x12 | 15x15 | 17x16 |
| Area 4 | 13x15 | 17x17 | 9x15 | 16x14 | 13x13 |
| King Coliseum | 11x18 | 13x17 | 20x18 | 13x15 | 16x23 |

The bottom screen's map fits each whole: squares of 10 px (16x23) to
23 px (9x10). Only Area 2's third (16x10, Valley of Howling Winds) comes
near the chart's button: its top row starts at y 25, inside the button's
finger room, so a tap on the map's squares goes to the map there.

A battle starts for the bottom screen (`in_battle`) when 002c81e0 runs or
when the placed pieces change: the opening Symbols are placed before the
cursor's function first runs.
