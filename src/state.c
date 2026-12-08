/*
 * state.c - implementation of the shared application model.
 *
 * Every public function takes the mutex and releases it before returning; no
 * interior pointer ever escapes. See state.h for why that matters.
 */
#include "state.h"
#include "util.h"

#include <stdio.h>

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>

AppState g_app;

static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Bumped by every mutation. The frame loop uses it to tell "nothing changed"
 * from "something did", which is what lets an idle window stop redrawing. */
static unsigned long g_version;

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

static Channel *find_channel_and_guild_locked(const char *channel_id,
                                              Guild **out_guild) {
    if (out_guild) *out_guild = NULL;
    if (!channel_id || !channel_id[0]) return NULL;
    for (size_t i = 0; i < g_app.guild_count; i++) {
        Guild *g = &g_app.guilds[i];
        for (size_t j = 0; j < g->channels.count; j++) {
            if (strcmp(g->channels.items[j].id, channel_id) == 0) {
                if (out_guild) *out_guild = g;
                return &g->channels.items[j];
            }
        }
    }
    return NULL;
}

static Channel *find_channel_locked(const char *channel_id) {
    return find_channel_and_guild_locked(channel_id, NULL);
}

/* The image formats the cache decodes. Discord reports a MIME type on most
 * attachments but leaves it out on old ones, so the filename is the fallback. */
static bool name_has_image_ext(const char *name) {
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return false;
    return !strcasecmp(dot, ".png") || !strcasecmp(dot, ".jpg") ||
           !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".gif");
}

/* ---- relationships ------------------------------------------------------- */

static int find_id(const char ids[][32], int count, const char *id) {
    for (int i = 0; i < count; i++)
        if (strcmp(ids[i], id) == 0) return i;
    return -1;
}

void state_set_relationship(const char *user_id, int type) {
    if (!user_id || !user_id[0]) return;
    state_lock();
    int f = find_id((const char (*)[32])g_app.friends, g_app.friend_count, user_id);
    int b = find_id((const char (*)[32])g_app.blocked, g_app.blocked_count, user_id);
    /* One list at a time: blocking drops the friendship and vice versa. */
    if (type == 1) {
        if (b >= 0) {
            memmove(g_app.blocked[b], g_app.blocked[b + 1],
                    (size_t)(g_app.blocked_count - b - 1) * sizeof g_app.blocked[0]);
            g_app.blocked_count--;
        }
        if (f < 0 && g_app.friend_count < RELATION_MAX) {
            snprintf(g_app.friends[g_app.friend_count], 32, "%s", user_id);
            g_app.friend_count++;
        }
    } else if (type == 2) {
        if (f >= 0) {
            memmove(g_app.friends[f], g_app.friends[f + 1],
                    (size_t)(g_app.friend_count - f - 1) * sizeof g_app.friends[0]);
            g_app.friend_count--;
        }
        if (b < 0 && g_app.blocked_count < RELATION_MAX) {
            snprintf(g_app.blocked[g_app.blocked_count], 32, "%s", user_id);
            g_app.blocked_count++;
        }
    } else {
        /* A pending request or a removal: neither is a friendship any more. */
        if (f >= 0) {
            memmove(g_app.friends[f], g_app.friends[f + 1],
                    (size_t)(g_app.friend_count - f - 1) * sizeof g_app.friends[0]);
            g_app.friend_count--;
        }
    }
    g_version++;
    state_unlock();
}

void state_clear_relationships(void) {
    state_lock();
    g_app.friend_count = 0;
    g_app.blocked_count = 0;
    state_unlock();
}

bool state_is_friend(const char *user_id) {
    if (!user_id || !user_id[0]) return false;
    state_lock();
    bool yes = find_id((const char (*)[32])g_app.friends, g_app.friend_count,
                       user_id) >= 0;
    state_unlock();
    return yes;
}

bool state_is_blocked(const char *user_id) {
    if (!user_id || !user_id[0]) return false;
    state_lock();
    bool yes = find_id((const char (*)[32])g_app.blocked, g_app.blocked_count,
                       user_id) >= 0;
    state_unlock();
    return yes;
}

bool attachment_is_image(const Attachment *a) {
    if (!a) return false;
    if (a->content_type[0]) {
        if (!strncasecmp(a->content_type, "image/", 6)) {
            /* WebP is an image, but stb_image does not decode it; showing a
             * permanently blank box is worse than showing the file chip. */
            if (!strncasecmp(a->content_type, "image/webp", 10))
                return name_has_image_ext(a->filename);
            return true;
        }
        return false;
    }
    return name_has_image_ext(a->filename) || name_has_image_ext(a->url);
}

bool attachment_is_gif(const Attachment *a) {
    if (!a || !attachment_is_image(a)) return false;
    if (a->content_type[0])
        return !strncasecmp(a->content_type, "image/gif", 9);
    return name_has_image_ext(a->filename) &&
           !strcasecmp(strrchr(a->filename, '.'), ".gif");
}

