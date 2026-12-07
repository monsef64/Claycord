/*
 * ui.h - the Clay UI layer.
 */
#ifndef CLAYCORD_UI_H
#define CLAYCORD_UI_H

#include <stdbool.h>

#include "platform.h"

/* Create the Clay context, apply the theme and focus the token field. */
bool ui_init(Platform *p);

/* Build, lay out and draw one frame. */
void ui_frame(Platform *p, float dt);

void ui_shutdown(void);

/* Force a UI scale factor (--scale); 0 = derive it from the window height. */
void ui_set_scale(float scale);
float ui_scale(void);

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
