/* view.h -- the application-owned transcript viewport used in fullscreen mode.
   The transcript lives in memory (logical lines, wrapped to the terminal
   width) so PageUp/PageDown, the wheel and Up/Down can move through it in the
   alternate screen. */
#ifndef CHAT_VIEW_H
#define CHAT_VIEW_H

#include <stddef.h>

#define UI_FOOT_ROWS 3 /* the footer's own lines below the prompt */

/* Rows one scroll-wheel notch moves: a wheel tick is a finer gesture than a
   page, so a few lines at a time keeps the place a notch lands on readable. */
#define VIEW_WHEEL_STEP 3

/* Enter the alternate screen and reset the transcript buffer. Returns 1 if
   the terminal supports it and the view is active. */
int view_start(void);

/* Leave the alternate screen and print the transcript back to the main screen. */
void view_stop(void);

int view_active(void);

/* Repaint the visible transcript rows for the current terminal size and scroll
   position; leaves the prompt row cleared. */
void view_render(void);

/* Scroll by one screenful; dir < 0 up, > 0 down. */
void view_page(int dir);

/* Scroll by `lines` rows (negative = up). Reaching the bottom re-arms
   follow, so a wheel or arrow scroll back down rejoins the live output. */
void view_scroll(int lines);

/* Jump to the live end and follow new output again. */
void view_bottom(void);

/* 1 when the viewport is scrolled away from the live end. */
int view_scrolled(void);

#endif