/* Discord message ids are snowflakes: decimal strings that grow with time.
 * Comparing them by length and then lexicographically is the same as comparing
 * them as numbers, without parsing a value that can exceed 64 bits. */
static bool message_id_newer(const char *a, const char *b) {
    if (!a || !a[0]) return false;
    if (!b || !b[0]) return true;
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) return la > lb;
    return strcmp(a, b) > 0;
}

/* Keep the Direct Messages list in Discord's own order: newest activity first.
 * Only the changed channel moves, so equal timestamps (or channels that have
 * never had a message) keep the order Discord sent them in. Selection is by
 * position, so it has to follow the channel it was pointing at. */
static void dm_sort_channel_locked(Guild *g, size_t index) {
    if (!g || !g->is_dm || index >= g->channels.count) return;
    Channel *items = g->channels.items;

    bool selected = g_app.selected_guild >= 0 &&
                    (size_t)g_app.selected_guild < g_app.guild_count &&
                    &g_app.guilds[g_app.selected_guild] == g;
    char selected_id[32] = "";
    if (selected && g_app.selected_channel >= 0 &&
        (size_t)g_app.selected_channel < g->channels.count)
        str_cpy(selected_id, sizeof selected_id,
                items[g_app.selected_channel].id);

    while (index > 0 &&
           message_id_newer(items[index].last_message_id,
                            items[index - 1].last_message_id)) {
        Channel tmp = items[index - 1];
        items[index - 1] = items[index];
        items[index] = tmp;
        index--;
    }
    while (index + 1 < g->channels.count &&
           message_id_newer(items[index + 1].last_message_id,
                            items[index].last_message_id)) {
        Channel tmp = items[index + 1];
        items[index + 1] = items[index];
        items[index] = tmp;
        index++;
    }

    if (selected && selected_id[0]) {
        for (size_t i = 0; i < g->channels.count; i++) {
            if (strcmp(items[i].id, selected_id) == 0) {
                g_app.selected_channel = (int)i;
                break;
            }
        }
    }
}

/* Record activity and, for a DM channel, move it to where it now belongs.
 * Caller holds the lock. */
static void note_last_message_locked(Guild *g, Channel *c, const char *id) {
    if (!c || !id || !id[0]) return;
    if (!message_id_newer(id, c->last_message_id)) return;
    str_cpy(c->last_message_id, sizeof c->last_message_id, id);
    if (g && g->is_dm) {
        size_t index = (size_t)(c - g->channels.items);
        dm_sort_channel_locked(g, index);
    }
    g_version++;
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
    /* "Direct Messages" belongs at the top of the rail, like Discord. */
    Guild *g;
    if (is_dm && g_app.guild_count > 0) {
        memmove(&g_app.guilds[1], &g_app.guilds[0],
                g_app.guild_count * sizeof(Guild));
        if (g_app.selected_guild >= 0) g_app.selected_guild++;
        g = &g_app.guilds[0];
    } else {
        g = &g_app.guilds[g_app.guild_count];
    }
    g_app.guild_count++;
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

/* One place that knows how a message goes into a channel: ignore ids we already
 * hold (history pages and live events overlap), keep the list in time order
 * whatever order the pages arrive in, and grow/trim the array. Caller holds the
 * lock. */
static void message_insert_locked(MessageList *ml, const Message *m) {
    if (m->id[0]) {
        for (size_t i = 0; i < ml->count; i++) {
            if (strcmp(ml->items[i].id, m->id) == 0) return;
        }
    }
    if (ml->count >= ml->cap) {
        size_t ncap = ml->cap ? ml->cap * 2 : 64;
        if (ncap > MAX_MESSAGES) ncap = MAX_MESSAGES;
        Message *nm = realloc(ml->items, ncap * sizeof(Message));
        if (!nm) return;
        ml->items = nm;
        ml->cap = ncap;
    }

    /* Where does it belong? Discord timestamps are ISO-8601 in UTC, so the
     * string comparison is the date comparison. Messages without one are the
     * newest we know of and go at the end. */
    size_t at = ml->count;
    if (m->timestamp[0]) {
        for (size_t i = 0; i < ml->count; i++) {
            if (!ml->items[i].timestamp[0] ||
                strcmp(m->timestamp, ml->items[i].timestamp) < 0) {
                at = i;
                break;
            }
        }
    }

    if (ml->count >= MAX_MESSAGES) {
        /* Full: drop the end that is furthest from what just arrived, so a
         * reader walking backwards keeps their page and a live message keeps
         * the present. */
        if (at == ml->count) {
            memmove(&ml->items[0], &ml->items[1],
                    (MAX_MESSAGES - 1) * sizeof(Message));
            ml->count = MAX_MESSAGES - 1;
            at = ml->count;
        } else {
            ml->count = MAX_MESSAGES - 1;
        }
    }
    if (at < ml->count)
        memmove(&ml->items[at + 1], &ml->items[at],
                (ml->count - at) * sizeof(Message));
    ml->items[at] = *m;
    ml->count++;
}

void state_set_channel_last_message(const char *channel_id, const char *message_id) {
    if (!channel_id || !channel_id[0] || !message_id || !message_id[0]) return;
    state_lock();
    Guild *g = NULL;
    Channel *c = find_channel_and_guild_locked(channel_id, &g);
    if (c) note_last_message_locked(g, c, message_id);
    state_unlock();
}

bool state_add_pending_message(const char *channel_id, const char *text,
                               const char *reply_to_author, char *out_id,
                               size_t out_sz) {
    if (!channel_id || !channel_id[0] || !text || !text[0]) return false;
    state_lock();
    Guild *g = NULL;
    Channel *c = find_channel_and_guild_locked(channel_id, &g);
    if (!c) { state_unlock(); return false; }

    static unsigned long n_pending;
    Message m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "pending-%lu", ++n_pending);
    str_cpy(m.content, sizeof m.content, text);
    str_cpy(m.author_id, sizeof m.author_id, g_app.user_id);
    str_cpy(m.author_name, sizeof m.author_name,
            g_app.user_name[0] ? g_app.user_name : "you");
    m.is_self = true;
    m.pending = true;
    if (reply_to_author && reply_to_author[0]) {
        m.has_reply = true;
        str_cpy(m.reply_author, sizeof m.reply_author, reply_to_author);
    }
    message_insert_locked(&c->messages, &m);
    if (out_id && out_sz) str_cpy(out_id, out_sz, m.id);
    g_app.auto_scroll = true;
    g_version++;
    state_unlock();
    return true;
}

