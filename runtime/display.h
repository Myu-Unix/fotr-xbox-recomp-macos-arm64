/* The window showing the scanned-out frame (runtime/display.c). Runs on the main thread until running() is 0 or
 * the window is closed. */
#ifndef FOTR_DISPLAY_H
#define FOTR_DISPLAY_H
#include <stdint.h>
int display_run(int (*running)(void));
/* After each D3DDevice_Swap, on the guest thread with the guest lock (runtime/cheats.c): FOTR_SHOT_AT's shots */
void display_swap_done(unsigned swap);

/* The host's gamepad state in XINPUT_GAMEPAD's form, from an SDL3 gamepad or the keyboard (runtime/display.c).
 * buttons: XINPUT_GAMEPAD_* digital bits; analog: A B X Y Black White LT RT (0-255); thumbs: LX LY RX RY (up is +). */
typedef struct { uint16_t buttons; uint8_t analog[8]; int16_t thumbs[4]; } HostPad;
void host_pad_get(HostPad *p);
#endif
