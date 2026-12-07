/*
 * state.c - implementation of the shared application model.
 *
 * Every public function takes the mutex and releases it before returning; no
 * interior pointer ever escapes. See state.h for why that matters.
 */
#include "state.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>
#include <pthread.h>

AppState g_app;

static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;

void state_lock(void)   { pthread_mutex_lock(&g_state_mutex); }
void state_unlock(void) { pthread_mutex_unlock(&g_state_mutex); }

void state_init(void) {
    memset(&g_app, 0, sizeof(g_app));
    g_app.selected_guild = 0;
    g_app.selected_channel = 0;
    g_app.auto_scroll = true;
}

/* ---- locked helpers ------------------------------------------------------ */

static void channel_free(Channel *c) {
    if (c->messages.items) free(c->messages.items);
    c->messages.items = NULL;
    c->messages.count = c->messages.cap = 0;
}

static Guild *find_guild_locked(const char *id) {
    if (!id || !id[0]) return NULL;
    for (size_t i = 0; i < g_app.guild_count; i++) {
        if (strcmp(g_app.guilds[i].id, id) == 0) return &g_app.guilds[i];
    }
    return NULL;
}

static Channel *find_channel_locked(const char *channel_id) {
    if (!channel_id || !channel_id[0]) return NULL;
    for (size_t i = 0; i < g_app.guild_count; i++) {
        ChannelList *cl = &g_app.guilds[i].channels;
        for (size_t j = 0; j < cl->count; j++) {
            if (strcmp(cl->items[j].id, channel_id) == 0) return &cl->items[j];
        }
    }
    return NULL;
}

/* Channels of the selected guild (NULL when the selection is stale). */
static Guild *selected_guild_locked(void) {
    if (g_app.selected_guild < 0 || (size_t)g_app.selected_guild >= g_app.guild_count)
        return NULL;
    return &g_app.guilds[g_app.selected_guild];
}

static Channel *selected_channel_locked(void) {
    Guild *g = selected_guild_locked();
    if (!g) return NULL;
    if (g_app.selected_channel < 0 || (size_t)g_app.selected_channel >= g->channels.count)
        return NULL;
    return &g->channels.items[g_app.selected_channel];
}

/* ---- writers ------------------------------------------------------------- */

Guild *state_add_guild(const char *id, const char *name, bool is_dm) {
    if (!id || !id[0]) return NULL;
    state_lock();
    Guild *existing = find_guild_locked(id);
    if (existing) {
        str_cpy(existing->name, sizeof(existing->name), name);
        state_unlock();
        return existing;
    }
    if (g_app.guild_count >= MAX_GUILDS) { state_unlock(); return NULL; }
    if (g_app.guild_count >= g_app.guild_cap) {
        size_t ncap = g_app.guild_cap ? g_app.guild_cap * 2 : 16;
        if (ncap > MAX_GUILDS) ncap = MAX_GUILDS;
        Guild *ng = realloc(g_app.guilds, ncap * sizeof(Guild));
        if (!ng) { state_unlock(); return NULL; }
        g_app.guilds = ng;
        g_app.guild_cap = ncap;
    }
    Guild *g = &g_app.guilds[g_app.guild_count++];
    memset(g, 0, sizeof(*g));
    str_cpy(g->id, sizeof(g->id), id);
    str_cpy(g->name, sizeof(g->name), name);
    g->is_dm = is_dm;
    state_unlock();
    return g;
}

Channel *state_add_channel(const char *guild_id, const char *id,
                           const char *name, int type, const char *topic) {
    if (!guild_id || !guild_id[0] || !id || !id[0]) return NULL;
    state_lock();
    /* Resolve the guild *under* the lock: a Guild* cached by the caller could
     * have been invalidated by a realloc() in the meantime. */
    Guild *g = find_guild_locked(guild_id);
    if (!g) { state_unlock(); return NULL; }
    for (size_t i = 0; i < g->channels.count; i++) {
        Channel *c = &g->channels.items[i];
        if (strcmp(c->id, id) == 0) {
            str_cpy(c->name, sizeof(c->name), name);
            c->type = type;
            str_cpy(c->topic, sizeof(c->topic), topic ? topic : "");
            state_unlock();
            return c;
        }
    }
    if (g->channels.count >= MAX_CHANNELS) { state_unlock(); return NULL; }
    if (g->channels.count >= g->channels.cap) {
        size_t ncap = g->channels.cap ? g->channels.cap * 2 : 16;
        if (ncap > MAX_CHANNELS) ncap = MAX_CHANNELS;
        Channel *nc = realloc(g->channels.items, ncap * sizeof(Channel));
        if (!nc) { state_unlock(); return NULL; }
        g->channels.items = nc;
        g->channels.cap = ncap;
    }
    Channel *c = &g->channels.items[g->channels.count++];
    memset(c, 0, sizeof(*c));
    str_cpy(c->id, sizeof(c->id), id);
    str_cpy(c->name, sizeof(c->name), name);
    c->type = type;
    str_cpy(c->topic, sizeof(c->topic), topic ? topic : "");
    state_unlock();
    return c;
}