void state_add_message(const char *channel_id, const Message *m) {
    if (!channel_id || !channel_id[0] || !m) return;
    state_lock();
    Guild *g = NULL;
    Channel *c = find_channel_and_guild_locked(channel_id, &g);
    if (!c) { state_unlock(); return; }
    message_insert_locked(&c->messages, m);
    note_last_message_locked(g, c, m->id);
    g_app.auto_scroll = true;
    g_version++;
    state_unlock();
}

void state_add_older_message(const char *channel_id, const Message *m) {
    if (!channel_id || !channel_id[0] || !m) return;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (!c) { state_unlock(); return; }
    message_insert_locked(&c->messages, m);
    /* Deliberately no g_app.auto_scroll: that would yank the view to the
     * bottom of a channel the user is scrolling *up* through. */
    g_version++;
    state_unlock();
}

void state_set_history_end(const char *channel_id, bool end) {
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c && c->history_end != end) {
        c->history_end = end;
        g_version++;
    }
    state_unlock();
}

bool state_history_end(const char *channel_id) {
    if (!channel_id || !channel_id[0]) return true;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    bool end = c ? c->history_end : true;
    state_unlock();
    return end;
}

/* ---- readers ------------------------------------------------------------- */

void state_update_reaction(const char *channel_id, const char *message_id,
                           const char *emoji, const char *emoji_id, int delta,
                           bool me) {
    if (!channel_id || !message_id) return;
    if (!emoji || (!emoji[0] && (!emoji_id || !emoji_id[0]))) return;
    const char *id = emoji_id ? emoji_id : "";
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (!c) { state_unlock(); return; }
    MessageList *ml = &c->messages;
    for (size_t i = 0; i < ml->count; i++) {
        Message *m = &ml->items[i];
        if (strcmp(m->id, message_id) != 0) continue;
        for (int k = 0; k < m->reaction_count; k++) {
            Reaction *r = &m->reactions[k];
            if (strcmp(r->emoji, emoji ? emoji : "") == 0 &&
                strcmp(r->emoji_id, id) == 0) {
                if (me && ((r->pending > 0 && delta > 0) ||
                           (r->pending < 0 && delta < 0))) {
                    /* The click already moved this count; the echo only
                     * confirms it. */
                    r->pending = 0;
                } else {
                    r->count += delta;
                    if (r->count < 0) r->count = 0;
                    if (me) r->me = delta > 0;
                }
                if (r->count == 0) {
                    /* A chip with nobody left on it goes away entirely. */
                    for (int j = k; j + 1 < m->reaction_count; j++)
                        m->reactions[j] = m->reactions[j + 1];
                    m->reaction_count--;
                    memset(&m->reactions[m->reaction_count], 0, sizeof(Reaction));
                }
                g_version++;
                state_unlock();
                return;
            }
        }
        if (delta <= 0 || m->reaction_count >= MAX_REACTIONS) {
            state_unlock();
            return;
        }
        Reaction *r = &m->reactions[m->reaction_count++];
        memset(r, 0, sizeof *r);
        str_cpy(r->emoji, sizeof r->emoji, emoji ? emoji : "");
        str_cpy(r->emoji_id, sizeof r->emoji_id, id);
        r->count = delta;
        r->me = me;
        g_version++;
        state_unlock();
        return;
    }
    state_unlock();
}

/* Our own reaction, applied at click time. `add` is what the user did (their
 * own emoji, or a toggle off), not what the gateway said. */
