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

/* Input snapshot for diagnostics (--debug-input). Cumulative counters are for
 * the whole session; mouse/focus state is the current frame's. */
typedef struct {
    Vector2  mouse;
    bool     mouseDown;
    bool     windowFocused;
    unsigned hovers;          /* Clay hover callbacks seen */
    unsigned clicks;          /* presses Clay registered */
    unsigned chars;           /* text (keyChar) characters received */
    unsigned keys;            /* raw key presses received */
    bool     textEventsWork;  /* at least one keyChar event ever arrived */
    int      focusedField;
} UiInputStats;

void ui_input_stats(UiInputStats *out);

#endif /* CLAYCORD_UI_H */
