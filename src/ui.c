/*
 * ui.c - the Claycord user interface, laid out with Clay.
 *
 * Clay owns the layout: every pane, row and card below is declared as Clay
 * elements, and render.c turns the resulting command list into pixels. What
 * Clay has no concept of is text editing, so the three login fields and the
 * composer are real single-line editors (src/textfield.c): the element draws
 * its own background through Clay, and its text, selection, horizontal scroll
 * and caret are drawn onto the framebuffer afterwards, clipped to the box.
 *
 * Input arrives as a per-frame snapshot from the platform layer, so this file
 * never sees Xlib.
 */
#include "ui.h"

#include "clay.h"
#include "config.h"
#include "discord.h"
#include "font.h"
#include "gfx.h"
#include "emoji.h"
#include "imagecache.h"
#include "render.h"
#include "state.h"
#include "textfield.h"
#include "theme.h"
#include "util.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* Which input has the keyboard. */
#define F_NONE     0
#define F_TOKEN    6
#define F_EMAIL    7
#define F_PASS     8
#define F_MFA      9
#define F_COMPOSER 10

#define C(...) (__VA_ARGS__)
/* Dynamic Clay string from a NUL-terminated buffer. */
#define DSTR(s) ((Clay_String){.chars = (const char *)(s), \
                               .length = (int32_t)strlen(s), \
                               .isStaticallyAllocated = false})

#define MAX_FIELDS 4

static Platform *g_pl;
static double g_time;
static float g_scale;
static float g_scale_override;

static int  g_focus = F_TOKEN;
static bool g_focus_requested;
static int  g_login_mode; /* 0 = token, 1 = email + password */

static TextField g_tf_token, g_tf_email, g_tf_pass, g_tf_mfa, g_tf_composer;

static char g_token_input[TOKEN_MAX];
static char g_email_input[256];
static char g_password_input[256];
static char g_mfa_input[32];
static char g_composer[CONTENT_MAX];

static bool g_submit_requested;
static bool g_send_requested;
static int  g_pick_guild = -1;
static int  g_pick_channel = -1;

/* The channel whose history was last requested, so switching to a channel that
 * has no messages yet fetches it exactly once (and a guild whose channels only
 * arrived after the click still gets its messages). */
static char g_fetched_channel[32];

/* Bounding boxes captured after layout, used by the next frame to place the
 * caret and to decide which field a click landed in. */
typedef struct FieldBox {
    Clay_BoundingBox box;
    bool found;
} FieldBox;

static FieldBox g_box_token, g_box_email, g_box_pass, g_box_mfa, g_box_composer;

/* ---- images -------------------------------------------------------------
 * Avatars and server icons are PNGs from the CDN, decoded on a background
 * thread (src/imagecache.c). Clay has no concept of a bitmap, so each one is
 * declared as an ordinary Clay element - which is what gives it a position,
 * a size and a place inside the scroll containers - and the pixels are blitted
 * into that box after layout, exactly like the text fields. */

#define IMG_MAX 320

enum { IMG_CLIP_NONE = 0, IMG_CLIP_SIDEBAR, IMG_CLIP_MESSAGES };

typedef struct {
    Clay_ElementId id;
    char url[200];
    int clip;
    float radius;   /* < 0 means "circle": radius = half the drawn width */
} UIImageSlot;

static UIImageSlot g_img[IMG_MAX];
static int g_img_count;

static unsigned g_stat_hovers, g_stat_clicks, g_stat_chars, g_stat_keys;

/* ---- message rows -------------------------------------------------------
 * Each rendered row gets a stable Clay id and a slot here, so a click can be
 * turned back into "which message did the pointer land on" after the layout
 * has run. Clay keeps the bounding boxes, including the scroll offset, which
 * is what makes the hit test agree with what is on screen. */
#define MSG_SLOTS 256

typedef struct {
    Clay_ElementId id;
    char id_str[32];
    char author[USERNAME_MAX];
    char snippet[80];
} MsgSlot;

static MsgSlot g_msg[MSG_SLOTS];
static int g_msg_count;

/* ---- attachments --------------------------------------------------------
 * Up to four local files ride along with the next message. They come from the
 * paperclip button, from Ctrl+V of a path (or of file:// text a file manager
 * put on the clipboard), and from a drag-and-drop onto the window; all three
 * end up in the same list, which the composer shows above the input. */
#define ATTACH_MAX 4
#define ATTACH_PATH_MAX 512

static char g_attach[ATTACH_MAX][ATTACH_PATH_MAX];
static int g_attach_count;

/* Remove a file:// prefix and the percent escapes a file manager leaves in
 * the URI form, so both spellings point at the same file. */
static void attach_normalise(const char *in, char *out, size_t cap) {
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    if (strncmp(in, "file://", 7) == 0) {
        in += 7;
        if (strncmp(in, "localhost/", 10) == 0) in += 9;
    }
    size_t o = 0;
    for (; *in && o + 1 < cap; in++) {
        if (*in == '%' && in[1] && in[2]) {
            char hex[3] = {in[1], in[2], 0};
            char *end = NULL;
            long v = strtol(hex, &end, 16);
            if (end && *end == 0) {
                out[o++] = (char)v;
                in += 2;
                continue;
            }
        }
        if (*in == '\r' || *in == '\n') break;
        out[o++] = *in;
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\r' || out[o - 1] == '\n'))
        o--;
    out[o] = 0;
}

/* Add one path if it is a readable regular file we do not already hold. */
static bool attach_add(const char *raw) {
    if (!raw || !raw[0] || g_attach_count >= ATTACH_MAX) return false;
    char path[ATTACH_PATH_MAX];
    attach_normalise(raw, path, sizeof path);
    if (path[0] != '/') return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    for (int i = 0; i < g_attach_count; i++)
        if (strcmp(g_attach[i], path) == 0) return true;
    snprintf(g_attach[g_attach_count], ATTACH_PATH_MAX, "%s", path);
    g_attach_count++;
    return true;
}

static void attach_remove(int idx) {
    if (idx < 0 || idx >= g_attach_count) return;
    for (int i = idx; i + 1 < g_attach_count; i++)
        memcpy(g_attach[i], g_attach[i + 1], ATTACH_PATH_MAX);
    g_attach_count--;
}

static void attach_clear(void) { g_attach_count = 0; }

static const char *attach_label(int idx) {
    const char *slash = strrchr(g_attach[idx], '/');
    return slash ? slash + 1 : g_attach[idx];
}

/* The message the composer is answering (empty: a plain message). */
static char g_reply_to[32];
static char g_reply_author[USERNAME_MAX];

/* Headless testing hook: CLAYCORD_UI_WHEEL=n injects n wheel notches for the
 * first few frames, so the scroll smoothing can be screenshotted and checked
 * without a real mouse. */
static float g_test_wheel;
static int g_test_wheel_frames;
static bool g_test_wheel_done;

/* Headless testing hook: CLAYCORD_UI_THEME_SWITCH=name applies that palette on
 * frame 3, so the cross-fade can be screenshotted and compared. */
static char g_test_theme[16];
static int g_test_theme_frame;

/* Settings sheet (light / dark / system). */
static bool g_settings_open;
static char g_settings_note[96];

/* Reserve a slot for this frame and start the download. `url` may be empty:
 * the element is still declared, it just keeps its placeholder. */
static Clay_ElementId img_slot(const char *url, int clip, float radius) {
    if (g_img_count >= IMG_MAX)
        return Clay_GetElementIdWithIndex(CLAY_STRING("ImgOverflow"), 0);
    int i = g_img_count++;
    g_img[i].id = Clay_GetElementIdWithIndex(CLAY_STRING("Img"), (uint32_t)i);
    g_img[i].clip = clip;
    g_img[i].radius = radius;
    str_cpy(g_img[i].url, sizeof g_img[i].url, url ? url : "");
    if (url && url[0]) image_request(url);
    return g_img[i].id;
}

/* Is this image decoded already? (Used at build time to decide whether to
 * draw the initial letter as well.) */
static bool img_ready(const char *url) {
    return url && url[0] && image_request(url) > 0;
}

/* ---- smooth scrolling ----------------------------------------------------
 * Clay jumps straight to the wheel position. Smoothness comes from easing
 * between two numbers: `target` is where Clay wants the list, `value` is what
 * is on screen. Clay's own delta is read back every frame (so momentum, drag
 * scrolling and clamping keep working) and then the drawn offset is eased
 * towards it. */
#define SCROLL_SLOTS 4

typedef struct {
    Clay_ElementId id;
    float target;
    float value;
    bool init;
} ScrollState;

static ScrollState g_scroll[SCROLL_SLOTS];
static int g_scroll_count;

static ScrollState *scroll_track(Clay_ElementId id) {
    if (g_scroll_count >= SCROLL_SLOTS) return NULL;
    ScrollState *s = &g_scroll[g_scroll_count++];
    memset(s, 0, sizeof *s);
    s->id = id;
    return s;
}

static bool g_saw_text;
static bool g_mouse_down_prev;

static void *g_clay_mem;

/* Clay stores Clay_String by reference and only reads the characters when the
 * layout is finalised, i.e. after the declaring function has returned. Any text
 * built on the stack (channel names, timestamps, initials) therefore has to be
 * copied into storage that lives until Clay_EndLayout: this pool, reset once
 * per frame. */
static char g_strpool[128 * 1024];
static size_t g_strpool_used;

static void strpool_reset(void) { g_strpool_used = 0; }

static const char *fs(const char *fmt, ...) {
    if (g_strpool_used + 512 >= sizeof g_strpool) strpool_reset();
    char *dst = g_strpool + g_strpool_used;
    size_t room = sizeof g_strpool - g_strpool_used;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst, room, fmt, ap);
    va_end(ap);
    if (n < 0) return "";
    if ((size_t)n >= room) n = (int)room - 1;
    g_strpool_used += (size_t)n + 1;
    return dst;
}

/* ---- helpers ------------------------------------------------------------ */

static float ui_f(float v) { return v * g_scale; }

