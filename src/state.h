/*
 * state.h - the shared, thread-safe application model.
 *
 * The network thread (gateway + REST) writes to this state; the UI thread
 * reads from it. All mutation goes through the locked helpers below, and the
 * UI takes the lock while it copies out whatever it needs to draw a frame.
 */
#ifndef CLAYCORD_STATE_H
#define CLAYCORD_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include "config.h"

typedef struct {
    char id[32];
    char content[CONTENT_MAX];
    char author_id[32];
    char author_name[USERNAME_MAX];
    char timestamp[64];
    bool is_self;
    bool bot;
} Message;

typedef struct {
    Message *items;
    size_t count;
    size_t cap;
    char loaded_for[32]; /* channel id whose history we have already fetched */
} MessageList;

typedef struct {
    char id[32];
    char name[USERNAME_MAX];
    int type;       /* Discord channel type (0=text, 2=voice, 4=category, ...) */
    char topic[1024];
    MessageList messages;
} Channel;

typedef struct {
    Channel *items;
    size_t count;
    size_t cap;
} ChannelList;

typedef struct {
    char id[32];
    char name[USERNAME_MAX];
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

    /* UI selection. */
    int selected_guild;
    int selected_channel;
    bool auto_scroll; /* scroll message list to bottom on next draw */
} AppState;

extern AppState g_app;

void state_init(void);
void state_lock(void);
void state_unlock(void);
void state_clear(void); /* wipe guilds/channels/messages (logout) */

Guild   *state_find_guild(const char *id);
Channel *state_find_channel(const char *channel_id);

/* These add-or-get and are safe to call from the network thread. */
Guild   *state_add_guild(const char *id, const char *name, bool is_dm);
Channel *state_add_channel(Guild *g, const char *id, const char *name,
                           int type, const char *topic);
void     state_add_message(const char *channel_id, const Message *m);

/* Copy the currently selected channel id into `out` (or "" if none). */
void state_selected_channel_id(char *out, size_t out_sz);

#endif /* CLAYCORD_STATE_H */
