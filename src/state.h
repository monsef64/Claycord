/*
 * state.h - the shared, thread-safe application model.
 *
 * The network thread (gateway + REST) writes to this state; the UI thread
 * reads from it. Every accessor below takes the model mutex internally and
 * never hands out a pointer into the growable arrays: the network thread can
 * realloc() those arrays at any moment, so a pointer that escaped the lock
 * (the old state_find_guild()/state_add_channel() style) could dangle and the
 * UI would read or write freed memory - which shows up as a corrupt model
 * (e.g. a bogus guild count) and therefore as a frozen, endlessly laying out
 * window. Collections are exposed through for_each callbacks instead: the
 * callback runs with the mutex held and the arrays pinned.
 */
#ifndef CLAYCORD_STATE_H
#define CLAYCORD_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include "config.h"

#define MAX_REACTIONS 4
/* How many friends/blocked users the card can tell apart (READY sends the
 * whole list; anything past this is simply not recognised as a friend). */
#define RELATION_MAX 256
#define MAX_ATTACHMENTS 4
#define MAX_EMBEDS 3
#define MAX_EMBED_FIELDS 4

/* One file attached to a message. Discord serves the picture at `url`; the
 * dimensions are the ones it reported (0 when it did not), which the UI uses
 * to reserve the right amount of space before the download finishes. */
typedef struct {
    char id[32];
    char filename[96];
    char url[384];
    char content_type[48];
    int width, height;
    long size;
} Attachment;

/* One field of an embed, the "name / value" pairs bots and link previews use. */
typedef struct {
    char name[96];
    char value[384];
    bool inline_field;
} EmbedField;

/* A Discord embed: a link preview or a bot card. Only the parts Claycord can
 * draw are kept; unknown fields are ignored. `color` is 0 when the embed did
 * not ask for an accent colour. */
typedef struct {
    char type[16];   /* "rich", "image", "gifv", "video", "link", ... */
    char title[192];
    char description[384];
    char url[320];
    char author[128];
    char footer[128];
    char image_url[384];
    char thumbnail_url[384];
    int image_w, image_h;
    int thumbnail_w, thumbnail_h;
    unsigned color;
    EmbedField fields[MAX_EMBED_FIELDS];
    int field_count;
} Embed;

/* One reaction on a message. `emoji` is the unicode emoji when `emoji_id` is
 * empty (custom emoji live on the CDN by id), `count` is what Discord last
 * told us, `me` whether the logged-in user reacted. */
typedef struct {
    char emoji[32];
    char emoji_id[24];
    int count;
    bool me;
    /* +1 while our own add is counted here but Discord's event for it has not
     * arrived, -1 for our own removal. The matching gateway event clears it
     * instead of moving the count a second time. */
    int pending;
} Reaction;

typedef struct {
    char id[32];
    char content[CONTENT_MAX];
    char author_id[32];
    char author_name[USERNAME_MAX];      /* display name, when Discord has one */
    char author_username[USERNAME_MAX];  /* the account name, for the switch */
    /* Avatar *hash* as Discord sent it (empty when the user has none). The URL
     * is built from it when the row is drawn, so the model stays URL-free. */
    char author_avatar[128];
    char timestamp[64];
    bool is_self;
    bool bot;
    /* Shown but not accepted yet: the row the composer adds while the POST is
     * in flight, drawn in muted text (see state_add_pending_message()). */
    bool pending;

    /* A reply: Discord includes the message being answered as
     * "referenced_message" on MESSAGE_CREATE and in the REST history. We keep
     * only enough of it to show the "author: snippet" line above the message -
     * the full parent is usually already in the list. */
    bool has_reply;
    char reply_author[USERNAME_MAX];
    char reply_content[128];

    Reaction reactions[MAX_REACTIONS];
    int reaction_count;

    Attachment attachments[MAX_ATTACHMENTS];
    int attachment_count;
    Embed embeds[MAX_EMBEDS];
    int embed_count;
} Message;

