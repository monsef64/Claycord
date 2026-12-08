/*
 * Claycord - a native Discord client written in C++.
 *
 * text.hpp - the little bits of text handling the engine has to do before the
 * UI sees a string. Rendering itself belongs to Slint: it measures, wraps,
 * shapes and colours its own text, including right-to-left runs and colour
 * emoji, so there is no font or layout code here.
 *
 * What is left is the one rewrite Discord needs: message bodies carry custom
 * emoji as `<:name:id>` (and animated ones as `<a:name:id>`), which is markup,
 * not text.
 */
#ifndef CLAYCORD_TEXT_H
#define CLAYCORD_TEXT_H

/* Rewrite every `<:name:id>` / `<a:name:id>` token in `in` to `:name:`, which is
 * what a reader expects to see when the picture itself cannot be drawn yet.
 * Anything that is not a well-formed token is copied through unchanged. Writes
 * at most `outcap - 1` bytes plus the terminator and returns the length written.
 */
int text_emoji_rewrite(const char *in, char *out, int outcap);

#endif /* CLAYCORD_TEXT_H */