static float scale_for_height(int height) {
    /* 800 px tall is the design size. */
    float s = (float)height / 800.0f;
    if (s < 0.85f) s = 0.85f;
    if (s > 1.6f) s = 1.6f;
    return s;
}

void ui_set_scale(float scale) { g_scale_override = (scale > 0.0f) ? scale : 0.0f; }
float ui_scale(void) { return g_scale; }

static Color color(enum ThemeSlot slot) { return theme_color(slot); }

static void clay_error(Clay_ErrorData error) {
    fprintf(stderr, "clay: %s (line %d)\n", error.errorText.chars,
            error.errorType);
}

/* Nearest text field for a click, using last frame's boxes. */
static int field_at(float x, float y) {
    const FieldBox *boxes[MAX_FIELDS] = {&g_box_token, &g_box_email, &g_box_pass,
                                         &g_box_mfa};
    const int ids[MAX_FIELDS] = {F_TOKEN, F_EMAIL, F_PASS, F_MFA};
    for (int i = 0; i < MAX_FIELDS; i++) {
        const FieldBox *b = boxes[i];
        if (!b->found) continue;
        if (x >= b->box.x && x <= b->box.x + b->box.width &&
            y >= b->box.y && y <= b->box.y + b->box.height)
            return ids[i];
    }
    if (g_box_composer.found && x >= g_box_composer.box.x &&
        x <= g_box_composer.box.x + g_box_composer.box.width &&
        y >= g_box_composer.box.y &&
        y <= g_box_composer.box.y + g_box_composer.box.height)
        return F_COMPOSER;
    return F_NONE;
}

static TextField *tf_for(int focus, char **buf) {
    switch (focus) {
        case F_TOKEN:    *buf = g_token_input; return &g_tf_token;
        case F_EMAIL:    *buf = g_email_input; return &g_tf_email;
        case F_PASS:     *buf = g_password_input; return &g_tf_pass;
        case F_MFA:      *buf = g_mfa_input; return &g_tf_mfa;
        case F_COMPOSER: *buf = g_composer; return &g_tf_composer;
        default: *buf = NULL; return NULL;
    }
}

/* Width of the first `n` bytes of `s`, in pixels. */
static float prefix_width(const char *s, int n, int px) {
    return font_measure(px, s, n);
}

/* Caret index (bytes) nearest to x_rel pixels from the start of the text. */
static int caret_from_x(const TextField *tf, const char *buf, int px, float x_rel) {
    int n = (int)strlen(buf);
    int best = 0;
    float bestd = 1e9f;
    for (int i = 0; i <= n; i++) {
        if (i > 0 && i < n && ((unsigned char)buf[i] & 0xC0) == 0x80) continue;
        float w = prefix_width(buf, i, px) - tf->scroll;
        float d = fabsf(w - x_rel);
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

/* ---- smooth scrolling ---------------------------------------------------- */

/* One wheel notch, in pixels, before Clay's own 10x factor. */
#define WHEEL_PIXELS 9.0f

static void scroll_step(Platform *p, float dt) {
    /* Clay decides which container the wheel is over, clamps, and runs the
     * drag momentum; its result is read back as the *target*, and the offset
     * that actually gets drawn eases towards it. */
    float before[SCROLL_SLOTS];
    for (int i = 0; i < g_scroll_count; i++) {
        ScrollState *s = &g_scroll[i];
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(s->id);
        if (!d.found || !d.scrollPosition) { s->init = false; before[i] = 0.0f; continue; }
        before[i] = d.scrollPosition->y;
        if (!s->init) {
            /* First frame for this container: no animation, start where it is. */
            s->value = s->target = before[i];
            s->init = true;
        }
    }

    Clay_Vector2 delta = {0.0f, p->wheel * ui_f(WHEEL_PIXELS)};
    Clay_UpdateScrollContainers(true, delta, dt);

    for (int i = 0; i < g_scroll_count; i++) {
        ScrollState *s = &g_scroll[i];
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(s->id);
        if (!d.found || !d.scrollPosition) { s->init = false; continue; }

        /* Repeated notches accumulate: add Clay's step to the target, not to
         * the (lagging) drawn offset. */
        float moved = d.scrollPosition->y - before[i];
        s->target += moved;

        float min = -(d.contentDimensions.height - d.scrollContainerDimensions.height);
        if (min > 0.0f) min = 0.0f;
        if (s->target > 0.0f) s->target = 0.0f;
        if (s->target < min) s->target = min;

        s->value = util_scroll_ease(s->value, s->target, dt);
        d.scrollPosition->y = s->value;
    }
}

/* The offset currently drawn for a scroll container (0 at the top). */
static float scroll_value(Clay_ElementId id) {
    for (int i = 0; i < g_scroll_count; i++)
        if (g_scroll[i].id.id == id.id && g_scroll[i].init) return g_scroll[i].value;
    return 0.0f;
}

/* Put a container straight at its bottom (used when a channel opens). */
static void scroll_to_bottom(Clay_ElementId id) {
    for (int i = 0; i < g_scroll_count; i++) {
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(g_scroll[i].id);
        if (!d.found || !d.scrollPosition) continue;
        if (id.id != g_scroll[i].id.id) continue;
        float max = d.contentDimensions.height - d.scrollContainerDimensions.height;
        float y = max > 0.0f ? -max : 0.0f;
        d.scrollPosition->y = y;
        g_scroll[i].value = y;
        g_scroll[i].target = y;
        g_scroll[i].init = true;
        return;
    }
}

/* ---- theme-aware clay colours ------------------------------------------- */

static Clay_Color cc(Color c) {
    return (Clay_Color){(float)c.r, (float)c.g, (float)c.b, (float)c.a};
}

static Clay_Color slot(enum ThemeSlot s) { return cc(color(s)); }

static const Clay_Color AVATAR_PALETTE[] = {
    {88, 101, 242, 255}, {235, 69, 90, 255},  {67, 181, 129, 255},
    {250, 166, 26, 255}, {114, 137, 218, 255}, {149, 165, 166, 255},
    {188, 71, 209, 255}, {14, 171, 114, 255},
};

static Clay_Color avatar_color(const char *s) {
    unsigned h = 0;
    while (*s) h = h * 31 + (unsigned char)*s++;
    return AVATAR_PALETTE[h % (sizeof AVATAR_PALETTE / sizeof AVATAR_PALETTE[0])];
}

static void fmt_time(const char *iso, char *out, size_t n) {
    out[0] = '\0';
    if (!iso || !iso[0]) return;
    const char *t = strchr(iso, 'T');
    if (t && strlen(t) >= 6) snprintf(out, n, "%.5s", t + 1);
    else str_cpy(out, n, iso);
}

/* ---- text fields --------------------------------------------------------- */

typedef struct FieldSpec {
    const char *label;
    TextField *tf;
    char *buf;
    int cap;
    int focus;
    bool mask;
    Clay_ElementId id;
} FieldSpec;

/* Draw one editor into its Clay box: selection, text and caret, all clipped. */
static void draw_field(const FieldSpec *f, const FieldBox *fb, Color fg,
                       Color sel_bg, Color caret_c, int px) {
    if (!fb->found || !f->buf[0]) {
        /* Nothing to draw, but a focused empty field still shows a caret. */
        if (g_focus != f->focus || !fb->found) return;
    }
    float pad = ui_f(12);
    float x = fb->box.x + pad;
    float y = fb->box.y;
    float w = fb->box.width - pad * 2.0f;
    float h = fb->box.height;
    if (w <= 2.0f) return;

    float tw = prefix_width(f->buf, (int)strlen(f->buf), px);
    /* Keep the caret visible: scroll so that it is never outside [0, w]. */
    float caret_x = prefix_width(f->buf, f->tf->caret, px);
    if (caret_x - f->tf->scroll > w - 2.0f)
        f->tf->scroll = caret_x - w + 2.0f;
    if (caret_x - f->tf->scroll < 0.0f) f->tf->scroll = caret_x;
    if (f->tf->scroll > tw - w && tw > w) f->tf->scroll = tw - w;
    if (f->tf->scroll < 0.0f) f->tf->scroll = 0.0f;

    gfx_scissor_push((int)x, (int)y, (int)w, (int)h);

    float baseline = y + (h + font_ascent(px) - font_descent(px)) * 0.5f;

    /* Selection behind the text. */
    if (f->focus == g_focus && tf_has_selection(f->tf)) {
        float x0 = prefix_width(f->buf, tf_sel_start(f->tf), px) - f->tf->scroll;
        float x1 = prefix_width(f->buf, tf_sel_end(f->tf), px) - f->tf->scroll;
        gfx_rect(NULL, 0, 0, 0, 0, (Color){0, 0, 0, 0}); /* no-op, keeps intent */
        if (x1 > x0) {
            Surface s = platform_surface(g_pl);
            gfx_rect(&s, x + x0, y + ui_f(6), x1 - x0, h - ui_f(12), sel_bg);
        }
    }

    Surface surf = platform_surface(g_pl);
    if (f->mask) {
        /* One '*' per code point, so a password of Arabic characters still
         * looks like a password. */
        char stars[512];
        int k = 0;
        for (const char *p = f->buf; *p && k < (int)sizeof stars - 1; p++)
            if (((unsigned char)*p & 0xC0) != 0x80) stars[k++] = '*';
        stars[k] = '\0';
        font_draw(&surf, x - f->tf->scroll, baseline, px, fg, stars, k);
    } else {
        font_draw(&surf, x - f->tf->scroll, baseline, px, fg, f->buf, -1);
    }

    /* Caret: solid for the first half of the blink, gone for the second. */
    if (f->focus == g_focus && fmod(g_time, 1.06) < 0.62) {
        float cx = x + caret_x - f->tf->scroll;
        gfx_rect(&surf, cx, y + ui_f(8), 1.6f, h - ui_f(16), caret_c);
    }
    gfx_scissor_pop();
}

/* ---- click routing ------------------------------------------------------- */

#define ACT_NONE          0
#define ACT_LOGIN         1
#define ACT_TOGGLE        2
#define ACT_SETTINGS      3
#define ACT_CLOSE_SETTINGS 4
#define ACT_THEME_LIGHT   5
#define ACT_THEME_DARK    6
#define ACT_THEME_SYSTEM  7

static int g_pending_action;

/* Clay calls this while laying out any element the pointer is over, so a
 * press is recorded once, in layout order. */
static void on_hover(Clay_ElementId id, Clay_PointerData pd, void *userData) {
    (void)id;
    if (pd.state == CLAY_POINTER_DATA_PRESSED_THIS_FRAME)
        g_pending_action = (int)(intptr_t)userData;
}

/* ---- login screen -------------------------------------------------------- */

static void build_field(const char *label, const char *text_hint, bool focused,
                        bool mask, Clay_ElementId id) {
    (void)text_hint;
    (void)mask;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(16)}}}) {
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(12), .textColor = slot(T_TEXT_MUTED)}));
    }

    CLAY(id, {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(40)},
                   .padding = CLAY_PADDING_ALL((uint16_t)ui_f(12)),
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = focused ? slot(T_BG_INPUT) : slot(T_BG_HOVER),
        .cornerRadius = CLAY_CORNER_RADIUS(4),
        .border = focused ? (Clay_BorderElementConfig){
                      .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                          : (Clay_BorderElementConfig){0}}) {
        /* The text is drawn by draw_field() once the box is known. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1)}}}) {}
    }
}

static void build_login(void) {
    CLAY(CLAY_ID("Root"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = slot(T_BG_APP)}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(440)),
                                            CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                 .padding = {ui_f(28), ui_f(28), ui_f(28), ui_f(28)},
                                 .childGap = (uint16_t)ui_f(12)},
                      .backgroundColor = slot(T_BG_SIDEBAR),
                      .cornerRadius = CLAY_CORNER_RADIUS(10),
                      .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            /* Title */
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(CLAY_STRING("Claycord"), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(28), .textColor = slot(T_TEXT_BRIGHT)}));
            }
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(CLAY_STRING("Native Discord client - C, Clay and HarfBuzz"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(13),
                                            .textColor = slot(T_TEXT_MUTED)}));
            }

            /* Mode switch: token <-> email + password */
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_TOGGLE);
                CLAY_TEXT(DSTR(g_login_mode == 0 ? "Login with email & password"
                                                 : "Use a token instead"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(13),
                                            .textColor = slot(T_ACCENT_SOFT)}));
            }

            if (g_app.needs_mfa) {
                build_field("2FA code", "", g_focus == F_MFA, false,
                            CLAY_ID("mfa_field"));
            } else if (g_login_mode == 0) {
                build_field("Token", "", g_focus == F_TOKEN, false,
                            CLAY_ID("token_field"));
            } else {
                build_field("Email", "", g_focus == F_EMAIL, false,
                            CLAY_ID("email_field"));
                build_field("Password", "", g_focus == F_PASS, true,
                            CLAY_ID("pass_field"));
            }

            /* Login button */
            bool can_go = g_app.needs_mfa ? g_mfa_input[0] != '\0'
                          : (g_login_mode == 0 ? g_token_input[0] != '\0'
                                               : (g_email_input[0] && g_password_input[0]));
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(44)},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}},
                          .backgroundColor = can_go ? slot(T_ACCENT) : slot(T_BG_HOVER),
                          .cornerRadius = CLAY_CORNER_RADIUS(6)}) {
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_TOGGLE);
                CLAY_TEXT(DSTR(g_app.connecting ? "Connecting..." : "Login"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(16),
                                            .textColor = slot(T_TEXT_BRIGHT)}));
            }

            if (g_app.error[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(g_app.error), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_RED),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
                }
            } else if (g_app.status_text[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(g_app.status_text), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_GREEN),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
                }
            }
        }
    }
}

