/*
 * platform_headless.c - in-memory "window" for CI, screenshots and tests.
 *
 * Everything the windowed build does to pixels still happens here (Nuklear
 * rasterises into the same RGBA buffer); only the blit to a display is
 * missing, which is what makes `make smoke` and the PNG screenshots possible
 * on a machine with no X server at all.
 */
#include "platform.h"
#include "pixfmt.h"

#include <stdlib.h>
#include <string.h>

bool platform_open(Platform *p, int width, int height, const char *title) {
    (void)title;
    if (!p || width <= 0 || height <= 0) return false;

    p->headless = true;
    p->width = width;
    p->height = height;
    p->pitch = width * 4;

    p->pixels = calloc((size_t)p->pitch * (size_t)height, 1);
    if (!p->pixels) return false;

    /* 0x00RRGGBB with an unused (opaque) top byte - the same packing a
     * 24-bit X server wants, so PNGs and window pixels are directly
     * comparable. */
    pixfmt_pl_rgb32(&p->pl);

    p->focused = true;
    p->resized = false;
    return true;
}

bool platform_poll(Platform *p, struct nk_context *ctx) {
    (void)p;
    (void)ctx;
    return true;
}

void platform_present(Platform *p) { (void)p; }

void platform_shutdown(Platform *p) {
    if (!p) return;
    free(p->pixels);
    p->pixels = NULL;
}

bool platform_clipboard_get(Platform *p, char *out, size_t out_sz) {
    (void)p;
    if (out && out_sz) out[0] = '\0';
    return false;
}

bool platform_clipboard_set(Platform *p, const char *text, size_t len) {
    (void)p;
    (void)text;
    (void)len;
    return false;
}
