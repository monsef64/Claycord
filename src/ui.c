/*
 * ui.c - the Claycord user interface.
 *
 * Two screens are built every frame: a login card (token / email+password /
 * 2FA) and, once connected, a three-pane Discord layout (guild rail, channel
 * list, message view + composer). Clay produces the layout; the raylib
 * renderer draws it. Mouse/keyboard input is fed into Clay, and element clicks
 * are captured via Clay_OnHover callbacks that set a pending action.
 *
 * Sizing: every dimension below is authored for a ~620px-tall window and
 * multiplied by ui_scale(), which grows the whole UI (text included) on taller
 * windows. Font sizes are always whole pixels and each pixel size gets its own
 * rasterised atlas (see ClayRaylib_FontForSize), so glyphs are drawn 1:1
 * instead of being scaled up/down from a single 32px atlas.
 *
 * Threading: the model is only touched through the state_* API. The for_each
 * helpers run their callback with the model mutex held, so the builder
 * callbacks must not call any other state_* function.
 */
#include "ui.h"
#include "clay_renderer.h"
#include "state.h"
#include "discord.h"
#include "config.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* ---- interaction model --------------------------------------------------- */
#define ACT_LOGIN_TOKEN     1
#define ACT_LOGIN_CREDS     2
#define ACT_TOGGLE_MODE     3
#define ACT_SEL_GUILD       4
#define ACT_SEL_CHANNEL     5
#define ACT_FOCUS_TOKEN     6
#define ACT_FOCUS_EMAIL     7
#define ACT_FOCUS_PASS      8
#define ACT_FOCUS_MFA       9
#define ACT_FOCUS_COMPOSER  10
#define ACT_SEND            11

#define C(...) (__VA_ARGS__)

/* ---- per-frame string pool ----------------------------------------------
 * Clay keeps the pointers it is given and only reads them when the render
 * commands are consumed (ClayRaylib_Render(), after every build_*() function
 * has returned). A Clay_String built straight from a temporary buffer - a
 * masked password, a formatted timestamp, a stack copy of a channel name -
 * would therefore dangle and render as garbage or not at all. CSTR() copies
 * runtime text into this pool, which is reset once per frame.
 */
static char   g_frame_strings[512 * 1024];
static size_t g_frame_strings_used;

static void frame_strings_reset(void) { g_frame_strings_used = 0; }

static Clay_String frame_string(const char *s) {
    Clay_String out = CLAY_STRING("");
    if (!s) return out;

    size_t len = strlen(s);
    if (g_frame_strings_used + len + 1 > sizeof(g_frame_strings)) {
        /* Pathological frame (huge message list): fall back to the caller's
         * buffer instead of dropping the text. */
        out.chars = s;
        out.length = (int32_t)len;
        out.isStaticallyAllocated = false;
        return out;
    }

    char *dst = g_frame_strings + g_frame_strings_used;
    memcpy(dst, s, len + 1);
    g_frame_strings_used += len + 1;

    out.chars = dst;
    out.length = (int32_t)len;
    out.isStaticallyAllocated = false;
    return out;
}

/* Build a Clay_String from a NUL-terminated runtime buffer. */
#define CSTR(s) frame_string(s)

/* ---- UI scale ------------------------------------------------------------ */
static float g_ui_scale = 1.0f;
static float g_ui_scale_override = 0.0f;

void ui_set_scale(float scale) {
    g_ui_scale_override = (scale > 0.0f) ? scale : 0.0f;
}

float ui_scale(void) { return g_ui_scale; }

/* Snap to quarter steps so scaled sizes stay integral often enough for crisp
 * glyphs, and so a window drag does not re-rasterise slightly different atlases
 * on every event. */
static float ui_scale_for_height(int height) {
    if (g_ui_scale_override > 0.0f) return g_ui_scale_override;

    float s = (float)height / UI_SCALE_BASE_H;
    if (s < UI_SCALE_MIN) s = UI_SCALE_MIN;
    if (s > UI_SCALE_MAX) s = UI_SCALE_MAX;
    return floorf(s * 4.0f + 0.5f) / 4.0f;
}

static float ui_f(float v) { return v * g_ui_scale; }

