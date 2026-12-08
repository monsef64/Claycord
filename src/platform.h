/*
 * platform.h - the window, the clock and the input queue.
 *
 * On a real display this is Xlib; in headless mode (CI, --frames, screenshots)
 * the "window" is just a memory buffer. Both hand the UI the same thing: an
 * RGBA pixel buffer to draw into and a per-frame snapshot of the mouse,
 * keyboard and text input. The UI never sees Xlib.
 *
 * Only one platform_*.c is compiled into a binary:
 *   platform_x11.c      - windowed build
 *   platform_headless.c - CLAYCORD_HEADLESS build
 */
#ifndef CLAYCORD_PLATFORM_H
#define CLAYCORD_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>

#include "gfx.h"

/* Keys the UI cares about by name. Printable characters arrive through
 * platform_text(), not here, so this list stays short. */
enum PKey {
    PK_NONE = 0,
    PK_LEFT = 0x100,
    PK_RIGHT,
    PK_UP,
    PK_DOWN,
    PK_HOME,
    PK_END,
    PK_PAGEUP,
    PK_PAGEDOWN,
    PK_BACKSPACE,
    PK_DELETE,
    PK_ENTER,
    PK_TAB,
    PK_ESCAPE,
    PK_SHIFT,
    PK_CTRL,
    PK_ALT,
    PK_MAX
};

#define PL_TEXT_MAX 256

typedef struct Platform {
    int width;
    int height;
    int pitch;             /* bytes per row of `pixels` */
    unsigned char *pixels; /* RGBA, 4 bytes per pixel */

    bool headless;
    bool quit;
    bool focused;
    bool resized;

    /* Input snapshot, rebuilt on every platform_poll(). */
    float mouse_x, mouse_y;
    bool mouse_down;
    bool mouse_pressed;    /* went down this frame */
    bool mouse_released;   /* went up this frame */
    bool right_pressed;    /* the right button went down this frame; opens the
                            * context menus (messages, profile cards) */
    float wheel;           /* +1 per notch up (towards the start of a list) */
    bool shift, ctrl, alt;
    bool key_down[PK_MAX];
    bool key_pressed[PK_MAX];
    char text[PL_TEXT_MAX]; /* UTF-8 typed this frame */
    int text_len;

    void *impl;
} Platform;

/* What is drawing, for the banner and the log: "GPU (llvmpipe, 4x MSAA)" in the
 * window, "CPU (headless)" for the test binary that draws into memory. */
const char *platform_renderer_name(void);

/* Read the finished frame back as packed RGB (top row first) for --screenshot.
 * The window reads it from the GPU, the headless build copies its buffer. */
bool platform_read_rgb(Platform *p, unsigned char *rgb, int w, int h);

bool platform_open(Platform *p, int width, int height, const char *title);

/* Pump events into the input snapshot. Clears the per-frame fields
 * (mouse_pressed/released, key_pressed, text, wheel) first. */
bool platform_poll(Platform *p);

/* Blit the framebuffer. No-op when headless. */
void platform_present(Platform *p);

void platform_shutdown(Platform *p);

/* Timing. */
double platform_time(void);
void platform_sleep_ms(int ms);

/* File picking and drag-and-drop.
 *
 * platform_pick_files asks the desktop for files (zenity, or the command in
 * CLAYCORD_FILE_DIALOG) and writes up to `max` paths into `out`, returning how
 * many it filled; 0 means "nothing chosen" or "no dialog available".
 *
 * platform_take_drop pops one path from the queue of files dropped onto the
 * window (XDND). Call it until it returns false. */
int platform_pick_files(Platform *p, char (*out)[512], int max);
bool platform_take_drop(Platform *p, char *out, size_t out_sz);

/* True while a drag-and-drop is hovering the window (XdndEnter/Position seen,
 * no drop or leave yet). The UI uses it to show where the file will land. */
bool platform_drop_active(Platform *p);

/* Clipboard text (Ctrl+C/V). */
bool platform_clipboard_get(Platform *p, char *out, size_t out_sz);
bool platform_clipboard_set(Platform *p, const char *text, size_t len);

/* Put a picture on the clipboard (RGBA8, `w` x `h`). Offered to other programs
 * as image/png; returns false when the platform has no way to do it. */
bool platform_clipboard_set_image(Platform *p, const unsigned char *rgba,
                                  int w, int h);

/* Files or pictures on the clipboard. A file manager publishes its selection
 * as text/uri-list; screenshots and "Copy image" publish PNG/JPEG/GIF data.
 * Up to `max` local paths are written into `out` and the count is returned.
 * Pictures are saved into a private temp file named with PASTE_PREFIX, so the
 * UI can send them like any other attachment and clean them up afterwards.
 * Returns 0 when the clipboard only holds text. */
#define PLATFORM_PASTE_PREFIX "claycord-paste-"
int platform_clipboard_get_files(Platform *p, char (*out)[512], int max);

/* Convenience wrappers, valid after platform_poll(). */
static inline bool platform_key_down(const Platform *p, int key) {
    return key > 0 && key < PK_MAX && p->key_down[key];
}
static inline bool platform_key_pressed(const Platform *p, int key) {
    return key > 0 && key < PK_MAX && p->key_pressed[key];
}
static inline Surface platform_surface(Platform *p) {
    Surface s = {p->pixels, p->width, p->height, p->pitch};
    return s;
}

#endif /* CLAYCORD_PLATFORM_H */
