/*
 * theme.c - the palettes, and the light/dark cross-fade.
 *
 * Two things live here. First the palettes: `dark` is Discord's own look with
 * blurple #5865f2, `light` is the mirrored day palette, and graphite / mono /
 * midnight are the older neutral variants. Second the transition: theme_color()
 * never returns a palette entry directly, it returns the current interpolation
 * between "what was on screen" and "what the user just picked", so a switch can
 * be animated. theme_advance() moves that interpolation on; the UI uses the
 * circular reveal (and theme_complete_transition()) instead, but the cross-fade
 * remains the fallback. A switch is never a hard flash.
 *
 * `system` is resolved by asking the desktop (GNOME's color-scheme, then
 * GTK_THEME, then whatever is available) and is re-resolved every time the
 * theme is set, so plugging a laptop into a dark-mode monitor behaves.
 */
#define _GNU_SOURCE   /* strcasestr */
#include "theme.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct Palette {
    const char *name;
    const char *description;
    Color colors[T_COUNT];
} Palette;

/* Neutral greys, muted slate accent. */
static const Palette PAL_GRAPHITE = {
    "graphite", "neutral dark grey, muted slate accent",
    {
        [T_BG_APP]      = {30, 30, 32, 255},
        [T_BG_RAIL]     = {24, 24, 26, 255},
        [T_BG_SIDEBAR]  = {36, 36, 39, 255},
        [T_BG_CHAT]     = {42, 42, 45, 255},
        [T_BG_INPUT]    = {32, 32, 35, 255},
        [T_BG_COMPOSER] = {56, 56, 61, 255},
        [T_BG_HOVER]    = {52, 52, 57, 255},
        [T_BG_ACTIVE]   = {62, 62, 68, 255},
        [T_BG_MODAL]    = {20, 20, 22, 255},
        [T_ACCENT]      = {92, 100, 130, 255},
        [T_ACCENT_SOFT] = {76, 83, 108, 255},
        [T_ACCENT_HOVER]= {108, 117, 148, 255},
        [T_TEXT_NORMAL] = {216, 216, 219, 255},
        [T_TEXT_MUTED]  = {142, 142, 148, 255},
        [T_TEXT_BRIGHT] = {255, 255, 255, 255},
        [T_TEXT_ACCENT] = {255, 255, 255, 255},
        [T_DIVIDER]     = {56, 56, 61, 255},
        [T_RED]         = {210, 80, 82, 255},
        [T_GREEN]       = {84, 166, 124, 255},
        [T_ON_ACCENT]   = {255, 255, 255, 255},
    }
};

/* No chroma at all: a light-grey accent, grey text. */
static const Palette PAL_MONO = {
    "mono", "no colour at all, greys and a light accent",
    {
        [T_BG_APP]      = {28, 28, 28, 255},
        [T_BG_RAIL]     = {22, 22, 22, 255},
        [T_BG_SIDEBAR]  = {34, 34, 34, 255},
        [T_BG_CHAT]     = {40, 40, 40, 255},
        [T_BG_INPUT]    = {30, 30, 30, 255},
        [T_BG_COMPOSER] = {54, 54, 54, 255},
        [T_BG_HOVER]    = {50, 50, 50, 255},
        [T_BG_ACTIVE]   = {60, 60, 60, 255},
        [T_BG_MODAL]    = {18, 18, 18, 255},
        [T_ACCENT]      = {150, 150, 154, 255},
        [T_ACCENT_SOFT] = {132, 132, 136, 255},
        [T_ACCENT_HOVER]= {178, 178, 182, 255},
        [T_TEXT_NORMAL] = {220, 220, 220, 255},
        [T_TEXT_MUTED]  = {140, 140, 140, 255},
        [T_TEXT_BRIGHT] = {255, 255, 255, 255},
        [T_TEXT_ACCENT] = {20, 20, 20, 255},
        [T_DIVIDER]     = {54, 54, 54, 255},
        [T_RED]         = {205, 80, 80, 255},
        [T_GREEN]       = {100, 170, 120, 255},
        [T_ON_ACCENT]   = {255, 255, 255, 255},
    }
};