void state_add_message(const char *channel_id, const Message *m) {
    if (!channel_id || !channel_id[0] || !m) return;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (!c) { state_unlock(); return; }

    MessageList *ml = &c->messages;
    /* Deduplicate by id (history fetch + live events can overlap). */
    if (m->id[0]) {
        for (size_t i = 0; i < ml->count; i++) {
            if (strcmp(ml->items[i].id, m->id) == 0) {
                state_unlock();
                return;
            }
        }
    }
    if (ml->count >= ml->cap) {
        size_t ncap = ml->cap ? ml->cap * 2 : 64;
        if (ncap > MAX_MESSAGES) ncap = MAX_MESSAGES;
        Message *nm = realloc(ml->items, ncap * sizeof(Message));
        if (!nm) { state_unlock(); return; }
        ml->items = nm;
        ml->cap = ncap;
    }
    if (ml->count >= MAX_MESSAGES) {
        /* Drop the oldest message (shift left by one). */
        memmove(&ml->items[0], &ml->items[1],
                (MAX_MESSAGES - 1) * sizeof(Message));
        ml->count = MAX_MESSAGES - 1;
    }
    ml->items[ml->count++] = *m;
    g_app.auto_scroll = true;
    state_unlock();
}

/* ---- readers ------------------------------------------------------------- */

void state_for_each_guild(StateGuildFn fn, void *userdata) {
    if (!fn) return;
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++)
        fn(&g_app.guilds[i], i, userdata);
    state_unlock();
}

void state_for_each_channel(StateChannelFn fn, void *userdata) {
    if (!fn) return;
    state_lock();
    Guild *g = selected_guild_locked();
    if (g) {
        for (size_t i = 0; i < g->channels.count; i++)
            fn(&g->channels.items[i], i, userdata);
    }
    state_unlock();
}

void state_for_each_message(StateMessageFn fn, void *userdata) {
    if (!fn) return;
    state_lock();
    Channel *c = selected_channel_locked();
    if (c && c->messages.count > 0) {
        size_t count = c->messages.count;
        size_t first = 0;
        if (count > MAX_RENDERED_MESSAGES) first = count - MAX_RENDERED_MESSAGES;
        for (size_t i = first; i < count; i++)
            fn(&c->messages.items[i], userdata);
    }
    state_unlock();
}

size_t state_guild_count(void) {
    state_lock();
    size_t n = g_app.guild_count;
    state_unlock();
    return n;
}

size_t state_selected_message_count(void) {
    state_lock();
    Channel *c = selected_channel_locked();
    size_t n = c ? c->messages.count : 0;
    state_unlock();
    return n;
}

size_t state_selected_channel_count(void) {
    state_lock();
    Guild *g = selected_guild_locked();
    size_t n = g ? g->channels.count : 0;
    state_unlock();
    return n;
}

int state_selected_guild(void) {
    state_lock();
    int i = g_app.selected_guild;
    state_unlock();
    return i;
}

int state_selected_channel(void) {
    state_lock();
    int i = g_app.selected_channel;
    state_unlock();
    return i;
}

void state_selected_guild_name(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    state_lock();
    Guild *g = selected_guild_locked();
    if (g) str_cpy(out, out_sz, g->name);
    state_unlock();
}

void state_selected_channel_info(char *name, size_t name_sz,
                                 char *topic, size_t topic_sz) {
    if (name && name_sz) name[0] = '\0';
    if (topic && topic_sz) topic[0] = '\0';
    state_lock();
    Channel *c = selected_channel_locked();
    if (c) {
        if (name && name_sz) str_cpy(name, name_sz, c->name);
        if (topic && topic_sz) str_cpy(topic, topic_sz, c->topic);
    }
    state_unlock();
}

void state_selected_channel_name(char *out, size_t out_sz) {
    state_selected_channel_info(out, out_sz, NULL, 0);
}

void state_selected_channel_id(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    state_lock();
    Channel *c = selected_channel_locked();
    if (c) str_cpy(out, out_sz, c->id);
    state_unlock();
}

void state_select_guild(int index) {
    state_lock();
    if (index >= 0 && (size_t)index < g_app.guild_count) {
        g_app.selected_guild = index;
        g_app.selected_channel = 0;
        g_app.auto_scroll = true;
    }
    state_unlock();
}

void state_select_channel(int index) {
    state_lock();
    Guild *g = selected_guild_locked();
    if (g && index >= 0 && (size_t)index < g->channels.count) {
        g_app.selected_channel = index;
        g_app.auto_scroll = true;
    }
    state_unlock();
}

bool state_take_auto_scroll(void) {
    state_lock();
    bool v = g_app.auto_scroll;
    g_app.auto_scroll = false;
    state_unlock();
    return v;
}

void state_request_auto_scroll(void) {
    state_lock();
    g_app.auto_scroll = true;
    state_unlock();
}

void state_clear(void) {
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++) {
        Guild *g = &g_app.guilds[i];
        for (size_t j = 0; j < g->channels.count; j++)
            channel_free(&g->channels.items[j]);
        if (g->channels.items) free(g->channels.items);
        g->channels.items = NULL;
        g->channels.count = g->channels.cap = 0;
    }
    if (g_app.guilds) free(g_app.guilds);
    g_app.guilds = NULL;
    g_app.guild_count = g_app.guild_cap = 0;
    g_app.selected_guild = 0;
    g_app.selected_channel = 0;
    g_app.gateway_ready = false;
    g_app.needs_mfa = false;
    g_app.mfa_ticket[0] = '\0';
    state_unlock();
}
