/* bottom3ds.h -- the bottom screen during the game (bottom3ds.c). */
#ifndef BOTTOM3DS_H
#define BOTTOM3DS_H

#include <3ds.h>

/* the logo and its wall from the disc's D_SYS.BIN (disc_dir), the text
 * console off the screen; 0: no memory, the console stays */
int  bottom_init(const char *disc_dir, PrintConsole *con);
/* the console on the screen again (a fatal error's message) */
void bottom_console(void);
/* each picture, on the main thread before it is presented */
void bottom_frame(void);
/* a tap there: on a square of the map the cursor jumps to it, on the info
 * panel it is put away (until another piece is highlighted); 0: neither */
int  bottom_touch(int x, int y);

#endif
