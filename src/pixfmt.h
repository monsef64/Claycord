/*
 * pixfmt.h - how an 8-bit RGB colour is packed into a display pixel.
 *
 * The UI renders into a fixed RGBA buffer, but an X server may want a 16-bit
 * 5:6:5 pixel, a 30-bit 10:10:10 pixel, or 32-bit BGRA. This describes that
 * layout: bytes per pixel, and for each channel where its field starts (shift)
 * and how many low bits of an 8-bit value it cannot hold (loss).
 *
 * The windowed build derives the layout from the X server's TrueColor masks;
 * the headless build never needs it. pixfmt_selftest() pins the arithmetic: a
 * grey must stay grey on every layout we support (24/32-bit BGR, 16-bit 565,
 * 30-bit 10:10:10).
 */
#ifndef CLAYCORD_PIXFMT_H
#define CLAYCORD_PIXFMT_H

#include <stdbool.h>

/* One display pixel layout. */
typedef struct PixelLayout {
    unsigned char bytes_per_pixel;
    unsigned char rshift, gshift, bshift, ashift;
    unsigned char rloss, gloss, bloss, aloss;
} PixelLayout;

/* Offset of the lowest set bit of `mask`: where the field starts. */
unsigned pixfmt_shift(unsigned long mask);

/* 8 minus the number of set bits of `mask`: how many low bits of an 8-bit
 * channel the field drops. 0xff0000 drops none, 0xf800 (5 bits) drops 3, and a
 * mask of 0 (the channel does not exist) reports 8, i.e. "always 0". */
unsigned pixfmt_loss(unsigned long mask);

/* Fill `*pl` from three X-style channel masks. `bytes_per_pixel` is the
 * framebuffer's stride in bytes (2 for 16-bit visuals, 4 otherwise). The alpha
 * bytes are not displayed, so alpha is "lost" entirely. */
void pixfmt_pl_from_masks(PixelLayout *pl, unsigned long rmask,
                          unsigned long gmask, unsigned long bmask,
                          unsigned bytes_per_pixel);

/* Layout of a 32-bit 0x00RRGGBB buffer (the headless build). */
void pixfmt_pl_rgb32(PixelLayout *pl);

/* Pack an 8-bit RGB triplet into one display pixel. */
unsigned long pixfmt_pack(const PixelLayout *pl, unsigned r, unsigned g, unsigned b);

/* The inverse: decode one pixel back to 8-bit RGB (lossy on <8-bit fields). */
void pixfmt_unpack(const PixelLayout *pl, unsigned long pixel, unsigned char out[3]);

/* Prints one line per failed case and returns false if any layout packs a
 * non-zero colour into an all-zero pixel, or if a grey does not round-trip.
 * Used by `claycord --self-test` and by the CI smoke test. */
bool pixfmt_selftest(void);

#endif /* CLAYCORD_PIXFMT_H */