static uint16_t ui_px(float v) {
    float px = v * g_ui_scale;
    if (px < (float)UI_FONT_MIN_PX) px = (float)UI_FONT_MIN_PX;
    if (px > (float)UI_FONT_MAX_PX) px = (float)UI_FONT_MAX_PX;
    return (uint16_t)(px + 0.5f);
}

/* Font id whose atlas is rasterised exactly `v` logical pixels tall. */
#define FS(v) ((uint16_t)ClayRaylib_FontForSize((int)ui_px(v)))

#define TXT(v, col)                                                            \
    CLAY_TEXT_CONFIG({ .fontId = FS(v), .fontSize = ui_px(v), .textColor = (col) })

#define TXT_WRAP(v, col)                                                       \
    CLAY_TEXT_CONFIG({ .fontId = FS(v), .fontSize = ui_px(v), .textColor = (col), \
                       .wrapMode = CLAY_TEXT_WRAP_WORDS })

/* ---- module state -------------------------------------------------------- */
static int   g_pending_click = 0;     /* (action << 16) | index */
static int   g_focused_field = 0;    /* one of the ACT_FOCUS_* */
static int   g_login_mode = 0;       /* 0 = token, 1 = credentials */

/* Selection snapshot for the frame: read once under the lock so the building
 * callbacks (which run with the lock held) can compare against it. */
static int   g_sel_guild = 0;
static int   g_sel_channel = 0;

/* Input diagnostics (see ui_input_stats()): lets `--debug-input` tell apart
 * "events never arrive" from "events arrive but nothing reacts". */
static bool     g_saw_char_input = false;
static unsigned g_stat_hovers = 0;
static unsigned g_stat_clicks = 0;
static unsigned g_stat_chars = 0;
static unsigned g_stat_keys = 0;

static char g_token_input[TOKEN_MAX] = {0};
static char g_email_input[256] = {0};
static char g_password_input[256] = {0};
static char g_mfa_input[32] = {0};
static char g_composer[CONTENT_MAX] = {0};

static const Clay_Color AVATAR_PALETTE[] = {
    {88, 101, 242, 255}, {235, 69, 90, 255},  {67, 181, 129, 255},
    {250, 166, 26, 255}, {114, 137, 218, 255}, {149, 165, 166, 255},
    {188, 71, 209, 255}, {14, 171, 114, 255},
};

static Clay_Color avatar_color(const char *s) {
    unsigned h = 0;
    while (*s) h = h * 31 + (unsigned char)*s++;

    return AVATAR_PALETTE[h % (sizeof(AVATAR_PALETTE) / sizeof(AVATAR_PALETTE[0]))];
}

static void fmt_time(const char *iso, char *out, size_t n) {
    out[0] = '\0';
    if (!iso || !iso[0]) return;
    const char *t = strchr(iso, 'T');
    if (t && strlen(t) >= 6) {
        snprintf(out, n, "%.5s", t + 1); /* HH:MM */
    } else {
        str_cpy(out, n, iso);
    }
}

/* Called by Clay for any element the pointer is over; we record a click when
 * the press happened this frame. */
static void ui_click(Clay_ElementId id, Clay_PointerData pd, void *userData) {
    (void)id;
    g_stat_hovers++;
    if (pd.state == CLAY_POINTER_DATA_PRESSED_THIS_FRAME) {
        g_stat_clicks++;
        g_pending_click = (int)(intptr_t)userData;
    }
}

/* ---- login screen -------------------------------------------------------- */

/* Everything the user types goes through here; `caret` is drawn as a literal
 * block so a focused field is unmistakable (there is no text cursor in a
 * software-rendered Clay layout otherwise). */