/* A custom emoji the guild offers: the picker draws /emojis/<id>.png and
 * inserts <:name:id> (or <a:name:id> for the animated ones) into the message.
 * Fetched once per guild from GET /guilds/{id}/emojis. */
#define GUILD_EMOJI_MAX 256
typedef struct {
    char id[24];
    char name[40];
    bool animated;
} GuildEmoji;

/* Replace the emoji list held for `guild_id`. An empty list (the payload for a
 * guild with none) simply clears it, so the picker never shows stale rows. */
void state_set_guild_emojis(const char *guild_id, const GuildEmoji *list, int n);

/* The list for the guild that is open right now (possibly empty). */
int state_guild_emoji_count(void);
const GuildEmoji *state_guild_emoji(int index);

/* True when an attachment is a picture/gif the client can decode. */
bool attachment_is_image(const Attachment *a);
/* True for an animated GIF (the image cache plays all of its frames). */
bool attachment_is_gif(const Attachment *a);

typedef struct {
    Message *items;
    size_t count;
    size_t cap;
} MessageList;

typedef struct {
    char id[32];
    char name[USERNAME_MAX];       /* display name (global_name) when there is
                                    * one, the username otherwise */
    char username[USERNAME_MAX];   /* the account name: "\@someone", not their
                                    * display name. Kept beside `name` so the
                                    * settings switch can show either. */
    int type;       /* Discord channel type (0=text, 2=voice, 4=category, ...) */
    char topic[1024];
    /* Newest message id Discord told us about (channel payload or a live
     * MESSAGE_CREATE). Direct-message channels are kept newest-first by it. */
    char last_message_id[32];
    MessageList messages;
    /* History pagination: set once a request came back with a short page,
     * which means there is nothing older to ask for. */
    bool history_end;
} Channel;

typedef struct {
    Channel *items;
    size_t count;
    size_t cap;
} ChannelList;

typedef struct {
    char id[32];
    char name[USERNAME_MAX];
    char icon[128];   /* icon hash, empty when the guild has none */
    bool is_dm;
    ChannelList channels;
} Guild;

typedef struct {
    /* Guilds the user is in (DM "guild" is index 0 if present). */
    Guild *guilds;
    size_t guild_count;
    size_t guild_cap;

    /* Connection / auth state. */
    bool logged_in;
    bool connecting;
    bool gateway_ready;
    char token[TOKEN_MAX];
    char user_id[32];
    char user_name[USERNAME_MAX];
    char user_discriminator[16];
    char avatar_url[512];
    char status_text[256];
    char error[512];

    /* Credentials (email/password) flow. */
    bool needs_mfa;
    char mfa_ticket[256];

    /* Relationships, as READY lists them: type 1 is a friend, 2 blocked. The
     * profile card uses them to not offer "Send Friend Request" to someone who
     * already is one, and to not offer anything but Copy ID on yourself. */
    char friends[RELATION_MAX][32];
    int friend_count;
    char blocked[RELATION_MAX][32];
    int blocked_count;

    /* UI selection. */
    int selected_guild;
    int selected_channel;
    bool auto_scroll; /* scroll message list to bottom on next draw */
} AppState;

/* Record one relationship (id + Discord's type: 1 friend, 2 blocked). Type 3
 * and 4 are pending requests and are not friendship yet. */
void state_set_relationship(const char *user_id, int type);
void state_clear_relationships(void);
bool state_is_friend(const char *user_id);
bool state_is_blocked(const char *user_id);

extern AppState g_app;

void state_init(void);
void state_lock(void);
void state_unlock(void);
void state_clear(void); /* wipe guilds/channels/messages (logout) */

/* ---- writers (network thread) ------------------------------------------- */
/* Add-or-get by id; the returned pointer must not be kept across another
 * state_* call. Prefer state_add_channel()/state_add_message(), which take ids
 * and do the lookup themselves under the same lock acquisition. */
