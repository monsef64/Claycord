/*
 * ui.c - the Claycord user interface.
 *
 * Two screens are built every frame: a login card (token / email+password /
 * 2FA) and, once connected, a three-pane Discord layout (guild rail, channel
 * list, message view + composer). Clay produces the layout; the raylib renderer
 * draws it. Mouse/keyboard input is fed into Clay, and element clicks are
 * captured via Clay_OnHover callbacks that set a pending action.
 */
#include "ui.h"
#include "clay_renderer.h"
#include "state.h"
#include "discord.h"
#include "config.h"
#include "util.h"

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

/* ---- module state -------------------------------------------------------- */
Font g_fonts[2];

static int   g_pending_click = 0;     /* (action << 16) | index */
static int   g_focused_field = 0;    /* one of the ACT_FOCUS_* */
static int   g_login_mode = 0;       /* 0 = token, 1 = credentials */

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
    if (pd.state == CLAY_POINTER_DATA_PRESSED_THIS_FRAME)
        g_pending_click = (int)(intptr_t)userData;
}

/* ---- login screen -------------------------------------------------------- */
static void input_field(const char *label, const char *buf,
                        int focus_action, bool mask) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(16)},
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} } }) {
        CLAY_TEXT(CSTR(label),
                  CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = C(COLOR_TEXT_MUTED) }));
    }

    char disp[1024];
    if (mask) {
        int n = (int)strlen(buf);
        if (n > (int)sizeof(disp) - 1) n = (int)sizeof(disp) - 1;
        for (int i = 0; i < n; i++) disp[i] = '*';
        disp[n] = '\0';
    } else {
        str_cpy(disp, sizeof disp, buf[0] ? buf : "");
    }

    bool focused = (g_focused_field == focus_action);
    Clay_Color bg = focused ? C(COLOR_BG_INPUT) : C(COLOR_BG_HOVER);
    Clay_BorderElementConfig border = focused
        ? (Clay_BorderElementConfig){ .width = {2, 2, 2, 2}, .color = C(COLOR_ACCENT) }
        : (Clay_BorderElementConfig){0};

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(40)},
                       .padding = CLAY_PADDING_ALL(10),
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
          .backgroundColor = bg,
          .cornerRadius = CLAY_CORNER_RADIUS(4),
          .border = border }) {
        Clay_OnHover(ui_click, (void *)(intptr_t)focus_action);
        if (disp[0])
            CLAY_TEXT(CSTR(disp),
                      CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_NORMAL) }));
        else
            CLAY_TEXT(CLAY_STRING(""),
                      CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_MUTED) }));
    }
}

static void build_login_screen(void) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
          .backgroundColor = C(COLOR_BG_APP) }) {
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(420), CLAY_SIZING_FIXED(560)},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(28),
                           .childGap = 14,
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_TOP} },
              .backgroundColor = C(COLOR_BG_MODAL),
              .cornerRadius = CLAY_CORNER_RADIUS(10) }) {
            CLAY_TEXT(CLAY_STRING("Claycord"),
                      CLAY_TEXT_CONFIG({ .fontSize = 34, .textColor = C(COLOR_TEXT_BRIGHT),
                                         .letterSpacing = 1 }));
            CLAY_TEXT(CLAY_STRING("Native Discord client - pure C + Clay + raylib"),
                      CLAY_TEXT_CONFIG({ .fontSize = 13, .textColor = C(COLOR_TEXT_MUTED) }));

            /* Mode toggle */
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(22)},
                               .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
                  .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)ACT_TOGGLE_MODE);
                CLAY_TEXT(CSTR(g_login_mode ? "Use a token instead"
                                                  : "Login with email & password"),
                          CLAY_TEXT_CONFIG({ .fontSize = 12, .textColor = C(COLOR_ACCENT_SOFT) }));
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
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(44)},
                               .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
                  .backgroundColor = C(COLOR_ACCENT),
                  .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)(login_action << 16));
                CLAY_TEXT(CSTR(g_app.connecting ? "Connecting..." : "Login"),
                          CLAY_TEXT_CONFIG({ .fontSize = 16, .textColor = C(COLOR_TEXT_BRIGHT) }));
            }

            /* Status / error */
            if (g_app.error[0] || g_app.status_text[0]) {
                bool err = g_app.error[0] != '\0';
                CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                   .padding = CLAY_PADDING_ALL(4) } }) {
                    CLAY_TEXT(CSTR(err ? g_app.error : g_app.status_text),
                              CLAY_TEXT_CONFIG({ .fontSize = 13,
                                                 .textColor = err ? C(COLOR_RED) : C(COLOR_GREEN) }));
                }
            }
        }
    }
}

