/*
 * nk_app.c - Nuklear context, software framebuffer and font baking.
 *
 * The Nuklear context draws through nuklear_rawfb.h, which rasterises the
 * command buffer straight into Platform::pixels. That buffer is the window's
 * XImage in the windowed build and plain memory in the headless build, so the
 * pixels Claycord produces are identical either way.
 */
#include "nk_app.h"
#include "theme.h"
#include "util.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Last-resort font lookup: the first *.ttf under a font directory. Distributions
 * disagree wildly about paths, so guessing a fixed list is not enough. */
static const char *scan_font_dir(const char *dir, int depth, char *out, size_t out_sz) {
    if (depth <= 0) return NULL;

    DIR *d = opendir(dir);
    if (!d) return NULL;

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;

        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);

        size_t len = strlen(entry->d_name);
        if (len > 4 && strcasecmp(entry->d_name + len - 4, ".ttf") == 0) {
            FILE *f = fopen(path, "rb");
            if (f) {
                fclose(f);
                closedir(d);
                str_cpy(out, out_sz, path);
                return out;
            }
        }

        if (scan_font_dir(path, depth - 1, out, out_sz)) {
            closedir(d);
            return out;
        }
    }
    closedir(d);
    return NULL;
}

/* Font sizes baked into the atlas. Every size the UI asks for is snapped to
 * one of these, so glyphs are always drawn 1:1 from a 1:1 rasterisation (a
 * scaled glyph is what makes software-rendered text look blurry). */
static const float FONT_SIZES[] = { 11.0f, 13.0f, 15.0f, 17.0f, 20.0f, 26.0f, 34.0f };
#define FONT_COUNT ((int)(sizeof FONT_SIZES / sizeof FONT_SIZES[0]))

/* Fonts are looked up in the usual places; the first one that exists wins.
 * A user font can be forced with CLAYCORD_FONT=/path/to/font.ttf. */
static const char *const FONT_CANDIDATES[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/TTF/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
    "/Library/Fonts/Arial.ttf",
    "C:/Windows/Fonts/arial.ttf",
};

static const char *find_font(void) {
    /* Testing aid: force the built-in bitmap font to exercise the fallback. */
    if (getenv("CLAYCORD_NO_FONT")) return NULL;

    const char *env = getenv("CLAYCORD_FONT");
    if (env && env[0]) {
        FILE *f = fopen(env, "rb");
        if (f) {
            fclose(f);
            return env;
        }
        fprintf(stderr, "claycord: CLAYCORD_FONT=%s is not readable, using a system font\n", env);
    }

    for (size_t i = 0; i < sizeof FONT_CANDIDATES / sizeof FONT_CANDIDATES[0]; i++) {
        FILE *f = fopen(FONT_CANDIDATES[i], "rb");
        if (f) {
            fclose(f);
            return FONT_CANDIDATES[i];
        }
    }

    static char found[1024];
    if (scan_font_dir("/usr/share/fonts", 3, found, sizeof found)) return found;
    if (scan_font_dir("/usr/local/share/fonts", 2, found, sizeof found)) return found;
    if (getenv("CLAYCORD_TRACE")) fprintf(stderr, "trace: no .ttf under /usr/share/fonts\n");
    return NULL;
}

/* Nuklear asks for clipboard text through this hook (Ctrl+V in an edit box). */
static void nk_paste(nk_handle handle, struct nk_text_edit *edit) {
    NkApp *app = (NkApp *)handle.ptr;
    if (!app || !edit) return;

    char text[8192];
    if (!platform_clipboard_get(&app->plat, text, sizeof text)) return;
    if (text[0]) nk_textedit_paste(edit, text, (int)strlen(text));
}

static void nk_copy(nk_handle handle, const char *text, int len) {
    NkApp *app = (NkApp *)handle.ptr;
    if (!app || !text || len <= 0) return;
    platform_clipboard_set(&app->plat, text, (size_t)len);
}