static void input_field(const char *label, const char *buf,
                        int focus_action, bool mask) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(16))},
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} } }) {
        CLAY_TEXT(CSTR(label), TXT(12, C(COLOR_TEXT_MUTED)));
    }

    char disp[1024];
    int n = 0;
    if (mask) {
        int len = (int)strlen(buf);
        if (len > (int)sizeof(disp) - 4) len = (int)sizeof(disp) - 4;
        for (int i = 0; i < len; i++) disp[n++] = '*';
    } else {
        n = (int)strlen(buf);
        if (n > (int)sizeof(disp) - 4) n = (int)sizeof(disp) - 4;
        memcpy(disp, buf, (size_t)n);
    }

    bool focused = (g_focused_field == focus_action);
    Clay_ElementId fid = CLAY_IDI("InputField", focus_action);
    bool hovered = Clay_PointerOver(fid);
    bool pressed = hovered && IsMouseButtonDown(MOUSE_LEFT_BUTTON);

    /* Blinking caret: visible as soon as the field has focus, which is the
     * only feedback that tells the user their typing will land here. */
    if (focused && ((int)(GetTime() * 2.0) % 2) == 0) disp[n++] = '|';
    disp[n] = '\0';

    Clay_Color bg = focused ? C(COLOR_BG_INPUT)
                            : (pressed ? C(COLOR_BG_ACTIVE) : C(COLOR_BG_HOVER));
    Clay_BorderElementConfig border = focused
        ? (Clay_BorderElementConfig){ .width = {2, 2, 2, 2}, .color = C(COLOR_ACCENT) }
        : (Clay_BorderElementConfig){ .width = {1, 1, 1, 1}, .color = C(COLOR_DIVIDER) };

    CLAY(fid, { .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(40))},
                       .padding = CLAY_PADDING_ALL(ui_f(10)),
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
           .backgroundColor = bg,
           .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4)),
           .border = border }) {
        Clay_OnHover(ui_click, (void *)(intptr_t)focus_action);
        CLAY_TEXT(CSTR(disp), TXT(15, disp[0] ? C(COLOR_TEXT_NORMAL) : C(COLOR_TEXT_MUTED)));
    }
}

static void build_login_screen(void) {
    const char *login_hint = g_app.needs_mfa
        ? "Type the 6-digit 2FA code, then press Enter"
        : (g_login_mode == 0
            ? "Paste your token (Ctrl+V) or type it, then press Enter"
            : "Type your email and password, then press Enter");

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
          .backgroundColor = C(COLOR_BG_APP) }) {
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(ui_f(420)),
                                              CLAY_SIZING_FIT()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(ui_f(28)),
                           .childGap = ui_f(14),
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_TOP} },
              .backgroundColor = C(COLOR_BG_MODAL),
              .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)) }) {
            CLAY_TEXT(CLAY_STRING("Claycord"),
                      CLAY_TEXT_CONFIG({ .fontId = FS(34), .fontSize = ui_px(34),
                                         .letterSpacing = 1,
                                         .textColor = C(COLOR_TEXT_BRIGHT) }));
            CLAY_TEXT(CLAY_STRING("Native Discord client - pure C + Clay + raylib"),
                      TXT(13, C(COLOR_TEXT_MUTED)));

            /* Mode toggle */
            Clay_ElementId tid = CLAY_ID("ModeToggle");
            bool toggled_hover = Clay_PointerOver(tid);
            CLAY(tid, { .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(22))},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4)) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)ACT_TOGGLE_MODE);
                CLAY_TEXT(CSTR(g_login_mode ? "Use a token instead"
                                                  : "Login with email & password"),
                          TXT(12, toggled_hover ? C(COLOR_TEXT_BRIGHT) : C(COLOR_ACCENT_SOFT)));
            }

            if (g_app.needs_mfa) {
                input_field("2FA Code", g_mfa_input, ACT_FOCUS_MFA, false);
            } else if (g_login_mode == 0) {
                input_field("Token", g_token_input, ACT_FOCUS_TOKEN, false);
            } else {
                input_field("Email", g_email_input, ACT_FOCUS_EMAIL, false);
                input_field("Password", g_password_input, ACT_FOCUS_PASS, true);
            }

            /* Login button */
            int login_action = g_app.needs_mfa ? ACT_LOGIN_CREDS
                               : (g_login_mode == 0 ? ACT_LOGIN_TOKEN : ACT_LOGIN_CREDS);
            Clay_ElementId bid = CLAY_ID("LoginButton");
            bool btn_hover = Clay_PointerOver(bid);
            bool btn_down = btn_hover && IsMouseButtonDown(MOUSE_LEFT_BUTTON);
            Clay_Color btn_bg = btn_down ? C(COLOR_ACCENT_SOFT)
                                         : (btn_hover ? C(COLOR_ACCENT_HOVER) : C(COLOR_ACCENT));
            CLAY(bid, { .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(44))},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
                  .backgroundColor = btn_bg,
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4)) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)(login_action << 16));
                CLAY_TEXT(CSTR(g_app.connecting ? "Connecting..." : "Login"),
                          TXT(16, C(COLOR_TEXT_BRIGHT)));
            }

            /* Status / error. Something is always shown, so a click or a
             * keypress visibly does something even when the fields are empty. */
            {
                bool err = g_app.error[0] != '\0';
                const char *msg = err ? g_app.error
                                      : (g_app.status_text[0] ? g_app.status_text
                                                              : login_hint);
                CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                   .padding = CLAY_PADDING_ALL(ui_f(4)) } }) {
                    /* Wrapped: error messages now carry the HTTP status and
                     * Discord's own wording, which does not fit on one line. */
                    CLAY_TEXT(CSTR(msg),
                              TXT_WRAP(13, err ? C(COLOR_RED)
                                               : (g_app.status_text[0] ? C(COLOR_GREEN)
                                                                       : C(COLOR_TEXT_MUTED))));
                }
            }
        }
    }
}

