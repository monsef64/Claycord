/*
 * ui.h - Clay/raylib UI layer: layout, input and rendering loop.
 */
#ifndef CLAYCORD_UI_H
#define CLAYCORD_UI_H

#include "raylib.h"
#include "clay.h"

/* Load the fonts the UI needs (call once, after InitWindow()). */
void ui_load_fonts(void);

/* Force a UI scale factor (e.g. from --scale); 0 = derive it from the window
 * height each frame. */
void ui_set_scale(float scale);

/* Current UI scale (text/padding multiplier). */
float ui_scale(void);

/* Build and render one frame. */
void ui_frame(float dt);

#endif /* CLAYCORD_UI_H */