void state_reaction_mine(const char *channel_id, const char *message_id,
                         const char *emoji, const char *emoji_id, bool add) {
    if (!channel_id || !message_id) return;
    if (!emoji || (!emoji[0] && (!emoji_id || !emoji_id[0]))) return;
    const char *id = emoji_id ? emoji_id : "";
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (!c) { state_unlock(); return; }
    MessageList *ml = &c->messages;
    for (size_t i = 0; i < ml->count; i++) {
        Message *m = &ml->items[i];
        if (strcmp(m->id, message_id) != 0) continue;
        for (int k = 0; k < m->reaction_count; k++) {
            Reaction *r = &m->reactions[k];
            if (strcmp(r->emoji, emoji ? emoji : "") != 0 ||
                strcmp(r->emoji_id, id) != 0) continue;
            if (add) {
                if (!r->me) {
                    r->count++;
                    r->me = true;
                }
                r->pending = 1;
            } else {
                if (r->me) {
                    r->count--;
                    r->me = false;
                }
                r->pending = -1;
                if (r->count <= 0) {
                    for (int j = k; j + 1 < m->reaction_count; j++)
                        m->reactions[j] = m->reactions[j + 1];
                    m->reaction_count--;
                    memset(&m->reactions[m->reaction_count], 0, sizeof(Reaction));
                }
            }
            g_version++;
            state_unlock();
            return;
        }
        if (!add || m->reaction_count >= MAX_REACTIONS) {
            state_unlock();
            return;
        }
        Reaction *r = &m->reactions[m->reaction_count++];
        memset(r, 0, sizeof *r);
        str_cpy(r->emoji, sizeof r->emoji, emoji ? emoji : "");
        str_cpy(r->emoji_id, sizeof r->emoji_id, id);
        r->count = 1;
        r->me = true;
        r->pending = 1;
        g_version++;
        state_unlock();
        return;
    }
    state_unlock();
}

bool state_reaction_info(const char *channel_id, const char *message_id,
                         const char *emoji, const char *emoji_id,
                         int *count, bool *me) {
    if (count) *count = 0;
    if (me) *me = false;
    if (!channel_id || !message_id || !emoji) return false;
    const char *id = emoji_id ? emoji_id : "";
    bool found = false;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c) {
        MessageList *ml = &c->messages;
        for (size_t i = 0; i < ml->count && !found; i++) {
            Message *m = &ml->items[i];
            if (strcmp(m->id, message_id) != 0) continue;
            for (int k = 0; k < m->reaction_count; k++) {
                Reaction *r = &m->reactions[k];
                if (strcmp(r->emoji, emoji) != 0 || strcmp(r->emoji_id, id) != 0)
                    continue;
                if (count) *count = r->count;
                if (me) *me = r->me;
                found = true;
                break;
            }
            break;
        }
    }
    state_unlock();
    return found;
}

/* ---- one message at a time (context menu) ------------------------------- */

/* Everything the message context menu needs in one lock: the text for "Copy",
 * who wrote it, and whether it is ours (only our own messages can be deleted
 * without a moderation permission the client does not track). */
bool state_message_menu_info(const char *channel_id, const char *message_id,
                             char *text, size_t text_sz, char *author,
                             size_t author_sz, bool *is_self) {
    if (text && text_sz) text[0] = '\0';
    if (author && author_sz) author[0] = '\0';
    if (is_self) *is_self = false;
    if (!channel_id || !message_id) return false;
    bool found = false;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c) {
        for (size_t i = 0; i < c->messages.count; i++) {
            Message *m = &c->messages.items[i];
            if (strcmp(m->id, message_id) != 0) continue;
            if (text && text_sz) str_cpy(text, text_sz, m->content);
            if (author && author_sz) str_cpy(author, author_sz, m->author_name);
            if (is_self) *is_self = m->is_self;
            found = true;
            break;
        }
    }
    state_unlock();
    return found;
}

/* Drop a message from the model: Discord confirmed the deletion, or the
 * MESSAGE_DELETE event says someone else's message is gone. */
void state_trim_messages(const char *channel_id, size_t keep) {
    if (!channel_id || !channel_id[0] || keep == 0) return;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c && c->messages.count > keep) {
        size_t drop = c->messages.count - keep;
        memmove(&c->messages.items[0], &c->messages.items[drop],
                (c->messages.count - drop) * sizeof(Message));
        c->messages.count -= drop;
        g_version++;
    }
    state_unlock();
}

/* Drop the oldest `drop` messages of a channel and shrink the array when the
 * capacity it is holding is far past what it now needs. Caller holds the lock. */
static void trim_channel_locked(Channel *c, size_t keep) {
    if (!c || c->messages.count <= keep) return;
    size_t drop = c->messages.count - keep;
    MessageList *ml = &c->messages;
    memmove(&ml->items[0], &ml->items[drop], (ml->count - drop) * sizeof(Message));
    ml->count -= drop;

    /* Give the freed room back: a channel that held 400 rows and now holds 60
     * should not keep a 512-row array for the rest of the session. */
    size_t want = 64;
    while (want < ml->count) want *= 2;
    if (ml->cap > want * 2) {
        Message *nm = realloc(ml->items, want * sizeof(Message));
        if (nm) {
            ml->items = nm;
            ml->cap = want;
        }
    }
    g_version++;
}

