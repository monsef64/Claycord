/*
 * ui.c - the Claycord user interface, built on Nuklear.
 *
 * Nuklear owns input (mouse, wheel, keys, text) and all drawing: this file
 * paints through nk_fill_rect / nk_fill_circle / nk_stroke_line / nk_draw_text
 * on the window canvas, and the bundled raw framebuffer backend rasterises
 * every command in software. The message composer is a real Nuklear edit
 * widget, so it gets cursor movement, selection, Ctrl+V and Enter-to-send from
 * Nuklear itself.
 *
 * Sizing: dimensions are authored for a ~620px-tall window and multiplied by
 * ui_scale(); fonts are baked at each pixel size (see nk_app.c) so text is
 * always drawn 1:1 instead of being scaled.
 *
 * Threading: the model is only touched through the state_* API, and the
 * state_for_each_* callbacks run with the model mutex held - they must not call
 * any other state_* function, so they only record what to do after the lock is
 * released.
 */
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "discord.h"
#include "state.h"
#include "textfield.h"
#include "util.h"

/* ---- focus targets ------------------------------------------------------- */
/* The numbers are the ones --debug-input has always printed, so a log from an
 * older build still reads the same way (6 = token field). */
#define F_NONE     0
#define F_TOKEN    6
#define F_EMAIL    7
#define F_PASS     8
#define F_MFA      9
#define F_COMPOSER 10

#define C(...) (__VA_ARGS__)

static NkApp *g_app_nk;
static struct nk_context *g_ctx;
static double g_time;   /* seconds since start, for the blinking caret */

/* ---- UI scale ------------------------------------------------------------ */
static float g_ui_scale = 1.0f;
static float g_ui_scale_override = 0.0f;

void ui_set_scale(float scale) { g_ui_scale_override = (scale > 0.0f) ? scale : 0.0f; }

float ui_scale(void) { return g_ui_scale; }

/* Quarter steps: keeps scaled sizes mostly integral, so glyphs land on whole
 * pixels and dragging a window does not re-bake fonts. */
static float scale_for_height(int height) {
    if (g_ui_scale_override > 0.0f) return g_ui_scale_override;

    float s = (float)height / UI_SCALE_BASE_H;
    if (s < UI_SCALE_MIN) s = UI_SCALE_MIN;
    if (s > UI_SCALE_MAX) s = UI_SCALE_MAX;
    return floorf(s * 4.0f + 0.5f) / 4.0f;
}

static float ui_f(float v) { return v * g_ui_scale; }

/* ---- diagnostics counters (used by the drawing helpers) ------------------ */
static unsigned g_stat_hovers;
static unsigned g_stat_clicks;
static unsigned g_stat_chars;
static unsigned g_stat_keys;

/* ---- drawing helpers ----------------------------------------------------- */

static struct nk_command_buffer *canvas(void) { return nk_window_get_canvas(g_ctx); }

/* A font as the UI uses it: either a baked TrueType face, or - when this
 * machine has no TTF at all - Nuklear's built-in bitmap font, which is a bare
 * nk_user_font and not an nk_font. Keeping the handle and the height together
 * is what makes both cases safe to draw with. */
typedef struct {
    const struct nk_user_font *handle;
    float height;
} UiFont;

static UiFont font(float px) {
    UiFont out = { NULL, 0.0f };
    struct nk_font *baked = nk_app_font(g_app_nk, px * g_ui_scale);
    if (baked) {
        out.handle = &baked->handle;
        out.height = baked->info.height;
    } else if (g_ctx && g_ctx->style.font) {
        out.handle = g_ctx->style.font;
        out.height = g_ctx->style.font->height;
    }
    return out;
}

static float text_width(UiFont f, const char *s, int len) {
    if (!f.handle || !s || len <= 0) return 0.0f;
    return f.handle->width(f.handle->userdata, f.height, s, len);
}

static float text_width_s(UiFont f, const char *s) {
    return s ? text_width(f, s, (int)strlen(s)) : 0.0f;
}

/* One line of text, top-left anchored. rawfb ignores a text command's
 * background colour (it only blits glyphs), so passing the foreground twice
 * leaves the panel underneath untouched. */
static void draw_text(float x, float y, const char *s, UiFont f,
                      struct nk_color col) {
    if (!f.handle || !s || !s[0]) return;
    int len = (int)strlen(s);
    struct nk_rect r = nk_rect(x, y, text_width(f, s, len) + 2.0f, f.height);
    nk_draw_text(canvas(), r, s, len, f.handle, col, col);
}

static void draw_text_centered(struct nk_rect box, const char *s, UiFont f,
                               struct nk_color col) {
    if (!f.handle || !s) return;
    float tw = text_width_s(f, s);
    draw_text(box.x + (box.w - tw) * 0.5f, box.y + (box.h - f.height) * 0.5f, s, f, col);
}

/* Greedy word wrap. Always measures; paints too when `paint` is set, and
 * returns the height consumed either way. */
