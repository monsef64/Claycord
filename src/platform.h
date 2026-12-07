/*
 * platform.h - the tiny window/event layer Claycord sits on.
 *
 * There is no raylib and no SDL: on a real display this is Xlib, and the
 * pixel buffer Claycord draws into is a plain malloc'd RGBA array that gets
 * blitted with XPutImage. In headless mode (CI, `--frames`, screenshots)
 * the same array simply lives in memory, so the renderer, the UI code and the
 * screenshot path are byte-for-byte the same in both builds.
 *
 * Only one platform_*.c is compiled into a binary:
 *   platform_x11.c      - windowed build
 *   platform_headless.c - CLAYCORD_HEADLESS build
 */
#ifndef CLAYCORD_PLATFORM_H
#define CLAYCORD_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>

#include "nk_config.h"

typedef struct Platform {
    int width;              /* framebuffer width in pixels */
    int height;             /* framebuffer height in pixels */
    int pitch;              /* bytes per framebuffer row */
    unsigned char *pixels;  /* width*height pixels, 4 bytes each, RGBA order */
    struct rawfb_pl pl;     /* how rawfb should pack colours into pixels */
    bool headless;
    bool quit;              /* the user closed the window / asked to exit */
    bool focused;           /* does the window have keyboard focus? */
    bool resized;           /* geometry changed since the last poll */
    void *impl;             /* backend private state */
} Platform;

/* Allocate the framebuffer and, when windowed, open the window. */
bool platform_open(Platform *p, int width, int height, const char *title);

/* Pump events into Nuklear's input queue (call between nk_input_begin and
 * nk_input_end). Returns false once the window has been closed. */
bool platform_poll(Platform *p, struct nk_context *ctx);

/* Blit the framebuffer to the display. No-op when headless. */
void platform_present(Platform *p);

/* Release the window, the X connection and the framebuffer. */
void platform_shutdown(Platform *p);

/* Clipboard text (Ctrl+V). Returns false when nothing is available. */
bool platform_clipboard_get(Platform *p, char *out, size_t out_sz);
bool platform_clipboard_set(Platform *p, const char *text, size_t len);

#endif /* CLAYCORD_PLATFORM_H */