static size_t total_messages_locked(void) {
    size_t total = 0;
    for (size_t gi = 0; gi < g_app.guild_count; gi++) {
        Guild *g = &g_app.guilds[gi];
        for (size_t ci = 0; ci < g->channels.count; ci++)
            total += g->channels.items[ci].messages.count;
    }
    return total;
}

void state_trim_other_channels(const char *keep_channel, size_t keep) {
    if (keep == 0) keep = 60;
    state_lock();
    for (size_t gi = 0; gi < g_app.guild_count; gi++) {
        Guild *g = &g_app.guilds[gi];
        for (size_t ci = 0; ci < g->channels.count; ci++) {
            Channel *c = &g->channels.items[ci];
            if (keep_channel && keep_channel[0] &&
                strcmp(c->id, keep_channel) == 0)
                continue;
            trim_channel_locked(c, keep);
        }
    }
    state_unlock();
}

size_t state_trim_total_messages(size_t budget) {
    size_t dropped = 0;
    state_lock();
    size_t total = total_messages_locked();
    if (total > budget) {
        char sel[32] = "";
        Channel *cur = selected_channel_locked();
        if (cur) str_cpy(sel, sizeof sel, cur->id);
        /* Round after round: each one halves the widest channel that is not
         * the one being read, so a hundred quiet channels lose their history
         * before the open one loses a line. */
        while (total > budget) {
            Channel *widest = NULL;
            for (size_t gi = 0; gi < g_app.guild_count; gi++) {
                Guild *g = &g_app.guilds[gi];
                for (size_t ci = 0; ci < g->channels.count; ci++) {
                    Channel *c = &g->channels.items[ci];
                    if (sel[0] && strcmp(c->id, sel) == 0) continue;
                    if (c->messages.count < 2) continue;
                    if (!widest || c->messages.count > widest->messages.count)
                        widest = c;
                }
            }
            if (!widest) break;
            size_t keep = widest->messages.count / 2;
            size_t before = widest->messages.count;
            trim_channel_locked(widest, keep);
            dropped += before - widest->messages.count;
            total = total_messages_locked();
        }
    }
    state_unlock();
    return dropped;
}

size_t state_total_message_count(void) {
    state_lock();
    size_t n = total_messages_locked();
    state_unlock();
    return n;
}

void state_remove_message(const char *channel_id, const char *message_id) {
    if (!channel_id || !message_id || !message_id[0]) return;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c) {
        MessageList *ml = &c->messages;
        for (size_t i = 0; i < ml->count; i++) {
            if (strcmp(ml->items[i].id, message_id) != 0) continue;
            memmove(&ml->items[i], &ml->items[i + 1],
                    (ml->count - i - 1) * sizeof(Message));
            ml->count--;
            g_version++;
            break;
        }
    }
    state_unlock();
}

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

/* ---- guild emoji --------------------------------------------------------
 * Kept apart from the guild struct on purpose: the list is only ever needed
 * for the guild that is open, it is replaced wholesale when the API answers,
 * and nothing else in the model has to know it exists. */
static struct {
    char guild_id[32];
    GuildEmoji items[GUILD_EMOJI_MAX];
    int count;
} g_guild_emoji;

void state_set_guild_emojis(const char *guild_id, const GuildEmoji *list, int n) {
    state_lock();
    str_cpy(g_guild_emoji.guild_id, sizeof g_guild_emoji.guild_id,
            guild_id ? guild_id : "");
    if (n < 0) n = 0;
    if (n > GUILD_EMOJI_MAX) n = GUILD_EMOJI_MAX;
    g_guild_emoji.count = n;
    for (int i = 0; i < n; i++) g_guild_emoji.items[i] = list[i];
    g_version++;
    state_unlock();
}

int state_guild_emoji_count(void) {
    state_lock();
    int n = g_guild_emoji.count;
    state_unlock();
    return n;
}

const GuildEmoji *state_guild_emoji(int index) {
    static GuildEmoji copy;
    if (index < 0) return NULL;
    state_lock();
    if (index >= g_guild_emoji.count) {
        state_unlock();
        return NULL;
    }
    copy = g_guild_emoji.items[index];
    state_unlock();
    return &copy;
}

unsigned long state_version(void) {
    state_lock();
    unsigned long v = g_version;
    state_unlock();
    return v;
}

size_t state_guild_count(void) {
    state_lock();
    size_t n = g_app.guild_count;
    state_unlock();
    return n;
}