/* ---- main screen --------------------------------------------------------- */

/* The rail needs the guild list; gather it once per frame into a small array. */
#define RAIL_MAX 32
typedef struct RailEntry {
    char name[USERNAME_MAX];
    char id[32];
    char icon[128];
    bool is_dm;
} RailEntry;

static RailEntry g_rail[RAIL_MAX];
static size_t g_rail_count;

static void rail_collect(const Guild *g, size_t index, void *ud) {
    (void)ud;
    if (index >= RAIL_MAX) return;
    str_cpy(g_rail[index].name, USERNAME_MAX, g->name);
    str_cpy(g_rail[index].id, sizeof g_rail[index].id, g->id);
    str_cpy(g_rail[index].icon, sizeof g_rail[index].icon, g->icon);
    g_rail[index].is_dm = g->is_dm;
    if (index + 1 > g_rail_count) g_rail_count = index + 1;
}

static void build_guild_rail(void) {
    g_rail_count = 0;
    state_for_each_guild(rail_collect, NULL);

    int selected = state_selected_guild();
    CLAY(CLAY_ID("Rail"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(72)), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = CLAY_PADDING_ALL((uint16_t)ui_f(12)),
                   .childGap = (uint16_t)ui_f(8),
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_TOP}},
        .backgroundColor = slot(T_BG_RAIL)}) {
        for (size_t i = 0; i < g_rail_count; i++) {
            bool sel = (int)i == selected;
            const char *label = fs("%c", g_rail[i].is_dm
                                            ? '@'
                                            : (g_rail[i].name[0] ? g_rail[i].name[0] : '#'));

            /* A guild has an icon *hash*; the pixels are a CDN URL. DMs have
             * neither, so they keep the @ tile. */
            char url[320] = "";
            if (!g_rail[i].is_dm && g_rail[i].icon[0] && g_rail[i].id[0]) {
                snprintf(url, sizeof url, "%s/icons/%s/%s.png?size=64",
                         DISCORD_CDN_BASE, g_rail[i].id, g_rail[i].icon);
            }
            bool have_px = img_ready(url);
            Clay_ElementId tile = img_slot(url, IMG_CLIP_NONE, sel ? ui_f(16) : ui_f(24));

            CLAY(tile, {
                .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(48)), CLAY_SIZING_FIXED(ui_f(48))},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = sel ? slot(T_ACCENT) : slot(T_BG_HOVER),
                .cornerRadius = CLAY_CORNER_RADIUS(sel ? ui_f(16) : ui_f(24))}) {
                if (!have_px) {
                    CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(18),
                         .textColor = slot(sel ? T_ON_ACCENT : T_TEXT_NORMAL)}));
                }
            }
        }
    }
}

static void build_channel_rows(void);

/* The user panel: pinned to the bottom of the sidebar, outside the scroll
 * container, so it stays put while the channel list scrolls under it. */
static void build_profile_panel(void) {
    char uname[USERNAME_MAX] = "";
    str_cpy(uname, sizeof uname, g_app.user_name[0] ? g_app.user_name : "you");
    const char *status = g_app.gateway_ready ? "Online"
                         : (g_app.connecting ? "Connecting..." : "Offline");

    char url[320] = "";
    if (g_app.avatar_url[0]) str_cpy(url, sizeof url, g_app.avatar_url);
    bool have_px = img_ready(url);
    Clay_ElementId bubble = img_slot(url, IMG_CLIP_NONE, -1.0f);

    CLAY(CLAY_ID("Profile"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(58))},
                   .padding = {ui_f(10), ui_f(10), ui_f(8), ui_f(8)},
                   .childGap = (uint16_t)ui_f(8),
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = slot(T_BG_RAIL),
        .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
        CLAY(bubble, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(34)),
                                            CLAY_SIZING_FIXED(ui_f(34))},
                                 .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                    CLAY_ALIGN_Y_CENTER}},
                      .backgroundColor = avatar_color(uname),
                      .cornerRadius = CLAY_CORNER_RADIUS(ui_f(17))}) {
            if (!have_px) {
                CLAY_TEXT(DSTR(fs("%c", uname[0])), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_ON_ACCENT)}));
            }
        }

        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 1}}) {
            CLAY_TEXT(DSTR(fs("%s", uname)), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_TEXT_BRIGHT)}));
            CLAY_TEXT(DSTR(status), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
        }

        /* Settings lives here (bottom-left, like Discord) rather than in a menu
         * bar nobody would find in a borderless window. */
        CLAY(CLAY_ID("SettingsButton"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(58)), CLAY_SIZING_FIXED(ui_f(24))},
                       .padding = {ui_f(6), ui_f(6), 0, 0},
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_HOVER),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(5))}) {
            Clay_OnHover(on_hover, (void *)(intptr_t)ACT_SETTINGS);
            CLAY_TEXT(CLAY_STRING("Settings"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_NORMAL)}));
        }
    }
}

static void build_sidebar(void) {
    char gname[USERNAME_MAX] = "";
    state_selected_guild_name(gname, sizeof gname);
    if (!gname[0]) str_cpy(gname, sizeof gname, "Claycord");
    const char *gtitle = fs("%s", gname);

    /* The selected server's icon, if it has one, sits left of its name. */
    char gicon_url[320] = "";
    char gid[32] = "", gicon[128] = "";
    for (size_t i = 0; i < g_rail_count; i++) {
        if ((int)i != state_selected_guild()) continue;
        str_cpy(gid, sizeof gid, g_rail[i].id);
        str_cpy(gicon, sizeof gicon, g_rail[i].icon);
    }
    if (gid[0] && gicon[0])
        snprintf(gicon_url, sizeof gicon_url, "%s/icons/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, gid, gicon);
    bool have_icon = img_ready(gicon_url);
    Clay_ElementId header_icon = img_slot(gicon_url, IMG_CLIP_NONE, ui_f(6));

    CLAY(CLAY_ID("Sidebar"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(240)), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM},
        .backgroundColor = slot(T_BG_SIDEBAR)}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                                 .padding = {ui_f(12), ui_f(16), 0, 0},
                                 .childGap = (uint16_t)ui_f(8),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                      .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
            if (gicon_url[0]) {
                CLAY(header_icon, {
                    .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(22)),
                                          CLAY_SIZING_FIXED(ui_f(22))}},
                    .backgroundColor = slot(T_BG_HOVER),
                    .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                    if (!have_icon) {
                        CLAY_TEXT(DSTR(fs("%c", gname[0])), CLAY_TEXT_CONFIG(
                            {.fontSize = (uint16_t)ui_f(12),
                             .textColor = slot(T_TEXT_NORMAL)}));
                    }
                }
            }
            CLAY_TEXT(DSTR(gtitle), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_TEXT_BRIGHT)}));
        }

        CLAY(CLAY_ID("ChannelScroll"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = {ui_f(8), ui_f(8), ui_f(8), ui_f(8)},
                       .childGap = 2},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            build_channel_rows();
        }

        build_profile_panel();
    }
}

