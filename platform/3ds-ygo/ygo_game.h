/*
 * ygo_game.h -- the recompiled game on the 3DS (platform/3ds-ygo), as the
 * ygo3ds app calls it.
 */
#ifndef YGO_GAME_H
#define YGO_GAME_H

#include <3ds.h>

/* Boots SLUS_209.40 from disc_dir (e.g. "sdmc:/YGOCMC") on ps2rt and runs
 * it until the game stops, HOME/power closes the app or START+SELECT is
 * held. stdout must already go to the log file; bottom is the console the
 * speed and time split are printed to (through stderr). Returns ps2rt's
 * exit code (0 after a user exit). */
int ygo_game_run(const char *disc_dir, PrintConsole *bottom);

/* Code size and free memory, to the log (stdout) and the bottom console. */
void ygo_game_report_memory(const char *when);

/* the log (log3ds.c): stdout appended to path through a ring in memory
 * that a thread writes to the SD card, so that a slow SD write never
 * holds up the game; sync writes what is pending from the caller */
int ygo_log_open(const char *path);
void ygo_log_sync(void);
void ygo_log_close(void);

#endif
