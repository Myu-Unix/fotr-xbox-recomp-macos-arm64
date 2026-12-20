/* The settings menu: a Dear ImGui window drawn over the game in the SDL3 window (runtime/settings_ui.cpp).
 * Driven by mouse, keyboard or gamepad. display.c owns the window and the loop; this only draws and handles input
 * while the menu is open. */
#ifndef FOTR_SETTINGS_UI_H
#define FOTR_SETTINGS_UI_H
#include <SDL3/SDL.h>
#ifdef __cplusplus
extern "C" {
#endif

void settings_ui_init(SDL_Window *win, SDL_Renderer *ren);
void settings_ui_set_gamepad(SDL_Gamepad *pad);      /* the pad the game reads (NULL: none) */
int settings_ui_is_open(void);
void settings_ui_set_open(int open);
void settings_ui_event(const SDL_Event *e);           /* every window event; used only while open */
/* Draws the menu if it is open, over what was rendered so far, just before SDL_RenderPresent. overlay and
 * debuglog are display.c's own toggles; base_w/base_h the game's frame size (0 if none yet). */
void settings_ui_draw(int *overlay, int *debuglog, int base_w, int base_h);

#ifdef __cplusplus
}
#endif
#endif
