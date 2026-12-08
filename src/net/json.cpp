/*
 * json.c - implementations of the cJSON wrappers declared in json.h.
 */
#include "json.hpp"
#include "util.hpp"

#include <stdio.h>
#include <string.h>

const char *j_get_str(const cJSON *obj, const char *key) {
    if (!obj) return NULL;
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return NULL;
}

void j_copy_str(const cJSON *obj, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    const char *s = j_get_str(obj, key);
    if (s) str_cpy(out, out_sz, s);
}

const char *j_get_str_path(const cJSON *obj, const char *key, const char *sub) {
    if (!obj) return NULL;
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v) return NULL;
    /* No `sub` means obj[key] itself is the string. (cJSON's lookup rejects a
     * NULL name, so delegating to j_get_str(v, NULL) always returned NULL -
     * which silently left DISCORD's /gateway response unread.) */
    if (!sub) return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
    return j_get_str(v, sub);
}

bool json_selftest(void) {
    const char *doc =
        "{\"url\":\"wss://gateway.example/?v=10\","
        "\"user\":{\"id\":\"1\",\"name\":\"ada\"},"
        "\"count\":7,\"flag\":true,\"nothing\":null}";
    cJSON *j = cJSON_Parse(doc);
    bool ok = true;
    if (!j) {
        fprintf(stderr, "json: could not parse a valid document\n");
        return false;
    }

    const char *url = j_get_str_path(j, "url", NULL);
    if (!url || strcmp(url, "wss://gateway.example/?v=10") != 0) {
        fprintf(stderr, "json: j_get_str_path(\"url\", NULL) = %s\n",
                url ? url : "(null)");
        ok = false;
    }
    const char *name = j_get_str_path(j, "user", "name");
    if (!name || strcmp(name, "ada") != 0) {
        fprintf(stderr, "json: j_get_str_path(\"user\", \"name\") = %s\n",
                name ? name : "(null)");
        ok = false;
    }
    if (j_get_str_path(j, "count", NULL) != NULL) {
        fprintf(stderr, "json: a number was returned as a string\n");
        ok = false;
    }
    if (j_get_str_path(j, "missing", NULL) != NULL) {
        fprintf(stderr, "json: a missing key produced a value\n");
        ok = false;
    }
    if (j_get_int(j, "count", -1) != 7 || j_get_bool(j, "flag", false) != true) {
        fprintf(stderr, "json: int/bool helpers are wrong\n");
        ok = false;
    }
    cJSON_Delete(j);

    if (ok) printf("json self-test: ok (str/path/int/bool)\n");
    return ok;
}

long j_get_int(const cJSON *obj, const char *key, long def) {
    if (!obj) return def;
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v && cJSON_IsNumber(v)) return (long)v->valuedouble;
    return def;
}

bool j_get_bool(const cJSON *obj, const char *key, bool def) {
    if (!obj) return def;
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v && cJSON_IsBool(v)) return cJSON_IsTrue(v);
    return def;
}
