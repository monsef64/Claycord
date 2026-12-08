/*
 * Claycord - a native Discord client written in C++.
 *
 * config.hpp - global constants, build-time options and protocol details.
 */
#ifndef CLAYCORD_CONFIG_H
#define CLAYCORD_CONFIG_H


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

/* ---- UI ---------------------------------------------------------------- *
 * The palette, the type scale and every colour now live in the Slint markup
 * (ui/palette.slint and ui/theme.slint), which is also where the palette is
 * switched: `--theme` / CLAYCORD_THEME only picks which global to hand to the
 * window. Nothing in the engine knows about colours any more.
 */
#define WINDOW_DEFAULT_W  1000
#define WINDOW_DEFAULT_H  620

#endif /* CLAYCORD_CONFIG_H */
