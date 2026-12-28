# Yu-Gi-Oh! Capsule Monster Coliseum on the 3DS: pending tasks (v2)

Branch `yugioh-v2`: the bottom screen shows only the wall, the Attributes'
chart button, the board's map and the Capability card; everything else
stays on the top screen as the original shows it. `yugioh-v1` keeps the
earlier two-screen menus. `[ ]` open, `[~]` partly done (what is left
after the dash).

## On the console

- [ ] Console run 38 with the v2 CIA: install it, play from the title into
  a battle and an attack, send `sdmc:/ygocmc_log.txt`.

## Speed

- [~] Normal gameplay at 60 vsync/s without lag or hiccups — Azahar's battle
  is at ~59.7 and run 37 on the console was smooth. Left: the short lag as
  an attack scene starts, the transitions into attacks, the water level
  rising (runs 34-37).
- [~] The 1 s lag when Select Monster starts and when the attack order card
  is picked — textures are made faster (c3c44a5); not yet measured on the
  console.

## Top screen

- [~] The info panel at the wide screen's edges — the player's (left)
  seen in Azahar; the opponent's (right) not yet seen.

## Bottom screen

- [ ] On the console: the map turned with the view (L2, R2) and taps on it;
  killed pieces gone; an opponent's monster's reach under the cursor; "No
  more of your pieces can accept commands!" on the bottom screen by itself;
  the wall after a battle (closing talk, save, Select Stage, Entrance Hall).
- [ ] On the console: the Condemned Warehouse's top left corner; the card in
  Select Enemy, the Shop, Build Unit and the Collection; the portraits after
  the first battle; the tutorial's glow on AP (all seen in Azahar).
- [ ] On the console: the player's pieces that can do no more this turn darker
  on the map; the victory scene's bands and flash over the whole width.
- [ ] Check in a real battle: an SPA's range (violet) while its target is
  chosen, and tapping squares then.

## The Windows builder (docs/ygo/builder.md)

- [ ] Try the package on another PC, and its CIA on the console.
- [ ] Generating the C takes 1-2 minutes on one core; half of it could be
  split over cores.

## Not in v2 (in v1; say if one should come back)

- A tap anywhere on the bottom screen moves a dialog on.
- Taps that jump straight to an entry: the title menu, Load Data, Config,
  the attack order's cards.
- Select Monster's list and button hints on the bottom screen.
- The battle's menus, Yes/No questions and blue messages on the bottom.
- The stage and opponent choices copied to the bottom.