/* ---- main UI ------------------------------------------------------------- */

/* One guild button. Called by state_for_each_guild() with the model lock held. */
static void build_guild_button(const Guild *g, size_t i, void *userdata) {
    (void)userdata;
    bool sel = ((int)i == g_sel_guild);
    int code = (ACT_SEL_GUILD << 16) | (int)i;
    char init[2] = { g->name[0] ? g->name[0] : '#', '\0' };
    /* Clay_PointerOver() reads the previous frame's layout, so the button can
     * colour itself based on hover before it is declared. */
    Clay_ElementId gid = CLAY_IDI("GuildButton", (int)i);
    bool hovered = Clay_PointerOver(gid);
    Clay_Color bg = (sel || hovered) ? C(COLOR_ACCENT) : C(COLOR_BG_SIDEBAR);

    CLAY(gid, { .layout = { .sizing = {CLAY_SIZING_FIXED(ui_f(48)), CLAY_SIZING_FIXED(ui_f(48))},
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
           .backgroundColor = bg,
           .cornerRadius = CLAY_CORNER_RADIUS(ui_f(sel ? 16 : 24)) }) {
        Clay_OnHover(ui_click, (void *)(intptr_t)code);
        CLAY_TEXT(CSTR(init), TXT(18, C(COLOR_TEXT_BRIGHT)));
    }
}

static void build_guild_rail(void) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(ui_f(72)), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = CLAY_PADDING_ALL(ui_f(12)), .childGap = ui_f(8) },
          .backgroundColor = C(COLOR_BG_RAIL) }) {
        state_for_each_guild(build_guild_button, NULL);
    }
}

/* One channel row. Called by state_for_each_channel() with the lock held. */
static void build_channel_row(const Channel *c, size_t j, void *userdata) {
    (void)userdata;
    bool sel = ((int)j == g_sel_channel);
    int code = (ACT_SEL_CHANNEL << 16) | (int)j;
    Clay_ElementId cid = CLAY_IDI("ChannelButton", (int)j);
    bool hovered = Clay_PointerOver(cid);
    Clay_Color bg = sel ? C(COLOR_BG_ACTIVE)
                       : (hovered ? C(COLOR_BG_HOVER) : C(COLOR_BG_SIDEBAR));
    Clay_Color fg = sel ? C(COLOR_TEXT_BRIGHT) : C(COLOR_TEXT_MUTED);

    CLAY(cid, { .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(34))},
                       .padding = CLAY_PADDING_ALL(ui_f(8)),
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
           .backgroundColor = bg,
           .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4)) }) {
        Clay_OnHover(ui_click, (void *)(intptr_t)code);
        CLAY_TEXT(CLAY_STRING("# "), TXT(15, fg));
        CLAY_TEXT(CSTR(c->name), TXT(15, fg));
    }
}

