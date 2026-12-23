/* bottom3ds.h -- the bottom screen during the game (bottom3ds.c). */
#ifndef BOTTOM3DS_H
#define BOTTOM3DS_H

#include <3ds.h>

/* the wall and icons from the disc's D_SYS.BIN (disc_dir), the text
 * console off the screen; 0: no memory, the console stays */
int  bottom_init(const char *disc_dir, PrintConsole *con);
/* the console on the screen again (a fatal error's message) */
void bottom_console(void);
/* each picture, on the main thread before it is presented */
void bottom_frame(void);
/* a tap there: the chart's button shows it (any tap puts it away); on a
 * square of the map the cursor jumps to it; 1 done, 2 the cursor's own
 * square or a line of a choice drawn here (press CROSS), 6 beside that
 * choice (press CIRCLE), BOTTOM_UP_A / BOTTOM_DOWN_A the other line of
 * the OK? box (press UP or DOWN, then CROSS), 0 none of them */
#define BOTTOM_UP_A   8
#define BOTTOM_DOWN_A 9
int  bottom_touch(int x, int y);

#endif