/* Cool blue-grey surfaces, accent as far from neon as a blue can get. */
static const Palette PAL_MIDNIGHT = {
    "midnight", "cool blue-grey surfaces, soft steel accent",
    {
        [T_BG_APP]      = {20, 22, 27, 255},
        [T_BG_RAIL]     = {16, 18, 22, 255},
        [T_BG_SIDEBAR]  = {27, 30, 37, 255},
        [T_BG_CHAT]     = {33, 36, 44, 255},
        [T_BG_INPUT]    = {24, 27, 33, 255},
        [T_BG_COMPOSER] = {47, 51, 62, 255},
        [T_BG_HOVER]    = {40, 44, 54, 255},
        [T_BG_ACTIVE]   = {50, 55, 67, 255},
        [T_BG_MODAL]    = {13, 15, 19, 255},
        [T_ACCENT]      = {88, 110, 160, 255},
        [T_ACCENT_SOFT] = {74, 94, 138, 255},
        [T_ACCENT_HOVER]= {104, 128, 182, 255},
        [T_TEXT_NORMAL] = {214, 220, 229, 255},
        [T_TEXT_MUTED]  = {136, 144, 159, 255},
        [T_TEXT_BRIGHT] = {255, 255, 255, 255},
        [T_TEXT_ACCENT] = {255, 255, 255, 255},
        [T_DIVIDER]     = {42, 46, 56, 255},
        [T_RED]         = {208, 84, 88, 255},
        [T_GREEN]       = {82, 162, 124, 255},
        [T_ON_ACCENT]   = {255, 255, 255, 255},
    }
};

/* Discord's own palette, blurple and all. */
static const Palette PAL_DISCORD = {
    "discord", "Discord's dark palette with blurple accents",
    {
        [T_BG_APP]      = {30, 31, 34, 255},
        [T_BG_RAIL]     = {30, 31, 34, 255},
        [T_BG_SIDEBAR]  = {43, 45, 49, 255},
        [T_BG_CHAT]     = {49, 51, 56, 255},
        [T_BG_INPUT]    = {38, 40, 43, 255},
        [T_BG_COMPOSER] = {56, 58, 64, 255},
        [T_BG_HOVER]    = {60, 63, 69, 255},
        [T_BG_ACTIVE]   = {74, 78, 86, 255},
        [T_BG_MODAL]    = {17, 18, 20, 255},
        [T_ACCENT]      = {88, 101, 242, 255},
        [T_ACCENT_SOFT] = {78, 89, 215, 255},
        [T_ACCENT_HOVER]= {104, 116, 245, 255},
        [T_TEXT_NORMAL] = {219, 222, 225, 255},
        [T_TEXT_MUTED]  = {128, 132, 142, 255},
        [T_TEXT_BRIGHT] = {255, 255, 255, 255},
        [T_TEXT_ACCENT] = {255, 255, 255, 255},
        [T_DIVIDER]     = {60, 63, 69, 255},
        [T_RED]         = {242, 63, 67, 255},
        [T_GREEN]       = {67, 181, 129, 255},
        [T_ON_ACCENT]   = {255, 255, 255, 255},
    }
};

