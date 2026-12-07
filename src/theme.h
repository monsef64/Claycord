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

/* Declared incomplete: only the UI (which includes Nuklear) needs the layout of
 * a colour, but every file may include config.h. */
struct nk_color;

enum ThemeSlot {
    T_BG_APP,
    T_BG_RAIL,
    T_BG_SIDEBAR,
    T_BG_CHAT,
    T_BG_INPUT,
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
    T_COUNT
};

/* Colour of `slot` in the active palette. */
struct nk_color theme_color(enum ThemeSlot slot);

/* Switch palette. Returns the canonical name, or NULL when `name` is unknown
 * (the active palette is left untouched). */
const char *theme_set(const char *name);

/* Name of the active palette, e.g. "graphite". */
const char *theme_name(void);

/* Print the available palette names on stdout, one per line. */
void theme_list(void);

#endif /* CLAYCORD_THEME_H */
