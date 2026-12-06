/*
 * json.c - implementations of the cJSON wrappers declared in json.h.
 */
#include "json.h"
#include "util.h"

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
    return j_get_str(v, sub);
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
