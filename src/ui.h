/*
 * ui.h - the Nuklear UI layer.
 */
#ifndef CLAYCORD_UI_H
#define CLAYCORD_UI_H

#include <stdbool.h>

#include "nk_app.h"

/* Apply the theme and warm the font cache (call once, after nk_app_init). */
void ui_init(NkApp *app);

/* Force a UI scale factor (--scale); 0 = derive it from the window height. */
void ui_set_scale(float scale);

/* Current UI scale (text/padding multiplier). */
float ui_scale(void);

/* Build and draw one frame into the Nuklear command buffer. */
void ui_frame(NkApp *app, float dt);

/* Input snapshot for --debug-input. Counters are cumulative for the session,
 * mouse/focus state is the current frame's. */
typedef struct {
    float    mouseX, mouseY;
    bool     mouseDown;
    bool     windowFocused;
    unsigned hovers;
    unsigned clicks;
    unsigned chars;
    unsigned keys;
    bool     textEventsWork;
    int      focusedField;
} UiInputStats;

void ui_input_stats(UiInputStats *out);

#endif /* CLAYCORD_UI_H */