/* Channel rows are declared from the state callback, so the array is walked
 * once and each row declared inline. */
static int g_channel_index;
static int g_channel_selected;

static void channel_row(const Channel *c, size_t index, void *ud) {
    (void)ud;
    bool sel = (int)index == g_channel_selected;
    const char *sigil = (c->type == 1 || c->type == 3) ? "@" : "#";
    const char *label = fs("%s %s", sigil, c->name);
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("Channel"), (uint32_t)index), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(34))},
                   .padding = {ui_f(8), ui_f(8), ui_f(8), ui_f(8)},
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = sel ? slot(T_BG_ACTIVE) : slot(T_BG_SIDEBAR),
        .cornerRadius = CLAY_CORNER_RADIUS(4)}) {
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(15),
             .textColor = sel ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_MUTED)}));
    }
    g_channel_index++;
}

static void build_channel_rows(void) {
    g_channel_index = 0;
    g_channel_selected = state_selected_channel();
    state_for_each_channel(channel_row, NULL);
}

/* ---- messages ------------------------------------------------------------ */

/* "👍 3" for a unicode reaction, or the CDN picture's code point followed by
 * the count for a custom one. Both are ordinary text to the renderer, so a
 * custom emoji in a chip is drawn by the same code that draws it in a message. */
static const char *reaction_label(const Reaction *r) {
    if (r->emoji_id[0]) {
        char token[80], pic[16];
        snprintf(token, sizeof token, "<:%s:%s>", r->emoji, r->emoji_id);
        emoji_rewrite(token, pic, (int)sizeof pic);
        return fs("%s %d", pic, r->count);
    }
    return fs("%s %d", r->emoji[0] ? r->emoji : "?", r->count);
}

static void message_row(const Message *m, void *ud) {
    (void)ud;
    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);
    const char *when = fs("%s", timebuf);
    const char *init = fs("%c", m->author_name[0] ? m->author_name[0] : '?');

    char avatar_url[320] = "";
    if (m->author_avatar[0] && m->author_id[0])
        snprintf(avatar_url, sizeof avatar_url, "%s/avatars/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, m->author_id, m->author_avatar);
    bool have_px = img_ready(avatar_url);
    Clay_ElementId bubble = img_slot(avatar_url, IMG_CLIP_MESSAGES, -1.0f);

    Clay_ElementId row_id = Clay_GetElementIdWithIndex(CLAY_STRING("MsgRow"), 0);
    if (g_msg_count < MSG_SLOTS) {
        MsgSlot *slot = &g_msg[g_msg_count];
        slot->id = Clay_GetElementIdWithIndex(CLAY_STRING("MsgRow"),
                                              (uint32_t)g_msg_count);
        row_id = slot->id;
        str_cpy(slot->id_str, sizeof slot->id_str, m->id);
        str_cpy(slot->author, sizeof slot->author, m->author_name);
        str_cpy(slot->snippet, sizeof slot->snippet, m->content);
        g_msg_count++;
    }

    CLAY(row_id, {.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                             .childGap = (uint16_t)ui_f(12),
                             .padding = {ui_f(16), ui_f(16), ui_f(4), ui_f(4)},
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_TOP}}}) {
        CLAY(bubble, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(40)),
                                            CLAY_SIZING_FIXED(ui_f(40))},
                                 .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                    CLAY_ALIGN_Y_CENTER}},
                      .backgroundColor = avatar_color(m->author_name),
                      .cornerRadius = CLAY_CORNER_RADIUS(ui_f(20))}) {
            if (!have_px) {
                CLAY_TEXT(DSTR(init), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_ON_ACCENT)}));
            }
        }
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                 .childGap = 2}}) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childGap = (uint16_t)ui_f(8),
                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(DSTR(m->author_name), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(15),
                     .textColor = m->bot ? slot(T_GREEN) : slot(T_TEXT_BRIGHT)}));
                if (timebuf[0]) {
                    CLAY_TEXT(DSTR(when), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
                }
            }
            if (m->has_reply) {
                /* The answered message as one quiet line: a short rule, the
                 * author, then as much of their text as fits. The full parent
                 * is normally a few rows above anyway. */
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .childGap = (uint16_t)ui_f(6),
                                         .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                            CLAY_ALIGN_Y_CENTER}}}) {
                    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(2)),
                                                        CLAY_SIZING_FIXED(ui_f(12))}},
                                  .backgroundColor = slot(T_TEXT_MUTED)}) {
                    }
                    CLAY_TEXT(DSTR(fs("%s", m->reply_author[0] ? m->reply_author
                                                              : "a message")),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                .textColor = slot(T_ACCENT_SOFT)}));
                    if (m->reply_content[0]) {
                        CLAY_TEXT(DSTR(fs("%s", m->reply_content)),
                                  CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                    .textColor = slot(T_TEXT_MUTED),
                                                    .wrapMode = CLAY_TEXT_WRAP_NONE}));
                    }
                }
            }
            if (m->content[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                    CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(m->content), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(15),
                         .textColor = slot(T_TEXT_NORMAL),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
                }
            }
            if (m->reaction_count > 0) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .childGap = (uint16_t)ui_f(4),
                                         .padding = {0, 0, ui_f(4), 0},
                                         .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                            CLAY_ALIGN_Y_CENTER}}}) {
                    for (int r = 0; r < m->reaction_count; r++) {
                        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIT(),
                                                            CLAY_SIZING_FIT()},
                                                 .padding = {ui_f(7), ui_f(7),
                                                             ui_f(2), ui_f(2)}},
                                      .backgroundColor = slot(m->reactions[r].me
                                                                  ? T_ACCENT_SOFT
                                                                  : T_BG_INPUT),
                                      .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)),
                                      .border = {.width = {1, 1, 1, 1},
                                                 .color = slot(T_DIVIDER)}}) {
                            CLAY_TEXT(DSTR(reaction_label(&m->reactions[r])),
                                      CLAY_TEXT_CONFIG(
                                          {.fontSize = (uint16_t)ui_f(13),
                                           .textColor = slot(T_TEXT_NORMAL)}));
                        }
                    }
                }
            }
        }
    }
}

static void build_chat(void) {
    char cname[USERNAME_MAX] = "";
    char ctopic[1024] = "";
    state_selected_channel_info(cname, sizeof cname, ctopic, sizeof ctopic);
    int ctype = state_selected_channel_type();
    const char *sigil = (ctype == 1 || ctype == 3) ? "@" : "#";
    const char *cname_p = fs("%s", cname[0] ? cname : "No channel");
    const char *ctopic_p = fs("%s", ctopic);

    CLAY(CLAY_ID("Chat"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM},
        .backgroundColor = slot(T_BG_CHAT)}) {
        /* Header */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                                 .padding = {ui_f(16), ui_f(16), 0, 0},
                                 .childGap = (uint16_t)ui_f(8),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                      .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
            CLAY_TEXT(DSTR(sigil), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_MUTED)}));
            CLAY_TEXT(DSTR(cname_p), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            if (ctopic[0]) {
                CLAY_TEXT(DSTR(ctopic_p), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_TEXT_MUTED)}));
            }
        }

        /* Messages */
        CLAY(CLAY_ID("Messages"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = {0, 0, ui_f(8), ui_f(8)}},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            if (state_selected_message_count() == 0)
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .padding = {ui_f(16), ui_f(16), ui_f(8), ui_f(8)}}}) {
                    CLAY_TEXT(CLAY_STRING("No messages in this channel yet"),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(14),
                                                .textColor = slot(T_TEXT_MUTED)}));
                }
            state_for_each_message(message_row, NULL);
        }

        /* Files waiting to be sent, one chip each with its own remove box. */
        if (g_attach_count > 0) {
            CLAY(CLAY_ID("AttachStrip"), {
                .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(30))},
                           .padding = {ui_f(16), ui_f(12), 0, 0},
                           .childGap = (uint16_t)ui_f(6),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = slot(T_BG_INPUT)}) {
                for (int i = 0; i < g_attach_count; i++) {
                    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("AttachChip"),
                                                    (uint32_t)i), {
                        .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                                   .padding = {ui_f(8), ui_f(6), ui_f(2), ui_f(2)},
                                   .childGap = (uint16_t)ui_f(6),
                                   .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                      CLAY_ALIGN_Y_CENTER}},
                        .backgroundColor = slot(T_BG_CHAT),
                        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(9)),
                        .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
                        CLAY_TEXT(DSTR(fs("%s", attach_label(i))), CLAY_TEXT_CONFIG(
                            {.fontSize = (uint16_t)ui_f(12),
                             .textColor = slot(T_TEXT_NORMAL)}));
                        CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("AttachRemove"),
                                                        (uint32_t)i), {
                            .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                                       .padding = {ui_f(4), ui_f(4), 0, 0}},
                            .backgroundColor = slot(T_BG_INPUT),
                            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(7))}) {
                            CLAY_TEXT(CLAY_STRING("x"), CLAY_TEXT_CONFIG(
                                {.fontSize = (uint16_t)ui_f(11),
                                 .textColor = slot(T_TEXT_BRIGHT)}));
                        }
                    }
                }
            }
        }

        /* "Replying to ..." sits directly above the input, the way Discord
         * shows it, and has its own dismiss button. */
        if (g_reply_to[0]) {
            CLAY(CLAY_ID("ReplyStrip"), {
                .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(26))},
                           .padding = {ui_f(16), ui_f(12), 0, 0},
                           .childGap = (uint16_t)ui_f(8),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = slot(T_BG_INPUT)}) {
                CLAY_TEXT(DSTR(fs("Replying to %s",
                                  g_reply_author[0] ? g_reply_author : "a message")),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                            .textColor = slot(T_TEXT_MUTED)}));
                CLAY(CLAY_ID("ReplyCancel"), {
                    .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                               .padding = {ui_f(6), ui_f(6), ui_f(1), ui_f(1)}},
                    .backgroundColor = slot(T_BG_CHAT),
                    .cornerRadius = CLAY_CORNER_RADIUS(ui_f(9))}) {
                    CLAY_TEXT(CLAY_STRING("x"),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                .textColor = slot(T_TEXT_BRIGHT)}));
                }
            }
        }

        /* Composer row: the input box takes the width, the paperclip button
         * sits to its right. The button is a plain "+" tile rather than a
         * glyph, because a paperclip needs an emoji font that may not be
         * installed and a missing glyph would leave an empty box. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                            CLAY_SIZING_FIXED(ui_f(52))},
                                 .padding = {ui_f(12), ui_f(12), ui_f(8), ui_f(8)},
                                 .childGap = (uint16_t)ui_f(6),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                    CLAY_ALIGN_Y_CENTER}}}) {
        CLAY(CLAY_ID("composer_field"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(52))},
                       .padding = {ui_f(12), ui_f(12), ui_f(8), ui_f(8)},
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER},
                       .childGap = (uint16_t)ui_f(6)},
            .backgroundColor = slot(T_BG_INPUT),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8)),
            .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()}}}) {
                CLAY_TEXT(CLAY_STRING("|"), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_ACCENT_SOFT)}));
            }
        }
        CLAY(CLAY_ID("AttachButton"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(30)),
                                  CLAY_SIZING_FIXED(ui_f(30))},
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_INPUT),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8)),
            .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            CLAY_TEXT(CLAY_STRING("+"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_MUTED)}));
        }
        }
    }
}

/* ---- settings sheet ------------------------------------------------------ */

