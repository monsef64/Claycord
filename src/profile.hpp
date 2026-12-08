/*
 * profile.h - saved logins, encrypted at rest.
 *
 * Nobody wants to paste a token every time. Claycord keeps a small list of
 * "profiles" - the name the account answered with, and the token - in one file
 * under the user's config directory, and offers them on the login screen.
 *
 * The token is encrypted with AES-256-GCM before it is written. The key is
 * derived from the machine (host name, user id) and, if `CLAYCORD_PROFILE_KEY`
 * is set, from that too. Be clear about what that buys: the file cannot be read
 * by copying it to another machine, by another user, or by anything that merely
 * opens it, and the file is 0600. It is *not* protection against code running
 * as you - such code can derive the same key. Set CLAYCORD_PROFILE_KEY if you
 * want the extra step of a secret that is not on the disk.
 */
#ifndef CLAYCORD_PROFILE_H
#define CLAYCORD_PROFILE_H

#include <stdbool.h>
#include <stddef.h>

#include "config.hpp"

#define PROFILE_MAX 8

typedef struct {
    char name[USERNAME_MAX];  /* whatever the account called itself */
    char token[TOKEN_MAX];    /* decrypted, in memory only */
} Profile;

/* Path of the store; CLAYCORD_CONFIG_DIR overrides the directory (tests). */
const char *profile_path(void);

/* The directory those files live in ($CLAYCORD_CONFIG_DIR, or
 * ~/.config/claycord). The guild cache uses the same place. */
void profile_config_dir(char *out, size_t n);

/* Decrypt and return every saved profile. Returns the count, 0 when there is
 * nothing saved (or the file cannot be read/decrypted). */
int profile_load_all(Profile *out, int max);

/* Save `token` under `name`, replacing any saved profile with that name.
 * Returns false when the file could not be written. */
bool profile_save(const char *name, const char *token);

/* Drop the profile with this name. */
bool profile_forget(const char *name);

/* Round trip in a temporary directory: save, load, check the token is not on
 * the disk in the clear, forget. */
bool profile_selftest(void);

#endif /* CLAYCORD_PROFILE_H */
