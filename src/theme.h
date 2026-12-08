/*
 * theme.h - the UI palette.
 *
 * Colours are resolved at runtime (not at compile time) so the whole look can
 * be switched with `--theme NAME` or CLAYCORD_THEME. config.h maps the
 * COLOR_* names onto theme_color(T_*), so UI code does not care which palette
 * is active.
 */
#ifndef CLAYCORD_THEME_H
#define CLAYCORD_THEME_H

#include <stdbool.h>

#include "gfx.h"

enum ThemeSlot {
    T_BG_APP,
    T_BG_RAIL,
    T_BG_SIDEBAR,
    T_BG_CHAT,
    T_BG_INPUT,
    T_BG_COMPOSER, /* the message box: always a shade off the chat pane, so an
                    * empty channel still shows where to type */
    T_BG_HOVER,
    T_BG_ACTIVE,
    T_BG_MODAL,
    T_ACCENT,
    T_ACCENT_SOFT,
    T_ACCENT_HOVER,
    T_TEXT_NORMAL,
    T_TEXT_MUTED,
    T_TEXT_BRIGHT,
    T_TEXT_ACCENT,
    T_DIVIDER,
    T_RED,
    T_GREEN,
    T_ON_ACCENT,   /* text drawn on an accent / coloured bubble: always light */
    T_COUNT
};

/* Colour of `slot` in the active palette. During a switch this is the
 * interpolated colour, so call it every frame instead of caching. */
Color theme_color(enum ThemeSlot slot);

/* Switch palette. Accepts a palette name, "dark" (Discord's own dark look),
 * "light", or "system" (ask the desktop which it prefers). The change is
 * animated by theme_advance() (cross-fade) and, in the UI, by the circular
 * reveal that composites the previous frame with the new palette. Returns the
 * canonical palette name, or NULL when `name` is unknown (nothing changes). */
const char *theme_set(const char *name);

/* Advance the light/dark cross-fade by `dt` seconds. Safe to call always. */
void theme_advance(float dt);

/* Snap straight to the target palette, skipping the rest of the cross-fade.
 * The UI's circular reveal uses this: it composites the previous frame with a
 * fully-new one, so the colours must not also be interpolating underneath. */
void theme_complete_transition(void);

/* Is a palette transition still running? */
bool theme_transition_active(void);

/* Name of the active palette, e.g. "discord" or "light". */
const char *theme_name(void);

/* The mode the user picked: "light", "dark" or "system". Differs from
 * theme_name() for "system", where it names what the desktop asked for. */
const char *theme_mode(void);

/* True when a palette was named explicitly (--theme / CLAYCORD_THEME), so the
 * saved preference must not override it. */
bool theme_is_explicit(void);

/* Remember / restore the choice in ~/.config/claycord/theme. */
void theme_save_preference(void);
bool theme_load_preference(void);

/* Print the available palette names on stdout, one per line. */
void theme_list(void);

#endif /* CLAYCORD_THEME_H */
