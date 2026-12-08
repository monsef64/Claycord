/*
 * discord.c - authentication, REST helpers and the Discord gateway lifecycle.
 *
 * Responsibilities:
 *   - Token / email+password / 2FA login (turn credentials into a token).
 *   - Fetching the gateway URL, the current user, channel history and sending.
 *   - Running the gateway WebSocket: HELLO -> IDENTIFY/RESUME -> heartbeat ->
 *     DISPATCH events into the shared AppState (under its mutex).
 *
 * All REST + socket I/O happens on a single background thread; the UI thread
 * only reads g_app and pushes work through discord_fetch_messages()/send().
 */
#include "cache.h"
#include "discord.h"
#include "http.h"
#include "websocket.h"
#include "json.h"
#include "state.h"
#include "emoji.h"
#include "util.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/time.h>
#include <cJSON.h>

static void add_channels_from_array(const char *guild_id, cJSON *channels);

/* ---- static state -------------------------------------------------------- */
static bool        g_running = false;
static bool        g_stop    = false;

static char g_fingerprint[160];
static char g_auth_hdr[384];
static char g_super_hdr[1024];
static char g_fp_hdr[256];
static bool g_super_init = false;

/* Outgoing command queue (UI -> net thread). */
#define QMAX 64
typedef struct {
    int type;
    char channel_id[32];
    char content[CONTENT_MAX];
    char reply_to[32];   /* message id being answered, empty when not a reply */
    char before[32];     /* history cursor: fetch the page older than this id */
    int attach_count;
    char attach[4][512]; /* file paths to upload with this message */
    char pending_id[32]; /* the optimistic row this send put in the model */
} NetCmd;
static NetCmd        g_queue[QMAX];
static int           g_q_head = 0, g_q_tail = 0;
static pthread_mutex_t g_q_mutex = PTHREAD_MUTEX_INITIALIZER;

/* History page size: the limit Discord's REST endpoint takes, and the number
 * that tells us whether there is more to fetch (a short page is the start). */
#define HISTORY_PAGE 50

#define NETCMD_FETCH 1
#define NETCMD_SEND  2
#define NETCMD_CHANNELS 3
#define NETCMD_DELETE 4   /* channel_id + reply_to = the message */
#define NETCMD_REACT  5   /* channel_id + reply_to = message, content = emoji */
#define NETCMD_BLOCK  6   /* content = user id */
#define NETCMD_FRIEND 7   /* content = user id */
#define NETCMD_EMOJIS 8   /* channel_id = guild id: fill the picker's custom list */
#define NETCMD_UNREACT 9  /* channel_id + reply_to = message, content = emoji */

static const char *SUPER_PROPERTIES =
    "{\"os\":\"Linux\",\"browser\":\"Chrome\",\"device\":\"\",\"system_locale\":"
    "\"en-US\",\"browser_user_agent\":\"Mozilla/5.0 (X11; Linux x86_64) "
    "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36\","
    "\"browser_version\":\"120.0.0.0\",\"os_version\":\"6.1\","
    "\"release_channel\":\"stable\",\"client_build_number\":287439,"
    "\"client_event_source\":null}";

/* ---- small helpers ------------------------------------------------------- */
static long long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void init_super(void) {
    if (g_super_init) return;
    g_super_init = true;
    int off = snprintf(g_super_hdr, sizeof g_super_hdr, "X-Super-Properties: ");
    base64_encode((const unsigned char *)SUPER_PROPERTIES,
                  strlen(SUPER_PROPERTIES), g_super_hdr + off);
}

/* Discord tokens are copied by hand, so they arrive with all sorts of baggage:
 * trailing newlines, surrounding quotes, a "Bearer "/"Bot " prefix, or a stray
 * space from a wrapped terminal. Every one of those makes the Authorization
 * header invalid and Discord answers 401 - which looks exactly like a bad
 * token. Strip them before the token is used. */
static void normalize_token(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!in) return;

    const char *p = in;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '"' || *p == '\'') {
        char quote = *p++;
        size_t n = 0;
        while (p[n] && p[n] != quote && n + 1 < out_sz) { out[n] = p[n]; n++; }
        out[n] = '\0';
    } else {
        size_t n = 0;
        while (p[n] && n + 1 < out_sz) { out[n] = p[n]; n++; }
        out[n] = '\0';
    }

    /* Drop a trailing CR/LF/spaces. */
    size_t len = strlen(out);
    while (len > 0) {
        char c = out[len - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') out[--len] = '\0';
        else break;
    }

    /* Drop an "Authorization:"/"Bearer "/"Bot "/"token " prefix. */
    for (;;) {
        if (strncasecmp(out, "authorization:", 14) == 0) {
            memmove(out, out + 14, strlen(out + 14) + 1);
        } else if (strncasecmp(out, "bearer ", 7) == 0) {
            memmove(out, out + 7, strlen(out + 7) + 1);
        } else if (strncasecmp(out, "bot ", 4) == 0) {
            memmove(out, out + 4, strlen(out + 4) + 1);
        } else if (strncasecmp(out, "token ", 6) == 0) {
            memmove(out, out + 6, strlen(out + 6) + 1);
        } else {
            break;
        }
        while (*out == ' ' || *out == '\t') memmove(out, out + 1, strlen(out + 1) + 1);
    }
}

static void set_auth(const char *token) {
    char clean[TOKEN_MAX];
    normalize_token(token, clean, sizeof clean);
    str_cpy(g_app.token, sizeof g_app.token, clean);
    snprintf(g_auth_hdr, sizeof g_auth_hdr, "Authorization: %s", clean);

    /* Stderr breadcrumbs: the token itself is never printed, only its shape. */
    size_t raw_len = token ? strlen(token) : 0;
    size_t len = strlen(clean);
    if (len != raw_len)
        fprintf(stderr, "claycord: token normalised before use (%zu -> %zu chars)\n",
                raw_len, len);
    else
        fprintf(stderr, "claycord: using token of %zu chars\n", len);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)clean[i];
        if (c == ' ' || c == '\t' || c < 33 || c > 126) {
            fprintf(stderr, "claycord: warning - token contains a %s at offset %zu\n",
                    c == ' ' ? "space" : (c == '\t' ? "tab" : "non-ASCII byte"), i);
            break;
        }
    }
}

static int build_headers(char **hdrs, int max, bool with_auth) {
    int n = 0;
    if (with_auth && n < max) hdrs[n++] = g_auth_hdr;
    if (n < max) hdrs[n++] = g_super_hdr;
    if (g_fingerprint[0] && n < max) hdrs[n++] = g_fp_hdr;
    return n;
}

/* Like rest_get_json(), but keeps the HTTP status and a short excerpt of the
 * response body so callers can tell "bad token" from "no network", "rate
 * limited" or "Cloudflare said no". */
static bool rest_get_json_code(const char *url, cJSON **out, long *code,
                               char *note, size_t note_sz) {
    if (out) *out = NULL;
    if (code) *code = -1;
    if (note && note_sz) note[0] = '\0';

    char *hdrs[8];
    int n = build_headers(hdrs, 8, true);
    HttpResponse r;
    if (!http_request("GET", url, NULL, (const char **)hdrs, n, &r)) {
        if (note && note_sz) str_cpy(note, note_sz, "no HTTP response (network/TLS failure)");
        return false;
    }

    bool ok = false;
    if (code) *code = r.code;
    if (r.body) {
        cJSON *parsed = cJSON_Parse(r.body);
        if (parsed) { if (out) *out = parsed; ok = true; }
    }
    if (note && note_sz) {
        if (r.body && r.body[0]) {
            /* Discord answers {"message": "...", "code": 0} */
            cJSON *j = cJSON_Parse(r.body);
            const char *msg = j ? j_get_str(j, "message") : NULL;
            if (msg) str_cpy(note, note_sz, msg);
            else snprintf(note, note_sz, "%.200s", r.body);
            if (j) cJSON_Delete(j);
        } else {
            str_cpy(note, note_sz, "empty response body");
        }
    }
    http_response_free(&r);
    return ok;
}

static bool rest_get_json(const char *url, cJSON **out) {
    return rest_get_json_code(url, out, NULL, NULL, 0);
}

/* Percent-encode a UTF-8 string for a URL path segment. A reaction emoji is
 * non-ASCII (👍) or a custom name:id pair, and putting either into the path
 * unescaped makes Discord answer 400. */
static void url_escape(const char *in, char *out, size_t cap) {
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        unsigned char ch = *p;
        bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                     ch == '.' || ch == '~';
        if (plain) {
            out[o++] = (char)ch;
        } else {
            out[o++] = '%';
            out[o++] = hex[ch >> 4];
            out[o++] = hex[ch & 15];
        }
    }
    out[o] = '\0';
}

/* One request whose answer only matters as worked/failed. Discord answers 204
 * with no body to most of these; a refusal carries {"message": "..."}, which is
 * put into the same error line the send path uses so the reason is on screen
 * instead of only in the log. */