static void build_channel_list(void) {
    char gname[USERNAME_MAX] = "Direct Messages";
    state_selected_guild_name(gname, sizeof gname);
    if (!gname[0]) str_cpy(gname, sizeof gname, "Direct Messages");

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(ui_f(240)), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM },
          .backgroundColor = C(COLOR_BG_SIDEBAR) }) {
        /* Header */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(48))},
                           .padding = CLAY_PADDING_ALL(ui_f(16)),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .border = { .width = {0, 0, 1, 0}, .color = C(COLOR_DIVIDER) } }) {
            CLAY_TEXT(CSTR(gname), TXT(15, C(COLOR_TEXT_BRIGHT)));
        }
        /* Channels (scrollable) */
        CLAY(CLAY_ID("ChannelsScroll"), {
               .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(ui_f(8)), .childGap = ui_f(2) },
               .clip = { .vertical = true, .horizontal = false } }) {
            state_for_each_channel(build_channel_row, NULL);
        }
    }
}

static void build_message_row(const Message *m) {
    char init[2] = { m->author_name[0] ? m->author_name[0] : '?', '\0' };
    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                       .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = ui_f(12),
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_TOP} } }) {
        /* Avatar */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(ui_f(40)),
                                              CLAY_SIZING_FIXED(ui_f(40))},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
              .backgroundColor = avatar_color(m->author_name),
              .cornerRadius = CLAY_CORNER_RADIUS(ui_f(20)) }) {
            CLAY_TEXT(CSTR(init), TXT(16, C(COLOR_TEXT_BRIGHT)));
        }
        /* Body */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = ui_f(4) } }) {
            /* Header line */
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                               .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = ui_f(8),
                               .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} } }) {
                Clay_Color nameColor = m->is_self ? C(COLOR_TEXT_BRIGHT)
                                                  : (m->bot ? C(COLOR_GREEN) : C(COLOR_TEXT_BRIGHT));
                CLAY_TEXT(CSTR(m->author_name), TXT(15, nameColor));
                if (timebuf[0])
                    CLAY_TEXT(CSTR(timebuf), TXT(11, C(COLOR_TEXT_MUTED)));
            }
            /* Content (wrapped) */
            if (m->content[0]) {
                CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()} } }) {
                    CLAY_TEXT(CSTR(m->content), TXT_WRAP(15, C(COLOR_TEXT_NORMAL)));
                }
            }
        }
    }
}

/* One message row. Called by state_for_each_message() with the lock held. */
static void build_message_row_cb(const Message *m, void *userdata) {
    (void)userdata;
    build_message_row(m);
}

static void build_chat(void) {
    char cname[USERNAME_MAX] = "No channel";
    char ctopic[1024] = "";

    char tmp[USERNAME_MAX] = "";
    state_selected_channel_info(tmp, sizeof tmp, ctopic, sizeof ctopic);
    if (tmp[0]) str_cpy(cname, sizeof cname, tmp);
    else str_cpy(cname, sizeof cname, "No channel");

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM },
          .backgroundColor = C(COLOR_BG_CHAT) }) {
        /* Top bar */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(48))},
                           .padding = CLAY_PADDING_ALL(ui_f(16)),
                           .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = ui_f(10),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .border = { .width = {0, 0, 1, 0}, .color = C(COLOR_DIVIDER) } }) {
            CLAY_TEXT(CLAY_STRING("# "), TXT(16, C(COLOR_TEXT_BRIGHT)));
            CLAY_TEXT(CSTR(cname), TXT(16, C(COLOR_TEXT_BRIGHT)));
            if (ctopic[0])
                CLAY_TEXT(CSTR(ctopic), TXT(13, C(COLOR_TEXT_MUTED)));
        }

        /* Messages (scrollable) */
        CLAY(CLAY_ID("MessagesScroll"), {
               .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(ui_f(16)), .childGap = ui_f(10) },
               .clip = { .vertical = true, .horizontal = false } }) {
            state_for_each_message(build_message_row_cb, NULL);
        }

        /* Composer */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(56))},
                           .padding = CLAY_PADDING_ALL(ui_f(16)),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .backgroundColor = C(COLOR_BG_CHAT) }) {
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(40))},
                               .padding = CLAY_PADDING_ALL(ui_f(12)), .childGap = ui_f(8),
                               .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
                  .backgroundColor = C(COLOR_BG_INPUT),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(20)) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)ACT_FOCUS_COMPOSER);
                if (g_composer[0])
                    CLAY_TEXT(CSTR(g_composer), TXT(15, C(COLOR_TEXT_NORMAL)));
                else
                    CLAY_TEXT(CSTR(cname), TXT(15, C(COLOR_TEXT_MUTED)));
            }
        }
    }
}

