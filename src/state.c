/*
 * state.c - implementation of the shared application model.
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

static void channel_free(Channel *c) {
    if (c->messages.items) free(c->messages.items);
    c->messages.items = NULL;
    c->messages.count = c->messages.cap = 0;
}

Guild *state_find_guild(const char *id) {
    if (!id || !id[0]) return NULL;
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++) {
        if (strcmp(g_app.guilds[i].id, id) == 0) {
            Guild *g = &g_app.guilds[i];
            state_unlock();
            return g;
        }
    }
    state_unlock();
    return NULL;
}

Channel *state_find_channel(const char *channel_id) {
    if (!channel_id || !channel_id[0]) return NULL;
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++) {
        ChannelList *cl = &g_app.guilds[i].channels;
        for (size_t j = 0; j < cl->count; j++) {
            if (strcmp(cl->items[j].id, channel_id) == 0) {
                Channel *c = &cl->items[j];
                state_unlock();
                return c;
            }
        }
    }
    state_unlock();
    return NULL;
}

Guild *state_add_guild(const char *id, const char *name, bool is_dm) {
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++) {
        if (strcmp(g_app.guilds[i].id, id) == 0) {
            str_cpy(g_app.guilds[i].name, sizeof(g_app.guilds[i].name), name);
            Guild *g = &g_app.guilds[i];
            state_unlock();
            return g;
        }
    }
    if (g_app.guild_count >= g_app.guild_cap) {
        size_t ncap = g_app.guild_cap ? g_app.guild_cap * 2 : 16;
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

Channel *state_add_channel(Guild *g, const char *id, const char *name,
                           int type, const char *topic) {
    if (!g || !id || !id[0]) return NULL;
    state_lock();
    for (size_t i = 0; i < g->channels.count; i++) {
        if (strcmp(g->channels.items[i].id, id) == 0) {
            str_cpy(g->channels.items[i].name, sizeof(g->channels.items[i].name), name);
            g->channels.items[i].type = type;
            str_cpy(g->channels.items[i].topic, sizeof(g->channels.items[i].topic), topic ? topic : "");
            Channel *c = &g->channels.items[i];
            state_unlock();
            return c;
        }
    }
    if (g->channels.count >= g->channels.cap) {
        size_t ncap = g->channels.cap ? g->channels.cap * 2 : 16;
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
    Channel *c = state_find_channel(channel_id);
    if (!c) return;
    state_lock();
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
        memmove(&ml->items[0], &ml->items[1], (MAX_MESSAGES - 1) * sizeof(Message));
        ml->count = MAX_MESSAGES - 1;
    }
    ml->items[ml->count++] = *m;
    g_app.auto_scroll = true;
    state_unlock();
}

void state_selected_channel_id(char *out, size_t out_sz) {
    out[0] = '\0';
    state_lock();
    if (g_app.selected_guild >= 0 &&
        (size_t)g_app.selected_guild < g_app.guild_count) {
        Guild *g = &g_app.guilds[g_app.selected_guild];
        if (g_app.selected_channel >= 0 &&
            (size_t)g_app.selected_channel < g->channels.count) {
            str_cpy(out, out_sz, g->channels.items[g_app.selected_channel].id);
        }
    }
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