/* ---- main UI ------------------------------------------------------------- */
static void build_guild_rail(void) {
    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(72), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = CLAY_PADDING_ALL(12), .childGap = 8 },
          .backgroundColor = C(COLOR_BG_RAIL) }) {
        state_lock();
        for (size_t i = 0; i < g_app.guild_count; i++) {
            Guild *g = &g_app.guilds[i];
            bool sel = (int)i == g_app.selected_guild;
            int code = (ACT_SEL_GUILD << 16) | (int)i;
            char init[2] = { g->name[0] ? g->name[0] : '#', '\0' };
            /* Clay_PointerOver() reads the previous frame's layout, so the
             * button can colour itself based on hover before it is declared. */
            Clay_ElementId gid = CLAY_IDI("GuildButton", (int)i);
            bool hovered = Clay_PointerOver(gid);
            Clay_Color bg = (sel || hovered) ? C(COLOR_ACCENT) : C(COLOR_BG_SIDEBAR);
            CLAY(gid, { .layout = { .sizing = {CLAY_SIZING_FIXED(48), CLAY_SIZING_FIXED(48)},
                               .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
                   .backgroundColor = bg,
                   .cornerRadius = CLAY_CORNER_RADIUS(sel ? 16 : 24) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)code);
                CLAY_TEXT(CSTR(init),
                          CLAY_TEXT_CONFIG({ .fontSize = 18, .textColor = C(COLOR_TEXT_BRIGHT) }));
            }
        }
        state_unlock();
    }
}

static void build_channel_list(void) {
    char gname[USERNAME_MAX] = "Direct Messages";
    state_lock();
    if (g_app.selected_guild >= 0 && (size_t)g_app.selected_guild < g_app.guild_count)
        str_cpy(gname, sizeof gname, g_app.guilds[g_app.selected_guild].name);
    state_unlock();

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(240), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM },
          .backgroundColor = C(COLOR_BG_SIDEBAR) }) {
        /* Header */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                           .padding = CLAY_PADDING_ALL(16),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .border = { .width = {0, 0, 1, 0}, .color = C(COLOR_DIVIDER) } }) {
            CLAY_TEXT(CSTR(gname),
                      CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_BRIGHT) }));
        }
        /* Channels (scrollable) */
        CLAY(CLAY_ID("ChannelsScroll"), {
               .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(8), .childGap = 2 },
               .clip = { .vertical = true, .horizontal = false } }) {
            state_lock();
            if (g_app.selected_guild >= 0 &&
                (size_t)g_app.selected_guild < g_app.guild_count) {
                Guild *g = &g_app.guilds[g_app.selected_guild];
                for (size_t j = 0; j < g->channels.count; j++) {
                    Channel *c = &g->channels.items[j];
                    bool sel = (int)j == g_app.selected_channel;
                    int code = (ACT_SEL_CHANNEL << 16) | (int)j;
                    Clay_ElementId cid = CLAY_IDI("ChannelButton", (int)j);
                    bool hovered = Clay_PointerOver(cid);
                    Clay_Color bg = sel ? C(COLOR_BG_ACTIVE)
                                       : (hovered ? C(COLOR_BG_HOVER) : C(COLOR_BG_SIDEBAR));
                    Clay_Color fg = sel ? C(COLOR_TEXT_BRIGHT) : C(COLOR_TEXT_MUTED);
                    CLAY(cid, { .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(34)},
                                       .padding = CLAY_PADDING_ALL(8),
                                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
                           .backgroundColor = bg,
                           .cornerRadius = CLAY_CORNER_RADIUS(4) }) {
                        Clay_OnHover(ui_click, (void *)(intptr_t)code);
                        CLAY_TEXT(CLAY_STRING("# "),
                                  CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = fg }));
                        CLAY_TEXT(CSTR(c->name),
                                  CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = fg }));
                    }
                }
            }
            state_unlock();
        }
    }
}

