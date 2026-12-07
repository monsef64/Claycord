/*
 * Claycord - a native Discord client written in pure C.
 *
 * config.h - global constants, build-time options and the UI theme.
 */
#ifndef CLAYCORD_CONFIG_H
#define CLAYCORD_CONFIG_H

/* ---- Version / endpoints ------------------------------------------------ */
#define CLAYCORD_VERSION "0.2.0"
#define DISCORD_API_BASE "https://discord.com/api/v10"
#define DISCORD_CDN_BASE "https://cdn.discordapp.com"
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

/* ---- Theme (Discord "dark" palette, 0-255) ------------------------------ */
/* Each is a (struct nk_color) compound literal so it can be used anywhere a
 * color is expected (widget, canvas primitive, or style table). */
#define COLOR_BG_APP        ((struct nk_color){30, 31, 34, 255})    /* #1e1f22 */
#define COLOR_BG_RAIL       ((struct nk_color){30, 31, 34, 255})    /* #1e1f22 */
#define COLOR_BG_SIDEBAR    ((struct nk_color){43, 45, 49, 255})    /* #2b2d31 */
#define COLOR_BG_CHAT       ((struct nk_color){49, 51, 56, 255})    /* #313338 */
#define COLOR_BG_INPUT      ((struct nk_color){38, 40, 43, 255})    /* #26282c */
#define COLOR_BG_HOVER      ((struct nk_color){60, 63, 69, 255})    /* #3c3f45 */
#define COLOR_BG_ACTIVE     ((struct nk_color){74, 78, 86, 255})    /* #4a4e56 */
#define COLOR_BG_MODAL      ((struct nk_color){17, 18, 20, 255})    /* #111214 */
#define COLOR_ACCENT        ((struct nk_color){88, 101, 242, 255})  /* #5865f2 blurple */
#define COLOR_ACCENT_SOFT   ((struct nk_color){78, 89, 215, 255})
#define COLOR_ACCENT_HOVER  ((struct nk_color){104, 116, 245, 255})
#define COLOR_TEXT_NORMAL   ((struct nk_color){219, 222, 225, 255}) /* #dbdee1 */
#define COLOR_TEXT_MUTED    ((struct nk_color){128, 132, 142, 255}) /* #80848e */
#define COLOR_TEXT_BRIGHT   ((struct nk_color){255, 255, 255, 255})
#define COLOR_TEXT_ACCENT   ((struct nk_color){255, 255, 255, 255})
#define COLOR_DIVIDER       ((struct nk_color){60, 63, 69, 255})
#define COLOR_RED           ((struct nk_color){242, 63, 67, 255})   /* #f23f43 */
#define COLOR_GREEN         ((struct nk_color){67, 181, 129, 255})  /* #43b581 */

#endif /* CLAYCORD_CONFIG_H */