static float wrap_text(struct nk_rect box, const char *s, UiFont f,
                       struct nk_color col, bool paint) {
    if (!f.handle || !s || !s[0] || box.w <= 1.0f) return 0.0f;

    const float lh = f.height + ui_f(4);
    const int len = (int)strlen(s);
    float y = box.y;
    int start = 0;

    while (start < len) {
        int line_end = start;
        int last_break = -1;

        while (line_end < len) {
            int probe = line_end;
            while (probe < len && s[probe] != ' ' && s[probe] != '\n') probe++;

            if (s[probe] == '\n') {
                line_end = probe;
                break;
            }
            if (text_width(f, s + start, probe - start) > box.w) {
                line_end = (last_break > start) ? last_break : probe;
                break;
            }
            last_break = probe;
            line_end = probe;
            if (probe < len) line_end = probe + 1;
            if (line_end >= len) break;
        }

        int draw_end = line_end;
        while (draw_end > start && (s[draw_end - 1] == ' ' || s[draw_end - 1] == '\n')) draw_end--;

        if (paint && draw_end > start) {
            char tmp[2048];
            int n = draw_end - start;
            if (n > (int)sizeof tmp - 1) n = (int)sizeof tmp - 1;
            memcpy(tmp, s + start, (size_t)n);
            tmp[n] = '\0';
            draw_text(box.x, y, tmp, f, col);
        }
        y += lh;

        start = line_end;
        while (start < len && (s[start] == ' ' || s[start] == '\n')) start++;
        if (start <= line_end && start < len) start = line_end + 1;
    }
    return y - box.y;
}

static bool hovered(struct nk_rect r) {
    return nk_input_is_mouse_hovering_rect(&g_ctx->input, r) != 0;
}

static bool clicked(struct nk_rect r) {
    if (nk_input_mouse_clicked(&g_ctx->input, NK_BUTTON_LEFT, r)) {
        g_stat_clicks++;
        return true;
    }
    return false;
}

/* ---- module state -------------------------------------------------------- */
static int  g_focus = F_NONE;
static bool g_focus_requested;
static int  g_login_mode;          /* 0 = token, 1 = email + password */

static TextField g_tf_token, g_tf_email, g_tf_pass, g_tf_mfa;
static int g_drag_field = F_NONE;   /* field being drag-selected */

static char g_token_input[TOKEN_MAX] = {0};
static char g_email_input[256] = {0};
static char g_password_input[256] = {0};
static char g_mfa_input[32] = {0};
static char g_composer[CONTENT_MAX] = {0};

static float g_msg_scroll;         /* pixels scrolled down in the chat view */
static float g_msg_content_h;      /* total height of the message list */

/* Requests collected while drawing; acted on after the frame is built. */
static bool g_submit_requested;
static bool g_send_requested;
static int  g_pick_guild = -1;
static int  g_pick_channel = -1;

static bool     g_saw_text;
static bool     g_mouse_down;
static float    g_mouse_x, g_mouse_y;

static const struct nk_color AVATAR_PALETTE[] = {
    {88, 101, 242, 255}, {235, 69, 90, 255},   {67, 181, 129, 255},
    {250, 166, 26, 255}, {114, 137, 218, 255}, {149, 165, 166, 255},
    {188, 71, 209, 255}, {14, 171, 114, 255},
};

static struct nk_color avatar_color(const char *s) {
    unsigned h = 0;
    while (s && *s) h = h * 31 + (unsigned char)*s++;

    return AVATAR_PALETTE[h % (sizeof(AVATAR_PALETTE) / sizeof(AVATAR_PALETTE[0]))];
}

static void fmt_time(const char *iso, char *out, size_t n) {
    out[0] = '\0';
    if (!iso || !iso[0]) return;
    const char *t = strchr(iso, 'T');
    if (t && strlen(t) >= 6) snprintf(out, n, "%.5s", t + 1);
    else str_cpy(out, n, iso);
}

/* ---- login text fields --------------------------------------------------- */

static char *field_buffer(int field) {
    switch (field) {
        case F_TOKEN: return g_token_input;
        case F_EMAIL: return g_email_input;
        case F_PASS:  return g_password_input;
        case F_MFA:   return g_mfa_input;
        default:      return NULL;
    }
}

static TextField *field_tf(int field) {
    switch (field) {
        case F_TOKEN: return &g_tf_token;
        case F_EMAIL: return &g_tf_email;
        case F_PASS:  return &g_tf_pass;
        case F_MFA:   return &g_tf_mfa;
        default:      return NULL;
    }
}

static int field_max(int field) {
    switch (field) {
        case F_TOKEN: return TOKEN_MAX - 1;
        case F_MFA:   return (int)sizeof g_mfa_input - 1;
        case F_EMAIL:
        case F_PASS:  return (int)sizeof g_email_input - 1;
        default:      return 0;
    }
}

/* Apply this frame's typed characters and editing keys to the focused login
 * field (the composer is a Nuklear widget and reads input itself). */
