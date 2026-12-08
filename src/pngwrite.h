/*
 * pngwrite.h - a small PNG writer, for "copy this picture" and for saving one.
 *
 * The client already *reads* PNG through stb_image; when it has to hand a
 * picture to another program (the clipboard, an export) it has to write one
 * too. Rather than pull in zlib just for that, the writer emits a valid PNG
 * whose image data is a single *stored* (uncompressed) deflate block: every
 * decoder accepts it, the file is about the size of the raw pixels, and there
 * is no dependency to add to the build. Colour type 6 (RGBA), 8 bits per
 * channel, no interlacing.
 */
#ifndef CLAYCORD_PNGWRITE_H
#define CLAYCORD_PNGWRITE_H

#include <stdbool.h>
#include <stddef.h>

/* Encode RGBA8 pixels (top row first) into a malloc()ed PNG buffer. The
 * caller frees it. *out_len gets the byte count; NULL on failure. */
unsigned char *png_encode_rgba(const unsigned char *px, int w, int h,
                               size_t *out_len);

/* Encode and write to `path` (atomically: write, then rename). */
bool png_write_rgba(const char *path, const unsigned char *px, int w, int h);

/* Round trip in a temporary directory: encode a small gradient, decode it back
 * with the image cache and compare a few pixels. */
bool pngwrite_selftest(void);

#endif /* CLAYCORD_PNGWRITE_H */
