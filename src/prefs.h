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

/* ---- renderer ------------------------------------------------------------
 * Which path puts the frame on screen. CPU is the default: the software
 * rasteriser is the one that works on every X server and it is fast enough to
 * hold 60 fps, and it does not depend on a driver deciding to block. GPU hands
 * the finished frame to OpenGL as one texture upload instead. The choice is
 * read at startup, so switching it takes effect on the next launch. */
bool prefs_renderer_gpu(void);
void prefs_set_renderer_gpu(bool gpu);

/* ---- GIF favourites ------------------------------------------------------
 * The GIF panel is a small drawer of the pictures somebody actually uses. There
 * is no Tenor key to ship, so a favourite is a GIF that was already on screen:
 * right click it, "Save to GIF Favourites", and it is here next time. One URL
 * per line in <config>/gifs, newest first. */
#define PREFS_GIF_MAX 24

void prefs_gifs_load(void);
int prefs_gif_count(void);
const char *prefs_gif(int index);
/* Newest first, no duplicates, capped at PREFS_GIF_MAX. Returns false when the
 * URL was not worth keeping (empty, not http(s)) or the list could not be
 * written. */
bool prefs_gif_add(const char *url);
bool prefs_gif_contains(const char *url);

#endif /* CLAYCORD_PREFS_H */