static bool rest_send(const char *method, const char *url, const char *json,
                      const char *what) {
    char *hdrs[8];
    int n = build_headers(hdrs, 8, true);
    if (json && n < 8) hdrs[n++] = "Content-Type: application/json";
    HttpResponse r;
    if (!http_request(method, url, json, (const char **)hdrs, n, &r)) {
        snprintf(g_app.error, sizeof g_app.error, "%s: no response from Discord", what);
        fprintf(stderr, "claycord: %s %s -> no response\n", method, url);
        return false;
    }
    long code = r.code;
    bool ok = r.ok && code >= 200 && code < 300;
    char why[192] = "";
    if (!ok && r.body && r.body[0]) {
        cJSON *j = cJSON_Parse(r.body);
        const char *m = j ? j_get_str(j, "message") : NULL;
        if (m) str_cpy(why, sizeof why, m);
        if (j) cJSON_Delete(j);
    }
    http_response_free(&r);
    if (!ok) {
        snprintf(g_app.error, sizeof g_app.error, "%s%s%s (HTTP %ld)", what,
                 why[0] ? ": " : "", why[0] ? why : "rejected", code);
        fprintf(stderr, "claycord: %s %s -> HTTP %ld %s\n", method, url, code, why);
        return false;
    }
    g_app.error[0] = '\0';
    return true;
}

static void delete_message(const char *channel_id, const char *message_id) {
    char url[512];
    snprintf(url, sizeof url, "%s/channels/%s/messages/%s", DISCORD_API_BASE,
             channel_id, message_id);
    if (rest_send("DELETE", url, NULL, "Delete failed")) {
        /* Take it off screen at once; MESSAGE_DELETE will confirm it. */
        state_remove_message(channel_id, message_id);
        fprintf(stderr, "claycord: deleted message %s in %s\n", message_id, channel_id);
    }
}

static void add_reaction(const char *channel_id, const char *message_id,
                         const char *emoji) {
    char enc[256], url[1024];
    url_escape(emoji, enc, sizeof enc);
    snprintf(url, sizeof url, "%s/channels/%s/messages/%s/reactions/%s/@me",
             DISCORD_API_BASE, channel_id, message_id, enc);
    /* The model is moved at click time (state_reaction_mine); the gateway's
     * MESSAGE_REACTION_ADD confirms it and does not count it twice. */
    if (rest_send("PUT", url, NULL, "Reaction not added"))
        fprintf(stderr, "claycord: reacted with %s\n", emoji);
}

/* DELETE .../reactions/<emoji>/@me: the same chip, pressed again. */
static void remove_reaction(const char *channel_id, const char *message_id,
                            const char *emoji) {
    char enc[256], url[1024];
    url_escape(emoji, enc, sizeof enc);
    snprintf(url, sizeof url, "%s/channels/%s/messages/%s/reactions/%s/@me",
             DISCORD_API_BASE, channel_id, message_id, enc);
    if (rest_send("DELETE", url, NULL, "Reaction not removed"))
        fprintf(stderr, "claycord: removed reaction %s\n", emoji);
}

static void block_user(const char *user_id) {
    char url[512];
    snprintf(url, sizeof url, "%s/users/@me/relationships/%.64s",
             DISCORD_API_BASE, user_id);
    /* Type 2 is "blocked"; it also removes any existing friend relationship,
     * which is what blocking means on Discord. */
    if (rest_send("PUT", url, "{\"type\":2}", "Block failed")) {
        fprintf(stderr, "claycord: blocked %s\n", user_id);
        /* Blocking drops the friendship, so the card must stop offering
         * "Send Friend Request" straight away rather than after a restart. */
        state_set_relationship(user_id, 2);
    }
}

static void friend_request(const char *user_id) {
    /* Discord wants the username (and discriminator when it is not "0"), not
     * the id, so the user is looked up first - which the profile card needs
     * anyway. */
    char url[512];
    snprintf(url, sizeof url, "%s/users/%.64s", DISCORD_API_BASE, user_id);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j) || !j) {
        if (j) cJSON_Delete(j);
        str_cpy(g_app.error, sizeof g_app.error,
                "Friend request failed: could not look the user up");
        return;
    }
    const char *uname = j_get_str(j, "username");
    const char *disc = j_get_str(j, "discriminator");
    cJSON *body = cJSON_CreateObject();
    if (body && uname && uname[0]) {
        cJSON_AddStringToObject(body, "username", uname);
        if (disc && disc[0] && strcmp(disc, "0") != 0)
            cJSON_AddStringToObject(body, "discriminator", disc);
        char *text = cJSON_PrintUnformatted(body);
        char rel[512];
        snprintf(rel, sizeof rel, "%s/users/@me/relationships", DISCORD_API_BASE);
        if (text && rest_send("POST", rel, text, "Friend request failed"))
            fprintf(stderr, "claycord: friend request sent to %s\n", uname);
        free(text);
    } else {
        str_cpy(g_app.error, sizeof g_app.error,
                "Friend request failed: that account has no username");
    }
    if (body) cJSON_Delete(body);
    cJSON_Delete(j);
}

/* ---- REST endpoints ------------------------------------------------------ */
static bool fetch_fingerprint(void) {
    char url[512];
    snprintf(url, sizeof url, "%s/experiments", DISCORD_API_BASE);
    char *hdrs[4];
    int n = 0;
    hdrs[n++] = g_super_hdr;
    HttpResponse r;
    if (!http_request("GET", url, NULL, (const char **)hdrs, n, &r)) return false;
    if (r.body) {
        cJSON *j = cJSON_Parse(r.body);
        if (j) {
            j_copy_str(j, "fingerprint", g_fingerprint, sizeof g_fingerprint);
            int off = snprintf(g_fp_hdr, sizeof g_fp_hdr, "X-Fingerprint: ");
            str_cpy(g_fp_hdr + off, sizeof g_fp_hdr - (size_t)off, g_fingerprint);
            cJSON_Delete(j);
        }
    }
    http_response_free(&r);
    return g_fingerprint[0] != '\0';
}

static bool get_gateway_url(char *out, size_t out_sz) {
    char url[512];
    snprintf(url, sizeof url, "%s/gateway", DISCORD_API_BASE);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j)) return false;
    const char *u = j_get_str_path(j, "url", NULL);
    if (!u) { cJSON_Delete(j); return false; }
    /* Discord answers "wss://gateway.discord.gg" with no path at all. The
     * query has to be attached to a path ("/?v=10&encoding=json"), otherwise
     * it becomes part of the hostname and DNS fails. */
    if (strchr(u, '?')) {
        snprintf(out, out_sz, "%s&v=10&encoding=json", u);
    } else {
        size_t n = strlen(u);
        bool has_path = false;
        const char *scheme = strstr(u, "://");
        if (scheme && strchr(scheme + 3, '/')) has_path = true;
        if (has_path || (n && u[n - 1] == '/'))
            snprintf(out, out_sz, "%s?v=10&encoding=json", u);
        else
            snprintf(out, out_sz, "%s/?v=10&encoding=json", u);
    }
    cJSON_Delete(j);
    return true;
}

/* Turn an HTTP status into something a user can act on. Before this, every
 * failure - DNS, TLS, 429, 403 - was reported as "Invalid token". */
static void auth_error_message(long code, const char *note) {
    switch (code) {
        case 200:
            str_cpy(g_app.error, sizeof g_app.error,
                    "Discord sent a response Claycord cannot parse: see the terminal");
            break;
        case 401:
            str_cpy(g_app.error, sizeof g_app.error,
                    "Discord rejected the token: invalid or expired (HTTP 401)");
            break;
        case 403:
            str_cpy(g_app.error, sizeof g_app.error,
                    "Discord refused the request (HTTP 403): see the terminal");
            break;
        case 429:
            str_cpy(g_app.error, sizeof g_app.error,
                    "Rate limited by Discord (HTTP 429): retry in a minute");
            break;
        case -1:
            str_cpy(g_app.error, sizeof g_app.error,
                    "Cannot reach discord.com (network/TLS): see the terminal");
            break;
        default:
            snprintf(g_app.error, sizeof g_app.error,
                     "Discord returned HTTP %ld: %.120s", code,
                     (note && note[0]) ? note : "no details");
            break;
    }
}

static bool get_me(void) {
    char url[512];
    snprintf(url, sizeof url, "%s/users/@me", DISCORD_API_BASE);
    cJSON *j = NULL;
    long code = -1;
    char note[512];
    if (!rest_get_json_code(url, &j, &code, note, sizeof note) ||
        !j || code != 200) {
        fprintf(stderr, "claycord: GET /users/@me -> HTTP %ld  %s\n", code, note);
        auth_error_message(code, note);
        if (j) cJSON_Delete(j);
        return false;
    }
    j_copy_str(j, "id", g_app.user_id, sizeof g_app.user_id);
    const char *global = j_get_str(j, "global_name");
    j_copy_str(j, global ? "global_name" : "username", g_app.user_name,
               sizeof g_app.user_name);
    j_copy_str(j, "discriminator", g_app.user_discriminator,
               sizeof g_app.user_discriminator);
    char avatar[128];
    j_copy_str(j, "avatar", avatar, sizeof avatar);
    if (avatar[0])
        snprintf(g_app.avatar_url, sizeof g_app.avatar_url,
                 "%s/avatars/%s/%s.png?size=64", DISCORD_CDN_BASE,
                 g_app.user_id, avatar);
    cJSON_Delete(j);
    return g_app.user_id[0] != '\0';
}