/* One row of the appearance picker. Active row: accent border + a checkmark. */
static void theme_option(const char *label, const char *mode, int action) {
    bool active = strcasecmp(theme_mode(), mode) == 0;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(38))},
                             .padding = {ui_f(12), ui_f(12), 0, 0},
                             .childGap = (uint16_t)ui_f(8),
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                  .backgroundColor = active ? slot(T_BG_ACTIVE) : slot(T_BG_HOVER),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6)),
                  .border = active ? (Clay_BorderElementConfig){
                                .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                            : (Clay_BorderElementConfig){0}}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(14),
             .textColor = active ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_NORMAL)}));
        if (active) {
            CLAY_TEXT(CLAY_STRING("\xE2\x9C\x93"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_ACCENT)}));
        }
    }
}

static void build_settings_sheet(void) {
    if (!g_settings_open) return;
    bool system_mode = strcasecmp(theme_mode(), "system") == 0;

    CLAY(CLAY_ID("SettingsOverlay"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT,
                     .offset = {0, 0}, .zIndex = 20},
        .backgroundColor = {0, 0, 0, 130}}) {
        CLAY_AUTO_ID({
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(340)), CLAY_SIZING_FIT()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = CLAY_PADDING_ALL((uint16_t)ui_f(18)),
                       .childGap = (uint16_t)ui_f(10)},
            .backgroundColor = slot(T_BG_SIDEBAR),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)),
            .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            CLAY_TEXT(CLAY_STRING("Appearance"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            CLAY_TEXT(CLAY_STRING("Light, dark, or whatever the desktop is using."),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                        .textColor = slot(T_TEXT_MUTED),
                                        .wrapMode = CLAY_TEXT_WRAP_WORDS}));

            theme_option("Light", "light", ACT_THEME_LIGHT);
            theme_option("Dark", "dark", ACT_THEME_DARK);
            theme_option("Match the system", "system", ACT_THEME_SYSTEM);

            if (system_mode) {
                CLAY_TEXT(DSTR(fs("The desktop asked for %s.", theme_name())),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                            .textColor = slot(T_TEXT_MUTED)}));
            } else if (g_settings_note[0]) {
                CLAY_TEXT(DSTR(g_settings_note), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
            }

            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(36))},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}},
                          .backgroundColor = slot(T_ACCENT),
                          .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_CLOSE_SETTINGS);
                CLAY_TEXT(CLAY_STRING("Done"), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_ON_ACCENT)}));
            }
        }
    }
}

static void build_main(void) {
    CLAY(CLAY_ID("Root"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}},
        .backgroundColor = slot(T_BG_APP)}) {
        build_guild_rail();
        build_sidebar();
        build_chat();
    }
    /* Floating, so it is painted over the panes regardless of layout order. */
    build_settings_sheet();
}

/* ---- input --------------------------------------------------------------- */

static void insert_text(TextField *tf, char *buf, int cap, const char *text) {
    if (!tf || !buf || !text || !text[0]) return;
    tf_insert(tf, buf, cap, text);
}

static void handle_shortcuts(void) {
    Platform *p = g_pl;
    /* The settings sheet owns the keyboard while it is up. */
    if (g_settings_open) return;
    char *buf = NULL;
    TextField *tf = tf_for(g_focus, &buf);
    int cap = 0;
    switch (g_focus) {
        case F_TOKEN: cap = TOKEN_MAX; break;
        case F_EMAIL: case F_PASS: cap = 256; break;
        case F_MFA: cap = 32; break;
        case F_COMPOSER: cap = CONTENT_MAX; break;
        default: break;
    }

    if (tf && p->ctrl) {
        char clip[4096];
        if (platform_key_pressed(p, 'a')) tf_select_all(tf);
        if (platform_key_pressed(p, 'c')) {
            if (tf_copy(tf, buf, clip, sizeof clip))
                platform_clipboard_set(p, clip, strlen(clip));
        }
        if (platform_key_pressed(p, 'x')) {
            if (tf_copy(tf, buf, clip, sizeof clip)) {
                platform_clipboard_set(p, clip, strlen(clip));
                tf_key(tf, buf, cap, TF_KEY_BACKSPACE, false);
            }
        }
        if (platform_key_pressed(p, 'v')) {
            char pasted[2048];
            if (platform_clipboard_get(p, pasted, sizeof pasted)) {
                /* A copied file arrives as a path or as a file:// URI. Paste
                 * that as an attachment; anything else is text. */
                if (attach_add(pasted)) return;
                /* Keep only printable characters: a token or a message line
                 * cannot contain newlines from a multi-line copy. */
                char clean[2048];
                int k = 0;
                for (const char *s = pasted; *s && k < (int)sizeof clean - 1; s++)
                    if ((unsigned char)*s >= 0x20 || *s == '\t') clean[k++] = *s;
                clean[k] = '\0';
                insert_text(tf, buf, cap, clean);
            }
        }
    }

    if (!tf) return;
    if (platform_key_pressed(p, PK_LEFT))
        tf_key(tf, buf, cap, p->ctrl ? TF_KEY_WORD_LEFT : TF_KEY_LEFT, p->shift);
    if (platform_key_pressed(p, PK_RIGHT))
        tf_key(tf, buf, cap, p->ctrl ? TF_KEY_WORD_RIGHT : TF_KEY_RIGHT, p->shift);
    if (platform_key_pressed(p, PK_HOME)) tf_key(tf, buf, cap, TF_KEY_HOME, p->shift);
    if (platform_key_pressed(p, PK_END)) tf_key(tf, buf, cap, TF_KEY_END, p->shift);
    if (platform_key_pressed(p, PK_BACKSPACE))
        tf_key(tf, buf, cap,
               p->ctrl ? TF_KEY_WORD_BACKSPACE : TF_KEY_BACKSPACE, false);
    if (platform_key_pressed(p, PK_DELETE)) tf_key(tf, buf, cap, TF_KEY_DELETE, false);

    if (p->text_len > 0) insert_text(tf, buf, cap, p->text);
}