static void feed_field(void) {
    if (g_app.logged_in) return;

    char *buf = field_buffer(g_focus);
    TextField *tf = field_tf(g_focus);
    if (!buf || !tf) return;
    int cap = field_max(g_focus) + 1;
    tf_sync(tf, buf, cap);

    const struct nk_input *in = &g_ctx->input;
    bool ctrl = nk_input_is_key_down(in, NK_KEY_CTRL) != 0;
    bool shift = nk_input_is_key_down(in, NK_KEY_SHIFT) != 0;

    /* Printable characters first: they replace any selection. */
    for (int i = 0; i < in->keyboard.text_len; i++) {
        unsigned char c = (unsigned char)in->keyboard.text[i];
        if (c < 32 || c > 126) continue;
        char one[2] = { (char)c, '\0' };
        tf_insert(tf, buf, cap, one);
    }

    /* Movement and editing keys. */
    static const struct { enum nk_keys key; TfKey tf; } MAP[] = {
        { NK_KEY_LEFT,             TF_KEY_LEFT },
        { NK_KEY_RIGHT,            TF_KEY_RIGHT },
        { NK_KEY_UP,               TF_KEY_HOME },
        { NK_KEY_DOWN,             TF_KEY_END },
        { NK_KEY_TEXT_LINE_START,  TF_KEY_HOME },
        { NK_KEY_TEXT_LINE_END,    TF_KEY_END },
        { NK_KEY_BACKSPACE,        TF_KEY_BACKSPACE },
        { NK_KEY_DEL,              TF_KEY_DELETE },
        { NK_KEY_TEXT_SELECT_ALL,  TF_KEY_SELECT_ALL },
    };
    for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; i++) {
        if (!nk_input_is_key_pressed(in, MAP[i].key)) continue;
        TfKey k = MAP[i].tf;
        if (ctrl) {
            if (k == TF_KEY_LEFT) k = TF_KEY_WORD_LEFT;
            else if (k == TF_KEY_RIGHT) k = TF_KEY_WORD_RIGHT;
            else if (k == TF_KEY_BACKSPACE) k = TF_KEY_WORD_BACKSPACE;
        }
        tf_key(tf, buf, cap, k, shift);
    }

    /* Clipboard. Only the characters the field accepts are pasted. */
    if (ctrl && nk_input_is_key_pressed(in, NK_KEY_PASTE)) {
        static char clip[8192];
        if (platform_clipboard_get(&g_app_nk->plat, clip, sizeof clip)) {
            char clean[TOKEN_MAX];
            int n = 0;
            for (const char *p = clip; *p && n < cap - 1; p++)
                if ((unsigned char)*p >= 32 && (unsigned char)*p <= 126)
                    clean[n++] = *p;
            clean[n] = '\0';
            if (n) tf_insert(tf, buf, cap, clean);
        }
    }
    if (ctrl && nk_input_is_key_pressed(in, NK_KEY_CUT)) {
        char sel[TOKEN_MAX];
        if (tf_copy(tf, buf, sel, (int)sizeof sel)) {
            platform_clipboard_set(&g_app_nk->plat, sel, strlen(sel));
            tf_key(tf, buf, cap, TF_KEY_DELETE, false);
        }
    }
    if (ctrl && nk_input_is_key_pressed(in, NK_KEY_COPY)) {
        char sel[TOKEN_MAX];
        if (tf_copy(tf, buf, sel, (int)sizeof sel))
            platform_clipboard_set(&g_app_nk->plat, sel, strlen(sel));
    }
}

/* Where a click at `mx` should put the caret, given the drawn text. */
static int field_index_at(struct nk_rect input, UiFont f, const char *shown,
                          int len, float scroll, float mx) {
    float x0 = input.x + ui_f(12) - scroll;
    float prev = 0.0f;
    for (int i = 0; i <= len; i++) {
        float w = text_width(f, shown, i);
        if (i > 0 && mx < x0 + (prev + w) * 0.5f) return i - 1;
        prev = w;
    }
    return len;
}

/* Label above, box with the value (or asterisks), selection and caret.
 *
 * Long values scroll horizontally instead of spilling out of the box, the
 * caret sits where it was put (not at the end), and a selection is drawn behind
 * the text - the three things that made typing a token feel broken. */
static void login_field(struct nk_rect box, const char *label, int field, bool mask) {
    UiFont small = font(12);
    UiFont body = font(15);

    draw_text(box.x, box.y, label, small, C(COLOR_TEXT_MUTED));

    struct nk_rect input = nk_rect(box.x, box.y + ui_f(18), box.w, ui_f(40));
    char *buf = field_buffer(field);
    TextField *tf = field_tf(field);
    int cap = field_max(field) + 1;
    if (!buf || !tf) return;
    tf_sync(tf, buf, cap);

    bool focused = (g_focus == field);
    bool over = hovered(input);
    if (over) g_stat_hovers++;

    /* Value as drawn: the password is masked, everything else verbatim. */
    char shown[TOKEN_MAX + 8];
    int len = tf->len;
    if (len > (int)sizeof shown - 1) len = (int)sizeof shown - 1;
    if (mask) {
        memset(shown, '*', (size_t)len);
    } else {
        memcpy(shown, buf, (size_t)len);
    }
    shown[len] = '\0';

    /* Scroll so the caret stays inside the field. */
    {
        const float inner = input.w - ui_f(24);
        float caret_x = text_width(body, shown, tf->caret);
        float total = text_width(body, shown, len);
        float max_scroll = total - inner;
        if (max_scroll < 0.0f) max_scroll = 0.0f;

        if (caret_x - tf->scroll > inner) tf->scroll = caret_x - inner;
        if (caret_x - tf->scroll < 0.0f) tf->scroll = caret_x;
        if (tf->scroll > max_scroll) tf->scroll = max_scroll;
        if (tf->scroll < 0.0f) tf->scroll = 0.0f;
    }

    /* Mouse: click places the caret, dragging extends the selection. */
    const struct nk_input *in = &g_ctx->input;
    bool shift = nk_input_is_key_down(in, NK_KEY_SHIFT) != 0;
    float mx = in->mouse.pos.x;
    if (clicked(input)) {
        g_focus = field;
        g_focus_requested = true;
        focused = true;
        tf_set_caret(tf, field_index_at(input, body, shown, len, tf->scroll, mx), shift);
        g_drag_field = field;
    } else if (g_drag_field == field) {
        if (g_mouse_down) {
            tf_set_caret(tf, field_index_at(input, body, shown, len, tf->scroll, mx), true);
            focused = true;
            g_focus = field;
        } else {
            g_drag_field = F_NONE;
        }
    }

    nk_fill_rect(canvas(), input, ui_f(4),
                 (over && !focused) ? C(COLOR_BG_HOVER) : C(COLOR_BG_INPUT));
    if (focused)
        nk_stroke_rect(canvas(), input, ui_f(4), 2.0f, C(COLOR_ACCENT));
    else
        nk_stroke_rect(canvas(), input, ui_f(4), 1.0f, C(COLOR_DIVIDER));

    /* Everything inside the box is clipped to it. */
    nk_push_scissor(canvas(), input);

    float tx = input.x + ui_f(12) - tf->scroll;
    float ty = input.y + (input.h - body.height) * 0.5f;

    if (tf_has_selection(tf)) {
        float a = text_width(body, shown, tf_sel_start(tf));
        float b = text_width(body, shown, tf_sel_end(tf));
        struct nk_rect sel = nk_rect(tx + a, input.y + ui_f(7), b - a,
                                     input.h - ui_f(14));
        nk_fill_rect(canvas(), sel, ui_f(2), C(COLOR_ACCENT_SOFT));
    }

    if (len > 0)
        draw_text(tx, ty, shown, body, C(COLOR_TEXT_NORMAL));

    if (focused && ((int)(g_time * 2.0) % 2) == 0) {
        float cx = tx + text_width(body, shown, tf->caret);
        nk_fill_rect(canvas(), nk_rect(cx + 1.0f, input.y + ui_f(10), 1.5f,
                                       input.h - ui_f(20)), 0, C(COLOR_TEXT_BRIGHT));
    }

    if (tf->scroll > 0.0f) {
        /* Fade the text that is scrolled out, so the cut is not mistaken for
         * the start of the value. */
        nk_fill_rect(canvas(), nk_rect(input.x + ui_f(1), input.y + ui_f(1),
                                       ui_f(10), input.h - ui_f(2)),
                     0, C(COLOR_BG_INPUT));
    }

    nk_push_scissor(canvas(), nk_rect(0, 0, (float)g_app_nk->width,
                                      (float)g_app_nk->height));
}