bool state_oldest_message_id(const char *channel_id, char *out, size_t out_sz) {
    if (out && out_sz) out[0] = '\0';
    if (!channel_id || !channel_id[0] || !out || out_sz == 0) return false;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    bool ok = c && c->messages.count > 0 && c->messages.items[0].id[0];
    if (ok) str_cpy(out, out_sz, c->messages.items[0].id);
    state_unlock();
    return ok;
}

bool state_selected_oldest_message_id(char *out, size_t out_sz) {
    char cid[32];
    state_selected_channel_id(cid, sizeof cid);
    return state_oldest_message_id(cid, out, out_sz);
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

void state_set_guild_icon(const char *guild_id, const char *icon) {
    if (!guild_id || !guild_id[0]) return;
    state_lock();
    Guild *g = find_guild_locked(guild_id);
    if (g) str_cpy(g->icon, sizeof g->icon, icon ? icon : "");
    state_unlock();
}

void state_selected_guild_id(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    state_lock();
    Guild *g = selected_guild_locked();
    if (g) str_cpy(out, out_sz, g->id);
    state_unlock();
}

void state_selected_guild_name(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    state_lock();
    Guild *g = selected_guild_locked();
    if (g) str_cpy(out, out_sz, g->name);
    state_unlock();
}

int state_selected_channel_type(void) {
    state_lock();
    Channel *c = selected_channel_locked();
    int type = c ? c->type : -1;
    state_unlock();
    return type;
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

void state_set_channel_username(const char *channel_id, const char *username) {
    if (!channel_id || !channel_id[0] || !username) return;
    state_lock();
    Channel *c = find_channel_locked(channel_id);
    if (c && strcmp(c->username, username) != 0) {
        str_cpy(c->username, sizeof c->username, username);
        g_version++;
    }
    state_unlock();
}

void state_selected_channel_username(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    state_lock();
    Channel *c = selected_channel_locked();
    if (c) str_cpy(out, out_sz, c->username);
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
        g_version++;
    }
    state_unlock();
}

void state_select_channel(int index) {
    state_lock();
    Guild *g = selected_guild_locked();
    if (g && index >= 0 && (size_t)index < g->channels.count) {
        g_app.selected_channel = index;
        g_app.auto_scroll = true;
        g_version++;
    }
    state_unlock();
}

bool state_select_server(int index) {
    bool picked = false;
    state_lock();
    if (index >= 0) {
        /* The guild at `index`, unless that is the DM list (or past the end):
         * then the next server, wrapping to the first one. A restored cache can
         * put the DMs at index 0, and landing on an empty direct message is
         * never what "open server 0" means. */
        for (int pass = 0; pass < 2 && !picked; pass++) {
            for (size_t i = pass == 0 ? (size_t)index : 0; i < g_app.guild_count; i++) {
                if (g_app.guilds[i].is_dm) continue;
                if (pass == 0 && i >= (size_t)g_app.guild_count) break;
                g_app.selected_guild = (int)i;
                g_app.selected_channel = 0;
                g_app.auto_scroll = true;
                g_version++;
                picked = true;
                break;
            }
        }
    }
    state_unlock();
    return picked;
}

bool state_select_dm(void) {
    state_lock();
    for (size_t i = 0; i < g_app.guild_count; i++) {
        if (!g_app.guilds[i].is_dm) continue;
        if (g_app.guilds[i].channels.count == 0) continue;
        g_app.selected_guild = (int)i;
        g_app.selected_channel = 0;
        g_app.auto_scroll = true;
        g_version++;
        state_unlock();
        return true;
    }
    state_unlock();
    return false;
}

static char g_failed_send[CONTENT_MAX];
static bool g_failed_send_set;

void state_note_failed_send(const char *text) {
    state_lock();
    str_cpy(g_failed_send, sizeof g_failed_send, text ? text : "");
    g_failed_send_set = g_failed_send[0] != '\0';
    state_unlock();
}

bool state_take_failed_send(char *out, size_t out_sz) {
    state_lock();
    bool had = g_failed_send_set;
    if (had) str_cpy(out, out_sz, g_failed_send);
    else if (out_sz) out[0] = '\0';
    g_failed_send_set = false;
    state_unlock();
    return had;
}

bool state_selected_is_dm(void) {
    state_lock();
    Guild *g = selected_guild_locked();
    bool dm = g && g->is_dm;
    state_unlock();
    return dm;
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
    g_app.friend_count = 0;
    g_app.blocked_count = 0;
    state_unlock();
}

/* ---- self test ---------------------------------------------------------- */

typedef struct OrderBuf {
    char text[256];
} OrderBuf;

static void collect_channel_name(const Channel *c, size_t index, void *ud) {
    (void)index;
    OrderBuf *b = (OrderBuf *)ud;
    size_t used = strlen(b->text);
    snprintf(b->text + used, sizeof b->text - used, "%s%s",
             used ? "," : "", c->name);
}

static bool order_is(const char *want) {
    OrderBuf b;
    memset(&b, 0, sizeof b);
    state_for_each_channel(collect_channel_name, &b);
    if (strcmp(b.text, want) != 0) {
        fprintf(stderr, "state: DM order '%s', wanted '%s'\n", b.text, want);
        return false;
    }
    return true;
}

bool state_selftest(void) {
    state_clear();
    bool ok = true;

    state_add_guild("__dm__", "Direct Messages", true);
    state_add_channel("__dm__", "s1", "alpha", 1, "");
    state_set_channel_last_message("s1", "100");
    state_add_channel("__dm__", "s2", "beta", 1, "");
    state_set_channel_last_message("s2", "300");
    state_add_channel("__dm__", "s3", "gamma", 1, "");
    state_set_channel_last_message("s3", "200");
    state_add_channel("__dm__", "s4", "delta", 1, "");

    state_select_guild(0);
    ok = order_is("beta,gamma,alpha,delta") && ok;

    /* A live message moves its channel to the top and the selection follows. */
    state_select_channel(2); /* alpha */
    Message m;
    memset(&m, 0, sizeof m);
    str_cpy(m.id, sizeof m.id, "400");
    str_cpy(m.author_name, sizeof m.author_name, "ada");
    str_cpy(m.content, sizeof m.content, "hello");
    state_add_message("s1", &m);
    ok = order_is("alpha,beta,gamma,delta") && ok;
    if (state_selected_channel() != 0) {
        fprintf(stderr, "state: selection moved to %d, wanted 0\n",
                state_selected_channel());
        ok = false;
    }

    /* A history page is older: it must not drag the channel back down. */
    memset(&m, 0, sizeof m);
    str_cpy(m.id, sizeof m.id, "350");
    str_cpy(m.author_name, sizeof m.author_name, "ada");
    str_cpy(m.content, sizeof m.content, "an older message");
    state_add_message("s1", &m);
    ok = order_is("alpha,beta,gamma,delta") && ok;

    state_clear();
    if (ok) printf("state self-test: ok (DM order by last message)\n");
    return ok;
}

/* ---- demo data ----------------------------------------------------------
 * CLAYCORD_DEMO=1 fills the model with a couple of guilds, channels and
 * messages so the main screen can be checked (and screenshotted) without a
 * Discord account, a token or a network connection. Development aid only. */
void state_seed_demo(void) {
    state_add_guild("dm", "Direct Messages", true);
    state_add_channel("dm", "dm1", "Sarah", 1, "");
    state_set_channel_username("dm1", "sarah");

    state_add_guild("g1", "Claycord Lounge", false);
    state_add_channel("g1", "c1", "general", 0, "Everything and anything");
    state_add_channel("g1", "c2", "rendering", 0, "Pixels, fonts, software rasterisers");
    state_add_channel("g1", "c3", "off-topic", 0, "");

    state_add_guild("g2", "C Programming", false);
    state_add_channel("g2", "c4", "c11", 0, "ISO/IEC 9899:2011");

    const struct { const char *chan, *author, *text; } demo[] = {
        { "c1", "ada", "Morning! Did anyone else try the new build? \xF0\x9F\x8E\x89" },
        { "c1", "linus", "Yes - the frame goes to the GPU as one texture now, so "
                         "the window no longer converts a million pixels per frame. "
                         "Clay still lays out and our rasteriser still draws, which "
                         "is what keeps the screenshots honest. \xF0\x9F\x91\x8D" },
        { "c1", "ada", "Nice. Scrolling feels smoother too. \xE2\x9C\xA8" },
        { "c1", "grace", "The login screen now says why a token was rejected "
                         "instead of calling every failure an invalid token." },
        /* Arabic, with a Latin word and a number in the middle: the demo needs
         * a line where the two directions meet, because that is exactly what
         * the bidi pass and the shaping pass have to get right together. */
        { "c1", "amal", "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7\xD8\x9F "
                         "\xD8\x9B\xD9\x85 \xD8\xA3\xD8\xAE\xD8\xA8\xD8\xB1\xD8\xAA "
                         "Claycord 0.2 \xD9\x88\xD9\x87\xD9\x88 "
                         "\xD9\x8A\xD8\xB9\xD9\x85\xD9\x84 "
                         "\xD8\xA8\xD8\xAF\xD9\x88\xD9\x86 "
                         "\xD8\xA7\xD9\x84\xD8\xB4\xD8\xA8\xD9\x83\xD8\xA9." },
        /* Markdown: every inline style, a quote and a list in one message. */
        { "c1", "linus", "**Markdown** now carries *italics*, __underlines__, "
                         "`inline code`, ~~strikethrough~~, ||spoilers|| and "
                         "[masked links](https://example.com).\n"
                         "> quoted text keeps its own bar\n"
                         "- wrapped bullets\n"
                         "- without the dash" },
        /* Emoji-only messages, which the transcript draws as pictures rather
         * than as text: three big ones, and a row of many small ones. */
        { "c1", "ada", "\xF0\x9F\x8E\x89\xF0\x9F\x91\x8D\xF0\x9F\x94\xA5" },
        { "c1", "grace", "\xE2\x9C\xA8\xF0\x9F\x98\x80\xF0\x9F\x98\x82"
                         "\xF0\x9F\xA4\xA3\xF0\x9F\x98\x8D\xF0\x9F\x98\x8E"
                         "\xF0\x9F\xA4\x94\xF0\x9F\x91\x8F\xF0\x9F\x99\x8F"
                         "\xF0\x9F\x92\xAA\xF0\x9F\x91\x80" },
    };

    for (size_t i = 0; i < sizeof demo / sizeof demo[0]; i++) {
        Message m;
        memset(&m, 0, sizeof m);
        snprintf(m.id, sizeof m.id, "m%zu", i + 1);
        str_cpy(m.author_id, sizeof m.author_id, demo[i].author);
        str_cpy(m.author_name, sizeof m.author_name, demo[i].author);
        /* The demo names are handles; give them a display name too, so the
         * names preference has something to switch between. */
        snprintf(m.author_name, sizeof m.author_name, "%c%s",
                 demo[i].author[0] >= 'a' && demo[i].author[0] <= 'z'
                     ? demo[i].author[0] - 'a' + 'A'
                     : demo[i].author[0],
                 demo[i].author + 1);
        str_cpy(m.author_username, sizeof m.author_username, demo[i].author);
        snprintf(m.timestamp, sizeof m.timestamp, "2026-12-07T09:%02zu:00.000000+00:00", 12 + i);
        str_cpy(m.content, sizeof m.content, demo[i].text);
        m.is_self = (i == 2);
        state_add_message(demo[i].chan, &m);
    }

    /* A burst: two lines from one person inside the same minute. The transcript
     * groups them into one block (one avatar, one name), and the demo needs a
     * case of that so the screenshots show it. */
    {
        const char *lines[] = {
            "Also: the transcript now groups what one person says in a minute,",
            "so a burst of short lines reads as one thought instead of six rows "
            "each repeating the same avatar.",
        };
        for (int i = 0; i < 2; i++) {
            Message g;
            memset(&g, 0, sizeof g);
            snprintf(g.id, sizeof g.id, "m-group-%d", i + 1);
            str_cpy(g.author_id, sizeof g.author_id, "ada");
            str_cpy(g.author_name, sizeof g.author_name, "Ada");
            str_cpy(g.author_username, sizeof g.author_username, "ada");
            str_cpy(g.timestamp, sizeof g.timestamp,
                    "2026-12-07T09:21:05.000000+00:00");
            str_cpy(g.content, sizeof g.content, lines[i]);
            state_add_message("c1", &g);
        }
    }

    /* A reply and a couple of reactions, so the demo shows what a real channel
     * looks like instead of only plain text rows. */
    {
        Message r;
        memset(&r, 0, sizeof r);
        snprintf(r.id, sizeof r.id, "m%zu", sizeof demo / sizeof demo[0] + 1);
        str_cpy(r.author_id, sizeof r.author_id, "grace");
        str_cpy(r.author_name, sizeof r.author_name, "grace");
        snprintf(r.timestamp, sizeof r.timestamp, "2026-12-07T09:30:00.000000+00:00");
        str_cpy(r.content, sizeof r.content,
                "Seconded. The channel list stopped jumping as well.");
        r.has_reply = true;
        str_cpy(r.reply_author, sizeof r.reply_author, "ada");
        str_cpy(r.reply_content, sizeof r.reply_content,
                "Nice. Scrolling feels smoother too.");
        r.reactions[0].count = 3;
        str_cpy(r.reactions[0].emoji, sizeof r.reactions[0].emoji, "\xF0\x9F\x91\x8D");
        r.reactions[1].count = 1;
        r.reactions[1].me = true;
        str_cpy(r.reactions[1].emoji, sizeof r.reactions[1].emoji, "\xE2\x9C\xA8");
        r.reaction_count = 2;
        state_add_message("c1", &r);
    }

    /* An embed card, the shape a link preview or a bot takes. */
    {
        Message e;
        memset(&e, 0, sizeof e);
        snprintf(e.id, sizeof e.id, "m%zu", sizeof demo / sizeof demo[0] + 2);
        str_cpy(e.author_id, sizeof e.author_id, "release bot");
        str_cpy(e.author_name, sizeof e.author_name, "release bot");
        snprintf(e.timestamp, sizeof e.timestamp, "2026-12-07T09:31:00.000000+00:00");
        e.bot = true;
        Embed *em = &e.embeds[0];
        str_cpy(em->author, sizeof em->author, "Claycord releases");
        str_cpy(em->title, sizeof em->title, "Claycord 0.2 is out");
        str_cpy(em->description, sizeof em->description,
                "Pictures, GIFs, **Markdown** and embeds now render in the "
                "message list.");
        str_cpy(em->footer, sizeof em->footer, "Downloaded 128 times");
        em->color = 0x5865F2;
        e.embed_count = 1;
        state_add_message("c1", &e);
    }

    state_select_guild(1);
    state_select_channel(0);
    state_request_auto_scroll();
}
