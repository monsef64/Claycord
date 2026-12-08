/*
 * discord.h - public entry points for authentication and the live gateway.
 */
#ifndef CLAYCORD_DISCORD_H
#define CLAYCORD_DISCORD_H

#include <stdbool.h>

/* Validate a token against GET /users/@me and print what Discord answered
 * (status, message, and whether the token needed normalising). For
 * `claycord --check-token <TOKEN>`; does not touch the UI. */
bool discord_check_token(const char *token);

/* Log in with a user token. Returns true when the login was *started*: the
 * token is validated on the network thread, so the UI never blocks on I/O.
 * Progress/results appear in g_app.status_text / g_app.error. */
bool discord_login_token(const char *token);

/* Log in with email + password, also asynchronously. Discord may ask for 2FA:
 * g_app.needs_mfa becomes true (watch it from the UI), then call again with the
 * TOTP code in `mfa_code`. Returns false only when the request could not be
 * handed to a worker thread. */
bool discord_login_credentials(const char *email, const char *password,
                              const char *mfa_code);

/* Ask the network thread to lazily load a channel's history (idempotent-ish). */
void discord_fetch_messages(const char *channel_id);

/* Load the page *before* `before_id` and insert it in front of what we hold.
 * The UI calls this when the message list is scrolled to the top. A page with
 * fewer than PAGE messages marks the channel's history as complete. */
void discord_fetch_older(const char *channel_id, const char *before_id);

/* Ask the network thread for a guild's channel list (GET /guilds/{id}/channels).
 * Called when a server is selected, so the sidebar fills in even when
 * GUILD_CREATE is late or never arrives. */
void discord_fetch_channels(const char *guild_id);

/* Fill the picker's custom emoji list for one guild. Sent when a guild is
 * opened (the list is per guild and small). */
void discord_fetch_emojis(const char *guild_id);

/* Send a chat message to a channel (via REST; the gateway echoes it back). */
void discord_send_message(const char *channel_id, const char *content);

/* Same send, but the model already holds a greyed-out row for it (see
 * state_add_pending_message()); `pending_id` is removed when the POST answers,
 * whichever way it answers. */
void discord_send_pending(const char *channel_id, const char *content,
                          const char *reply_to_id, const char *pending_id);

/* Same, but as a reply: Discord wants a message_reference object naming the
 * message being answered. */
void discord_send_reply(const char *channel_id, const char *content,
                        const char *reply_to_id);

/* Send with files. `paths` are local files, at most four, 8 MB each; they go
 * up as a multipart upload together with the text. */
void discord_send_attachments(const char *channel_id, const char *content,
                              const char *reply_to_id, const char *const *paths,
                              int npaths);

/* Delete one of our messages (Discord also allows this for other people's with
 * MANAGE_MESSAGES; the client shows the item for every message and reports the
 * refusal if the account is not allowed). The model drops the message once
 * Discord confirms, and MESSAGE_DELETE covers everyone else's. */
void discord_delete_message(const char *channel_id, const char *message_id);

/* React to a message as ourselves: PUT .../reactions/<emoji>/@me. The reaction
 * appears in the model through the gateway's MESSAGE_REACTION_ADD. */
/* Take our own reaction back (a second click on the same chip). */
void discord_remove_reaction(const char *channel_id, const char *message_id,
                             const char *emoji);

void discord_add_reaction(const char *channel_id, const char *message_id,
                          const char *emoji);

/* Relationship changes from a profile card. Both take the user id; the friend
 * request resolves the username first, because that is what Discord's endpoint
 * takes. A refusal lands in g_app.error like a failed send. */
void discord_block_user(const char *user_id);
void discord_friend_request(const char *user_id);

/* Tear down the network thread (logout / quit). */
void discord_shutdown(void);

/* Is the background gateway thread currently alive? */
bool discord_running(void);

#endif /* CLAYCORD_DISCORD_H */