static void build_message_row(const Message *m) {
    char init[2] = { m->author_name[0] ? m->author_name[0] : '?', '\0' };
    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                       .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 12,
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_TOP} } }) {
        /* Avatar */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_FIXED(40), CLAY_SIZING_FIXED(40)},
                           .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER} },
              .backgroundColor = avatar_color(m->author_name),
              .cornerRadius = CLAY_CORNER_RADIUS(20) }) {
            CLAY_TEXT(CSTR(init),
                      CLAY_TEXT_CONFIG({ .fontSize = 16, .textColor = C(COLOR_TEXT_BRIGHT) }));
        }
        /* Body */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 4 } }) {
            /* Header line */
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                               .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 8,
                               .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} } }) {
                Clay_Color nameColor = m->is_self ? C(COLOR_TEXT_BRIGHT)
                                                  : (m->bot ? C(COLOR_GREEN) : C(COLOR_TEXT_BRIGHT));
                CLAY_TEXT(CSTR(m->author_name),
                          CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = nameColor }));
                if (timebuf[0])
                    CLAY_TEXT(CSTR(timebuf),
                              CLAY_TEXT_CONFIG({ .fontSize = 11, .textColor = C(COLOR_TEXT_MUTED) }));
            }
            /* Content (wrapped) */
            if (m->content[0]) {
                CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()} } }) {
                    CLAY_TEXT(CSTR(m->content),
                              CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_NORMAL),
                                                 .wrapMode = CLAY_TEXT_WRAP_WORDS }));
                }
            }
        }
    }
}