/* Discord's day palette: white chat, grey chrome, the same blurple. */
static const Palette PAL_LIGHT = {
    "light", "Discord's light palette, dark text on white",
    {
        [T_BG_APP]      = {255, 255, 255, 255},
        [T_BG_RAIL]     = {229, 232, 236, 255},
        [T_BG_SIDEBAR]  = {242, 243, 245, 255},
        [T_BG_CHAT]     = {255, 255, 255, 255},
        [T_BG_INPUT]    = {235, 237, 240, 255},
        [T_BG_COMPOSER] = {235, 237, 240, 255},
        [T_BG_HOVER]    = {226, 229, 233, 255},
        [T_BG_ACTIVE]   = {211, 215, 221, 255},
        [T_BG_MODAL]    = {255, 255, 255, 255},
        [T_ACCENT]      = {88, 101, 242, 255},
        [T_ACCENT_SOFT] = {71, 82, 196, 255},
        [T_ACCENT_HOVER]= {104, 116, 245, 255},
        [T_TEXT_NORMAL] = {49, 51, 56, 255},
        [T_TEXT_MUTED]  = {94, 99, 110, 255},
        [T_TEXT_BRIGHT] = {6, 6, 7, 255},
        [T_TEXT_ACCENT] = {255, 255, 255, 255},
        [T_DIVIDER]     = {220, 223, 228, 255},
        [T_RED]         = {214, 40, 44, 255},
        [T_GREEN]       = {36, 128, 77, 255},
        [T_ON_ACCENT]   = {255, 255, 255, 255},
    }
};

static const Palette *const PALETTES[] = {
    &PAL_DISCORD, &PAL_LIGHT, &PAL_GRAPHITE, &PAL_MONO, &PAL_MIDNIGHT,
};
#define PALETTE_COUNT (sizeof PALETTES / sizeof PALETTES[0])

/* ---- light / dark / system ---------------------------------------------- */

/* How long a palette switch takes. Long enough to see, short enough that it
 * never feels like the UI is stuck. */
#define THEME_FADE_SECONDS 0.22f

static const Palette *g_active = &PAL_DISCORD;   /* the palette we are heading for */
static char g_mode[16] = "dark";                 /* what the user picked */

/* Interpolation state: cur goes from -> to over t in [0,1]. */
static bool g_explicit;   /* set by --theme / CLAYCORD_THEME */
static Color g_cur[T_COUNT];
static Color g_from[T_COUNT];
static Color g_to[T_COUNT];
static float g_t = 1.0f;
static bool g_cur_init;

static Color lerp_color(Color a, Color b, float t) {
    Color out;
    out.r = (unsigned char)((float)a.r + ((float)b.r - (float)a.r) * t + 0.5f);
    out.g = (unsigned char)((float)a.g + ((float)b.g - (float)a.g) * t + 0.5f);
    out.b = (unsigned char)((float)a.b + ((float)b.b - (float)a.b) * t + 0.5f);
    out.a = (unsigned char)((float)a.a + ((float)b.a - (float)a.a) * t + 0.5f);
    return out;
}

static void snap_to(const Palette *p) {
    for (int i = 0; i < T_COUNT; i++) {
        g_cur[i] = g_from[i] = g_to[i] = p->colors[i];
    }
    g_t = 1.0f;
    g_cur_init = true;
}

/* Ask the desktop whether it is in dark mode. GNOME answers via gsettings;
 * GTK_THEME covers XFCE/MATE/anything GTK; COLORFGBG comes from terminals.
 * CLAYCORD_SYSTEM_THEME overrides everything, which is what the tests use. */
static bool system_prefers_dark(void) {
    const char *forced = getenv("CLAYCORD_SYSTEM_THEME");
    if (forced && forced[0]) return strcasecmp(forced, "light") != 0;

    const char *gtk = getenv("GTK_THEME");
    if (gtk && gtk[0]) return strcasestr(gtk, "dark") != NULL;

    FILE *f = popen("gsettings get org.gnome.desktop.interface color-scheme "
                    "2>/dev/null", "r");
    if (f) {
        char buf[128] = "";
        bool read_ok = fgets(buf, sizeof buf, f) != NULL;
        pclose(f);
        if (read_ok && strcasestr(buf, "dark")) return true;
        if (read_ok && strcasestr(buf, "light")) return false;
    }

    const char *fgbg = getenv("COLORFGBG");
    if (fgbg && fgbg[0]) {
        const char *last = strrchr(fgbg, ';');
        int bg = atoi(last ? last + 1 : fgbg);
        return bg >= 0 && bg < 8; /* dark background */
    }
    return true; /* Discord-like default */
}