/* ---- login screen -------------------------------------------------------- */

static void submit_login(void) {
    if (g_app.needs_mfa) {
        if (!g_mfa_input[0]) {
            str_cpy(g_app.error, sizeof g_app.error, "Enter the 2FA code");
            g_focus = F_MFA;
            return;
        }
        discord_login_credentials(g_email_input, g_password_input, g_mfa_input);
        return;
    }
    if (g_login_mode == 0) {
        if (!g_token_input[0]) {
            str_cpy(g_app.error, sizeof g_app.error,
                    "Enter your token first, then press Enter");
            g_focus = F_TOKEN;
            return;
        }
        discord_login_token(g_token_input);
        return;
    }
    if (!g_email_input[0] || !g_password_input[0]) {
        str_cpy(g_app.error, sizeof g_app.error, "Enter your email and password");
        g_focus = g_email_input[0] ? F_PASS : F_EMAIL;
        return;
    }
    discord_login_credentials(g_email_input, g_password_input, NULL);
}

static void build_login(float w, float h) {
    UiFont title = font(34);
    UiFont sub = font(13);
    UiFont body = font(15);
    UiFont hint = font(13);

    bool err = g_app.error[0] != '\0';
    const char *login_hint = g_app.needs_mfa
        ? "Type the 6-digit 2FA code, then press Enter"
        : (g_login_mode == 0
            ? "Paste your token (Ctrl+V) or type it, then press Enter"
            : "Type your email and password, then press Enter");
    const char *status = err ? g_app.error
                             : (g_app.status_text[0] ? g_app.status_text : login_hint);

    const float pad = ui_f(28);
    const float card_w = ui_f(440);
    const float inner_w = card_w - pad * 2.0f;

    float status_h = wrap_text(nk_rect(0, 0, inner_w, 0), status, hint,
                               C(COLOR_TEXT_MUTED), false);

    int field_count = g_app.needs_mfa ? 1 : (g_login_mode == 0 ? 1 : 2);
    float field_block = ui_f(18 + 40 + 10);

    float card_h = pad * 2.0f
                 + title.height + ui_f(6) + sub.height + ui_f(14)
                 + ui_f(22) + ui_f(18)
                 + (float)field_count * field_block
                 + ui_f(8) + ui_f(44) + ui_f(14)
                 + status_h;

    struct nk_rect card = nk_rect((w - card_w) * 0.5f, (h - card_h) * 0.5f, card_w, card_h);
    nk_fill_rect(canvas(), card, ui_f(10), C(COLOR_BG_MODAL));

    float x = card.x + pad;
    float y = card.y + pad;

    {
        float tw = text_width_s(title, "Claycord");
        draw_text(card.x + (card_w - tw) * 0.5f, y, "Claycord", title, C(COLOR_TEXT_BRIGHT));
        y += title.height + ui_f(6);
    }
    {
        const char *s = "Native Discord client - pure C + Nuklear";
        float tw = text_width_s(sub, s);
        draw_text(card.x + (card_w - tw) * 0.5f, y, s, sub, C(COLOR_TEXT_MUTED));
        y += sub.height + ui_f(14);
    }

    /* Mode toggle */
    {
        const char *label = g_login_mode ? "Use a token instead"
                                         : "Login with email & password";
        struct nk_rect tbox = nk_rect(x, y, inner_w, ui_f(22));
        bool over = hovered(tbox);
        if (over) g_stat_hovers++;
        draw_text_centered(tbox, label, hint,
                           over ? C(COLOR_TEXT_BRIGHT) : C(COLOR_ACCENT_SOFT));
        if (clicked(tbox)) {
            g_login_mode = g_login_mode ? 0 : 1;
            g_focus = g_login_mode ? F_EMAIL : F_TOKEN;
            g_focus_requested = true;
        }
        y += ui_f(22) + ui_f(18);
    }

    if (g_app.needs_mfa) {
        login_field(nk_rect(x, y, inner_w, ui_f(58)), "2FA Code", F_MFA, false);
    } else if (g_login_mode == 0) {
        login_field(nk_rect(x, y, inner_w, ui_f(58)), "Token", F_TOKEN, false);
    } else {
        login_field(nk_rect(x, y, inner_w, ui_f(58)), "Email", F_EMAIL, false);
        y += field_block;
        login_field(nk_rect(x, y, inner_w, ui_f(58)), "Password", F_PASS, true);
    }
    y += field_block + ui_f(8);

    /* Login button */
    {
        struct nk_rect btn = nk_rect(x, y, inner_w, ui_f(44));
        bool over = hovered(btn);
        if (over) g_stat_hovers++;
        bool down = over && g_mouse_down;
        nk_fill_rect(canvas(), btn, ui_f(4),
                     down ? C(COLOR_ACCENT_SOFT)
                          : (over ? C(COLOR_ACCENT_HOVER) : C(COLOR_ACCENT)));
        draw_text_centered(btn, g_app.connecting ? "Connecting..." : "Login", body,
                           C(COLOR_TEXT_BRIGHT));
        if (clicked(btn)) g_submit_requested = true;
        y += ui_f(44) + ui_f(14);
    }

    {
        struct nk_color col = err ? C(COLOR_RED)
                                  : (g_app.status_text[0] ? C(COLOR_GREEN)
                                                          : C(COLOR_TEXT_MUTED));
        wrap_text(nk_rect(x, y, inner_w, status_h), status, hint, col, true);
    }
}

