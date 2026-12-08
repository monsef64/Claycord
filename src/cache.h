/*
 * cache.h - the guild and channel lists, kept on disk between runs.
 *
 * Discord answers "who am I" first, and only then do the guild list and the DM
 * list arrive over REST - a round trip each, and only after the gateway has
 * said READY. Until that finishes the rail is empty and the window looks logged
 * out. So the lists are written to a file after they land, and read back the
 * moment the token is accepted: the rail and the sidebar are populated from the
 * previous run while the fresh data is still on the way, and the REST answer
 * then corrects them (state_add_guild()/state_add_channel() are add-or-get by
 * id, so a cached guild that changed its name is updated in place, and one that
 * was left stays until the next save).
 *
 * One file per account, next to the saved logins, in plain text: guild and
 * channel names are not secrets (the token is, and stays in the encrypted
 * store). A cache that cannot be read is ignored - the client then behaves as
 * it did before this file existed.
 */
#ifndef CLAYCORD_CACHE_H
#define CLAYCORD_CACHE_H

#include <stdbool.h>
#include <stddef.h>

/* Where the cache for `user_id` lives ("" when there is no user id yet). */
void cache_path(const char *user_id, char *out, size_t out_sz);

/* Read the cache into the model. Returns the number of guilds it added (0 when
 * there is no cache yet, or it cannot be read). */
int cache_load(const char *user_id);

/* Write the model out. Atomic: a temporary file is renamed over the old one, so
 * a crash mid-write leaves the previous cache intact. */
bool cache_save(const char *user_id);

/* Round trip in a temporary config dir: save an empty model, read it back and
 * check the file is valid JSON. Leaves the model as it found it. */
bool cache_selftest(void);

#endif /* CLAYCORD_CACHE_H */