/* Discord sends both a direct CDN URL and a media proxy. Prefer the direct one
 * (the tests point it at their own server); fall back to the proxy. */
static const char *media_url(cJSON *obj) {
    const char *u = j_get_str(obj, "url");
    if (u && u[0]) return u;
    u = j_get_str(obj, "proxy_url");
    return (u && u[0]) ? u : NULL;
}

static void resolve_attachment_url(const Message *msg, char *url, size_t cap) {
    static const char PREFIX[] = "attachment://";
    if (!url || strncmp(url, PREFIX, sizeof PREFIX - 1) != 0) return;
    const char *name = url + sizeof PREFIX - 1;
    for (int i = 0; i < msg->attachment_count; i++) {
        if (strcmp(msg->attachments[i].filename, name) == 0) {
            str_cpy(url, cap, msg->attachments[i].url);
            return;
        }
    }
    url[0] = '\0';
}

static void parse_attachments(cJSON *m, Message *msg) {
    cJSON *atts = cJSON_GetObjectItemCaseSensitive(m, "attachments");
    if (!cJSON_IsArray(atts)) return;
    int n = cJSON_GetArraySize(atts);
    for (int i = 0; i < n && msg->attachment_count < MAX_ATTACHMENTS; i++) {
        cJSON *a = cJSON_GetArrayItem(atts, i);
        if (!cJSON_IsObject(a)) continue;
        Attachment *out = &msg->attachments[msg->attachment_count];
        memset(out, 0, sizeof *out);
        j_copy_str(a, "id", out->id, sizeof out->id);
        j_copy_str(a, "filename", out->filename, sizeof out->filename);
        j_copy_str(a, "content_type", out->content_type,
                   sizeof out->content_type);
        const char *url = media_url(a);
        if (url) str_cpy(out->url, sizeof out->url, url);
        if (!out->url[0]) continue;
        out->width = (int)j_get_int(a, "width", 0);
        out->height = (int)j_get_int(a, "height", 0);
        out->size = j_get_int(a, "size", 0);
        msg->attachment_count++;
    }
}

static void parse_media(cJSON *parent, const char *key, char *url, size_t url_sz,
                        int *w, int *h) {
    cJSON *media = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsObject(media)) return;
    const char *u = media_url(media);
    if (u) str_cpy(url, url_sz, u);
    *w = (int)j_get_int(media, "width", 0);
    *h = (int)j_get_int(media, "height", 0);
}

static void parse_embeds(cJSON *m, Message *msg) {
    cJSON *embeds = cJSON_GetObjectItemCaseSensitive(m, "embeds");
    if (!cJSON_IsArray(embeds)) return;
    int n = cJSON_GetArraySize(embeds);
    for (int i = 0; i < n && msg->embed_count < MAX_EMBEDS; i++) {
        cJSON *e = cJSON_GetArrayItem(embeds, i);
        if (!cJSON_IsObject(e)) continue;
        Embed *out = &msg->embeds[msg->embed_count];
        memset(out, 0, sizeof *out);
        j_copy_str(e, "type", out->type, sizeof out->type);
        j_copy_str(e, "title", out->title, sizeof out->title);
        j_copy_str(e, "description", out->description,
                   sizeof out->description);
        j_copy_str(e, "url", out->url, sizeof out->url);
        out->color = (unsigned)(j_get_int(e, "color", 0) & 0xFFFFFF);

        cJSON *author = cJSON_GetObjectItemCaseSensitive(e, "author");
        if (cJSON_IsObject(author))
            j_copy_str(author, "name", out->author, sizeof out->author);
        cJSON *footer = cJSON_GetObjectItemCaseSensitive(e, "footer");
        if (cJSON_IsObject(footer))
            j_copy_str(footer, "text", out->footer, sizeof out->footer);
        parse_media(e, "image", out->image_url, sizeof out->image_url,
                    &out->image_w, &out->image_h);
        parse_media(e, "thumbnail", out->thumbnail_url,
                    sizeof out->thumbnail_url, &out->thumbnail_w,
                    &out->thumbnail_h);
        resolve_attachment_url(msg, out->image_url, sizeof out->image_url);
        resolve_attachment_url(msg, out->thumbnail_url,
                               sizeof out->thumbnail_url);

        cJSON *fields = cJSON_GetObjectItemCaseSensitive(e, "fields");
        if (cJSON_IsArray(fields)) {
            int fn = cJSON_GetArraySize(fields);
            for (int k = 0; k < fn && out->field_count < MAX_EMBED_FIELDS; k++) {
                cJSON *f = cJSON_GetArrayItem(fields, k);
                if (!cJSON_IsObject(f)) continue;
                EmbedField *fld = &out->fields[out->field_count];
                j_copy_str(f, "name", fld->name, sizeof fld->name);
                j_copy_str(f, "value", fld->value, sizeof fld->value);
                fld->inline_field = j_get_bool(f, "inline", false);
                if (fld->name[0] || fld->value[0]) out->field_count++;
            }
        }

        if (out->title[0] || out->description[0] || out->author[0] ||
            out->footer[0] || out->image_url[0] || out->thumbnail_url[0] ||
            out->field_count > 0)
            msg->embed_count++;
    }
}

/* One place that turns a Discord message object into our Message. Both the
 * REST history and MESSAGE_CREATE go through it, so a reply, an attachment, an
 * embed and a reaction set look the same however the message arrived. */
static void message_from_json(cJSON *m, Message *msg) {
    if (!m || !msg) return;
    memset(msg, 0, sizeof *msg);
    j_copy_str(m, "id", msg->id, sizeof msg->id);

    /* Custom emoji arrive as <:name:id> in the text; rewrite them to private
     * use code points now so measuring and drawing treat them as one glyph. */
    const char *content = j_get_str(m, "content");
    emoji_rewrite(content ? content : "", msg->content, (int)sizeof msg->content);
    j_copy_str(m, "timestamp", msg->timestamp, sizeof msg->timestamp);

    parse_attachments(m, msg);
    parse_embeds(m, msg);

    cJSON *author = cJSON_GetObjectItemCaseSensitive(m, "author");
    if (author) {
        j_copy_str(author, "id", msg->author_id, sizeof msg->author_id);
        j_copy_str(author, "avatar", msg->author_avatar, sizeof msg->author_avatar);
        const char *an = j_get_str(author, "global_name");
        j_copy_str(author, an ? "global_name" : "username", msg->author_name,
                   sizeof msg->author_name);
        /* The handle is kept too: the settings sheet can switch the whole
         * client from display names to usernames. */
        j_copy_str(author, "username", msg->author_username,
                   sizeof msg->author_username);
        msg->bot = j_get_bool(author, "bot", false);
    }
    if (msg->author_id[0] && strcmp(msg->author_id, g_app.user_id) == 0)
        msg->is_self = true;

    cJSON *ref = cJSON_GetObjectItemCaseSensitive(m, "referenced_message");
    if (cJSON_IsObject(ref)) {
        msg->has_reply = true;
        cJSON *ra = cJSON_GetObjectItemCaseSensitive(ref, "author");
        const char *rn = ra ? j_get_str(ra, "global_name") : NULL;
        if (!rn && ra) rn = j_get_str(ra, "username");
        str_cpy(msg->reply_author, sizeof msg->reply_author, rn ? rn : "");
        char tmp[CONTENT_MAX];
        emoji_rewrite(j_get_str(ref, "content") ? j_get_str(ref, "content") : "",
                      tmp, (int)sizeof tmp);
        str_cpy(msg->reply_content, sizeof msg->reply_content, tmp);
    } else {
        cJSON *reftype = cJSON_GetObjectItemCaseSensitive(m, "type");
        /* Type 19 is a reply whose parent Discord no longer sends. */
        if (cJSON_IsNumber(reftype) && reftype->valueint == 19) msg->has_reply = true;
    }

    cJSON *reactions = cJSON_GetObjectItemCaseSensitive(m, "reactions");
    if (cJSON_IsArray(reactions)) {
        int n = cJSON_GetArraySize(reactions);
        for (int i = 0; i < n && msg->reaction_count < MAX_REACTIONS; i++) {
            cJSON *r = cJSON_GetArrayItem(reactions, i);
            if (!cJSON_IsObject(r)) continue;
            cJSON *e = cJSON_GetObjectItemCaseSensitive(r, "emoji");
            if (!cJSON_IsObject(e)) continue;
            Reaction *out = &msg->reactions[msg->reaction_count];
            memset(out, 0, sizeof *out);
            j_copy_str(e, "id", out->emoji_id, sizeof out->emoji_id);
            const char *name = j_get_str(e, "name");
            if (name) emoji_rewrite(name, out->emoji, (int)sizeof out->emoji);
            out->count = (int)j_get_int(r, "count", 1);
            out->me = j_get_bool(r, "me", false);
            if (out->emoji[0] || out->emoji_id[0]) msg->reaction_count++;
        }
    }
}