/* ---- main screen: guild rail -------------------------------------------- */

typedef struct {
    float x, y, w, h;   /* panel */
    float cursor;
    int   selected;
} RailDraw;

static void rail_guild(const Guild *g, size_t index, void *ud) {
    RailDraw *d = ud;
    const float size = ui_f(48);
    if (d->cursor + size > d->y + d->h) return;

    float bx = d->x + (ui_f(72) - size) * 0.5f;
    struct nk_rect box = nk_rect(bx, d->cursor, size, size);
    bool sel = ((int)index == d->selected);
    bool over = hovered(box);
    if (over) g_stat_hovers++;

    nk_fill_rect(canvas(), box, sel ? ui_f(16) : ui_f(24),
                 (sel || over) ? C(COLOR_ACCENT) : C(COLOR_BG_SIDEBAR));

    char init[2] = { g->name[0] ? g->name[0] : '#', '\0' };
    draw_text_centered(box, init, font(18), C(COLOR_TEXT_BRIGHT));

    if (clicked(box)) g_pick_guild = (int)index;

    d->cursor += size + ui_f(8);
}

static void build_rail(float x, float y, float w, float h) {
    nk_fill_rect(canvas(), nk_rect(x, y, w, h), 0, C(COLOR_BG_RAIL));

    RailDraw d = { x, y + ui_f(12), w, h - ui_f(24), y + ui_f(12),
                   (int)state_selected_guild() };
    state_for_each_guild(rail_guild, &d);

    if (state_guild_count() == 0) {
        const char *msg = "No servers yet";
        float tw = text_width_s(font(11), msg);
        draw_text(x + (w - tw) * 0.5f, y + h * 0.5f, msg, font(11), C(COLOR_TEXT_MUTED));
    }
}

/* ---- main screen: channel list ------------------------------------------ */

typedef struct {
    float x, y, w;      /* list area (below the header) */
    float cursor;
    int   selected;
} ChannelDraw;

static void channel_row(const Channel *c, size_t index, void *ud) {
    ChannelDraw *d = ud;
    const float row_h = ui_f(34);
    if (d->cursor + row_h > d->y + ui_f(100000)) return; /* clipped further down */

    struct nk_rect row = nk_rect(d->x, d->cursor, d->w, row_h);
    bool sel = ((int)index == d->selected);
    bool over = hovered(row);
    if (over) g_stat_hovers++;

    if (sel || over)
        nk_fill_rect(canvas(), row, ui_f(4),
                     sel ? C(COLOR_BG_ACTIVE) : C(COLOR_BG_HOVER));

    UiFont f = font(15);
    struct nk_color fg = sel ? C(COLOR_TEXT_BRIGHT) : C(COLOR_TEXT_MUTED);
    float ty = row.y + (row_h - f.height) * 0.5f;
    char label[USERNAME_MAX + 4];
    snprintf(label, sizeof label, "%s %s",
             (c->type == 1 || c->type == 3) ? "@" : "#", c->name);
    draw_text(row.x + ui_f(10), ty, label, f, fg);

    if (clicked(row)) g_pick_channel = (int)index;

    d->cursor += row_h + ui_f(2);
}

