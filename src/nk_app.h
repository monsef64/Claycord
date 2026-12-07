/*
 * nk_app.h - Nuklear context + software framebuffer + platform, in one object.
 *
 * Frame shape (see main.c):
 *
 *     nk_app_begin(app);          // input: platform events -> nk_input_*
 *     ui_frame(app, dt);          // layout + widgets -> nk command buffer
 *     nk_app_end(app);            // rasterise the command buffer (rawfb) and
 *                                 // blit it to the window / keep it for a PNG
 *
 * Nuklear's raw framebuffer backend does the rasterising: filled rects,
 * rounded corners, circles, lines and glyph blitting, all on the CPU. Nothing
 * here touches OpenGL, SDL, GLFW or raylib.
 */
#ifndef CLAYCORD_NK_APP_H
#define CLAYCORD_NK_APP_H

#include <stdbool.h>

#include "nk_config.h"
#include "platform.h"

/* Pixel buffer beyond the glyph atlas (alpha8) that rawfb bakes into. */
#define NK_TEX_BYTES (1024 * 1024)

typedef struct NkApp {
    struct nk_context *ctx;
    struct rawfb_context *rawfb;
    Platform plat;

    /* Owns the baked glyph atlas (allocated here, kept alive while running). */
    unsigned char *tex;

    int width;
    int height;
    bool ok;
    bool headless;
} NkApp;

/* Open the platform (window or memory buffer), create the Nuklear context and
 * bake the fonts. Returns false when no window could be opened. */
bool nk_app_init(NkApp *app, int width, int height, bool headless);

/* Input phase: nk_input_begin(), platform events, nk_input_end(). */
void nk_app_begin(NkApp *app);

/* Render phase: rasterise + present. */
void nk_app_end(NkApp *app);

void nk_app_shutdown(NkApp *app);

/* Baked font whose height is closest to `px`, or NULL when only the built-in
 * bitmap font is available (no TrueType font on this machine). */
struct nk_font *nk_app_font(NkApp *app, float px);

/* Make `px` the font the following widgets measure with. */
void nk_app_use_font(NkApp *app, float px);

#endif /* CLAYCORD_NK_APP_H */