static void handle_click(void) {
    Platform *p = g_pl;
    if (!p->mouse_pressed) return;
    g_stat_clicks++;

    /* With the settings sheet up, the only clickable things are its own rows
     * (handled by Clay's hover callbacks); a click must not also land on the
     * channel list behind it. */
    if (g_settings_open) return;

    int field = field_at(p->mouse_x, p->mouse_y);
    if (field != F_NONE) {
        char *buf = NULL;
        TextField *tf = tf_for(field, &buf);
        const FieldBox *fb = NULL;
        switch (field) {
            case F_TOKEN: fb = &g_box_token; break;
            case F_EMAIL: fb = &g_box_email; break;
            case F_PASS: fb = &g_box_pass; break;
            case F_MFA: fb = &g_box_mfa; break;
            default: fb = &g_box_composer; break;
        }
        if (tf && buf && fb) {
            int px = (int)ui_f(15);
            float rel = p->mouse_x - (fb->box.x + ui_f(12)) + tf->scroll;
            tf_set_caret(tf, caret_from_x(tf, buf, px, rel), false);
            g_focus = field;
            g_focus_requested = true;
            return;
        }
    }

    /* Rail clicks: the whole 72 px strip is carved into 48 px cells. */
    if (p->mouse_x < ui_f(72)) {
        float top = ui_f(12);
        int idx = (int)floorf((p->mouse_y - top) / ui_f(56));
        if (idx >= 0 && (size_t)idx < g_rail_count) {
            g_pick_guild = idx;
            g_focus = F_COMPOSER;
            return;
        }
    }
    /* Sidebar clicks: 48 px header, then 34 px rows with 8 px padding. The
     * list scrolls, so the click has to be translated into *content* space -
     * without this, clicking a row near the bottom of a scrolled list selects
     * whichever row happens to sit at that screen position. */
    if (p->mouse_x >= ui_f(72) && p->mouse_x < ui_f(72 + 240)) {
        float rows_top = ui_f(48 + 8);
        float scrolled = scroll_value(CLAY_ID("ChannelScroll"));
        float content_y = p->mouse_y - rows_top - scrolled;
        if (p->mouse_y >= rows_top && content_y >= 0.0f) {
            int idx = (int)floorf(content_y / ui_f(36));
            if (idx >= 0 && (size_t)idx < state_selected_channel_count()) {
                g_pick_channel = idx;
                g_focus = F_COMPOSER;
                return;
            }
        }
    }

    /* Paperclip: ask the desktop for a file. */
    {
        Clay_ElementData btn = Clay_GetElementData(CLAY_ID("AttachButton"));
        if (btn.found && p->mouse_x >= btn.boundingBox.x &&
            p->mouse_x <= btn.boundingBox.x + btn.boundingBox.width &&
            p->mouse_y >= btn.boundingBox.y &&
            p->mouse_y <= btn.boundingBox.y + btn.boundingBox.height) {
            char picked[4][ATTACH_PATH_MAX];
            int n = platform_pick_files(p, picked, 4);
            for (int i = 0; i < n; i++) attach_add(picked[i]);
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* A chip's remove box. */
    for (int i = 0; i < g_attach_count; i++) {
        Clay_ElementData d =
            Clay_GetElementData(Clay_GetElementIdWithIndex(CLAY_STRING("AttachRemove"),
                                                           (uint32_t)i));
        if (!d.found) continue;
        if (p->mouse_x >= d.boundingBox.x &&
            p->mouse_x <= d.boundingBox.x + d.boundingBox.width &&
            p->mouse_y >= d.boundingBox.y &&
            p->mouse_y <= d.boundingBox.y + d.boundingBox.height) {
            attach_remove(i);
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* Reply strip: its dismiss button is a fixed box of its own. */
    if (g_reply_to[0]) {
        Clay_ElementData cancel = Clay_GetElementData(CLAY_ID("ReplyCancel"));
        if (cancel.found && p->mouse_x >= cancel.boundingBox.x &&
            p->mouse_x <= cancel.boundingBox.x + cancel.boundingBox.width &&
            p->mouse_y >= cancel.boundingBox.y &&
            p->mouse_y <= cancel.boundingBox.y + cancel.boundingBox.height) {
            g_reply_to[0] = '\0';
            g_reply_author[0] = '\0';
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* A click on a message row answers it. Clay's bounding boxes already have
     * the scroll offset applied, so this agrees with what is on screen. */
    for (int i = 0; i < g_msg_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_msg[i].id);
        if (!d.found || !g_msg[i].id_str[0]) continue;
        if (p->mouse_x < d.boundingBox.x ||
            p->mouse_x > d.boundingBox.x + d.boundingBox.width ||
            p->mouse_y < d.boundingBox.y ||
            p->mouse_y > d.boundingBox.y + d.boundingBox.height)
            continue;
        str_cpy(g_reply_to, sizeof g_reply_to, g_msg[i].id_str);
        str_cpy(g_reply_author, sizeof g_reply_author, g_msg[i].author);
        g_focus = F_COMPOSER;
        return;
    }
}

static void handle_keys(void) {
    Platform *p = g_pl;

    if (g_settings_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_settings_open = false;
        return;
    }

    if (platform_key_pressed(p, PK_ENTER)) {
        if (g_app.logged_in) {
            if (g_composer[0]) g_send_requested = true;
        } else {
            g_submit_requested = true;
        }
    }

    if (!g_app.logged_in && platform_key_pressed(p, PK_TAB)) {
        if (g_app.needs_mfa) g_focus = F_MFA;
        else if (g_login_mode == 0) g_focus = F_TOKEN;
        else g_focus = (g_focus == F_EMAIL) ? F_PASS : F_EMAIL;
        g_focus_requested = true;
    }

    if (!g_app.logged_in) return;

    /* Navigation is on Alt+arrows while the composer has the caret, so plain
     * arrows keep moving the caret. */
    size_t guilds = state_guild_count();
    size_t channels = state_selected_channel_count();
    bool nav = p->alt || g_focus != F_COMPOSER;
    bool changed = false;

    if (nav && guilds > 0 && platform_key_pressed(p, PK_LEFT)) {
        size_t g = (size_t)state_selected_guild();
        g_pick_guild = (int)((g == 0) ? guilds - 1 : g - 1);
        changed = true;
    }
    if (nav && guilds > 0 && platform_key_pressed(p, PK_RIGHT)) {
        size_t g = (size_t)state_selected_guild();
        g_pick_guild = (int)((g + 1) % guilds);
        changed = true;
    }
    if (nav && channels > 0 && platform_key_pressed(p, PK_DOWN)) {
        size_t c = (size_t)state_selected_channel();
        g_pick_channel = (int)((c + 1) % channels);
        changed = true;
    }
    if (nav && channels > 0 && platform_key_pressed(p, PK_UP)) {
        size_t c = (size_t)state_selected_channel();
        g_pick_channel = (int)((c == 0) ? channels - 1 : c - 1);
        changed = true;
    }
    (void)changed;
}

static void apply_actions(void) {
    switch (g_pending_action) {
        case ACT_LOGIN:
            g_submit_requested = true;
            break;
        case ACT_TOGGLE:
            if (!g_app.needs_mfa) g_login_mode = g_login_mode ? 0 : 1;
            break;
        case ACT_SETTINGS:
            g_settings_open = !g_settings_open;
            break;
        case ACT_CLOSE_SETTINGS:
            g_settings_open = false;
            break;
        case ACT_THEME_LIGHT:
        case ACT_THEME_DARK:
        case ACT_THEME_SYSTEM: {
            const char *mode = g_pending_action == ACT_THEME_LIGHT ? "light"
                               : g_pending_action == ACT_THEME_DARK ? "dark"
                                                                    : "system";
            const char *resolved = theme_set(mode);
            if (resolved) {
                theme_save_preference();
                snprintf(g_settings_note, sizeof g_settings_note, "%s",
                         strcasecmp(mode, "system") == 0 ? "" : "Saved for next time.");
                /* The palette fades over ~220 ms; say so in the log so a
                 * screenshot test knows why the frame is mid-transition. */
                fprintf(stderr, "claycord: theme -> %s (%s)\n", mode, resolved);
            }
            break;
        }
        default:
            break;
    }
    g_pending_action = ACT_NONE;

    if (g_pick_guild >= 0) {
        int want = g_pick_guild;
        g_pick_guild = -1;
        state_select_guild(want);
        if ((int)state_selected_guild() == want) {
            /* Channel *names* come with GUILD_CREATE, which can be late or
             * missing; ask REST directly so the sidebar fills in on click. */
            char gid[32];
            state_selected_guild_id(gid, sizeof gid);
            if (gid[0] && strncmp(gid, "__", 2) != 0) discord_fetch_channels(gid);

            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) discord_fetch_messages(cid);
        }
    }
    if (g_pick_channel >= 0) {
        int want = g_pick_channel;
        g_pick_channel = -1;
        state_select_channel(want);
        if ((int)state_selected_channel() == want && state_selected_message_count() == 0) {
            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) discord_fetch_messages(cid);
        }
    }
    {
        /* Files dropped on the window since the last frame. */
        char drop[ATTACH_PATH_MAX];
        while (platform_take_drop(g_pl, drop, sizeof drop)) attach_add(drop);
    }
    if (g_send_requested) {
        g_send_requested = false;
        if (g_composer[0] || g_attach_count > 0) {
            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) {
                if (g_attach_count > 0) {
                    const char *paths[ATTACH_MAX];
                    for (int i = 0; i < g_attach_count; i++) paths[i] = g_attach[i];
                    discord_send_attachments(cid, g_composer,
                                             g_reply_to[0] ? g_reply_to : NULL,
                                             paths, g_attach_count);
                } else if (g_reply_to[0]) {
                    discord_send_reply(cid, g_composer, g_reply_to);
                } else {
                    discord_send_message(cid, g_composer);
                }
            }
            g_composer[0] = '\0';
            tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
            g_reply_to[0] = '\0';
            g_reply_author[0] = '\0';
            attach_clear();
        }
    }
    if (g_submit_requested && !g_app.connecting && !g_app.logged_in) {
        g_submit_requested = false;
        discord_login_token(g_token_input);
    }
}

/* ---- frame --------------------------------------------------------------- */

/* Custom emoji pictures are fetched through the same cache as avatars. The
 * emoji module only asks; it never owns a socket or a lock of its own. */
static bool emoji_image_provider(const char *url, EmojiPixels *out) {
    ImageId id = image_request(url);
    if (id <= 0) return false;
    int w = 0, h = 0;
    const unsigned char *px = image_pixels(id, &w, &h);
    if (!px || w <= 0 || h <= 0) return false;
    out->rgba = px;
    out->w = w;
    out->h = h;
    return true;
}

bool ui_init(Platform *p) {
    g_pl = p;
    image_init();
    emoji_set_image_provider(emoji_image_provider);
    /* Order matters: the palette from --theme / CLAYCORD_THEME wins, otherwise
     * the one last picked in the settings sheet is restored. Either way the
     * first frame is already the right colour - no fade on startup. */
    theme_set(NULL);
    if (!theme_is_explicit())
        theme_load_preference();
    theme_advance(1.0f);

    g_scroll_count = 0;
    scroll_track(CLAY_ID("Messages"));
    scroll_track(CLAY_ID("ChannelScroll"));
    g_scale = g_scale_override > 0.0f ? g_scale_override
                                      : scale_for_height(p->height);

    if (!font_init()) return false;

    uint32_t need = Clay_MinMemorySize();
    g_clay_mem = malloc(need);
    if (!g_clay_mem) return false;
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(need, g_clay_mem);
    Clay_Initialize(arena, (Clay_Dimensions){(float)p->width, (float)p->height},
                    (Clay_ErrorHandler){clay_error});
    Clay_SetMeasureTextFunction(render_measure_text, NULL);

    /* Testing aid: prefill the token so a long value can be screenshotted. */
    const char *prefill = getenv("CLAYCORD_PREFILL_TOKEN");
    if (prefill && prefill[0]) {
        str_cpy(g_token_input, sizeof g_token_input, prefill);
        tf_sync(&g_tf_token, g_token_input, TOKEN_MAX);
    }
    /* Screenshot/testing hook: open the appearance sheet without a click. */
    const char *switch_theme = getenv("CLAYCORD_UI_THEME_SWITCH");
    if (switch_theme && switch_theme[0]) {
        str_cpy(g_test_theme, sizeof g_test_theme, switch_theme);
        fprintf(stderr, "claycord: theme switch scheduled -> %s\n", g_test_theme);
    }

    const char *wheel = getenv("CLAYCORD_UI_WHEEL");
    if (wheel && wheel[0]) g_test_wheel = (float)atof(wheel);

    const char *sheet = getenv("CLAYCORD_UI_SETTINGS");
    if (sheet && sheet[0] && sheet[0] != '0') g_settings_open = true;

    g_focus = F_TOKEN;
    return true;
}

void ui_shutdown(void) {
    image_shutdown();
    free(g_clay_mem);
    g_clay_mem = NULL;
}

static void cache_boxes(void) {
    Clay_ElementData d;
    d = Clay_GetElementData(CLAY_ID("token_field"));
    g_box_token = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("email_field"));
    g_box_email = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("pass_field"));
    g_box_pass = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("mfa_field"));
    g_box_mfa = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("composer_field"));
    g_box_composer = (FieldBox){d.boundingBox, d.found};
}

