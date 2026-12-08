/*
 * platform_headless.c - the "window" for CI, --frames and screenshots.
 *
 * There is no display: the framebuffer is plain memory, the input snapshot is
 * always empty, and platform_present() does nothing. Everything above this file
 * - layout, rendering, the UI - runs exactly as it does on a desktop, which is
 * what makes the screenshots in CI meaningful.
 */
#include "platform.h"
#include "pngwrite.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>   /* getpid, for the copied-image temp name */

typedef struct {
    int unused;
} Headless;

bool platform_open(Platform *p, int width, int height, const char *title) {
    (void)title;
    if (!p || width <= 0 || height <= 0) return false;
    memset(p, 0, sizeof *p);

    Headless *h = calloc(1, sizeof *h);
    unsigned char *px = calloc((size_t)width * (size_t)height * 4u, 1);
    if (!h || !px) {
        free(h);
        free(px);
        return false;
    }

    p->impl = h;
    p->headless = true;
    p->pixels = px;
    p->width = width;
    p->height = height;
    p->pitch = width * 4;
    p->focused = true;
    return true;
}

/* The headless binary has no window and no GL: it draws with the software
 * rasteriser into a plain buffer, which is what makes --screenshot and the
 * self-test work without a display. */
const char *platform_renderer_name(void) { return "CPU (headless)"; }

bool platform_read_rgb(Platform *p, unsigned char *rgb, int w, int h) {
    if (!p || !p->pixels || !rgb || w <= 0 || h <= 0) return false;
    for (int y = 0; y < h; y++) {
        const unsigned char *src = p->pixels + (size_t)y * (size_t)p->pitch;
        unsigned char *dst = rgb + (size_t)y * (size_t)w * 3u;
        for (int x = 0; x < w; x++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            src += 4;
            dst += 3;
        }
    }
    return true;
}

bool platform_poll(Platform *p) {
    if (!p) return false;
    p->mouse_pressed = false;
    p->mouse_released = false;
    p->right_pressed = false;
    p->wheel = 0.0f;
    p->text_len = 0;
    p->text[0] = '\0';
    memset(p->key_pressed, 0, sizeof p->key_pressed);
    return !p->quit;
}

void platform_present(Platform *p) { (void)p; }

void platform_shutdown(Platform *p) {
    if (!p) return;
    free(p->impl);
    free(p->pixels);
    p->impl = NULL;
    p->pixels = NULL;
}

double platform_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void platform_sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

int platform_pick_files(Platform *p, char (*out)[512], int max) {
    (void)p;
    (void)out;
    (void)max;
    return 0;
}

bool platform_take_drop(Platform *p, char *out, size_t out_sz) {
    (void)p;
    /* Testing hook: CLAYCORD_UI_DROP=a:b lets a headless run exercise the same
     * drop queue the XDND code fills, so the attach-and-send path is covered
     * by the end-to-end test. Re-reading the variable when it changes lets a
     * self-test seed a drop after the window is already running. */
    static char list[1024];
    static char seen[1024];
    static char *cursor;
    const char *env = getenv("CLAYCORD_UI_DROP");
    if (strcmp(seen, env ? env : "") != 0) {
        snprintf(seen, sizeof seen, "%s", env ? env : "");
        snprintf(list, sizeof list, "%s", env ? env : "");
        cursor = list;
    }
    if (!cursor || !cursor[0]) {
        if (out && out_sz) out[0] = '\0';
        return false;
    }
    char *colon = strchr(cursor, ':');
    if (colon) *colon = '\0';
    snprintf(out, out_sz, "%s", cursor);
    cursor = colon ? colon + 1 : NULL;
    return out[0] != '\0';
}

bool platform_drop_active(Platform *p) {
    (void)p;
    return getenv("CLAYCORD_UI_DROP") != NULL;
}

/* The clipboard is a string in memory, seeded by CLAYCORD_CLIPBOARD_TEXT so a
 * screenshot or a self-test can paste a link without a desktop. The variable is
 * re-read on every call, so a test can change it between frames. */
static char hclip_text[4096];

bool platform_clipboard_get(Platform *p, char *out, size_t out_sz) {
    (void)p;
    if (!out || out_sz == 0) return false;
    const char *env = getenv("CLAYCORD_CLIPBOARD_TEXT");
    if (env) snprintf(hclip_text, sizeof hclip_text, "%s", env);
    if (!hclip_text[0]) {
        out[0] = '\0';
        return false;
    }
    snprintf(out, out_sz, "%s", hclip_text);
    return true;
}

/* Remember the last picture "copied", as a file path - enough for a self-test
 * to prove the menu row reached the platform. */
static char hclip_image_path[512];

const char *platform_clipboard_image_path(void) { return hclip_image_path; }

bool platform_clipboard_set_image(Platform *p, const unsigned char *rgba,
                                  int w, int h) {
    (void)p;
    if (!rgba || w <= 0 || h <= 0) return false;
    snprintf(hclip_image_path, sizeof hclip_image_path,
             "/tmp/claycord-copied-image-%d.png", (int)getpid());
    return png_write_rgba(hclip_image_path, rgba, w, h);
}

bool platform_clipboard_set(Platform *p, const char *text, size_t len) {
    (void)p;
    if (!text) return false;
    size_t n = len < sizeof hclip_text - 1 ? len : sizeof hclip_text - 1;
    memcpy(hclip_text, text, n);
    hclip_text[n] = '\0';
    /* A copy with no environment behind it still reads back. */
    setenv("CLAYCORD_CLIPBOARD_TEXT", hclip_text, 1);
    return true;
}

int platform_clipboard_get_files(Platform *p, char (*out)[512], int max) {
    (void)p;
    /* Testing hook: CLAYCORD_UI_PASTE=a:b pretends the clipboard held a file
     * list, so the Ctrl+V-attaches-files path is covered without a desktop.
     * Re-reading the variable when it changes lets a self-test seed a paste
     * after the window is already running. */
    static char list[1024];
    static char seen[1024];
    static char *cursor;
    const char *env = getenv("CLAYCORD_UI_PASTE");
    if (strcmp(seen, env ? env : "") != 0) {
        snprintf(seen, sizeof seen, "%s", env ? env : "");
        snprintf(list, sizeof list, "%s", env ? env : "");
        cursor = list;
    }
    int n = 0;
    while (cursor && cursor[0] && n < max) {
        char *colon = strchr(cursor, ':');
        if (colon) *colon = '\0';
        if (cursor[0]) snprintf(out[n], 512, "%s", cursor);
        if (cursor[0]) n++;
        cursor = colon ? colon + 1 : NULL;
    }
    return n;
}
