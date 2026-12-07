/*
 * theme.c - the palettes.
 *
 * The default is deliberately neutral: grey surfaces with a muted slate accent.
 * Discord's own blurple (#5865f2) is available as `--theme discord`, but on a
 * full-window software-rendered UI a saturated blue everywhere (buttons, focus
 * rings, selected rows, links) reads as "the whole app is blue", so it is not
 * the default.
 */
#include "theme.h"

#include "nk_config.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef struct Palette {
    const char *name;
    const char *description;
    struct nk_color colors[T_COUNT];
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
    }
};

static const Palette *const PALETTES[] = {
    &PAL_GRAPHITE, &PAL_MONO, &PAL_MIDNIGHT, &PAL_DISCORD,
};
#define PALETTE_COUNT (sizeof PALETTES / sizeof PALETTES[0])

static const Palette *g_active = &PAL_GRAPHITE;

struct nk_color theme_color(enum ThemeSlot slot) {
    if (slot < 0 || slot >= T_COUNT) {
        struct nk_color none = { 255, 0, 255, 255 };
        return none;
    }
    return g_active->colors[slot];
}

const char *theme_set(const char *name) {
    if (!name || !name[0]) return g_active->name;

    for (size_t i = 0; i < PALETTE_COUNT; i++) {
        if (strcasecmp(PALETTES[i]->name, name) == 0) {
            g_active = PALETTES[i];
            return g_active->name;
        }
    }
    return NULL;
}

const char *theme_name(void) { return g_active->name; }

void theme_list(void) {
    for (size_t i = 0; i < PALETTE_COUNT; i++)
        printf("  %-9s %s\n", PALETTES[i]->name, PALETTES[i]->description);
}
