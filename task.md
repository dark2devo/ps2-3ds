# Yu-Gi-Oh! Capsule Monster Coliseum on the 3DS: requests (v2)

v2 (branch yugioh-v2) branches off before the bottom-screen work
(ee0ca5b); v1 (branch yugioh-v1) keeps it all, menus and choices by
touch included.

What has been asked, and where it stands. `[x]` done (the commit),
`[ ]` open, `[~]` partly done (what is left after the dash).

## Speed

- [~] Normal gameplay at 60 vsync/s, without lag or hiccups — 59.7 in Azahar
  in the battle; the console's run 37 was smooth. Left: the short lag as an
  attack scene starts, the transitions into attacks, the water level rising
  (runs 34-37).
- [~] The 1 s lag when Select Monster starts, and when the attack order card is
  picked — textures made faster (c3c44a5), not yet measured on the console.
- [ ] Console run 38 with the v2 CIA (its log).
- [x] Grey boxes in place of text after long play (0601d78).
- [x] Sound that stutters when slow, in the menus and area selection
  (0601d78: sound stretched when slow).
- [x] Grainy arena greenery, blurred crystal since run 31 (7d82a83).
- [x] Find the attack effect's VU program (the VU recording) and take it off
  the VU thread (67638bd).
- [x] The blurry card selection text (2026-12-16).
- [x] The 1 s of garbled screen after choosing the save, and the monster shown
  in inverted colours for 1 s with L1/R1 (run 28A): not seen since a later
  change, as you found (2026-12-22).
- [x] The PC build's picture differs since 67638bd (found by me): not so.
  The build just before 67638bd draws the same frames as now (all 1392 of
  the Free Battle check to vsync 5100); my old reference list was stale,
  and the check's reference is now today's frames.

## Notes

- [x] PORT.md: short notes on porting to the 3DS (96c10e2, 961579a).

## Top screen

- [x] The 3D scenes fill the whole top screen, a wider view (ee0ca5b).
- [x] Menus, messages, dialogue and the info panel on the top screen, as
  the original shows them.
- [x] The highlighted monster's info panel at the wide screen's edges (80
  to the left for the player's, to the right for the opponent's).
- [x] The 3DS's button letters on the game's button pictures (d67a28a).

## Bottom screen (v2: background, Attributes' chart, the board's grid)

- [x] The background: the memory card screens' wall (D_SYS.BIN 59).
- [x] A button at the top left shows the Attributes' chart; a tap closes it.
- [x] A map of the board seen from above: terrain, pieces, Symbols, the
  cursor.
- [x] A tap on a square moves the cursor there; a tap on the cursor's
  square presses A (not while a menu is over the board).
- [x] The squares a monster can move to and attack highlighted; the SPA's
  range; no old squares left after the turn.
- [x] The player's pieces no longer turn red while summoning.
