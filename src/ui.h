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

/* True when this frame has anything new to draw. The loop uses it to leave an
 * idle window alone instead of re-compositing the same picture sixty times a
 * second; see the comment in ui.c. */
bool ui_need_frame(Platform *p);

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

/* Drive a few synthetic frames through the real UI - type into the composer,
 * backspace, click the settings button, press Escape - and check that the
 * input plumbing actually runs. Run by --self-test in headless builds; it is
 * what catches "the handlers are no longer called from ui_frame()". */
bool ui_selftest(void);

#endif /* CLAYCORD_UI_H */
