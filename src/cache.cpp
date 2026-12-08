/*
 * cache.c - the guild and channel lists, kept on disk between runs.
 *
 * See cache.h for why this exists. The file is JSON so a stale or half-written
 * cache is simply not parsed instead of being misread, and it is written to a
 * temporary name and renamed, so a crash in the middle leaves the previous one
 * whole.
 */
#include "cache.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.hpp"
#include "json.hpp"
#include "profile.hpp"
#include "state.hpp"
#include "util.hpp"

#define CACHE_VERSION 1

void cache_path(const char *user_id, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!user_id || !user_id[0]) return;
    /* The id is digits in practice; anything else is sanitised so a stray
     * character cannot walk out of the directory. */
    char safe[64];
    size_t o = 0;
    for (const char *p = user_id; *p && o + 1 < sizeof safe; p++)
        if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') ||
            (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-')
            safe[o++] = *p;
    safe[o] = '\0';
    if (!safe[0]) return;
    char dir[512];
    profile_config_dir(dir, sizeof dir);
    snprintf(out, out_sz, "%s/cache-%s.json", dir, safe);
}

/* ---- reading ------------------------------------------------------------- */

typedef struct {
    int guilds;   /* how many guilds were added */
    int channels;
} LoadCounts;

static bool read_whole(const char *path, char **out) {
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long len = ftell(f);
    if (len < 0 || len > 16 * 1024 * 1024) { fclose(f); return false; }
    rewind(f);
    char *buf = static_cast<char*>(malloc((size_t)len + 1));
    if (!buf) { fclose(f); return false; }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    buf[got] = '\0';
    *out = buf;
    return true;
}

int cache_load(const char *user_id) {
    char path[640];
    cache_path(user_id, path, sizeof path);
    if (!path[0]) return 0;

    char *text = NULL;
    if (!read_whole(path, &text)) return 0;
    cJSON *root = cJSON_Parse(text);
    free(text);
    if (!root) {
        fprintf(stderr, "claycord: cache %s is not valid JSON, ignoring it\n", path);
        return 0;
    }
    long version = j_get_int(root, "version", 0);
    cJSON *guilds = cJSON_GetObjectItemCaseSensitive(root, "guilds");
    if (version != CACHE_VERSION || !cJSON_IsArray(guilds)) {
        cJSON_Delete(root);
        return 0;
    }

    int added = 0, channels = 0;
    int n = cJSON_GetArraySize(guilds);
    for (int i = 0; i < n; i++) {
        cJSON *g = cJSON_GetArrayItem(guilds, i);
        char id[32], name[USERNAME_MAX], icon[128];
        j_copy_str(g, "id", id, sizeof id);
        if (!id[0]) continue;
        j_copy_str(g, "name", name, sizeof name);
        j_copy_str(g, "icon", icon, sizeof icon);
        bool is_dm = j_get_bool(g, "dm", false);
        state_add_guild(id, name, is_dm);
        if (icon[0]) state_set_guild_icon(id, icon);
        added++;

        cJSON *chans = cJSON_GetObjectItemCaseSensitive(g, "channels");
        if (!cJSON_IsArray(chans)) continue;
        int cn = cJSON_GetArraySize(chans);
        for (int k = 0; k < cn; k++) {
            cJSON *c = cJSON_GetArrayItem(chans, k);
            char cid[32], cname[USERNAME_MAX], topic[1024], last[32];
            j_copy_str(c, "id", cid, sizeof cid);
            if (!cid[0]) continue;
            j_copy_str(c, "name", cname, sizeof cname);
            j_copy_str(c, "topic", topic, sizeof topic);
            j_copy_str(c, "last", last, sizeof last);
            int type = (int)j_get_int(c, "type", 0);
            state_add_channel(id, cid, cname, type, topic);
            if (last[0]) state_set_channel_last_message(cid, last);
            channels++;
        }
    }
    cJSON_Delete(root);
    fprintf(stderr, "claycord: cache %s -> %d guilds, %d channels\n", path, added,
            channels);
    return added;
}

/* ---- writing ------------------------------------------------------------- */

typedef struct {
    cJSON *guilds;
} SaveCtx;