static void draw_fields(void) {
    Surface s = platform_surface(g_pl);
    int px = (int)ui_f(15);
    Color fg = color(T_TEXT_NORMAL);
    Color sel = color(T_ACCENT_SOFT);

    FieldSpec specs[4] = {
        {"Token", &g_tf_token, g_token_input, TOKEN_MAX, F_TOKEN, false, CLAY_ID("token_field")},
        {"Email", &g_tf_email, g_email_input, 256, F_EMAIL, false, CLAY_ID("email_field")},
        {"Password", &g_tf_pass, g_password_input, 256, F_PASS, true, CLAY_ID("pass_field")},
        {"2FA code", &g_tf_mfa, g_mfa_input, 32, F_MFA, false, CLAY_ID("mfa_field")},
    };
    const FieldBox *boxes[4] = {&g_box_token, &g_box_email, &g_box_pass, &g_box_mfa};
    for (int i = 0; i < 4; i++) {
        if (!boxes[i]->found) continue;
        draw_field(&specs[i], boxes[i], fg, sel, color(T_TEXT_BRIGHT), px);
    }
    (void)s;

    if (g_box_composer.found) {
        /* The composer draws its own hint when empty. */
        FieldSpec spec = {"Message", &g_tf_composer, g_composer, CONTENT_MAX,
                          F_COMPOSER, false, CLAY_ID("composer_field")};
        if (!g_composer[0] && g_focus != F_COMPOSER) {
            Surface surf = platform_surface(g_pl);
            float pad = ui_f(12);
            gfx_scissor_push((int)(g_box_composer.box.x + pad),
                             (int)g_box_composer.box.y,
                             (int)(g_box_composer.box.width - pad * 2),
                             (int)g_box_composer.box.height);
            float baseline = g_box_composer.box.y +
                             (g_box_composer.box.height + font_ascent(px) -
                              font_descent(px)) * 0.5f;
            char hint[USERNAME_MAX + 16];
            char cname[USERNAME_MAX] = "";
            state_selected_channel_name(cname, sizeof cname);
            int ctype = state_selected_channel_type();
            snprintf(hint, sizeof hint, "Message %s%s",
                     (ctype == 1 || ctype == 3) ? "@" : "#", cname);
            font_draw(&surf, g_box_composer.box.x + pad + ui_f(10), baseline, px,
                      color(T_TEXT_MUTED), hint, -1);
            gfx_scissor_pop();
        } else {
            draw_field(&spec, &g_box_composer, fg, sel, color(T_TEXT_BRIGHT), px);
        }
    }
}

/* Blit the avatars and icons into the boxes Clay laid out for them. Runs after
 * render_clay(), so an image covers its placeholder; the scroll containers'
 * boxes are re-used as scissor rectangles so a message avatar cannot paint over
 * the channel header. */
static void draw_images(void) {
    if (g_img_count == 0) return;
    Surface surf = platform_surface(g_pl);

    Clay_ElementData sidebar = Clay_GetElementData(CLAY_ID("ChannelScroll"));
    Clay_ElementData messages = Clay_GetElementData(CLAY_ID("Messages"));

    for (int i = 0; i < g_img_count; i++) {
        if (!g_img[i].url[0]) continue;
        Clay_ElementData d = Clay_GetElementData(g_img[i].id);
        if (!d.found) continue;

        ImageId id = image_request(g_img[i].url);
        int w = 0, h = 0;
        const unsigned char *px = id > 0 ? image_pixels(id, &w, &h) : NULL;
        if (!px) continue;

        bool clipped = false;
        if (g_img[i].clip == IMG_CLIP_SIDEBAR && sidebar.found) {
            gfx_scissor_push((int)floorf(sidebar.boundingBox.x),
                             (int)floorf(sidebar.boundingBox.y),
                             (int)ceilf(sidebar.boundingBox.width),
                             (int)ceilf(sidebar.boundingBox.height));
            clipped = true;
        } else if (g_img[i].clip == IMG_CLIP_MESSAGES && messages.found) {
            gfx_scissor_push((int)floorf(messages.boundingBox.x),
                             (int)floorf(messages.boundingBox.y),
                             (int)ceilf(messages.boundingBox.width),
                             (int)ceilf(messages.boundingBox.height));
            clipped = true;
        }

        float radius = g_img[i].radius < 0.0f
                           ? d.boundingBox.width * 0.5f
                           : g_img[i].radius;
        gfx_image(&surf, d.boundingBox.x, d.boundingBox.y, d.boundingBox.width,
                  d.boundingBox.height, px, w, h, radius);
        if (clipped) gfx_scissor_pop();
    }
}

/* Does this frame have anything to show?
 *
 * Drawing is not free: the layout runs, every glyph is composited and the frame
 * goes across to the GPU. A chat window that is sitting still does none of
 * that, so the loop asks first. Anything that can change the picture is
 * covered: input, a palette fade, a scroll that is still easing, a picture that
 * just arrived, any change to the model, and - as a floor - a redraw twice a
 * second so the text caret blinks and nothing can stay stale for long. */
bool ui_need_frame(Platform *p) {
    static unsigned long last_state, last_images;
    static float last_x = -1.0f, last_y = -1.0f;
    static int last_down;
    static unsigned long frames_since_draw;

    bool first = (last_state == 0 && last_images == 0 && frames_since_draw == 0);
    bool input = p->mouse_pressed || p->mouse_released || p->mouse_down != last_down ||
                 p->mouse_x != last_x || p->mouse_y != last_y || p->wheel != 0.0f ||
                 p->text_len > 0 || p->resized || p->quit;
    for (int k = 0; k < PK_MAX && !input; k++)
        if (p->key_pressed[k]) input = true;

    last_x = p->mouse_x;
    last_y = p->mouse_y;
    last_down = p->mouse_down;

    bool animating = theme_transition_active();
    for (int i = 0; i < g_scroll_count; i++)
        if (g_scroll[i].value != g_scroll[i].target) animating = true;

    unsigned long st = state_version();
    unsigned long im = image_generation();
    bool changed = st != last_state || im != last_images;
    last_state = st;
    last_images = im;

    frames_since_draw++;
    if (first || input || animating || changed || frames_since_draw >= 30) {
        frames_since_draw = 0;
        return true;
    }
    return false;
}

void ui_frame(Platform *p, float dt) {
    g_pl = p;
    g_time += dt;
    g_scale = g_scale_override > 0.0f ? g_scale_override
                                      : scale_for_height(p->height);

    if (p->mouse_pressed) g_mouse_down_prev = true;
    if (!p->mouse_down) g_mouse_down_prev = false;
    if (p->text_len) { g_saw_text = true; g_stat_chars += (unsigned)p->text_len; }
    for (int k = 0; k < PK_MAX; k++)
        if (p->key_pressed[k]) g_stat_keys++;

    if (g_test_theme[0] && ++g_test_theme_frame == 3) {
        const char *resolved = theme_set(g_test_theme);
        fprintf(stderr, "claycord: theme -> %s (%s)\n", g_test_theme,
                resolved ? resolved : "?");
    }
    theme_advance(dt);

    Clay_SetLayoutDimensions((Clay_Dimensions){(float)p->width, (float)p->height});

    /* The wheel only reaches the container under the pointer, so the test hook
     * parks the pointer over the middle of the window first. */
    if (g_test_wheel != 0.0f && g_test_wheel_frames < 6) {
        p->mouse_x = (float)p->width * 0.6f;
        p->mouse_y = (float)p->height * 0.5f;
        p->wheel = g_test_wheel;
        g_test_wheel_frames++;
        fprintf(stderr, "ui: test wheel %.1f on frame %d\n", g_test_wheel,
                g_test_wheel_frames);
    }

    Clay_SetPointerState((Clay_Vector2){p->mouse_x, p->mouse_y}, p->mouse_down);
    scroll_step(p, dt);

    if (g_test_wheel != 0.0f && !g_test_wheel_done) {
        bool settled = true;
        for (int i = 0; i < g_scroll_count; i++) {
            Clay_ScrollContainerData d = Clay_GetScrollContainerData(g_scroll[i].id);
            if (!d.found || !d.scrollPosition) continue;
            fprintf(stderr, "ui: scroll %s value=%.1f target=%.1f\n",
                    i ? "sidebar" : "messages", g_scroll[i].value, g_scroll[i].target);
            if (g_scroll[i].value != g_scroll[i].target) settled = false;
        }
        if (settled && g_test_wheel_frames >= 6) {
            g_test_wheel_done = true;
            fprintf(stderr, "ui: scroll settled at %.1f\n", g_scroll[0].value);
        }
    }

    handle_click();
    handle_shortcuts();
    handle_keys();

    strpool_reset();
    g_img_count = 0;
    g_msg_count = 0;
    Clay_BeginLayout();
    if (g_app.logged_in) build_main();
    else build_login();
    Clay_RenderCommandArray cmds = Clay_EndLayout(dt);

    Surface surf = platform_surface(p);
    gfx_scissor_reset();
    gfx_clear(&surf, color(T_BG_APP));
    render_clay(cmds, &surf);

    cache_boxes();
    draw_images();
    draw_fields();

    /* Auto-scroll the message list to the bottom when a channel opens. */
    if (state_take_auto_scroll()) scroll_to_bottom(CLAY_ID("Messages"));

    apply_actions();

    /* Lazy history: the moment a channel is on screen with nothing in it, ask
     * the network thread for its messages. */
    if (g_app.logged_in) {
        char cid[32];
        state_selected_channel_id(cid, sizeof cid);
        if (cid[0] && strcmp(cid, g_fetched_channel) != 0 &&
            state_selected_message_count() == 0) {
            str_cpy(g_fetched_channel, sizeof g_fetched_channel, cid);
            discord_fetch_messages(cid);
        }
    }

    (void)g_channel_index;
}

