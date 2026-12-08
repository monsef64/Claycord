/*
 * bidi.h - right-to-left text: paragraph direction, Arabic joining, and the
 * visual reordering of a line, without a Unicode library.
 *
 * FriBidi and HarfBuzz are the right tools for this, and the build uses them
 * when they are installed (see Makefile HARFBUZZ=1). This is the fallback for
 * a plain build: enough of UAX#9 to put Arabic and Hebrew in the order a
 * reader expects, and enough of the Arabic joining rules to pick the
 * isolated/initial/medial/final form of a letter (via the Unicode presentation
 * forms the fonts already carry) so "مرحبا" is one joined word instead of five
 * loose glyphs.
 *
 * It is deliberately a subset: numbers keep their own direction, Latin runs
 * inside Arabic are laid out left to right in the right place, and punctuation
 * between two Arabic words belongs to the Arabic.
 */
#ifndef CLAYCORD_BIDI_H
#define CLAYCORD_BIDI_H

#include <stdbool.h>
#include <stdint.h>

/* True for a code point that is written right to left (Hebrew, Arabic, and
 * the Arabic supplement/presentation blocks). */
bool bidi_is_rtl(uint32_t cp);

/* Direction of a paragraph: the first strong (letters, not digits or
 * punctuation) character decides, exactly as a browser does it. No strong
 * character at all means left to right. */
bool bidi_paragraph_rtl(const char *utf8, int len);

/* Replace Arabic letters with their joined presentation forms, in place, in
 * logical order, and fold lam + alef into the lam-alef ligature (which is one
 * glyph, not two). Text with no Arabic is left untouched. */
void bidi_shape_arabic(uint32_t *cp, int n);

/* Reorder a paragraph into visual order for drawing: `out` holds the code
 * points in the order they should be painted left to right, and `rtl` (may be
 * NULL) says, per position, whether that character came from a right-to-left
 * run - which is what tells a caller to lay it out from the right. Returns the
 * number of code points written, or 0 when `out` is too small. */
int bidi_visual_order(const uint32_t *in, int n, bool base_rtl,
                      uint32_t *out, bool *rtl, int cap);

#endif /* CLAYCORD_BIDI_H */