static void build_channel_list(float x, float y, float w, float h) {
    nk_fill_rect(canvas(), nk_rect(x, y, w, h), 0, C(COLOR_BG_SIDEBAR));

    char gname[USERNAME_MAX] = "";
    state_selected_guild_name(gname, sizeof gname);
    if (!gname[0]) str_cpy(gname, sizeof gname, "Direct Messages");

    UiFont bf = font(15);
    draw_text(x + ui_f(16), y + (ui_f(48) - bf.height) * 0.5f, gname, bf,
              C(COLOR_TEXT_BRIGHT));
    nk_stroke_line(canvas(), x, y + ui_f(48), x + w, y + ui_f(48), 1.0f, C(COLOR_DIVIDER));

    struct nk_rect list = nk_rect(x + ui_f(8), y + ui_f(54), w - ui_f(16), h - ui_f(60));
    nk_push_scissor(canvas(), list);

    ChannelDraw d = { list.x, list.y, list.w, list.y, (int)state_selected_channel() };
    state_for_each_channel(channel_row, &d);

    if (state_selected_channel_count() == 0) {
        draw_text(list.x + ui_f(4), list.y + ui_f(4), "No channels", font(13),
                  C(COLOR_TEXT_MUTED));
    }

    nk_push_scissor(canvas(), nk_rect(0, 0, (float)g_app_nk->width,
                                      (float)g_app_nk->height));
}

/* ---- main screen: messages ---------------------------------------------- */

typedef struct {
    float x, y, w;      /* message area */
    float scroll;       /* pixels scrolled down */
    float cursor;       /* content y before scrolling */
    bool  paint;
} MsgDraw;

static float message_row_height(const Message *m, float body_w) {
    UiFont body = font(15);
    float header_h = body.height + ui_f(4);
    float content_h = 0.0f;
    if (m->content[0])
        content_h = wrap_text(nk_rect(0, 0, body_w, 0), m->content, body,
                              C(COLOR_TEXT_NORMAL), false);
    float text_h = header_h + content_h;
    float avatar = ui_f(40);
    return (text_h > avatar ? text_h : avatar) + ui_f(10);
}

static void message_row(const Message *m, void *ud) {
    MsgDraw *d = ud;
    const float avatar = ui_f(40);
    const float text_x = d->x + avatar + ui_f(12);
    const float body_w = d->w - avatar - ui_f(12);
    const float row_h = message_row_height(m, body_w);

    float top = d->cursor - d->scroll;
    d->cursor += row_h;

    if (!d->paint) return;
    if (top + row_h < d->y || top > d->y + ui_f(100000)) return;

    UiFont name_f = font(15);
    UiFont time_f = font(11);
    UiFont body_f = font(15);

    /* Avatar: a circle with the author's initial. */
    struct nk_rect av = nk_rect(d->x, top, avatar, avatar);
    nk_fill_circle(canvas(), av, avatar_color(m->author_name));
    char init[2] = { m->author_name[0] ? m->author_name[0] : '?', '\0' };
    draw_text_centered(av, init, font(16), C(COLOR_TEXT_BRIGHT));

    struct nk_color name_col = m->bot ? C(COLOR_GREEN) : C(COLOR_TEXT_BRIGHT);
    draw_text(text_x, top, m->author_name, name_f, name_col);

    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);
    float nx = text_x + text_width_s(name_f, m->author_name) + ui_f(8);
    draw_text(nx, top + (name_f.height - time_f.height) * 0.5f + ui_f(2),
              timebuf, time_f, C(COLOR_TEXT_MUTED));

    if (m->content[0]) {
        float cy = top + name_f.height + ui_f(4);
        wrap_text(nk_rect(text_x, cy, body_w, 0), m->content, body_f,
                  C(COLOR_TEXT_NORMAL), true);
    }
}