/* One page of history. With `before` set the page is the chunk *older* than
 * that message id, which is how the UI walks back through a channel; without
 * it this is the first load, and the newest page comes back. */
static void get_messages(const char *channel_id, const char *before) {
    if (!channel_id || !channel_id[0]) return;
    bool older = before && before[0];

    char url[700];
    snprintf(url, sizeof url, "%s/channels/%s/messages?limit=%d%s%s",
             DISCORD_API_BASE, channel_id, HISTORY_PAGE,
             older ? "&before=" : "", older ? before : "");

    cJSON *j = NULL;
    if (!rest_get_json(url, &j)) {
        fprintf(stderr, "claycord: history %s%s%s failed\n", channel_id,
                older ? " before " : "", older ? before : "");
        if (j) cJSON_Delete(j);
        /* Let the UI try again instead of waiting forever for a page that
         * never arrives. */
        state_set_history_end(channel_id, false);
        return;
    }
    if (!cJSON_IsArray(j)) { cJSON_Delete(j); return; }

    /* API returns newest-first; add oldest-first so display order is correct. */
    int arrlen = cJSON_GetArraySize(j);
    int added = 0;
    for (int i = arrlen - 1; i >= 0; i--) {
        cJSON *m = cJSON_GetArrayItem(j, i);
        if (!cJSON_IsObject(m)) continue;
        Message msg;
        message_from_json(m, &msg);
        if (older) state_add_older_message(channel_id, &msg);
        else state_add_message(channel_id, &msg);
        added++;
    }
    cJSON_Delete(j);

    /* Discord answers with a full page while there is more history; a short
     * page means we have reached the beginning of the channel. */
    state_set_history_end(channel_id, arrlen < HISTORY_PAGE);
    fprintf(stderr, "claycord: history %s%s%s -> %d message(s)%s\n", channel_id,
            older ? " before " : "", older ? before : "", added,
            arrlen < HISTORY_PAGE ? " (beginning of channel)" : "");
}

/* Only READY's guild list is guaranteed to arrive; GUILD_CREATE carries the
 * channels but can lag by seconds (or never, for big guilds). Selecting a
 * server therefore asks REST for its channels, so the sidebar shows names
 * immediately instead of an empty column. */
/* GET /guilds/{id}/emojis - the custom emoji of one guild, for the picker.
 * Nothing here is fatal: a guild the token cannot see simply leaves the list
 * empty and the Unicode grid is still there. */
static void fetch_emojis(const char *guild_id) {
    if (!guild_id || !guild_id[0]) return;
    char url[640];
    snprintf(url, sizeof url, "%s/guilds/%s/emojis", DISCORD_API_BASE, guild_id);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j) || !j) {
        if (j) cJSON_Delete(j);
        return;
    }
    static GuildEmoji list[GUILD_EMOJI_MAX];
    int n = 0;
    int count = cJSON_GetArraySize(j);
    for (int i = 0; i < count && n < GUILD_EMOJI_MAX; i++) {
        cJSON *e = cJSON_GetArrayItem(j, i);
        if (!e || !cJSON_IsObject(e)) continue;
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(e, "id");
        cJSON *jname = cJSON_GetObjectItemCaseSensitive(e, "name");
        const char *id = cJSON_IsString(jid) ? jid->valuestring : NULL;
        const char *name = cJSON_IsString(jname) ? jname->valuestring : NULL;
        if (!id || !id[0] || !name || !name[0]) continue;
        memset(&list[n], 0, sizeof list[n]);
        str_cpy(list[n].id, sizeof list[n].id, id);
        str_cpy(list[n].name, sizeof list[n].name, name);
        cJSON *anim = cJSON_GetObjectItemCaseSensitive(e, "animated");
        list[n].animated = cJSON_IsTrue(anim);
        n++;
    }
    state_set_guild_emojis(guild_id, list, n);
    cJSON_Delete(j);
}

static void fetch_channels(const char *guild_id) {
    if (!guild_id || !guild_id[0]) return;
    char url[640];
    snprintf(url, sizeof url, "%s/guilds/%s/channels", DISCORD_API_BASE, guild_id);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j) || !j) {
        if (j) cJSON_Delete(j);
        return;
    }
    add_channels_from_array(guild_id, j);
    cJSON_Delete(j);
}

/* ---- attachments --------------------------------------------------------- */

typedef struct {
    unsigned char *data;
    size_t len, cap;
} ByteBuf;

static bool buf_add(ByteBuf *b, const void *p, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + n + 1) ncap *= 2;
        unsigned char *nd = realloc(b->data, ncap);
        if (!nd) return false;
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}
static bool buf_add_str(ByteBuf *b, const char *s) { return buf_add(b, s, strlen(s)); }

static const char *mime_for(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcasecmp(dot, ".png")) return "image/png";
    if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(dot, ".gif")) return "image/gif";
    if (!strcasecmp(dot, ".webp")) return "image/webp";
    if (!strcasecmp(dot, ".mp4")) return "video/mp4";
    if (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".log")) return "text/plain";
    if (!strcasecmp(dot, ".pdf")) return "application/pdf";
    if (!strcasecmp(dot, ".zip")) return "application/zip";
    if (!strcasecmp(dot, ".json")) return "application/json";
    return "application/octet-stream";
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Read a file whole, with Discord's 8 MB attachment limit as the ceiling. */
static unsigned char *read_whole(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || n > 8 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) { free(buf); return NULL; }
    *out_len = got;
    return buf;
}

/* The send did not just disappear into the network: whatever Discord answered
 * is reported, and a successful POST is put into the model straight away - the
 * gateway echo can lag, and the sender should see their own message the moment
 * the server accepted it. (state_add_message() deduplicates by id, so the echo
 * changes nothing when it arrives.) */
static void finish_send(const char *channel_id, const char *text, HttpResponse *r,
                        const char *pending_id) {
    if (!r || !r->ok || r->code < 200 || r->code >= 300) {
        char why[256] = "";
        if (r && r->body) {
            cJSON *j = cJSON_Parse(r->body);
            if (j) {
                const char *m = j_get_str(j, "message");
                if (m) str_cpy(why, sizeof why, m);
                cJSON_Delete(j);
            }
        }
        fprintf(stderr, "claycord: send to %s failed (HTTP %ld%s%s)\n", channel_id,
                r ? r->code : -1L, why[0] ? ": " : "", why);
        snprintf(g_app.error, sizeof g_app.error, "Message not sent%s%s",
                 why[0] ? ": " : "", why);
        fprintf(stderr, "claycord: the window says \"%s\"\n", g_app.error);
        /* Give the text back: the composer was cleared when this was queued,
         * and take the greyed-out row away - it is not going to happen. */
        state_remove_message(channel_id, pending_id);
        state_note_failed_send(text);
        return;
    }
    g_app.error[0] = '\0';
    /* The optimistic row has done its job: the real one replaces it below. */
    state_remove_message(channel_id, pending_id);
    if (r->body) {
        cJSON *j = cJSON_Parse(r->body);
        if (j) {
            Message m;
            message_from_json(j, &m);
            if (m.id[0]) {
                state_add_message(channel_id, &m);
                fprintf(stderr, "claycord: sent message %s to %s (%zu chars)\n",
                        m.id, channel_id, strlen(m.content));
            }
            cJSON_Delete(j);
        }
    }
}

/* POST one message, with or without files. With files the body is
 * multipart/form-data: a payload_json part carrying the text (and the reply
 * reference) and one files[n] part per attachment, which is what Discord
 * expects. */