bool ui_selftest(void) {
    Platform p;
    if (!platform_open(&p, 1000, 700, "claycord selftest")) {
        fprintf(stderr, "ui: cannot open a headless surface\n");
        return false;
    }
    bool ok = true;

    state_seed_demo();
    g_app.logged_in = true;
    str_cpy(g_app.user_name, sizeof g_app.user_name, "you");
    if (!ui_init(&p)) {
        platform_shutdown(&p);
        fprintf(stderr, "ui: init failed\n");
        return false;
    }

    const float dt = 1.0f / 60.0f;
    g_focus = F_NONE;

    /* Two frames: the first lays out, the second gives every box a position. */
    ui_frame(&p, dt);
    ui_frame(&p, dt);

    /* 1. Clicking the composer must move the caret there. */
    if (g_box_composer.found) {
        p.mouse_x = g_box_composer.box.x + g_box_composer.box.width * 0.5f;
        p.mouse_y = g_box_composer.box.y + g_box_composer.box.height * 0.5f;
        p.mouse_pressed = true;
        p.mouse_down = true;
        ui_frame(&p, dt);
        p.mouse_pressed = false;
        p.mouse_down = false;
        if (g_focus != F_COMPOSER) {
            fprintf(stderr, "ui: a click in the composer did not focus it\n");
            ok = false;
        }
    } else {
        fprintf(stderr, "ui: the composer was never laid out\n");
        ok = false;
    }

    /* 2. Typed text has to reach the buffer. */
    str_cpy(p.text, sizeof p.text, "hi");
    p.text_len = 2;
    ui_frame(&p, dt);
    p.text_len = 0;
    p.text[0] = '\0';
    if (strcmp(g_composer, "hi") != 0) {
        fprintf(stderr, "ui: typed text did not arrive ('%s')\n", g_composer);
        ok = false;
    }

    /* 3. ... and Backspace has to remove it. */
    p.key_pressed[PK_BACKSPACE] = true;
    ui_frame(&p, dt);
    p.key_pressed[PK_BACKSPACE] = false;
    if (strcmp(g_composer, "h") != 0) {
        fprintf(stderr, "ui: Backspace did not delete ('%s')\n", g_composer);
        ok = false;
    }

    /* 4. The settings button opens the sheet, Escape closes it. */
    Clay_ElementData btn = Clay_GetElementData(CLAY_ID("SettingsButton"));
    if (btn.found) {
        p.mouse_x = btn.boundingBox.x + btn.boundingBox.width * 0.5f;
        p.mouse_y = btn.boundingBox.y + btn.boundingBox.height * 0.5f;
        p.mouse_pressed = true;
        p.mouse_down = true;
        ui_frame(&p, dt);
        p.mouse_pressed = false;
        p.mouse_down = false;
        ui_frame(&p, dt);
        if (!g_settings_open) {
            fprintf(stderr, "ui: the settings button did nothing\n");
            ok = false;
        }
        p.key_pressed[PK_ESCAPE] = true;
        ui_frame(&p, dt);
        p.key_pressed[PK_ESCAPE] = false;
        if (g_settings_open) {
            fprintf(stderr, "ui: Escape did not close the settings sheet\n");
            ok = false;
        }
    } else {
        fprintf(stderr, "ui: the settings button was never laid out\n");
        ok = false;
    }

    /* 5. Clicking a server in the rail has to select it (and therefore load
     * its channel names). */
    if (state_guild_count() > 1) {
        int want = (state_selected_guild() == 0) ? 1 : 0;
        p.mouse_x = ui_f(36);
        p.mouse_y = ui_f(12) + ui_f(56) * (float)want + ui_f(10);
        p.mouse_pressed = true;
        p.mouse_down = true;
        ui_frame(&p, dt);
        p.mouse_pressed = false;
        p.mouse_down = false;
        ui_frame(&p, dt);
        if (state_selected_guild() != want) {
            fprintf(stderr, "ui: clicking the rail selected guild %d, wanted %d\n",
                    state_selected_guild(), want);
            ok = false;
        }
    }

    /* 6. A click on a message row has to become a reply target, and the
     * attachment list has to accept a real file, ignore a duplicate and drop
     * it again. */
    /* Back to the demo channel: the rail test above may have left the
     * selection on a server with no messages. */
    state_select_guild(1);
    state_select_channel(0);
    ui_frame(&p, dt);
    ui_frame(&p, dt);

    if (g_msg_count > 0) {
        Clay_ElementData row = Clay_GetElementData(g_msg[g_msg_count - 1].id);
        if (!row.found) {
            fprintf(stderr, "ui: the last message row has no box\n");
            ok = false;
        } else {
            p.mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
            p.mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (!g_reply_to[0]) {
                fprintf(stderr, "ui: clicking a message did not set a reply\n");
                ok = false;
            }
            if (g_reply_to[0]) {
                Clay_ElementData cancel = Clay_GetElementData(CLAY_ID("ReplyCancel"));
                if (cancel.found) {
                    p.mouse_x = cancel.boundingBox.x + 2.0f;
                    p.mouse_y = cancel.boundingBox.y + 2.0f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    if (g_reply_to[0]) {
                        fprintf(stderr, "ui: the reply strip would not close\n");
                        ok = false;
                    }
                }
            }
        }
    } else {
        fprintf(stderr, "ui: no message rows were laid out\n");
        ok = false;
    }

    {
        const char *tmp = "/tmp/claycord-selftest-attach.txt";
        FILE *f = fopen(tmp, "w");
        if (f) {
            fputs("attachment", f);
            fclose(f);
        }
        if (!attach_add(tmp) || g_attach_count != 1) {
            fprintf(stderr, "ui: a real file was not attached\n");
            ok = false;
        }
        attach_add(tmp); /* duplicate: must not count twice */
        if (g_attach_count != 1) {
            fprintf(stderr, "ui: the same file attached twice (%d)\n", g_attach_count);
            ok = false;
        }
        char uri[600];
        snprintf(uri, sizeof uri, "file://%s", tmp);
        attach_add(uri); /* the same file as a URI */
        if (g_attach_count != 1) {
            fprintf(stderr, "ui: a file:// URI was not recognised as the same file\n");
            ok = false;
        }
        if (attach_add("/tmp/claycord-selftest-missing.txt")) {
            fprintf(stderr, "ui: a missing file was attached\n");
            ok = false;
        }
        ui_frame(&p, dt);
        if (!Clay_GetElementData(CLAY_ID("AttachStrip")).found) {
            fprintf(stderr, "ui: the attachment strip was not drawn\n");
            ok = false;
        }
        attach_remove(0);
        if (g_attach_count != 0) {
            fprintf(stderr, "ui: removing the attachment left %d\n", g_attach_count);
            ok = false;
        }
        remove(tmp);
    }

    /* 7. An idle window must stop redrawing, and any input must wake it up
     * again. Without this the loop is back to compositing the same frame
     * sixty times a second. */
    {
        ui_frame(&p, dt);
        (void)ui_need_frame(&p);   /* the first look may see the change above */
        if (ui_need_frame(&p)) {
            fprintf(stderr, "ui: an idle frame still asks to be redrawn\n");
            ok = false;
        }
        p.mouse_x += 3.0f;
        if (!ui_need_frame(&p)) {
            fprintf(stderr, "ui: moving the mouse did not wake the frame loop\n");
            ok = false;
        }
        (void)ui_need_frame(&p);
        ui_frame(&p, dt);
        (void)ui_need_frame(&p);
        p.key_pressed[PK_BACKSPACE] = true;
        if (!ui_need_frame(&p)) {
            fprintf(stderr, "ui: a key press did not wake the frame loop\n");
            ok = false;
        }
        p.key_pressed[PK_BACKSPACE] = false;
        (void)ui_need_frame(&p);
        ui_frame(&p, dt);
    }

    /* 8. A palette switch has to start a fade and finish on the palette. */
    if (theme_set("light")) {
        if (!theme_transition_active()) {
            fprintf(stderr, "ui: switching to light did not start a fade\n");
            ok = false;
        }
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
        if (theme_transition_active()) {
            fprintf(stderr, "ui: the palette fade never finished\n");
            ok = false;
        }
        theme_set("dark");
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
    }

    ui_shutdown();
    platform_shutdown(&p);
    state_clear();
    g_app.logged_in = false;
    g_focus = F_TOKEN;

    if (ok)
        printf("ui self-test: ok (click, type, backspace, rail, settings, reply, "
               "attach, idle, fade)\n");
    return ok;
}

void ui_input_stats(UiInputStats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (g_pl) {
        out->mouseX = g_pl->mouse_x;
        out->mouseY = g_pl->mouse_y;
        out->mouseDown = g_pl->mouse_down;
        out->windowFocused = g_pl->focused;
    }
    out->hovers = g_stat_hovers;
    out->clicks = g_stat_clicks;
    out->chars = g_stat_chars;
    out->keys = g_stat_keys;
    out->textEventsWork = g_saw_text;
    out->focusedField = g_focus;
}
