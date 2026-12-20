/* Widescreen (16:9): the game's own widescreen mode, chosen by FOTR_WIDESCREEN=1 or the F2 menu
 * (runtime/widescreen.c). */
#ifndef FOTR_WIDESCREEN_H
#define FOTR_WIDESCREEN_H

#include "x86.h"

int widescreen(void);              /* 16:9 on? (FOTR_WIDESCREEN at first) */
void widescreen_set(int on);       /* the game switches at its next D3DDevice_Swap; the window at its next frame */
void widescreen_swap(Cpu *c);      /* called at each D3DDevice_Swap (runtime/cheats.c wraps it), guest lock held */

#endif