static void post_message(const char *channel_id, const char *content,
                         const char *reply_to, const NetCmd *cmd,
                         const char *pending_id) {
    if (!channel_id || !channel_id[0]) return;
    if ((!content || !content[0]) && (!cmd || cmd->attach_count == 0)) return;
    char url[640];
    snprintf(url, sizeof url, "%s/channels/%s/messages", DISCORD_API_BASE,
             channel_id);

    int nfiles = cmd ? cmd->attach_count : 0;
    if (nfiles > 4) nfiles = 4;

    cJSON *body = cJSON_CreateObject();
    if (content && content[0]) cJSON_AddStringToObject(body, "content", content);
    if (reply_to && reply_to[0]) {
        cJSON *ref = cJSON_CreateObject();
        cJSON_AddStringToObject(ref, "message_id", reply_to);
        cJSON_AddBoolToObject(ref, "fail_if_not_exists", 0);
        cJSON_AddItemToObject(body, "message_reference", ref);
    }
    if (nfiles > 0) {
        cJSON *arr = cJSON_AddArrayToObject(body, "attachments");
        for (int i = 0; i < nfiles; i++) {
            cJSON *a = cJSON_CreateObject();
            char idbuf[8];
            snprintf(idbuf, sizeof idbuf, "%d", i);
            cJSON_AddStringToObject(a, "id", idbuf);
            cJSON_AddStringToObject(a, "filename", base_name(cmd->attach[i]));
            cJSON_AddItemToArray(arr, a);
        }
    }
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!body_str) return;

    char *hdrs[8];
    int n = build_headers(hdrs, 8, true);
    char ctype[128] = "";
    HttpResponse r;

    if (nfiles == 0) {
        http_request("POST", url, body_str, (const char **)hdrs, n, &r);
        finish_send(channel_id, content, &r, pending_id);
        http_response_free(&r);
        free(body_str);
        return;
    }

    char boundary[48];
    snprintf(boundary, sizeof boundary, "----claycord%ld%lx", (long)time(NULL),
             (unsigned long)(uintptr_t)cmd);
    snprintf(ctype, sizeof ctype, "multipart/form-data; boundary=%s", boundary);

    ByteBuf mb;
    memset(&mb, 0, sizeof mb);
    bool ok = buf_add(&mb, "--", 2) && buf_add_str(&mb, boundary) &&
              buf_add_str(&mb, "\r\nContent-Disposition: form-data; "
                                "name=\"payload_json\"\r\n"
                                "Content-Type: application/json\r\n\r\n") &&
              buf_add_str(&mb, body_str) && buf_add_str(&mb, "\r\n");

    for (int i = 0; i < nfiles && ok; i++) {
        size_t len = 0;
        unsigned char *data = read_whole(cmd->attach[i], &len);
        if (!data) {
            fprintf(stderr, "claycord: cannot read attachment '%s', sending "
                            "the message without it\n", cmd->attach[i]);
            continue;
        }
        char part[640];
        snprintf(part, sizeof part,
                 "--%s\r\nContent-Disposition: form-data; name=\"files[%d]\"; "
                 "filename=\"%s\"\r\nContent-Type: %s\r\n\r\n",
                 boundary, i, base_name(cmd->attach[i]), mime_for(cmd->attach[i]));
        ok = buf_add_str(&mb, part) && buf_add(&mb, data, len) &&
             buf_add_str(&mb, "\r\n");
        free(data);
    }
    if (ok) {
        char tail[80];
        snprintf(tail, sizeof tail, "--%s--\r\n", boundary);
        ok = buf_add_str(&mb, tail);
    }

    if (ok) {
        char *mhdrs[9];
        int mn = 0;
        for (int i = 0; i < n && mn < 8; i++) mhdrs[mn++] = hdrs[i];
        char cth[192];
        snprintf(cth, sizeof cth, "Content-Type: %s", ctype);
        mhdrs[mn++] = cth;
        http_request_n("POST", url, mb.data, mb.len, ctype,
                       (const char **)mhdrs, mn, &r);
        finish_send(channel_id, content, &r, pending_id);
        http_response_free(&r);
    } else {
        str_cpy(g_app.error, sizeof g_app.error, "Attachment could not be read");
    }
    free(mb.data);
    free(body_str);
}

/* ---- queue --------------------------------------------------------------- */
static void enqueue_ex5(int type, const char *channel_id, const char *content,
                        const char *reply_to, const char *const *paths, int npaths,
                        const char *before, const char *pending_id);

static void enqueue_ex(int type, const char *channel_id, const char *content,
                       const char *reply_to, const char *const *paths, int npaths,
                       const char *before) {
    enqueue_ex5(type, channel_id, content, reply_to, paths, npaths, before, NULL);
}

static void enqueue_ex5(int type, const char *channel_id, const char *content,
                        const char *reply_to, const char *const *paths, int npaths,
                        const char *before, const char *pending_id) {
    pthread_mutex_lock(&g_q_mutex);
    int next = (g_q_tail + 1) % QMAX;
    if (next == g_q_head) { /* full: drop */ pthread_mutex_unlock(&g_q_mutex); return; }
    str_cpy(g_queue[g_q_tail].channel_id, sizeof g_queue[g_q_tail].channel_id,
            channel_id ? channel_id : "");
    if (content)
        str_cpy(g_queue[g_q_tail].content, sizeof g_queue[g_q_tail].content, content);
    else g_queue[g_q_tail].content[0] = '\0';
    if (reply_to)
        str_cpy(g_queue[g_q_tail].reply_to, sizeof g_queue[g_q_tail].reply_to, reply_to);
    else g_queue[g_q_tail].reply_to[0] = '\0';
    if (pending_id && pending_id[0])
        str_cpy(g_queue[g_q_tail].pending_id, sizeof g_queue[g_q_tail].pending_id,
                pending_id);
    else g_queue[g_q_tail].pending_id[0] = '\0';
    int na = 0;
    if (paths) {
        for (int i = 0; i < npaths && na < 4; i++) {
            if (!paths[i] || !paths[i][0]) continue;
            str_cpy(g_queue[g_q_tail].attach[na], sizeof g_queue[g_q_tail].attach[na],
                    paths[i]);
            na++;
        }
    }
    g_queue[g_q_tail].attach_count = na;
    if (before)
        str_cpy(g_queue[g_q_tail].before, sizeof g_queue[g_q_tail].before, before);
    else
        g_queue[g_q_tail].before[0] = '\0';
    g_queue[g_q_tail].type = type;
    g_q_tail = next;
    pthread_mutex_unlock(&g_q_mutex);
}

static void process_queue(void) {
    pthread_mutex_lock(&g_q_mutex);
    while (g_q_head != g_q_tail) {
        NetCmd cmd = g_queue[g_q_head];
        g_q_head = (g_q_head + 1) % QMAX;
        pthread_mutex_unlock(&g_q_mutex);
        if (cmd.type == NETCMD_FETCH) get_messages(cmd.channel_id, cmd.before);
        else if (cmd.type == NETCMD_SEND)
            post_message(cmd.channel_id, cmd.content, cmd.reply_to, &cmd,
                         cmd.pending_id);
        else if (cmd.type == NETCMD_CHANNELS) fetch_channels(cmd.channel_id);
        else if (cmd.type == NETCMD_DELETE) delete_message(cmd.channel_id, cmd.reply_to);
        else if (cmd.type == NETCMD_REACT)
            add_reaction(cmd.channel_id, cmd.reply_to, cmd.content);
        else if (cmd.type == NETCMD_UNREACT)
            remove_reaction(cmd.channel_id, cmd.reply_to, cmd.content);
        else if (cmd.type == NETCMD_BLOCK) block_user(cmd.content);
        else if (cmd.type == NETCMD_FRIEND) friend_request(cmd.content);
        else if (cmd.type == NETCMD_EMOJIS) fetch_emojis(cmd.channel_id);
        pthread_mutex_lock(&g_q_mutex);
    }
    pthread_mutex_unlock(&g_q_mutex);
}

void discord_fetch_messages(const char *channel_id) {
    if (g_running) enqueue_ex(NETCMD_FETCH, channel_id, NULL, NULL, NULL, 0, NULL);
}
void discord_fetch_older(const char *channel_id, const char *before_id) {
    if (!channel_id || !channel_id[0] || !before_id || !before_id[0]) return;
    if (g_running)
        enqueue_ex(NETCMD_FETCH, channel_id, NULL, NULL, NULL, 0, before_id);
}
void discord_fetch_channels(const char *guild_id) {
    if (g_running) enqueue_ex(NETCMD_CHANNELS, guild_id, NULL, NULL, NULL, 0, NULL);
}

void discord_fetch_emojis(const char *guild_id) {
    if (g_running && guild_id && guild_id[0])
        enqueue_ex(NETCMD_EMOJIS, guild_id, NULL, NULL, NULL, 0, NULL);
}
void discord_send_message(const char *channel_id, const char *content) {
    if (g_running) enqueue_ex(NETCMD_SEND, channel_id, content, NULL, NULL, 0, NULL);
}

void discord_send_pending(const char *channel_id, const char *content,
                          const char *reply_to_id, const char *pending_id) {
    if (g_running && pending_id && pending_id[0])
        enqueue_ex5(NETCMD_SEND, channel_id, content, reply_to_id, NULL, 0, NULL,
                    pending_id);
    else if (g_running)
        enqueue_ex(NETCMD_SEND, channel_id, content, reply_to_id, NULL, 0, NULL);
}

void discord_send_reply(const char *channel_id, const char *content,
                        const char *reply_to_id) {
    if (g_running)
        enqueue_ex(NETCMD_SEND, channel_id, content, reply_to_id, NULL, 0, NULL);
}

void discord_send_attachments(const char *channel_id, const char *content,
                              const char *reply_to_id, const char *const *paths,
                              int npaths) {
    if (g_running)
        enqueue_ex(NETCMD_SEND, channel_id, content, reply_to_id, paths, npaths, NULL);
}

void discord_delete_message(const char *channel_id, const char *message_id) {
    if (!channel_id || !channel_id[0] || !message_id || !message_id[0]) return;
    if (g_running)
        enqueue_ex(NETCMD_DELETE, channel_id, NULL, message_id, NULL, 0, NULL);
}

void discord_add_reaction(const char *channel_id, const char *message_id,
                          const char *emoji) {
    if (!channel_id || !message_id || !emoji || !emoji[0]) return;
    if (g_running)
        enqueue_ex(NETCMD_REACT, channel_id, emoji, message_id, NULL, 0, NULL);
}

