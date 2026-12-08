/*
 * prefs.h - the small preferences that are not the theme.
 *
 * One file per preference under ~/.config/claycord (theme is the other one),
 * because these are choices a person makes once and expects to survive a
 * restart. Keeping them apart from the saved logins means the ui can read them
 * before anything is decrypted.
 *
 * The first one is what a name means. Discord users have two: the account name
 * ("amal_97", the handle) and the display name ("Amal"), which is what the real
 * client shows everywhere. Claycord shows the display name by default and can
 * be switched back to handles from the settings sheet.
 */
#ifndef CLAYCORD_PREFS_H
#define CLAYCORD_PREFS_H

#include <stdbool.h>
#include <stddef.h>

/* Read both preferences from disk. Called once at startup; a missing file
 * simply leaves the defaults in place. */
void prefs_load(void);

/* Show display names (global_name) rather than account usernames. Default on. */
bool prefs_display_names(void);
void prefs_set_display_names(bool on);

/* The name to draw for a person or DM: `display` when display names are on and
 * there is one, `username` otherwise, and whichever of the two is non-empty as
 * a last resort. Both may be NULL. */
const char *prefs_person_name(const char *display, const char *username);

#endif /* CLAYCORD_PREFS_H */