static void build_chat(void) {
    char cname[USERNAME_MAX] = "No channel";
    char ctopic[1024] = "";
    state_lock();
    if (g_app.selected_guild >= 0 &&
        (size_t)g_app.selected_guild < g_app.guild_count) {
        Guild *g = &g_app.guilds[g_app.selected_guild];
        if (g_app.selected_channel >= 0 &&
            (size_t)g_app.selected_channel < g->channels.count) {
            str_cpy(cname, sizeof cname, g->channels.items[g_app.selected_channel].name);
            str_cpy(ctopic, sizeof ctopic, g->channels.items[g_app.selected_channel].topic);
        }
    }
    state_unlock();

    CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM },
          .backgroundColor = C(COLOR_BG_CHAT) }) {
        /* Top bar */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                           .padding = CLAY_PADDING_ALL(16),
                           .layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = 10,
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .border = { .width = {0, 0, 1, 0}, .color = C(COLOR_DIVIDER) } }) {
            CLAY_TEXT(CLAY_STRING("# "),
                      CLAY_TEXT_CONFIG({ .fontSize = 16, .textColor = C(COLOR_TEXT_BRIGHT) }));
            CLAY_TEXT(CSTR(cname),
                      CLAY_TEXT_CONFIG({ .fontSize = 16, .textColor = C(COLOR_TEXT_BRIGHT) }));
            if (ctopic[0])
                CLAY_TEXT(CSTR(ctopic),
                          CLAY_TEXT_CONFIG({ .fontSize = 13, .textColor = C(COLOR_TEXT_MUTED) }));
        }

        /* Messages (scrollable) */
        CLAY(CLAY_ID("MessagesScroll"), {
               .layout = { .sizing = {CLAY_SIZING_GROW(), CLAY_SIZING_GROW()},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .padding = CLAY_PADDING_ALL(16), .childGap = 10 },
               .clip = { .vertical = true, .horizontal = false } }) {
            state_lock();
            if (g_app.selected_guild >= 0 &&
                (size_t)g_app.selected_guild < g_app.guild_count) {
                Guild *g = &g_app.guilds[g_app.selected_guild];
                if (g_app.selected_channel >= 0 &&
                    (size_t)g_app.selected_channel < g->channels.count) {
                    Channel *c = &g->channels.items[g_app.selected_channel];
                    for (size_t k = 0; k < c->messages.count; k++)
                        build_message_row(&c->messages.items[k]);
                }
            }
            state_unlock();
        }

        /* Composer */
        CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(56)},
                           .padding = CLAY_PADDING_ALL(16),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
              .backgroundColor = C(COLOR_BG_CHAT) }) {
            CLAY_AUTO_ID({ .layout = { .sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(40)},
                               .padding = CLAY_PADDING_ALL(12), .childGap = 8,
                               .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER} },
                  .backgroundColor = C(COLOR_BG_INPUT),
                  .cornerRadius = CLAY_CORNER_RADIUS(20) }) {
                Clay_OnHover(ui_click, (void *)(intptr_t)ACT_FOCUS_COMPOSER);
                if (g_composer[0])
                    CLAY_TEXT(CSTR(g_composer),
                              CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_NORMAL) }));
                else
                    CLAY_TEXT(CSTR(cname),
                              CLAY_TEXT_CONFIG({ .fontSize = 15, .textColor = C(COLOR_TEXT_MUTED) }));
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
            discord_login_token(g_token_input);
            break;
        case ACT_LOGIN_CREDS:
            if (g_app.needs_mfa)
                discord_login_credentials(g_email_input, g_password_input, g_mfa_input);
            else
                discord_login_credentials(g_email_input, g_password_input, NULL);
            break;
        case ACT_TOGGLE_MODE:
            g_login_mode = g_login_mode ? 0 : 1;
            break;
        case ACT_SEL_GUILD: {
            state_lock();
            if (index >= 0 && (size_t)index < g_app.guild_count) {
                g_app.selected_guild = index;
                g_app.selected_channel = 0;
                g_app.auto_scroll = true;
                Guild *g = &g_app.guilds[index];
                if (g->channels.count > 0) {
                    char cid[32];
                    str_cpy(cid, sizeof cid, g->channels.items[0].id);
                    state_unlock();
                    discord_fetch_messages(cid);
                } else {
                    state_unlock();
                }
            } else {
                state_unlock();
            }
            break;
        }
        case ACT_SEL_CHANNEL: {
            state_lock();
            if (g_app.selected_guild >= 0 &&
                (size_t)g_app.selected_guild < g_app.guild_count) {
                Guild *g = &g_app.guilds[g_app.selected_guild];
                if (index >= 0 && (size_t)index < g->channels.count) {
                    g_app.selected_channel = index;
                    g_app.auto_scroll = true;
                    if (g->channels.items[index].messages.count == 0) {
                        char cid[32];
                        str_cpy(cid, sizeof cid, g->channels.items[index].id);
                        state_unlock();
                        discord_fetch_messages(cid);
                    } else {
                        state_unlock();
                    }
                } else {
                    state_unlock();
                }
            } else {
                state_unlock();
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

    int ch;
    while ((ch = GetCharPressed()) != 0) {
        if (ch >= 32 && ch <= 126) {
            int len = (int)strlen(buf);
            if (len < maxlen) { buf[len] = (char)ch; buf[len + 1] = '\0'; }
        }
    }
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

/* ---- frame --------------------------------------------------------------- */
void ui_frame(float dt) {
    frame_strings_reset();
    if (g_app.logged_in) g_focused_field = ACT_FOCUS_COMPOSER;

    int w = GetScreenWidth(), h = GetScreenHeight();
    Vector2 mouse = GetMousePosition();
    float wheel = GetMouseWheelMove();

    Clay_SetLayoutDimensions((Clay_Dimensions){(float)w, (float)h});
    Clay_SetPointerState((Clay_Vector2){mouse.x, mouse.y},
                         IsMouseButtonDown(MOUSE_LEFT_BUTTON));
    Clay_UpdateScrollContainers(true, (Clay_Vector2){0, wheel}, dt);

    g_pending_click = 0;

    Clay_BeginLayout();
    if (!g_app.logged_in)
        build_login_screen();
    else
        build_main_ui();
    Clay_RenderCommandArray cmds = Clay_EndLayout(dt);

    /* Auto-scroll the message view to the bottom when new content arrives. */
    if (g_app.auto_scroll) {
        Clay_ScrollContainerData sd = Clay_GetScrollContainerData(CLAY_ID("MessagesScroll"));
        if (sd.found && sd.contentDimensions.height > sd.scrollContainerDimensions.height) {
            *sd.scrollPosition =
                (Clay_Vector2){0, sd.contentDimensions.height - sd.scrollContainerDimensions.height};
        }
        g_app.auto_scroll = false;
    }

    ClayRaylib_Render(cmds, g_fonts);

    handle_text_input();
    handle_click();
}

void ui_load_fonts(void) {
    static const char *candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "C:/Windows/Fonts/arial.ttf",
        NULL,
    };
    g_fonts[0] = GetFontDefault();
    g_fonts[1] = g_fonts[0];
    for (int i = 0; candidates[i]; i++) {
        if (FileExists(candidates[i])) {
            Font f = LoadFont(candidates[i]);
            if (f.glyphs) { g_fonts[0] = f; g_fonts[1] = f; break; }
        }
    }
}
