/*
 * ui.h - Clay/raylib UI layer: layout, input and rendering loop.
 */
#ifndef CLAYCORD_UI_H
#define CLAYCORD_UI_H

#include "raylib.h"
#include "clay.h"

/* Loaded fonts, indexed by Clay fontId (we only use index 0). */
extern Font g_fonts[2];

void ui_load_fonts(void);
void ui_frame(float dt);

#endif /* CLAYCORD_UI_H */