static void build_main_ui(void) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_LEFT_TO_RIGHT },
          .backgroundColor = C(COLOR_BG_APP) }) {
        build_guild_rail();
        build_channel_list();
        build_chat();
    }
}

/* ---- click + text handling ---------------------------------------------- */
static void handle_click(void) {
    if (!g_pending_click) return;
    int action = g_pending_click >> 16;
    int index = g_pending_click & 0xFFFF;

    switch (action) {
        case ACT_LOGIN_TOKEN:
            if (!g_token_input[0]) {
                str_cpy(g_app.error, sizeof g_app.error,
                        "Enter your token first, then press Enter");
                g_focused_field = ACT_FOCUS_TOKEN;
                break;
            }
            discord_login_token(g_token_input);
            break;
        case ACT_LOGIN_CREDS:
            if (g_app.needs_mfa) {
                if (!g_mfa_input[0]) {
                    str_cpy(g_app.error, sizeof g_app.error, "Enter the 2FA code");
                    g_focused_field = ACT_FOCUS_MFA;
                    break;
                }
                discord_login_credentials(g_email_input, g_password_input, g_mfa_input);
            } else {
                if (!g_email_input[0] || !g_password_input[0]) {
                    str_cpy(g_app.error, sizeof g_app.error,
                            "Enter your email and password");
                    g_focused_field = g_email_input[0] ? ACT_FOCUS_PASS : ACT_FOCUS_EMAIL;
                    break;
                }
                discord_login_credentials(g_email_input, g_password_input, NULL);
            }
            break;
        case ACT_TOGGLE_MODE:
            g_login_mode = g_login_mode ? 0 : 1;
            break;
        case ACT_SEL_GUILD: {
            state_select_guild(index);
            if ((int)state_selected_guild() == index) {
                char cid[32];
                state_selected_channel_id(cid, sizeof cid);
                if (cid[0]) discord_fetch_messages(cid);
            }
            break;
        }
        case ACT_SEL_CHANNEL: {
            state_select_channel(index);
            if ((int)state_selected_channel() == index &&
                state_selected_message_count() == 0) {
                char cid[32];
                state_selected_channel_id(cid, sizeof cid);
                if (cid[0]) discord_fetch_messages(cid);
            }
            break;
        }
        case ACT_FOCUS_TOKEN:   g_focused_field = ACT_FOCUS_TOKEN; break;
        case ACT_FOCUS_EMAIL:   g_focused_field = ACT_FOCUS_EMAIL; break;
        case ACT_FOCUS_PASS:    g_focused_field = ACT_FOCUS_PASS; break;
        case ACT_FOCUS_MFA:     g_focused_field = ACT_FOCUS_MFA; break;
        case ACT_FOCUS_COMPOSER:g_focused_field = ACT_FOCUS_COMPOSER; break;
        case ACT_SEND: {
            if (g_composer[0]) {
                char cid[32];
                state_selected_channel_id(cid, sizeof cid);
                if (cid[0]) discord_send_message(cid, g_composer);
                g_composer[0] = '\0';
            }
            break;
        }
        default: break;
    }
}

/* Some X setups (XWayland without a working input method, for instance) never
 * deliver keyChar events, so GetCharPressed() stays empty and typing appears
 * completely dead. Map key codes to US-layout characters as a fallback. Most
 * raylib key codes equal their ASCII value, which keeps this short. */
static char key_to_ascii(int key, bool shift) {
    if (key >= KEY_A && key <= KEY_Z) {
        char c = (char)key;
        return shift ? c : (char)(c - 'A' + 'a');
    }
    if (key >= KEY_ZERO && key <= KEY_NINE) {
        static const char shifted[] = ")!@#$%^&*(";
        return shift ? shifted[key - KEY_ZERO] : (char)key;
    }
    if (key >= KEY_KP_0 && key <= KEY_KP_9) return (char)('0' + (key - KEY_KP_0));

    switch (key) {
        case KEY_SPACE:         return ' ';
        case KEY_PERIOD:        return shift ? '>' : '.';
        case KEY_COMMA:         return shift ? '<' : ',';
        case KEY_SLASH:         return shift ? '?' : '/';
        case KEY_MINUS:         return shift ? '_' : '-';
        case KEY_EQUAL:         return shift ? '+' : '=';
        case KEY_SEMICOLON:     return shift ? ':' : ';';
        case KEY_APOSTROPHE:    return shift ? '"' : '\'';
        case KEY_LEFT_BRACKET:  return shift ? '{' : '[';
        case KEY_RIGHT_BRACKET: return shift ? '}' : ']';
        case KEY_BACKSLASH:     return shift ? '|' : '\\';
        case KEY_GRAVE:         return shift ? '~' : '`';
        case KEY_KP_ADD:        return '+';
        case KEY_KP_SUBTRACT:   return '-';
        case KEY_KP_MULTIPLY:   return '*';
        case KEY_KP_DIVIDE:     return '/';
        case KEY_KP_DECIMAL:    return '.';
        case KEY_KP_EQUAL:      return '=';
        default:                return 0;
    }
}

