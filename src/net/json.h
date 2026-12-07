/*
 * json.h - thin, null-safe wrappers around cJSON for Discord payloads.
 */
#ifndef CLAYCORD_JSON_H
#define CLAYCORD_JSON_H

#include "cJSON.h"

#include <stdbool.h>
#include <stddef.h>

/* Return the raw cJSON string pointer for obj.key, or NULL if missing. */
const char *j_get_str(const cJSON *obj, const char *key);

/* Copy obj.key (a string) into out (always NUL terminated). */
void j_copy_str(const cJSON *obj, const char *key, char *out, size_t out_sz);

/* Like j_get_str but for a nested object: obj.key.sub. */
const char *j_get_str_path(const cJSON *obj, const char *key, const char *sub);

/* Checks the wrappers against a small document (run by --self-test). */
bool json_selftest(void);

long j_get_int(const cJSON *obj, const char *key, long def);
bool j_get_bool(const cJSON *obj, const char *key, bool def);

#endif /* CLAYCORD_JSON_H */