void discord_remove_reaction(const char *channel_id, const char *message_id,
                             const char *emoji) {
    if (!channel_id || !message_id || !emoji || !emoji[0]) return;
    if (g_running)
        enqueue_ex(NETCMD_UNREACT, channel_id, emoji, message_id, NULL, 0, NULL);
}

void discord_block_user(const char *user_id) {
    if (!user_id || !user_id[0]) return;
    if (g_running) enqueue_ex(NETCMD_BLOCK, "", user_id, NULL, NULL, 0, NULL);
}

void discord_friend_request(const char *user_id) {
    if (!user_id || !user_id[0]) return;
    if (g_running) enqueue_ex(NETCMD_FRIEND, "", user_id, NULL, NULL, 0, NULL);
}

/* ---- gateway frame sending ---------------------------------------------- */
static void ws_send_json(WsConnection *ws, cJSON *root) {
    char *s = cJSON_PrintUnformatted(root);
    if (s) { ws_send_text(ws, s); free(s); }
}

static void send_identify(WsConnection *ws) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "op", 2);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "d", d);
    cJSON_AddStringToObject(d, "token", g_app.token);
    cJSON_AddNumberToObject(d, "intents", (double)DISCORD_INTENTS);
    cJSON *props = cJSON_CreateObject();
    cJSON_AddItemToObject(d, "properties", props);
    cJSON_AddStringToObject(props, "$os", "Linux");
    cJSON_AddStringToObject(props, "$browser", "claycord");
    cJSON_AddStringToObject(props, "$device", "claycord");
    cJSON_AddStringToObject(props, "os", "Linux");
    cJSON_AddStringToObject(props, "browser", "claycord");
    cJSON_AddStringToObject(props, "device", "claycord");
    cJSON *pres = cJSON_CreateObject();
    cJSON_AddItemToObject(d, "presence", pres);
    cJSON_AddStringToObject(pres, "status", "online");
    cJSON_AddFalseToObject(pres, "afk");
    ws_send_json(ws, root);
    cJSON_Delete(root);
}

static void send_resume(WsConnection *ws, const char *session_id, long last_seq) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "op", 6);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "d", d);
    cJSON_AddStringToObject(d, "token", g_app.token);
    cJSON_AddStringToObject(d, "session_id", session_id);
    if (last_seq < 0) cJSON_AddItemToObject(d, "seq", cJSON_CreateNull());
    else cJSON_AddNumberToObject(d, "seq", (double)last_seq);
    ws_send_json(ws, root);
    cJSON_Delete(root);
}

static long long g_last_hb = 0;
static long g_hb_interval = 0; /* set by HELLO, read by the loop */
static void send_heartbeat(WsConnection *ws, long last_seq) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "op", 1);
    if (last_seq < 0) cJSON_AddItemToObject(root, "d", cJSON_CreateNull());
    else cJSON_AddNumberToObject(root, "d", (double)last_seq);
    ws_send_json(ws, root);
    cJSON_Delete(root);
    g_last_hb = now_ms();
}

/* ---- gateway event handling --------------------------------------------- */
enum { HM_NORMAL = 0, HM_HELLO = 1, HM_RECONNECT = 2 };

/* `guild_id` (not a Guild*): the model can realloc() its guild array between
 * calls, so the lookup happens inside state_add_channel(). */
static void add_channels_from_array(const char *guild_id, cJSON *channels) {
    if (!guild_id || !channels || !cJSON_IsArray(channels)) return;
    int n = cJSON_GetArraySize(channels);
    for (int i = 0; i < n; i++) {
        cJSON *c = cJSON_GetArrayItem(channels, i);
        if (!cJSON_IsObject(c)) continue;
        int type = j_get_int(c, "type", 0);
        /* Show text + announcement channels; skip voice/category/forum here. */
        if (type != 0 && type != 5 && type != 4) continue;
        char id[32], name[USERNAME_MAX], topic[1024];
        j_copy_str(c, "id", id, sizeof id);
        const char *nm = j_get_str(c, "name");
        str_cpy(name, sizeof name, nm ? nm : "(unnamed)");
        j_copy_str(c, "topic", topic, sizeof topic);
        state_add_channel(guild_id, id, name, type, topic);
    }
}

/* The rail entry that holds DM and group-DM channels. */
#define DM_GUILD_ID "__dm__"
#define DM_GUILD_NAME "Direct Messages"

/* Discord's READY only lists guild *ids* (names arrive with GUILD_CREATE, which
 * can be seconds later or not at all for unavailable guilds), and it stopped
 * sending `private_channels` years ago. Both lists are therefore fetched once
 * over REST so the rail is never empty on a healthy account. */
static void fetch_guild_list(void) {
    char url[512];
    snprintf(url, sizeof url, "%s/users/@me/guilds", DISCORD_API_BASE);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j) || !j) {
        if (j) cJSON_Delete(j);
        return;
    }
    int n = cJSON_GetArraySize(j), named = 0;
    for (int i = 0; i < n; i++) {
        cJSON *g = cJSON_GetArrayItem(j, i);
        char id[32], name[USERNAME_MAX], icon[128];
        j_copy_str(g, "id", id, sizeof id);
        j_copy_str(g, "name", name, sizeof name);
        j_copy_str(g, "icon", icon, sizeof icon);
        if (!id[0]) continue;
        state_add_guild(id, name, false);
        if (icon[0]) state_set_guild_icon(id, icon);
        if (name[0]) named++;
    }
    cJSON_Delete(j);
    fprintf(stderr, "claycord: /users/@me/guilds -> %d guilds (%d named)\n", n, named);
}

static void add_dm_channel(cJSON *c) {
    int type = (int)j_get_int(c, "type", 0);
    if (type != 1 && type != 3) return; /* 1 = DM, 3 = group DM */
    char id[32], name[USERNAME_MAX] = "", last_message_id[32] = "";
    j_copy_str(c, "id", id, sizeof id);
    if (!id[0]) return;
    j_copy_str(c, "last_message_id", last_message_id, sizeof last_message_id);

    /* A named group DM has a name; otherwise use the other participant, by
     * display name when they have one - and keep their @handle beside it so
     * the setting that shows usernames has something to show. */
    char username[USERNAME_MAX] = "";
    j_copy_str(c, "name", name, sizeof name);
    cJSON *recips = cJSON_GetObjectItemCaseSensitive(c, "recipients");
    if (cJSON_IsArray(recips) && cJSON_GetArraySize(recips) > 0) {
        cJSON *r0 = cJSON_GetArrayItem(recips, 0);
        if (r0) {
            j_copy_str(r0, "username", username, sizeof username);
            if (!name[0]) {
                const char *rn = j_get_str(r0, "global_name");
                j_copy_str(r0, rn ? "global_name" : "username", name, sizeof name);
            }
        }
    }
    if (!name[0]) str_cpy(name, sizeof name, "Direct Message");

    state_add_guild(DM_GUILD_ID, DM_GUILD_NAME, true);
    state_add_channel(DM_GUILD_ID, id, name, type, "");
    if (username[0]) state_set_channel_username(id, username);
    state_set_channel_last_message(id, last_message_id);
}

static void fetch_dm_list(void) {
    char url[512];
    snprintf(url, sizeof url, "%s/users/@me/channels", DISCORD_API_BASE);
    cJSON *j = NULL;
    if (!rest_get_json(url, &j) || !j) {
        if (j) cJSON_Delete(j);
        return;
    }
    int n = cJSON_GetArraySize(j), dms = 0;
    for (int i = 0; i < n; i++) {
        cJSON *c = cJSON_GetArrayItem(j, i);
        int type = (int)j_get_int(c, "type", 0);
        if (type != 1 && type != 3) continue;
        add_dm_channel(c);
        dms++;
    }
    cJSON_Delete(j);
    fprintf(stderr, "claycord: /users/@me/channels -> %d DM channels\n", dms);
}