static void handle_text_input(void) {
    char *buf = NULL;
    int maxlen = 0;
    switch (g_focused_field) {
        case ACT_FOCUS_TOKEN:    buf = g_token_input;    maxlen = TOKEN_MAX - 1; break;
        case ACT_FOCUS_EMAIL:    buf = g_email_input;    maxlen = 255; break;
        case ACT_FOCUS_PASS:     buf = g_password_input; maxlen = 255; break;
        case ACT_FOCUS_MFA:      buf = g_mfa_input;      maxlen = 31; break;
        case ACT_FOCUS_COMPOSER: buf = g_composer;       maxlen = CONTENT_MAX - 1; break;
        default: return;
    }

    /* Append one character, ignoring overflow. */
    #define APPEND_CHAR(c)                                                      \
        do {                                                                    \
            int len_ = (int)strlen(buf);                                        \
            if (len_ < maxlen) { buf[len_] = (char)(c); buf[len_ + 1] = '\0'; } \
        } while (0)

    int ch;
    bool got_text = false;
    while ((ch = GetCharPressed()) != 0) {
        got_text = true;
        g_saw_char_input = true;
        g_stat_chars++;
        if (ch >= 32 && ch <= 126) APPEND_CHAR(ch);
    }

    /* Ctrl+V pastes (tokens are long - nobody types them), Ctrl+U clears,
     * Tab moves between the login fields. */
    bool ctrl = IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL);
    if (ctrl && IsKeyPressed(KEY_V)) {
        const char *clip = GetClipboardText();
        if (clip) {
            for (const char *p = clip; *p; p++)
                if (*p >= 32 && *p <= 126) APPEND_CHAR(*p);
            g_stat_chars++;
        }
    }
    if (ctrl && IsKeyPressed(KEY_U)) buf[0] = '\0';
    if (IsKeyPressed(KEY_TAB)) {
        if (g_app.needs_mfa) {
            g_focused_field = ACT_FOCUS_MFA;
        } else if (g_login_mode == 0) {
            g_focused_field = ACT_FOCUS_TOKEN;
        } else {
            g_focused_field = (g_focused_field == ACT_FOCUS_EMAIL) ? ACT_FOCUS_PASS
                                                                  : ACT_FOCUS_EMAIL;
        }
    }

    /* Raw key fallback (see key_to_ascii). Skipped once real text events have
     * been seen, otherwise every character would be typed twice. */
    bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    int key;
    while ((key = GetKeyPressed()) != 0) {
        g_stat_keys++;
        if (got_text || g_saw_char_input) continue;
        char c = key_to_ascii(key, shift);
        if (c >= 32 && c <= 126) APPEND_CHAR(c);
    }
    #undef APPEND_CHAR
    if (IsKeyPressed(KEY_BACKSPACE)) {
        int len = (int)strlen(buf);
        if (len > 0) buf[len - 1] = '\0';
    }
    if (IsKeyPressed(KEY_ENTER)) {
        if (g_focused_field == ACT_FOCUS_COMPOSER) {
            g_pending_click = (ACT_SEND << 16);
        } else {
            int a = g_app.needs_mfa ? ACT_LOGIN_CREDS
                                     : (g_login_mode == 0 ? ACT_LOGIN_TOKEN : ACT_LOGIN_CREDS);
            g_pending_click = (a << 16);
        }
    }
}

