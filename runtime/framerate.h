/* Frame rate: 60 FPS (FOTR_60FPS=1 or the F2 menu) makes the game present every vertical blank instead of every
 * second one (runtime/framerate.c); FOTR_FPSLOG=1 logs the swap rate. */
#ifndef FOTR_FRAMERATE_H
#define FOTR_FRAMERATE_H

int framerate_60(void);           /* 60 FPS on? (FOTR_60FPS at first) */
void framerate_set_60(int on);    /* takes effect at the game's next D3DDevice_Swap */
void framerate_swap(void);   /* called at each D3DDevice_Swap (runtime/cheats.c wraps it) */
void framerate_swap_done(void);   /* and when it returns */
double framerate_last_swap(void); /* CLOCK_MONOTONIC seconds of the last swap; 0 before the first (the watchdog) */
unsigned framerate_swaps(void);
int framerate_fixed_step(void); /* FOTR_FIXED_STEP: game time from the frame count, a fixed random seed */

#endif