static void on_ready(cJSON *d, char **session_id) {
    g_app.gateway_ready = true;
    str_cpy(g_app.status_text, sizeof g_app.status_text, "Connected");
    const char *sid = j_get_str(d, "session_id");
    if (sid) { free(*session_id); *session_id = str_dup(sid); }

    cJSON *user = cJSON_GetObjectItemCaseSensitive(d, "user");
    if (user) {
        j_copy_str(user, "id", g_app.user_id, sizeof g_app.user_id);
        const char *gn = j_get_str(user, "global_name");
        j_copy_str(user, gn ? "global_name" : "username", g_app.user_name,
                   sizeof g_app.user_name);
        j_copy_str(user, "discriminator", g_app.user_discriminator,
                   sizeof g_app.user_discriminator);
    }
    /* Minimal guild list from READY (full data arrives via GUILD_CREATE). */
    cJSON *guilds = cJSON_GetObjectItemCaseSensitive(d, "guilds");
    if (cJSON_IsArray(guilds)) {
        int n = cJSON_GetArraySize(guilds);
        for (int i = 0; i < n; i++) {
            cJSON *g = cJSON_GetArrayItem(guilds, i);
            char id[32], name[USERNAME_MAX];
            j_copy_str(g, "id", id, sizeof id);
            j_copy_str(g, "name", name, sizeof name);
            state_add_guild(id, name, false);
        }
    }
    /* Who is already a friend, and who is blocked: the profile card needs both
     * to decide which rows to offer. Type 1 is a friend, 2 blocked, 3/4 are
     * pending requests. */
    cJSON *rels = cJSON_GetObjectItemCaseSensitive(d, "relationships");
    if (cJSON_IsArray(rels)) {
        state_clear_relationships();
        int n = cJSON_GetArraySize(rels);
        for (int i = 0; i < n; i++) {
            cJSON *r = cJSON_GetArrayItem(rels, i);
            char id[32];
            j_copy_str(r, "id", id, sizeof id);
            state_set_relationship(id, (int)j_get_int(r, "type", 0));
        }
    }
    /* Direct messages. */
    /* Older payloads still carry private_channels; newer ones do not, which is
     * why fetch_dm_list() runs after READY as well. */
    cJSON *pcs = cJSON_GetObjectItemCaseSensitive(d, "private_channels");
    if (cJSON_IsArray(pcs)) {
        int n = cJSON_GetArraySize(pcs);
        for (int i = 0; i < n; i++)
            add_dm_channel(cJSON_GetArrayItem(pcs, i));
    }
}

static void on_guild_create(cJSON *d) {
    char id[32], name[USERNAME_MAX];
    j_copy_str(d, "id", id, sizeof id);
    j_copy_str(d, "name", name, sizeof name);
    if (!id[0]) return;
    state_add_guild(id, name, false);
    char icon[128];
    j_copy_str(d, "icon", icon, sizeof icon);
    if (icon[0]) state_set_guild_icon(id, icon);
    cJSON *channels = cJSON_GetObjectItemCaseSensitive(d, "channels");
    add_channels_from_array(id, channels);
    g_app.gateway_ready = true;
}

static void on_message_create(cJSON *d) {
    if (!d) return;
    char channel_id[32];
    j_copy_str(d, "channel_id", channel_id, sizeof channel_id);
    if (!channel_id[0]) return;
    Message msg;
    message_from_json(d, &msg);
    state_add_message(channel_id, &msg);
}

/* MESSAGE_REACTION_ADD / _REMOVE. The counts on the message we hold are
 * adjusted in place; Discord sends one event per user, not the new total. */
static void on_reaction(cJSON *d, bool add) {
    if (!d) return;
    char channel_id[32], message_id[32], emoji_id[32];
    j_copy_str(d, "channel_id", channel_id, sizeof channel_id);
    j_copy_str(d, "message_id", message_id, sizeof message_id);
    cJSON *e = cJSON_GetObjectItemCaseSensitive(d, "emoji");
    char name[32] = "";
    if (cJSON_IsObject(e)) {
        j_copy_str(e, "id", emoji_id, sizeof emoji_id);
        const char *n = j_get_str(e, "name");
        if (n) emoji_rewrite(n, name, (int)sizeof name);
    } else {
        emoji_id[0] = '\0';
    }
    char user_id[32] = "";
    j_copy_str(d, "user_id", user_id, sizeof user_id);
    bool me = user_id[0] && g_app.user_id[0] &&
              strcmp(user_id, g_app.user_id) == 0;
    if (!channel_id[0] || !message_id[0]) return;
    state_update_reaction(channel_id, message_id, name, emoji_id, add ? 1 : -1, me);
}

/* A DM/group DM can appear at any time (someone messages you). */
static void on_channel_create(cJSON *d) {
    if (!d) return;
    int type = (int)j_get_int(d, "type", 0);
    if (type == 1 || type == 3) {
        add_dm_channel(d);
        return;
    }
    /* A channel created inside a guild we already know about. */
    char guild_id[32], id[32], name[USERNAME_MAX], topic[1024];
    j_copy_str(d, "guild_id", guild_id, sizeof guild_id);
    j_copy_str(d, "id", id, sizeof id);
    if (!guild_id[0] || !id[0]) return;
    const char *nm = j_get_str(d, "name");
    str_cpy(name, sizeof name, nm ? nm : "");
    j_copy_str(d, "topic", topic, sizeof topic);
    state_add_channel(guild_id, id, name, type, topic);
}

static void on_message_delete(cJSON *d) {
    char id[32], channel_id[32];
    j_copy_str(d, "id", id, sizeof id);
    j_copy_str(d, "channel_id", channel_id, sizeof channel_id);
    if (id[0] && channel_id[0]) {
        state_remove_message(channel_id, id);
        fprintf(stderr, "claycord: message %s deleted\n", id);
    }
}

static void on_guild_update(cJSON *d) {
    if (!d) return;
    char id[32], name[USERNAME_MAX];
    j_copy_str(d, "id", id, sizeof id);
    j_copy_str(d, "name", name, sizeof name);
    if (id[0] && name[0]) state_add_guild(id, name, false);
}

static int handle_dispatch(const char *t, cJSON *d, char **session_id) {
    if (!t) return HM_NORMAL;
    if (strcmp(t, "READY") == 0)               on_ready(d, session_id);
    else if (strcmp(t, "GUILD_CREATE") == 0)    on_guild_create(d);
    else if (strcmp(t, "MESSAGE_CREATE") == 0)  on_message_create(d);
    else if (strcmp(t, "CHANNEL_CREATE") == 0)  on_channel_create(d);
    else if (strcmp(t, "GUILD_UPDATE") == 0)    on_guild_update(d);
    else if (strcmp(t, "MESSAGE_REACTION_ADD") == 0)    on_reaction(d, true);
    else if (strcmp(t, "MESSAGE_REACTION_REMOVE") == 0) on_reaction(d, false);
    else if (strcmp(t, "MESSAGE_DELETE") == 0)   on_message_delete(d);
    /* Other events (PRESENCE, TYPING, etc.) are intentionally ignored. */
    return HM_NORMAL;
}

static int handle_message(const char *json, char **session_id, long *last_seq,
                          long *hb_interval, bool *resume) {
    cJSON *root = cJSON_Parse(json);
    if (!root) return HM_NORMAL;
    int op = j_get_int(root, "op", -1);
    cJSON *s_item = cJSON_GetObjectItemCaseSensitive(root, "s");
    if (cJSON_IsNumber(s_item)) *last_seq = (long)s_item->valuedouble;
    const char *t = j_get_str(root, "t");
    cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "d");
    int result = HM_NORMAL;

    switch (op) {
        case 10: { /* HELLO */
            *hb_interval = j_get_int(d, "heartbeat_interval", 0);
            long long iv = (*hb_interval > 0) ? *hb_interval : 1;
            g_last_hb = now_ms() - iv; /* fire first heartbeat immediately */
            result = HM_HELLO;
            break;
        }
        case 11: /* HEARTBEAT_ACK */ break;
        case 9: { /* INVALID_SESSION */
            bool can_resume = cJSON_IsTrue(d);
            *resume = can_resume;
            if (!can_resume) { free(*session_id); *session_id = NULL; }
            result = HM_RECONNECT;
            break;
        }
        case 7: /* RECONNECT */
            *resume = true;
            result = HM_RECONNECT;
            break;
        case 0: /* DISPATCH */
            result = handle_dispatch(t, d, session_id);
            break;
        default: break;
    }
    cJSON_Delete(root);
    return result;
}

