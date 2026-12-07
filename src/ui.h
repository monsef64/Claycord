/*
 * ui.h - Clay UI layer: layout, SDL2 input and the render loop.
 *
 * Clay produces the layout; the SDL2 renderer (clay_renderer) draws it.
 * Mouse/keyboard/text input is fed into Clay from SDL2 events.
 */
#ifndef CLAYCORD_UI_H
#define CLAYCORD_UI_H

#include "SDL.h"
#include "clay.h"

/* The SDL2 window, set by main after creation. */
extern SDL_Window *g_window;
void ui_set_window(SDL_Window *window);

/* Locate a system TTF font and hand it to the renderer. */
void ui_load_fonts(void);

/* Run one frame: poll SDL2 events, update Clay layout, render.
 * Returns true to keep running, false to quit. */
bool ui_frame(void);

#endif /* CLAYCORD_UI_H */