static void save_guild(const Guild *g, size_t index, void *userdata) {
    (void)index;
    SaveCtx *ctx = static_cast<SaveCtx *>(userdata);
    cJSON *o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "id", g->id);
    cJSON_AddStringToObject(o, "name", g->name);
    if (g->icon[0]) cJSON_AddStringToObject(o, "icon", g->icon);
    if (g->is_dm) cJSON_AddBoolToObject(o, "dm", true);

    cJSON *chans = cJSON_CreateArray();
    if (chans) {
        for (size_t k = 0; k < g->channels.count; k++) {
            const Channel *c = &g->channels.items[k];
            cJSON *co = cJSON_CreateObject();
            if (!co) continue;
            cJSON_AddStringToObject(co, "id", c->id);
            cJSON_AddStringToObject(co, "name", c->name);
            if (c->type) cJSON_AddNumberToObject(co, "type", c->type);
            if (c->topic[0]) cJSON_AddStringToObject(co, "topic", c->topic);
            if (c->last_message_id[0])
                cJSON_AddStringToObject(co, "last", c->last_message_id);
            cJSON_AddItemToArray(chans, co);
        }
        cJSON_AddItemToObject(o, "channels", chans);
    }
    cJSON_AddItemToArray(ctx->guilds, o);
}

bool cache_save(const char *user_id) {
    char path[640];
    cache_path(user_id, path, sizeof path);
    if (!path[0]) return false;

    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddNumberToObject(root, "version", CACHE_VERSION);
    SaveCtx ctx = {cJSON_CreateArray()};
    if (!ctx.guilds) { cJSON_Delete(root); return false; }
    state_for_each_guild(save_guild, &ctx);
    cJSON_AddItemToObject(root, "guilds", ctx.guilds);

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return false;

    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    bool ok = false;
    if (f) {
        size_t len = strlen(text), wrote = fwrite(text, 1, len, f);
        if (fflush(f) != 0) wrote = 0;
        if (fclose(f) != 0) wrote = 0;
        if (wrote == len) ok = rename(tmp, path) == 0;
        if (!ok) unlink(tmp);
    }
    free(text);
    if (ok)
        fprintf(stderr, "claycord: cache written to %s\n", path);
    return ok;
}

/* ---- self-test ----------------------------------------------------------- */

/* Uses a throwaway config dir, an empty model, and puts everything back: the
 * point is the file format and the path, not the network. */
bool cache_selftest(void) {
    char dir[] = "/tmp/claycord-cache-XXXXXX";
    if (!mkdtemp(dir)) {
        fprintf(stderr, "cache: could not make a temporary directory\n");
        return false;
    }
    const char *old = getenv("CLAYCORD_CONFIG_DIR");
    char old_copy[512] = "";
    if (old) str_cpy(old_copy, sizeof old_copy, old);
    setenv("CLAYCORD_CONFIG_DIR", dir, 1);

    bool ok = true;
    state_clear();

    char path[640];
    cache_path("12345", path, sizeof path);
    if (!strstr(path, "cache-12345.json")) {
        fprintf(stderr, "cache: unexpected path %s\n", path);
        ok = false;
    }

    /* An empty model still writes a valid file. */
    if (!cache_save("12345")) {
        fprintf(stderr, "cache: could not write\n");
        ok = false;
    }
    if (cache_load("12345") != 0) {
        fprintf(stderr, "cache: an empty cache reported guilds\n");
        ok = false;
    }

    /* Now with something in the model. */
    state_add_guild("111", "Test Guild", false);
    state_set_guild_icon("111", "abc");
    state_add_channel("111", "222", "general", 0, "the topic");
    state_set_channel_last_message("222", "999");
    if (!cache_save("12345")) {
        fprintf(stderr, "cache: could not write the guild list\n");
        ok = false;
    }
    state_clear();
    int n = cache_load("12345");
    if (n != 1 || state_guild_count() != 1) {
        fprintf(stderr, "cache: loaded %d guilds, model has %zu\n", n,
                state_guild_count());
        ok = false;
    }
    if (state_selected_channel_count() != 1) {
        fprintf(stderr, "cache: the channel did not come back\n");
        ok = false;
    }
    char topic[64] = "";
    state_selected_channel_info(NULL, 0, topic, sizeof topic);
    if (strcmp(topic, "the topic") != 0) {
        fprintf(stderr, "cache: the topic came back as \"%s\"\n", topic);
        ok = false;
    }

    /* A garbage file is ignored, not obeyed. */
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs("{not json", f);
        fclose(f);
    }
    state_clear();
    if (cache_load("12345") != 0) {
        fprintf(stderr, "cache: a broken file was loaded\n");
        ok = false;
    }

    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0) { /* nothing useful to do */ }
    if (old_copy[0]) setenv("CLAYCORD_CONFIG_DIR", old_copy, 1);
    else unsetenv("CLAYCORD_CONFIG_DIR");
    state_clear();
    if (ok)
        printf("cache self-test: ok (path, save, load, broken file)\n");
    return ok;
}