Guild *state_add_guild(const char *id, const char *name, bool is_dm);

/* Record a guild's icon hash (from GUILD_CREATE or the guild list). */
void state_set_guild_icon(const char *guild_id, const char *icon);
Channel *state_add_channel(const char *guild_id, const char *id,
                           const char *name, int type, const char *topic);

/* Record the newest message id for a channel (Discord's `last_message_id`,
 * or the id of a live message). Direct-message channels are re-sorted
 * newest-first, and the selection follows its channel when it moves. */
void state_set_channel_last_message(const char *channel_id, const char *message_id);

void state_add_message(const char *channel_id, const Message *m);

/* Insert a message *in front* of the ones we hold - history pages fetched with
 * `before=` arrive older than everything on screen. Keeps the list in time
 * order, ignores ids we already have, and does not ask the UI to scroll to the
 * bottom (which state_add_message() does, because a live message is new). */
void state_add_older_message(const char *channel_id, const Message *m);

/* Record that a channel's history has (or has not) reached its beginning, so
 * the UI stops asking for pages that cannot exist. */
void state_set_history_end(const char *channel_id, bool end);
bool state_history_end(const char *channel_id);

/* ---- readers (UI thread) ------------------------------------------------ */
/* Callbacks are invoked with the model mutex held; they must not call any
 * other state_* function (that would deadlock). */
typedef void (*StateGuildFn)(const Guild *g, size_t index, void *userdata);
typedef void (*StateChannelFn)(const Channel *c, size_t index, void *userdata);
typedef void (*StateMessageFn)(const Message *m, void *userdata);

void state_for_each_guild(StateGuildFn fn, void *userdata);

/* Channels of the currently selected guild. */
void state_for_each_channel(StateChannelFn fn, void *userdata);

/* Messages of the currently selected channel, newest MAX_RENDERED_MESSAGES
 * entries only (the layout cost of a very long history is not worth paying
 * every frame). */
void state_for_each_message(StateMessageFn fn, void *userdata);

size_t state_guild_count(void);

/* Select the guild at `index`, skipping the DM list: if that index is the DM
 * pseudo-guild (or past the end), the first server is selected instead.
 * Returns false if there is no server yet. This is what the screenshot hook
 * uses, so "open server 0" never lands on an empty direct message just because
 * a restored cache put the DMs first. */
bool state_select_server(int index);
size_t state_selected_message_count(void);

/* Id of the oldest message we hold for the selected channel ("" when empty),
 * which is the `before` cursor for the next page. */
bool state_selected_oldest_message_id(char *out, size_t out_sz);

/* Id of the oldest message held for any channel (used by the tests). */
bool state_oldest_message_id(const char *channel_id, char *out, size_t out_sz);

/* Bumped by every change to the model. The frame loop compares it to decide
 * whether the window has anything new to draw. */
unsigned long state_version(void);

/* Apply one reaction add/remove to a message we already hold: create the
 * entry if this emoji is new, then move its count. Missing messages (an event
 * for a channel we have not loaded) are ignored. */
void state_update_reaction(const char *channel_id, const char *message_id,
                           const char *emoji, const char *emoji_id, int delta,
                           bool me);

/* Our own reaction, applied the moment it is sent: the chip appears (or goes)
 * with the click instead of waiting for the gateway to echo it back. The echo
 * then finds `pending` set and leaves the count alone. */
void state_reaction_mine(const char *channel_id, const char *message_id,
                         const char *emoji, const char *emoji_id, bool add);

/* What the model holds for one reaction: the count and whether it is ours.
 * False when the message or the reaction is not there at all. */
bool state_reaction_info(const char *channel_id, const char *message_id,
                         const char *emoji, const char *emoji_id,
                         int *count, bool *me);

/* What the message context menu needs, read under one lock: the text ("Copy"),
 * the author name, and whether the message is ours ("Delete" is only offered
 * for our own messages - see the header note in state.h). */