/* Keyboard navigation for the main screen: arrow keys move between guilds
 * (left/right) and channels (up/down). Clicks are the normal path, but this
 * keeps the app usable when a window never receives pointer events. */
static void handle_navigation(void) {
    if (!g_app.logged_in) return;

    size_t guilds = state_guild_count();
    size_t channels = state_selected_channel_count();
    bool changed = false;

    if (guilds > 0 && IsKeyPressed(KEY_LEFT)) {
        size_t g = (size_t)(int)state_selected_guild();
        state_select_guild((int)((g == 0) ? guilds - 1 : g - 1));
        changed = true;
    }
    if (guilds > 0 && IsKeyPressed(KEY_RIGHT)) {
        size_t g = (size_t)(int)state_selected_guild();
        state_select_guild((int)((g + 1) % guilds));
        changed = true;
    }
    if (channels > 0 && IsKeyPressed(KEY_DOWN)) {
        size_t c = (size_t)(int)state_selected_channel();
        state_select_channel((int)((c + 1) % channels));
        changed = true;
    }
    if (channels > 0 && IsKeyPressed(KEY_UP)) {
        size_t c = (size_t)(int)state_selected_channel();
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
void ui_frame(float dt) {
    frame_strings_reset();

    int w = GetScreenWidth(), h = GetScreenHeight();
    g_ui_scale = ui_scale_for_height(h);

    /* Keyboard focus: the composer while chatting, otherwise a login field.
     * Focus is set up front on purpose - before this, nothing was focused
     * until the user managed to click a field, and typing appeared to do
     * nothing at all. */
    if (g_app.logged_in) {
        g_focused_field = ACT_FOCUS_COMPOSER;
    } else if (g_focused_field == 0) {
        g_focused_field = g_app.needs_mfa ? ACT_FOCUS_MFA
                        : (g_login_mode ? ACT_FOCUS_EMAIL : ACT_FOCUS_TOKEN);
    }

    Vector2 mouse = GetMousePosition();
    float wheel = GetMouseWheelMove();

    Clay_SetLayoutDimensions((Clay_Dimensions){(float)w, (float)h});
    Clay_SetPointerState((Clay_Vector2){mouse.x, mouse.y},
                         IsMouseButtonDown(MOUSE_LEFT_BUTTON));
    Clay_UpdateScrollContainers(true, (Clay_Vector2){0, wheel}, dt);

    g_pending_click = 0;
    g_sel_guild = state_selected_guild();
    g_sel_channel = state_selected_channel();

    Clay_BeginLayout();
    if (!g_app.logged_in)
        build_login_screen();
    else
        build_main_ui();
    Clay_RenderCommandArray cmds = Clay_EndLayout(dt);

    /* Auto-scroll the message view to the bottom when new content arrives. */
    if (state_take_auto_scroll()) {
        Clay_ScrollContainerData sd = Clay_GetScrollContainerData(CLAY_ID("MessagesScroll"));
        if (sd.found && sd.contentDimensions.height > sd.scrollContainerDimensions.height) {
            *sd.scrollPosition =
                (Clay_Vector2){0, sd.contentDimensions.height - sd.scrollContainerDimensions.height};
        }
    }

    ClayRaylib_Render(cmds, ClayRaylib_Fonts());

    handle_text_input();
    handle_navigation();
    handle_click();
}

void ui_input_stats(UiInputStats *out) {
    if (!out) return;
    out->mouse = GetMousePosition();
    out->mouseDown = IsMouseButtonDown(MOUSE_LEFT_BUTTON);
    out->windowFocused = IsWindowFocused();
    out->hovers = g_stat_hovers;
    out->clicks = g_stat_clicks;
    out->chars = g_stat_chars;
    out->keys = g_stat_keys;
    out->textEventsWork = g_saw_char_input;
    out->focusedField = g_focused_field;
}

void ui_load_fonts(void) {
    ClayRaylib_InitFonts();

    /* Adopt the scale for the window we are about to draw into, then warm the
     * atlases for the sizes the layout uses so the first frames do not pay for
     * glyph rasterisation. */
    g_ui_scale = ui_scale_for_height(GetScreenHeight());

    static const int sizes[] = { 11, 12, 13, 15, 16, 18, 34 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        ClayRaylib_FontForSize((int)ui_px((float)sizes[i]));
}
