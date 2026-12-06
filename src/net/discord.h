/*
 * discord.h - public entry points for authentication and the live gateway.
 */
#ifndef CLAYCORD_DISCORD_H
#define CLAYCORD_DISCORD_H

#include <stdbool.h>

/* Log in with a user token. Returns true if the token validated and the
 * background network thread was started. */
bool discord_login_token(const char *token);

/* Log in with email + password. If Discord requires 2FA it returns false with
 * g_app.needs_mfa set; call again passing the TOTP code in `mfa_code`. */
bool discord_login_credentials(const char *email, const char *password,
                              const char *mfa_code);

/* Ask the network thread to lazily load a channel's history (idempotent-ish). */
void discord_fetch_messages(const char *channel_id);

/* Send a chat message to a channel (via REST; the gateway echoes it back). */
void discord_send_message(const char *channel_id, const char *content);

/* Tear down the network thread (logout / quit). */
void discord_shutdown(void);

/* Is the background gateway thread currently alive? */
bool discord_running(void);

#endif /* CLAYCORD_DISCORD_H */