static void build_chat(float x, float y, float w, float h, float dt) {
    (void)dt;
    nk_fill_rect(canvas(), nk_rect(x, y, w, h), 0, C(COLOR_BG_CHAT));

    char cname[USERNAME_MAX] = "";
    char ctopic[1024] = "";
    state_selected_channel_info(cname, sizeof cname, ctopic, sizeof ctopic);
    if (!cname[0]) str_cpy(cname, sizeof cname, "No channel");

    /* Header */
    {
        UiFont bf = font(16);
        UiFont tf = font(13);
        float ty = y + (ui_f(48) - bf.height) * 0.5f;
        int ctype = state_selected_channel_type();
        const char *sigil = (ctype == 1 || ctype == 3) ? "@" : "#";
        draw_text(x + ui_f(16), ty, sigil, bf, C(COLOR_TEXT_BRIGHT));
        float nx = x + ui_f(16) + text_width_s(bf, sigil) + ui_f(6);
        draw_text(nx, ty, cname, bf, C(COLOR_TEXT_BRIGHT));
        if (ctopic[0]) {
            float tx = nx + text_width_s(bf, cname) + ui_f(12);
            float avail = (x + w) - tx - ui_f(16);
            if (avail > ui_f(60))
                wrap_text(nk_rect(tx, y + (ui_f(48) - tf.height) * 0.5f, avail, 0),
                          ctopic, tf, C(COLOR_TEXT_MUTED), true);
        }
        nk_stroke_line(canvas(), x, y + ui_f(48), x + w, y + ui_f(48), 1.0f,
                       C(COLOR_DIVIDER));
    }

    const float composer_h = ui_f(56);
    struct nk_rect area = nk_rect(x + ui_f(16), y + ui_f(58), w - ui_f(32),
                                  h - ui_f(58) - composer_h);

    /* Measure the list, then clamp the scroll offset against it. */
    MsgDraw measure = { area.x, area.y, area.w, g_msg_scroll, area.y, false };
    state_for_each_message(message_row, &measure);
    g_msg_content_h = measure.cursor - area.y;

    float max_scroll = g_msg_content_h - area.h;
    if (max_scroll < 0.0f) max_scroll = 0.0f;

    if (state_take_auto_scroll()) g_msg_scroll = max_scroll;
    if (hovered(area)) {
        float wheel = g_ctx->input.mouse.scroll_delta.y;
        if (wheel != 0.0f) g_msg_scroll -= wheel * ui_f(40);
    }
    if (g_msg_scroll > max_scroll) g_msg_scroll = max_scroll;
    if (g_msg_scroll < 0.0f) g_msg_scroll = 0.0f;

    nk_push_scissor(canvas(), area);
    MsgDraw draw = { area.x, area.y, area.w, g_msg_scroll, area.y, true };
    state_for_each_message(message_row, &draw);
    nk_push_scissor(canvas(), nk_rect(0, 0, (float)g_app_nk->width,
                                      (float)g_app_nk->height));

    if (state_selected_message_count() == 0) {
        draw_text(area.x, area.y + ui_f(4), "No messages in this channel yet",
                  font(13), C(COLOR_TEXT_MUTED));
    }

    /* Composer: a real Nuklear edit widget. */
    {
        struct nk_rect box = nk_rect(x + ui_f(16), y + h - composer_h + ui_f(8),
                                     w - ui_f(32), ui_f(40));

        struct nk_style_edit *edit = &g_ctx->style.edit;
        edit->normal = nk_style_item_color(C(COLOR_BG_INPUT));
        edit->hover = nk_style_item_color(C(COLOR_BG_INPUT));
        edit->active = nk_style_item_color(C(COLOR_BG_INPUT));
        edit->border_color = C(COLOR_DIVIDER);
        edit->rounding = ui_f(20);
        edit->padding = nk_vec2(ui_f(14), ui_f(10));
        edit->text_normal = C(COLOR_TEXT_NORMAL);
        edit->text_hover = C(COLOR_TEXT_NORMAL);
        edit->text_active = C(COLOR_TEXT_NORMAL);
        edit->selected_normal = C(COLOR_ACCENT);
        edit->selected_hover = C(COLOR_ACCENT);
        edit->selected_text_normal = C(COLOR_TEXT_BRIGHT);
        edit->selected_text_hover = C(COLOR_TEXT_BRIGHT);
        edit->cursor_normal = C(COLOR_ACCENT);
        edit->cursor_hover = C(COLOR_ACCENT);
        edit->cursor_text_normal = C(COLOR_TEXT_BRIGHT);
        edit->cursor_text_hover = C(COLOR_TEXT_BRIGHT);
        edit->border = 0.0f;

        /* The edit widget measures and draws with the context's style font, so
         * select the 15px face before drawing it. */
        nk_app_use_font(g_app_nk, ui_f(15));

        nk_layout_space_begin(g_ctx, NK_STATIC, h, 1);
        nk_layout_space_push(g_ctx, box);

        /* Keep the composer ready for typing without a click: there is nothing
         * else to focus while chatting, and "typing does nothing until you
         * click the box" reads as a broken window. */
        if (g_focus == F_COMPOSER) nk_edit_focus(g_ctx, 0);

        char hint_text[USERNAME_MAX + 64];
        int htype = state_selected_channel_type();
        snprintf(hint_text, sizeof hint_text, "Message %s%s",
                 (htype == 1 || htype == 3) ? "@" : "#", cname);

        nk_flags res = nk_edit_string_zero_terminated(g_ctx,
            NK_EDIT_FIELD | NK_EDIT_SIG_ENTER, g_composer, (int)sizeof g_composer,
            nk_filter_default);
        nk_layout_space_end(g_ctx);

        if (!g_composer[0]) {
            /* Placeholder. When the box is focused Nuklear already drew a caret
             * at the start of the text, so shift the hint past it instead of
             * painting over it. */
            UiFont hf = font(15);
            float hx = box.x + ui_f(14) + ((res & NK_EDIT_ACTIVE) ? ui_f(9) : 0.0f);
            draw_text(hx, box.y + (box.h - hf.height) * 0.5f, hint_text, hf,
                      C(COLOR_TEXT_MUTED));
        }
        if (res & NK_EDIT_COMMITTED) g_send_requested = true;
    }
}

static void build_main(float w, float h) {
    const float rail_w = ui_f(72);
    const float chan_w = ui_f(240);

    build_rail(0, 0, rail_w, h);
    build_channel_list(rail_w, 0, chan_w, h);
    build_chat(rail_w + chan_w, 0, w - rail_w - chan_w, h, 0.0f);
}

/* ---- actions and keys ---------------------------------------------------- */

static void apply_actions(void) {
    if (g_submit_requested) {
        g_submit_requested = false;
        submit_login();
    }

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
        }
    }
}