bool nk_app_init(NkApp *app, int width, int height, bool headless) {
    if (!app) return false;
    memset(app, 0, sizeof *app);
    app->headless = headless;

    if (!platform_open(&app->plat, width, height, "Claycord")) {
        fprintf(stderr, "claycord: could not open a %s framebuffer\n",
                headless ? "headless" : "window");
        return false;
    }
    app->width = app->plat.width;
    app->height = app->plat.height;

    app->tex = malloc(NK_TEX_BYTES);
    if (!app->tex) {
        fprintf(stderr, "claycord: out of memory for the glyph atlas\n");
        platform_shutdown(&app->plat);
        return false;
    }

    const char *font_path = find_font();
    if (font_path) {
        app->rawfb = nk_rawfb_init_fonts(app->plat.pixels, app->tex, NK_TEX_BYTES,
                                         (unsigned)app->width, (unsigned)app->height,
                                         (unsigned)app->plat.pitch, app->plat.pl,
                                         font_path, FONT_SIZES, FONT_COUNT);
        if (app->rawfb)
            printf("claycord: font %s at %d sizes\n", font_path, FONT_COUNT);
    }
    if (!app->rawfb) {
        /* No usable TTF: Nuklear's built-in 8x8 bitmap font still renders, it
         * is just not pretty. Better a working window than none. */
        fprintf(stderr, "claycord: no TrueType font found, falling back to the "
                        "built-in bitmap font\n");
        app->rawfb = nk_rawfb_init(app->plat.pixels, app->tex,
                                   (unsigned)app->width, (unsigned)app->height,
                                   (unsigned)app->plat.pitch, app->plat.pl);
    }
    if (!app->rawfb) {
        fprintf(stderr, "claycord: could not initialise the software renderer\n");
        platform_shutdown(&app->plat);
        free(app->tex);
        app->tex = NULL;
        return false;
    }

    app->ctx = nk_rawfb_ctx(app->rawfb);
    app->ctx->clip.userdata = nk_handle_ptr(app);
    app->ctx->clip.paste = nk_paste;
    app->ctx->clip.copy = nk_copy;

    app->ok = true;
    return true;
}

void nk_app_begin(NkApp *app) {
    if (!app || !app->ok) return;

    /* Nuklear paints its own mouse pointer over the frame; in the headless
     * build there is no pointer, and it would show up at the origin of every
     * screenshot. */
    if (app->headless) app->ctx->style.cursor_visible = nk_false;

    nk_input_begin(app->ctx);
    platform_poll(&app->plat, app->ctx);
    nk_input_end(app->ctx);

    if (app->plat.resized) {
        app->width = app->plat.width;
        app->height = app->plat.height;
        nk_rawfb_resize_fb(app->rawfb, app->plat.pixels, (unsigned)app->width,
                           (unsigned)app->height, (unsigned)app->plat.pitch, app->plat.pl);
        nk_set_display_size(app->ctx, (float)app->width, (float)app->height);
        app->plat.resized = false;
    }
}

void nk_app_end(NkApp *app) {
    if (!app || !app->ok) return;

    /* Cleared with the theme's app background: the UI paints over it, but a
     * resize can expose a strip for one frame. */
    nk_rawfb_render(app->rawfb, theme_color(T_BG_APP), 1);
    platform_present(&app->plat);
}

void nk_app_shutdown(NkApp *app) {
    if (!app) return;
    if (app->rawfb) nk_rawfb_shutdown(app->rawfb);
    app->rawfb = NULL;
    app->ctx = NULL;

    platform_shutdown(&app->plat);
    free(app->tex);
    app->tex = NULL;
    app->ok = false;
}

struct nk_font *nk_app_font(NkApp *app, float px) {
    if (!app || !app->rawfb) return NULL;
    /* Only baked TrueType fonts are real nk_font objects; when the atlas holds
     * Nuklear's built-in bitmap font this returns NULL and the caller uses the
     * style font handle instead (see ui.c). */
    return nk_rawfb_font(app->rawfb, px);
}

void nk_app_use_font(NkApp *app, float px) {
    struct nk_font *font = nk_app_font(app, px);
    if (font) nk_rawfb_use_font(app->rawfb, font);
}
