/* Developer content the retail game leaves out of reach (runtime/cheats.c), driven by the settings menu. */
#ifndef FOTR_CHEATS_H
#define FOTR_CHEATS_H

/* The unused combat test arenas, Scenes\Rivendell\CombatRange, CombatRange1, CombatRange2: 0 none, 1-3 */
enum { ARENA_COUNT = 4 };
extern const char *const arena_label[ARENA_COUNT];   /* "off", "Frodo", "Aragorn", "Gandalf" */
/* Ask for a warp: the game's next area change goes to that arena instead (once). 0 cancels. */
void cheats_set_arena(int n);
int cheats_arena(void);              /* the pending one, 0 if none */

#include <stdint.h>
/* FOTR_GOTO: the autopilot's buttons (OR-ed in) and left stick for this poll; returns 1 if it drives the stick */
int cheats_autopilot(uint32_t *buttons, int16_t *lx, int16_t *ly);

#endif