static const Palette *palette_named(const char *name) {
    for (size_t i = 0; i < PALETTE_COUNT; i++)
        if (strcasecmp(PALETTES[i]->name, name) == 0) return PALETTES[i];
    return NULL;
}

/* ---- public API ---------------------------------------------------------- */

Color theme_color(enum ThemeSlot slot) {
    if (slot < 0 || slot >= T_COUNT) {
        Color none = { 255, 0, 255, 255 };
        return none;
    }
    return g_cur[slot];
}

const char *theme_set(const char *name) {
    if (name && name[0]) g_explicit = true;
    if (!name || !name[0]) {
        if (!g_cur_init) snap_to(g_active);
        return g_active->name;
    }

    const Palette *want = NULL;
    if (strcasecmp(name, "system") == 0) {
        snprintf(g_mode, sizeof g_mode, "system");
        want = system_prefers_dark() ? &PAL_DISCORD : &PAL_LIGHT;
    } else if (strcasecmp(name, "dark") == 0) {
        snprintf(g_mode, sizeof g_mode, "dark");
        want = &PAL_DISCORD;
    } else if (strcasecmp(name, "light") == 0) {
        snprintf(g_mode, sizeof g_mode, "light");
        want = &PAL_LIGHT;
    } else {
        want = palette_named(name);
        if (want) snprintf(g_mode, sizeof g_mode, "%s", want->name);
    }
    if (!want) return NULL;

    if (!g_cur_init || g_active == want) {
        g_active = want;
        if (!g_cur_init) snap_to(want);
        return g_active->name;
    }

    /* Start (or restart) the fade from exactly what is on screen. */
    for (int i = 0; i < T_COUNT; i++) {
        g_from[i] = g_cur[i];
        g_to[i] = want->colors[i];
    }
    g_active = want;
    g_t = 0.0f;
    return g_active->name;
}

void theme_advance(float dt) {
    if (g_t >= 1.0f) return;
    if (dt <= 0.0f) return;
    g_t += dt / THEME_FADE_SECONDS;
    if (g_t > 1.0f) g_t = 1.0f;
    /* smoothstep: starts and ends gently, which reads as a fade rather than a
     * linear slide through muddy mid-tones. */
    float t = g_t * g_t * (3.0f - 2.0f * g_t);
    for (int i = 0; i < T_COUNT; i++) g_cur[i] = lerp_color(g_from[i], g_to[i], t);
    if (g_t >= 1.0f) {
        for (int i = 0; i < T_COUNT; i++) g_cur[i] = g_to[i];
    }
}

bool theme_transition_active(void) { return g_t < 1.0f; }

void theme_complete_transition(void) {
    if (g_t >= 1.0f) return;
    for (int i = 0; i < T_COUNT; i++) g_cur[i] = g_to[i];
    g_t = 1.0f;
}

bool theme_is_explicit(void) { return g_explicit; }

const char *theme_name(void) { return g_active->name; }
const char *theme_mode(void) { return g_mode; }

void theme_list(void) {
    for (size_t i = 0; i < PALETTE_COUNT; i++)
        printf("  %-9s %s\n", PALETTES[i]->name, PALETTES[i]->description);
    printf("  %-9s %s\n", "dark", "alias for discord");
    printf("  %-9s %s\n", "system", "follow the desktop's light/dark setting");
}

/* ---- preference file ----------------------------------------------------- */

static void pref_path(char *out, size_t n) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = ".";
    snprintf(out, n, "%s/.config/claycord/theme", home);
}

void theme_save_preference(void) {
    char path[512];
    pref_path(path, sizeof path);

    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; mkdir(dir, 0755); }

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", g_mode);
    fclose(f);
}

bool theme_load_preference(void) {
    char path[512];
    pref_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[32] = "";
    bool got = fgets(line, sizeof line, f) != NULL;
    fclose(f);
    if (!got) return false;
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = '\0';
    return line[0] && theme_set(line) != NULL;
}
