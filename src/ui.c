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

/* Bounding boxes captured after layout, used by the next frame to place the
 * caret and to decide which field a click landed in. */
typedef struct FieldBox {
    Clay_BoundingBox box;
    bool found;
} FieldBox;

static FieldBox g_box_token, g_box_email, g_box_pass, g_box_mfa, g_box_composer;

static unsigned g_stat_hovers, g_stat_clicks, g_stat_chars, g_stat_keys;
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

#define ACT_LOGIN      1
#define ACT_TOGGLE     2
#define ACT_NONE       0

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
    bool is_dm;
} RailEntry;

static RailEntry g_rail[RAIL_MAX];
static size_t g_rail_count;

static void rail_collect(const Guild *g, size_t index, void *ud) {
    (void)ud;
    if (index >= RAIL_MAX) return;
    str_cpy(g_rail[index].name, USERNAME_MAX, g->name);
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
            int code = (int)i;
            CLAY_AUTO_ID({
                .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(48)), CLAY_SIZING_FIXED(ui_f(48))},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = sel ? slot(T_ACCENT) : slot(T_BG_SIDEBAR),
                .cornerRadius = CLAY_CORNER_RADIUS(sel ? ui_f(16) : ui_f(24))}) {
                (void)code;
                CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_BRIGHT)}));
            }
        }
    }
}

static void build_channel_rows(void);

static void build_sidebar(void) {
    char gname[USERNAME_MAX] = "";
    state_selected_guild_name(gname, sizeof gname);
    if (!gname[0]) str_cpy(gname, sizeof gname, "Claycord");
    const char *gtitle = fs("%s", gname);

    CLAY(CLAY_ID("Sidebar"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(240)), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM},
        .backgroundColor = slot(T_BG_SIDEBAR)}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                                 .padding = {ui_f(16), ui_f(16), 0, 0},
                                 .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                      .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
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

static void message_row(const Message *m, void *ud) {
    (void)ud;
    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);
    const char *when = fs("%s", timebuf);
    const char *init = fs("%c", m->author_name[0] ? m->author_name[0] : '?');

    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                             .childGap = (uint16_t)ui_f(12),
                             .padding = {ui_f(16), ui_f(16), ui_f(4), ui_f(4)},
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_TOP}}}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(40)),
                                            CLAY_SIZING_FIXED(ui_f(40))},
                                 .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                    CLAY_ALIGN_Y_CENTER}},
                      .backgroundColor = avatar_color(m->author_name),
                      .cornerRadius = CLAY_CORNER_RADIUS(ui_f(20))}) {
            CLAY_TEXT(DSTR(init), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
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
            if (m->content[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                    CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(m->content), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(15),
                         .textColor = slot(T_TEXT_NORMAL),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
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

        /* Composer */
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
}

/* ---- input --------------------------------------------------------------- */

static void insert_text(TextField *tf, char *buf, int cap, const char *text) {
    if (!tf || !buf || !text || !text[0]) return;
    tf_insert(tf, buf, cap, text);
}

static void handle_shortcuts(void) {
    Platform *p = g_pl;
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
    /* Sidebar clicks: 48 px header, then 34 px rows with 8 px padding. */
    if (p->mouse_x >= ui_f(72) && p->mouse_x < ui_f(72 + 240)) {
        float rows_top = ui_f(48 + 8);
        if (p->mouse_y >= rows_top) {
            int idx = (int)floorf((p->mouse_y - rows_top) / ui_f(36));
            if (idx >= 0 && (size_t)idx < state_selected_channel_count()) {
                g_pick_channel = idx;
                g_focus = F_COMPOSER;
            }
        }
    }
}

static void handle_keys(void) {
    Platform *p = g_pl;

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
    if (g_pending_action == ACT_LOGIN) {
        g_submit_requested = true;
    } else if (g_pending_action == ACT_TOGGLE) {
        if (!g_app.needs_mfa) g_login_mode = g_login_mode ? 0 : 1;
    }
    g_pending_action = ACT_NONE;

    if (g_pick_guild >= 0) {
        int want = g_pick_guild;
        g_pick_guild = -1;
        state_select_guild(want);
        if ((int)state_selected_guild() == want) {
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
    if (g_send_requested) {
        g_send_requested = false;
        if (g_composer[0]) {
            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) discord_send_message(cid, g_composer);
            g_composer[0] = '\0';
            tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        }
    }
    if (g_submit_requested && !g_app.connecting && !g_app.logged_in) {
        g_submit_requested = false;
        discord_login_token(g_token_input);
    }
}

/* ---- frame --------------------------------------------------------------- */

bool ui_init(Platform *p) {
    g_pl = p;
    theme_set(NULL);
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
    g_focus = F_TOKEN;
    return true;
}

void ui_shutdown(void) {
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

    Clay_SetLayoutDimensions((Clay_Dimensions){(float)p->width, (float)p->height});
    Clay_SetPointerState((Clay_Vector2){p->mouse_x, p->mouse_y}, p->mouse_down);
    Clay_UpdateScrollContainers(true, (Clay_Vector2){0.0f, p->wheel * ui_f(40)}, dt);

    handle_click();
    handle_shortcuts();
    handle_keys();

    strpool_reset();
    Clay_BeginLayout();
    if (g_app.logged_in) build_main();
    else build_login();
    Clay_RenderCommandArray cmds = Clay_EndLayout(dt);

    Surface surf = platform_surface(p);
    gfx_scissor_reset();
    gfx_clear(&surf, color(T_BG_APP));
    render_clay(cmds, &surf);

    cache_boxes();
    draw_fields();

    /* Auto-scroll the message list to the bottom when a channel opens. */
    if (state_take_auto_scroll()) {
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(CLAY_ID("Messages"));
        if (d.found && d.scrollPosition) {
            float max = d.contentDimensions.height - d.scrollContainerDimensions.height;
            d.scrollPosition->y = max > 0.0f ? max : 0.0f;
        }
    }

    apply_actions();
    (void)g_channel_index;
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
