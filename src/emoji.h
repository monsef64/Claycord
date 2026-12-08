/*
 * emoji.h - emoji pictures, so a message does not read as a row of boxes.
 *
 * Two kinds have to work:
 *
 *   custom   Discord writes its own emoji into the text as <:name:id> (or
 *            <a:name:id> for animated ones). The picture lives on the CDN at
 *            /emojis/<id>.png, so the text is rewritten once, when the message
 *            arrives, into a private-use code point (U+E000+n) that names a
 *            slot in the emoji table. From then on the text pipeline treats it
 *            like any other character: it measures as one emoji and draws as
 *            one picture. The picture itself comes from the image cache the
 *            avatars already use, through the provider registered by the UI -
 *            this file does no networking and holds no lock the UI could block
 *            on.
 *
 *   unicode  😀 and friends are ordinary code points in the text, and the
 *            primary face (DejaVu, whatever CLAYCORD_FONT points at) has no
 *            glyph for them. We carry our own decoder for the bitmap (CBDT)
 *            table of a colour emoji font - Noto Color Emoji and friends -
 *            pull the PNG out for the code point, and scale it to the size the
 *            text is drawn at, once, into a small cache.
 *
 * Both are optional. With no colour emoji font and no CDN the client still lays
 * the text out correctly; it just does not draw a picture, and says so once.
 */
#ifndef CLAYCORD_EMOJI_H
#define CLAYCORD_EMOJI_H

#include <stdbool.h>
#include <stdint.h>

/* A decoded emoji picture: RGBA8, top row first. Not owned by the caller. */
typedef struct EmojiPixels {
    const unsigned char *rgba;
    int w, h;
} EmojiPixels;

/* Custom emoji pictures, supplied by the UI (it owns the image cache).
 * `url` is the full CDN URL. Returns false while the picture is still being
 * fetched, which is the normal answer for the first frame or two. */
typedef bool (*EmojiImageFn)(const char *url, EmojiPixels *out);
void emoji_set_image_provider(EmojiImageFn fn);

/* Load a colour emoji font. `path` may be NULL: a short list of the usual
 * locations is tried. Returns true when a CBDT font was found and parsed. */
bool emoji_init(const char *path);
const char *emoji_font_path(void);
bool emoji_available(void);

/* True when the loaded colour font can actually draw `cp` (a cmap hit, not a
 * range guess). False with no emoji font. */
bool emoji_font_has(uint32_t cp);

/* Fill `out` with the emoji this machine can draw, in a sensible order, and
 * return how many were written. 2048 is a comfortable cap. */
int emoji_unicode_list(uint32_t *out, int cap);

/* Should this code point be drawn as a picture? */
bool emoji_has_picture(uint32_t cp);

/* True for a rewritten custom emoji (U+E000..U+E000+EMOJI_CUSTOM_MAX). */
bool emoji_is_custom(uint32_t cp);

/* Decode (once) the picture for `cp` at `px` pixels. NULL when there is none -
 * missing font, missing picture, or a slot that has not downloaded yet. */
bool emoji_pixels(uint32_t cp, int px, EmojiPixels *out);

/* How wide one emoji draws, in pixels. */
float emoji_advance(int px);

/* Rewrite <:name:id> / <a:name:id> in `in` into private-use code points.
 * Writes at most `outcap` bytes to `out` (NUL-terminated) and returns the
 * number of bytes written. Text without custom emoji is copied unchanged, and
 * text that is already rewritten passes through as it is. */
int emoji_rewrite(const char *in, char *out, int outcap);

/* Count of distinct custom emoji seen so far (for --self-test). */
int emoji_custom_count(void);

/* Round trip: rewrite, measure a placeholder, decode one picture. */
bool emoji_selftest(void);

#endif /* CLAYCORD_EMOJI_H */