static void handle_keys(void) {
    if (nk_input_is_key_pressed(&g_ctx->input, NK_KEY_ENTER)) {
        if (g_app.logged_in) g_send_requested = g_composer[0] != '\0';
        else g_submit_requested = true;
    }

    if (!g_app.logged_in && nk_input_is_key_pressed(&g_ctx->input, NK_KEY_TAB)) {
        if (g_app.needs_mfa) {
            g_focus = F_MFA;
        } else if (g_login_mode == 0) {
            g_focus = F_TOKEN;
        } else {
            g_focus = (g_focus == F_EMAIL) ? F_PASS : F_EMAIL;
        }
        g_focus_requested = true;
    }

    if (!g_app.logged_in) return;

    size_t guilds = state_guild_count();
    size_t channels = state_selected_channel_count();
    bool changed = false;

    /* The composer owns the arrow keys while it has focus (they move the
     * caret), so navigation moves to Alt+arrows there - the same split every
     * chat client makes. */
    bool typing = (g_focus == F_COMPOSER);
    bool alt = nk_input_is_key_down(&g_ctx->input, NK_KEY_ALT) != 0;
    bool nav = !typing || alt;

    if (nav && guilds > 0 && nk_input_is_key_pressed(&g_ctx->input, NK_KEY_LEFT)) {
        size_t g = (size_t)state_selected_guild();
        state_select_guild((int)((g == 0) ? guilds - 1 : g - 1));
        changed = true;
    }
    if (nav && guilds > 0 && nk_input_is_key_pressed(&g_ctx->input, NK_KEY_RIGHT)) {
        size_t g = (size_t)state_selected_guild();
        state_select_guild((int)((g + 1) % guilds));
        changed = true;
    }
    if (nav && channels > 0 && nk_input_is_key_pressed(&g_ctx->input, NK_KEY_DOWN)) {
        size_t c = (size_t)state_selected_channel();
        state_select_channel((int)((c + 1) % channels));
        changed = true;
    }
    if (nav && channels > 0 && nk_input_is_key_pressed(&g_ctx->input, NK_KEY_UP)) {
        size_t c = (size_t)state_selected_channel();
        state_select_channel((int)((c == 0) ? channels - 1 : c - 1));
        changed = true;
    }

    if (changed && state_selected_message_count() == 0) {
        char cid[32];
        state_selected_channel_id(cid, sizeof cid);
        if (cid[0]) discord_fetch_messages(cid);
    }
}

/* ---- frame --------------------------------------------------------------- */

void ui_init(NkApp *app) {
    g_app_nk = app;
    g_ctx = app->ctx;

    struct nk_style *s = &g_ctx->style;
    s->window.fixed_background = nk_style_item_color(C(COLOR_BG_APP));
    s->window.background = C(COLOR_BG_APP);
    s->window.border = 0;
    s->window.rounding = 0;
    s->window.padding = nk_vec2(0, 0);
    s->window.group_padding = nk_vec2(0, 0);

    /* No OS cursor to mirror in a headless buffer, and the software cursor
     * would only paint an arrow at the origin in screenshots. */
    if (app->headless) s->cursor_visible = nk_false;

    /* Test hook: prefill the token box, so a screenshot can show a long value
     * running into the field's right edge (CLAYCORD_PREFILL_TOKEN). */
    const char *prefill = getenv("CLAYCORD_PREFILL_TOKEN");
    if (prefill && prefill[0]) {
        str_cpy(g_token_input, sizeof g_token_input, prefill);
        tf_sync(&g_tf_token, g_token_input, (int)sizeof g_token_input);
        g_tf_token.caret = g_tf_token.len;
        g_tf_token.anchor = g_tf_token.len;
    }

}

void ui_frame(NkApp *app, float dt) {
    g_app_nk = app;
    g_ctx = app->ctx;
    g_time += dt;

    float w = (float)app->width;
    float h = (float)app->height;
    g_ui_scale = scale_for_height(app->height);

    /* Mouse snapshot for hover/click tests and diagnostics. */
    g_mouse_x = g_ctx->input.mouse.pos.x;
    g_mouse_y = g_ctx->input.mouse.pos.y;
    g_mouse_down = g_ctx->input.mouse.buttons[NK_BUTTON_LEFT].down != 0;

    /* Diagnostics: characters and key presses that actually reached the UI. */
    if (g_ctx->input.keyboard.text_len > 0) {
        g_stat_chars += (unsigned)g_ctx->input.keyboard.text_len;
        g_saw_text = true;
    }
    for (int k = 0; k < NK_KEY_MAX; k++)
        if (g_ctx->input.keyboard.keys[k].clicked) g_stat_keys++;

    /* Focus defaults: the token field at startup, the composer once logged in.
     * Without this nothing is focused until a click lands, and typing looks
     * completely dead. */
    if (g_app.logged_in) {
        g_focus = F_COMPOSER;
    } else if (g_focus == F_NONE) {
        g_focus = g_app.needs_mfa ? F_MFA : (g_login_mode ? F_EMAIL : F_TOKEN);
    }

    feed_field();
    handle_keys();

    if (nk_begin(g_ctx, "claycord", nk_rect(0, 0, w, h), NK_WINDOW_NO_SCROLLBAR)) {
        nk_fill_rect(canvas(), nk_rect(0, 0, w, h), 0, C(COLOR_BG_APP));
        if (!g_app.logged_in) build_login(w, h);
        else build_main(w, h);
    }
    nk_end(g_ctx);

    apply_actions();
}

void ui_input_stats(UiInputStats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->mouseX = g_mouse_x;
    out->mouseY = g_mouse_y;
    out->mouseDown = g_mouse_down;
    out->windowFocused = g_app_nk ? g_app_nk->plat.focused : false;
    out->hovers = g_stat_hovers;
    out->clicks = g_stat_clicks;
    out->chars = g_stat_chars;
    out->keys = g_stat_keys;
    out->textEventsWork = g_saw_text;
    out->focusedField = g_focus;
}
