/*
 * font.h - text: TrueType loading, glyph atlas, shaping and drawing.
 *
 * Text goes through three stages:
 *
 *   1. bidi       - FriBidi puts the characters of a line into visual order
 *                   (Arabic reads right to left, numbers inside Arabic read
 *                   left to right);
 *   2. shaping    - HarfBuzz turns each run into glyph ids with advances, so
 *                   Arabic letters join and ligatures form;
 *   3. raster     - stb_truetype rasterises the glyph outline once per
 *                   (size, glyph) into a shared 8-bit atlas.
 *
 * Both libraries are optional at build time: without them the client still
 * draws Latin text, and says so once at startup (Arabic then appears as
 * isolated letters, which is wrong but visible). With them, Arabic renders the
 * way a browser does.
 */
#ifndef CLAYCORD_FONT_H
#define CLAYCORD_FONT_H

#include <stdbool.h>
#include <stddef.h>

#include "gfx.h"

/* Load the first usable font (CLAYCORD_FONT overrides). */
bool font_init(void);
const char *font_path(void);

/* True when HarfBuzz + FriBidi were compiled in, i.e. Arabic is shaped. */
bool font_shaping_available(void);

/* Metrics in pixels for a pixel size. */
float font_ascent(int px);
float font_descent(int px);
float font_line_height(int px);

/* Width of `s` (len bytes, -1 for NUL-terminated) shaped at `px`. */
float font_measure(int px, const char *s, int len);

/* Draw `s` with its left edge at x and its baseline at y. */
void font_draw(Surface *surf, float x, float baseline, int px, Color c,
               const char *s, int len);

/* Same, with synthetic bold/italic for Markdown. The face itself is a single
 * regular weight (carrying a bold face would double the atlas for one style),
 * so bold is a sub-pixel second pass and italic shears the glyph mask over the
 * baseline. Advances do not change, so wrapping stays exact. */
void font_draw_styled(Surface *surf, float x, float baseline, int px, Color c,
                      const char *s, int len, bool bold, bool italic);

/* Print, for `s`, the bidi runs and the shaped glyphs: direction, glyph ids
 * and advances. `--text-probe` uses it so CI (and a bug report) can show what
 * the text pipeline actually did instead of only a picture. Returns false when
 * the string could not be shaped. */
bool font_probe(const char *s, int px);

/* Counters for the self test / --font-stats. */
int font_cache_entries(void);
int font_atlas_height(void);

/* The glyph atlas and a counter that changes whenever a glyph is added to it.
 * The GPU renderer uploads it as one texture and watches the counter; the
 * software one reads the same bytes directly. */
void font_atlas_info(const unsigned char **pixels, int *w, int *h,
                     unsigned *generation);
bool font_selftest(void);

#endif /* CLAYCORD_FONT_H */