bool state_message_menu_info(const char *channel_id, const char *message_id,
                             char *text, size_t text_sz, char *author,
                             size_t author_sz, bool *is_self);

/* Remove a message from the model (after Discord confirmed the delete, or on a
 * MESSAGE_DELETE event for someone else's message). */
void state_remove_message(const char *channel_id, const char *message_id);

/* Put the text into the channel *before* Discord has answered, marked pending,
 * and return its temporary id. The net thread removes it again when the POST
 * comes back - with the server's own message id on success, or without
 * anything on failure (the text then goes back into the composer). */
bool state_add_pending_message(const char *channel_id, const char *text,
                               const char *reply_to_author, char *out_id,
                               size_t out_sz);
size_t state_selected_channel_count(void);
int    state_selected_guild(void);
int    state_selected_channel(void);

/* Copy the selected guild / channel text out. Always NUL-terminated. */
void state_selected_guild_name(char *out, size_t out_sz);
/* Id of the selected guild ("" when nothing is selected). */
void state_selected_guild_id(char *out, size_t out_sz);
void state_selected_channel_info(char *name, size_t name_sz,
                                 char *topic, size_t topic_sz);
void state_selected_channel_name(char *out, size_t out_sz);

/* Discord channel type of the selection (1 = DM, 3 = group DM, 0 = text). */
int  state_selected_channel_type(void);
void state_selected_channel_id(char *out, size_t out_sz);

/* Selection changes (called by the UI on click). */
void state_select_guild(int index);

/* Select the direct-messages pseudo-guild if there is one, so the client opens
 * on DMs after login instead of on the first server. Returns false when the
 * user has no DMs (the current selection is then left alone). */
bool state_select_dm(void);
void state_select_channel(int index);

/* True when the open channel belongs to the Direct Messages list. */
bool state_selected_is_dm(void);

/* A send that Discord rejected: the net thread hands the text back so the
 * composer can be filled again instead of losing what was typed. */
void state_note_failed_send(const char *text);
bool state_take_failed_send(char *out, size_t out_sz);

/* Keep at most `keep` messages in a channel, dropping the oldest. Called by
 * the UI when the list is scrolled to the bottom, where the dropped rows are
 * off-screen anyway: a long session used to grow the model without bound, and
 * the page above is re-fetched (with `before=`) if the reader scrolls back. */
/* Set the username of a channel (the account name, not the display name). */
void state_set_channel_username(const char *channel_id, const char *username);

/* Username of the channel that is open ("" when it has none). */
void state_selected_channel_username(char *out, size_t out_sz);

void state_trim_messages(const char *channel_id, size_t keep);

/* Trim every channel except `keep_channel` down to `keep` messages, oldest
 * first, and hand the memory back. Called when the conversation changes: the
 * history of a channel nobody is reading is the cheapest thing to drop, and it
 * is re-fetched if it is ever opened again. */
void state_trim_other_channels(const char *keep_channel, size_t keep);

/* The model's ceiling: while the whole app holds more than `budget` messages,
 * drop the oldest rows from the channels that are not selected, widest channel
 * first, until it fits. Returns how many messages were dropped. */
size_t state_trim_total_messages(size_t budget);

/* Total messages held for every channel (what the ceiling above measures). */
size_t state_total_message_count(void);

/* Fill the model with sample guilds/channels/messages (CLAYCORD_DEMO=1).
 * Development aid so the main screen can be inspected without Discord. */
void state_seed_demo(void);

/* The auto-scroll request is consumed by the UI: true at most once per
 * request. */
bool state_take_auto_scroll(void);
void state_request_auto_scroll(void);

/* Unit checks for `--self-test`: DM channels stay ordered newest-first and the
 * selection follows its channel when a live message moves it. Leaves the model
 * empty. */
bool state_selftest(void);

#endif /* CLAYCORD_STATE_H */
