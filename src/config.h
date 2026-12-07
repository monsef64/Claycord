/*
 * Claycord - a native Discord client written in pure C.
 *
 * config.h - global constants, build-time options and the UI theme.
 */
#ifndef CLAYCORD_CONFIG_H
#define CLAYCORD_CONFIG_H

#include "theme.h"

/* ---- Version / endpoints ------------------------------------------------ */
#define CLAYCORD_VERSION "0.2.0"
/* Overridable so the test suite can point the client at a mock server;
 * defaults to Discord's own API. Defined in util.c. */
const char *claycord_api_base(void);
#define DISCORD_API_BASE claycord_api_base()
/* cdn.discordapp.com, or CLAYCORD_CDN_BASE (defined in util.c) so the
 * end-to-end test can serve avatars itself. */
#define DISCORD_CDN_BASE claycord_cdn_base()
const char *claycord_cdn_base(void);
#define DISCORD_GATEWAY_PATH "/gateway" /* user-account gateway */
/* Discord's API answers 403/400 to clients that do not look like a browser, so
 * send the same user agent the X-Super-Properties below claims to be. */
#define DISCORD_USER_AGENT                                                     \
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "   \
    "Chrome/120.0.0.0 Safari/537.36"
#define DISCORD_ACCEPT_LANGUAGE "en-US,en;q=0.9" 
#define WS_HANDSHAKE_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

/* ---- Discord gateway intents (user account) ----------------------------- */
#define INTENT_GUILDS          (1u << 0)
#define INTENT_GUILD_MESSAGES  (1u << 9)
#define INTENT_DIRECT_MESSAGES (1u << 12)
#define INTENT_MESSAGE_CONTENT (1u << 15)
#define DISCORD_INTENTS                                                            \
    (INTENT_GUILDS | INTENT_GUILD_MESSAGES | INTENT_DIRECT_MESSAGES |             \
     INTENT_MESSAGE_CONTENT)

/* ---- Capacity limits ---------------------------------------------------- */
#define MAX_GUILDS        256
#define MAX_CHANNELS      512
#define MAX_MESSAGES      1024 /* per channel */
#define MAX_RENDERED_MESSAGES 200 /* newest messages laid out per frame */
#define TOKEN_MAX         256
#define CONTENT_MAX       4000
#define USERNAME_MAX      256

/* ---- UI scale ------------------------------------------------------------ */
/* The layout is authored against a ~620px-tall window; claycord scales text,
 * padding and fixed sizes up on taller windows so the UI stays readable
 * instead of shrinking into the corner on a 1080p display. */
#define UI_SCALE_MIN      1.0f
#define UI_SCALE_MAX      2.0f
#define UI_SCALE_BASE_H   620.0f
#define UI_FONT_MIN_PX    8
#define UI_FONT_MAX_PX    96

/* ---- Theme --------------------------------------------------------------
 * The values live in theme.c and are resolved at runtime, so the palette can be
 * switched with `--theme NAME` (or CLAYCORD_THEME) without a rebuild:
 *
 *   discord (default)  Discord's own dark palette with blurple
 *   graphite           neutral greys, muted slate accent
 *   mono               greys only
 *   midnight           cool blue-grey, steel accent
 *
 * Every name expands to a `Color`, so it can be used anywhere a
 * colour is expected (widget style, canvas primitive, or style table).
 */
#define COLOR_BG_APP        theme_color(T_BG_APP)
#define COLOR_BG_RAIL       theme_color(T_BG_RAIL)
#define COLOR_BG_SIDEBAR    theme_color(T_BG_SIDEBAR)
#define COLOR_BG_CHAT       theme_color(T_BG_CHAT)
#define COLOR_BG_INPUT      theme_color(T_BG_INPUT)
#define COLOR_BG_HOVER      theme_color(T_BG_HOVER)
#define COLOR_BG_ACTIVE     theme_color(T_BG_ACTIVE)
#define COLOR_BG_MODAL      theme_color(T_BG_MODAL)
#define COLOR_ACCENT        theme_color(T_ACCENT)
#define COLOR_ACCENT_SOFT   theme_color(T_ACCENT_SOFT)
#define COLOR_ACCENT_HOVER  theme_color(T_ACCENT_HOVER)
#define COLOR_TEXT_NORMAL   theme_color(T_TEXT_NORMAL)
#define COLOR_TEXT_MUTED    theme_color(T_TEXT_MUTED)
#define COLOR_TEXT_BRIGHT   theme_color(T_TEXT_BRIGHT)
#define COLOR_TEXT_ACCENT   theme_color(T_TEXT_ACCENT)
#define COLOR_DIVIDER       theme_color(T_DIVIDER)
#define COLOR_RED           theme_color(T_RED)
#define COLOR_GREEN         theme_color(T_GREEN)

#endif /* CLAYCORD_CONFIG_H */