/* ---- network thread ------------------------------------------------------ */
static void *net_thread(void *arg) {
    (void)arg;
    http_global_init();
    init_super();

    /* Authenticate on this thread, not on the UI thread: get_me() is a
     * blocking HTTPS round trip (seconds on a slow link) and doing it inside
     * the click handler froze the window - the "not responding" symptom. */
    if (!get_me()) {
        if (!g_app.error[0])
            str_cpy(g_app.error, sizeof g_app.error, "Token check failed");
        g_app.logged_in = false;
        g_app.connecting = false;
        g_running = false;
        return NULL;
    }
    g_app.logged_in = true;
    str_cpy(g_app.status_text, sizeof g_app.status_text, "Authenticated");
    /* The token was accepted, so the account is known: show the guild and DM
     * lists from the previous run right away instead of an empty rail while the
     * gateway connects and the REST lists are on their way. */
    cache_load(g_app.user_id);
    fetch_fingerprint();

    char gw_url[640];
    if (!get_gateway_url(gw_url, sizeof gw_url)) {
        str_cpy(g_app.error, sizeof g_app.error,
                "Could not reach Discord gateway");
        g_app.connecting = false;
        g_running = false;
        return NULL;
    }

    char *session_id = NULL;
    bool resume = false;
    long last_seq = -1;
    bool lists_synced = false;
    g_running = true;

    while (!g_stop) {
        WsConnection *ws = ws_connect(gw_url);
        if (!ws) {
            /* REST worked (the token got this far), so say that only the
             * gateway is unreachable instead of leaving an empty window. */
            if (g_app.error[0] == '\0')
                str_cpy(g_app.error, sizeof g_app.error,
                        "Connected to Discord, but not to its gateway: "
                        "a proxy or firewall is blocking the WebSocket");
            sleep(2);
            continue;
        }

        /* Wait for HELLO before identifying. */
        bool hello = false;
        for (int tries = 0; tries < 100 && !hello && !g_stop; tries++) {
            char *msg = NULL;
            WsStatus st = ws_recv_message(ws, &msg, 200);
            if (st == WS_OK && msg) {
                long seq = last_seq;
                if (handle_message(msg, &session_id, &seq, &g_hb_interval,
                                  &resume) == HM_HELLO)
                    hello = true;
                last_seq = seq;
                free(msg);
            } else if (st == WS_CLOSED || st == WS_ERROR) {
                break;
            }
        }
        if (!hello) { ws_close(ws); sleep(1); continue; }

        if (resume && session_id) send_resume(ws, session_id, last_seq);
        else                      send_identify(ws);

        bool inner_stop = false;
        while (!g_stop && !inner_stop) {
            process_queue();

            char *msg = NULL;
            WsStatus st = ws_recv_message(ws, &msg, 100);
            long long now = now_ms();
            if (st == WS_OK && msg) {
                long seq = last_seq;
                int r = handle_message(msg, &session_id, &seq, &g_hb_interval,
                                      &resume);
                last_seq = seq;
                free(msg);
                if (r == HM_RECONNECT) inner_stop = true;

                /* READY gave us user + guild ids; fill in the names and the DM
                 * list from REST so the rail is populated even when
                 * GUILD_CREATE is slow or the payload has no DM channels. */
                if (!lists_synced && g_app.gateway_ready) {
                    lists_synced = true;
                    fetch_guild_list();
                    fetch_dm_list();
                    /* Fresh data is in: replace what the cache had. */
                    cache_save(g_app.user_id);
                }
            } else if (st == WS_CLOSED || st == WS_ERROR) {
                inner_stop = true;
            }
            /* Heartbeat. */
            if (g_hb_interval > 0 && (now - g_last_hb) >= g_hb_interval)
                send_heartbeat(ws, last_seq);
        }
        ws_close(ws);
        if (g_stop) break;
        sleep(1);
    }
    free(session_id);
    g_running = false;
    g_app.connecting = false;
    return NULL;
}

/* ---- public API ---------------------------------------------------------- */

/* Start the network thread for an already-obtained token. The thread
 * authenticates, then runs the gateway loop; the UI keeps painting meanwhile. */
static bool start_session(const char *token) {
    init_super();
    set_auth(token);
    state_clear();

    g_app.error[0] = '\0';
    g_app.logged_in = false;
    g_app.connecting = true;
    str_cpy(g_app.status_text, sizeof g_app.status_text, "Authenticating...");
    g_stop = false;

    pthread_t thread;
    if (pthread_create(&thread, NULL, net_thread, NULL) != 0) {
        str_cpy(g_app.error, sizeof g_app.error, "Failed to start network thread");
        g_app.connecting = false;
        return false;
    }
    /* Detached: a failed login can be retried without leaking the old thread. */
    pthread_detach(thread);
    return true;
}

bool discord_check_token(const char *token) {
    char clean[TOKEN_MAX];
    normalize_token(token, clean, sizeof clean);

    size_t len = strlen(clean);
    bool has_space = false, has_non_ascii = false;
    for (const char *p = clean; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '\t') has_space = true;
        else if (c < 33 || c > 126) has_non_ascii = true;
    }

    printf("token: %zu characters, embedded whitespace: %s, non-ASCII: %s\n",
           len, has_space ? "yes" : "no", has_non_ascii ? "yes" : "no");
    if (token && strcmp(clean, token) != 0)
        printf("token: normalised (trimmed whitespace/quotes/prefix before use)\n");
    if (len == 0) {
        printf("token: empty\n");
        return false;
    }
    if (len < 50)
        printf("token: note - Discord user tokens are usually 59-80 characters\n");
    if (strncmp(clean, "mfa.", 4) == 0)
        printf("token: note - this looks like a 2FA ticket, not an account token\n");
    if (has_space || has_non_ascii)
        printf("token: note - stray characters will be stripped before the request\n");

    printf("checking %s/users/@me ...\n", DISCORD_API_BASE);
    fflush(stdout);

    init_super();
    set_auth(clean);

    char url[512];
    snprintf(url, sizeof url, "%s/users/@me", DISCORD_API_BASE);

    cJSON *j = NULL;
    long code = -1;
    char note[512];
    bool parsed = rest_get_json_code(url, &j, &code, note, sizeof note);

    printf("HTTP status: %ld\n", code);
    if (note[0]) printf("Discord says: %s\n", note);

    bool ok = parsed && j && (code == 200);
    if (ok) {
        char name[USERNAME_MAX] = "";
        j_copy_str(j, "username", name, sizeof name);
        printf("result: token accepted (logged in as %s)\n", name);
    } else {
        auth_error_message(code, note);
        printf("result: %s\n", g_app.error);
        if (code == 403)
            printf("        (a token from a browser session is refused if the account\n"
                   "         is flagged, or if Cloudflare wants a human check)\n");
        if (code == -1)
            printf("        (nothing reached discord.com - check DNS, proxy and the\n"
                   "         CA bundle; CLAYCORD_INSECURE=1 skips certificate checks)\n");
    }
    if (j) cJSON_Delete(j);
    return ok;
}

bool discord_login_token(const char *token) {
    if (!token || !token[0]) return false;
    if (g_app.connecting || g_app.logged_in) return true; /* already busy */
    return start_session(token);
}

typedef struct {
    char email[256];
    char password[256];
    char mfa[32];
} CredentialJob;

/* Email/password login runs on its own thread too: it is a blocking POST. */
static void *credential_thread(void *arg) {
    CredentialJob *job = (CredentialJob *)arg;

    init_super();
    char url[512];
    bool use_mfa = job->mfa[0] != '\0';
    snprintf(url, sizeof url, "%s/auth/%s", DISCORD_API_BASE,
             use_mfa ? "mfa/totp" : "login");

    cJSON *body = cJSON_CreateObject();
    if (use_mfa) {
        cJSON_AddStringToObject(body, "code", job->mfa);
        cJSON_AddStringToObject(body, "ticket", g_app.mfa_ticket);
    } else {
        cJSON_AddStringToObject(body, "email", job->email);
        cJSON_AddStringToObject(body, "password", job->password);
    }
    char *body_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    char *hdrs[4];
    int n = 0;
    hdrs[n++] = g_super_hdr;
    if (g_fingerprint[0]) hdrs[n++] = g_fp_hdr;

    HttpResponse r;
    bool ok = http_request("POST", url, body_str, (const char **)hdrs, n, &r);
    free(body_str);

    bool started = false;
    if (ok && r.body) {
        cJSON *j = cJSON_Parse(r.body);
        if (j) {
            const char *tok = j_get_str(j, "token");
            if (tok) {
                char token[TOKEN_MAX];
                str_cpy(token, sizeof token, tok);
                g_app.needs_mfa = false;
                started = start_session(token);
            } else if (j_get_str(j, "ticket")) {
                j_copy_str(j, "ticket", g_app.mfa_ticket, sizeof g_app.mfa_ticket);
                g_app.needs_mfa = true;
                g_app.connecting = false;
                str_cpy(g_app.error, sizeof g_app.error,
                        "Two-factor authentication required");
            } else {
                g_app.connecting = false;
                str_cpy(g_app.error, sizeof g_app.error,
                        j_get_str(j, "captcha_key")
                            ? "Captcha required - please use a token instead"
                            : "Login failed (check email/password)");
            }
            cJSON_Delete(j);
        }
    }
    if (!ok) {
        g_app.connecting = false;
        str_cpy(g_app.error, sizeof g_app.error, "Login request failed");
    }
    http_response_free(&r);

    free(job);
    return (void *)(intptr_t)started;
}

bool discord_login_credentials(const char *email, const char *password,
                              const char *mfa_code) {
    if (!email || !email[0] || !password) return false;
    if (g_app.connecting || g_app.logged_in) return true; /* already busy */

    CredentialJob *job = calloc(1, sizeof *job);
    if (!job) return false;
    str_cpy(job->email, sizeof job->email, email);
    str_cpy(job->password, sizeof job->password, password);
    str_cpy(job->mfa, sizeof job->mfa, mfa_code ? mfa_code : "");

    g_app.error[0] = '\0';
    g_app.connecting = true;
    str_cpy(g_app.status_text, sizeof g_app.status_text, "Signing in...");

    pthread_t thread;
    if (pthread_create(&thread, NULL, credential_thread, job) != 0) {
        str_cpy(g_app.error, sizeof g_app.error, "Failed to start login thread");
        g_app.connecting = false;
        free(job);
        return false;
    }
    pthread_detach(thread);
    return true;
}

void discord_shutdown(void) {
    g_stop = true;
    /* The network thread is detached and owns its own resources; give it a
     * moment to notice the flag, then return. It is not joined on purpose: a
     * blocked HTTPS request could otherwise delay quitting for seconds. */
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL);
    g_running = false;
}

bool discord_running(void) { return g_running; }
