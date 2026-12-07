/*
 * pixfmt.c - see pixfmt.h.
 *
 * History worth keeping: the loss of a channel is NOT "how far the field is
 * shifted". An earlier version computed it from the trailing bits of the mask
 * and returned 8 for every field that does not start at bit 0, so on a normal
 * 24-bit X visual red and green were shifted out completely and the window
 * came out blue-only (every pixel #000022 instead of #1e1f22). The fix is a
 * population count, and pixfmt_selftest() now fails loudly if it regresses.
 */
#include "pixfmt.h"

#include "nk_config.h"

#include <stdio.h>
#include <stdlib.h>

unsigned pixfmt_shift(unsigned long mask) {
    unsigned s = 0;
    if (!mask) return 0;
    while (!(mask & 1ul)) {
        mask >>= 1;
        s++;
    }
    return s;
}

unsigned pixfmt_loss(unsigned long mask) {
    unsigned bits = 0;
    if (!mask) return 8;

    for (unsigned long m = mask; m; m >>= 1)
        bits += (unsigned)(m & 1ul);

    /* A 10-bit-per-channel visual holds more than an 8-bit value: nothing is
     * lost, and a negative count would wrap to 254 and blank the channel. */
    return bits >= 8 ? 0 : 8 - bits;
}

void pixfmt_pl_from_masks(struct rawfb_pl *pl, unsigned long rmask,
                          unsigned long gmask, unsigned long bmask,
                          unsigned bytes_per_pixel) {
    pl->bytesPerPixel = (unsigned char)(bytes_per_pixel ? bytes_per_pixel : 4);
    pl->rshift = (unsigned char)pixfmt_shift(rmask);
    pl->gshift = (unsigned char)pixfmt_shift(gmask);
    pl->bshift = (unsigned char)pixfmt_shift(bmask);
    pl->ashift = (unsigned char)(bytes_per_pixel == 2 ? 0 : 24);
    pl->rloss = (unsigned char)pixfmt_loss(rmask);
    pl->gloss = (unsigned char)pixfmt_loss(gmask);
    pl->bloss = (unsigned char)pixfmt_loss(bmask);
    pl->aloss = 8; /* the display ignores alpha; keep it out of the pixel */
}

void pixfmt_pl_rgb32(struct rawfb_pl *pl) {
    pixfmt_pl_from_masks(pl, 0xff0000ul, 0x00ff00ul, 0x0000fful, 4);
}

unsigned long pixfmt_pack(const struct rawfb_pl *pl, unsigned r, unsigned g, unsigned b) {
    /* Same expression as nk_rawfb's setpixel, so a test failure here is a real
     * disagreement with the rasteriser rather than a second implementation. */
    unsigned long res = 0;
    res |= (unsigned long)(r >> pl->rloss) << pl->rshift;
    res |= (unsigned long)(g >> pl->gloss) << pl->gshift;
    res |= (unsigned long)(b >> pl->bloss) << pl->bshift;
    return res;
}

void pixfmt_unpack(const struct rawfb_pl *pl, unsigned long pixel, unsigned char out[3]) {
    out[0] = (unsigned char)(pl->rloss == 8 ? 0 : ((pixel >> pl->rshift) << pl->rloss) & 0xff);
    out[1] = (unsigned char)(pl->gloss == 8 ? 0 : ((pixel >> pl->gshift) << pl->gloss) & 0xff);
    out[2] = (unsigned char)(pl->bloss == 8 ? 0 : ((pixel >> pl->bshift) << pl->bloss) & 0xff);
}

static bool check(const char *what, const struct rawfb_pl *pl,
                  unsigned r, unsigned g, unsigned b) {
    unsigned char got[3] = { 0, 0, 0 };
    unsigned long px = pixfmt_pack(pl, r, g, b);
    pixfmt_unpack(pl, px, got);

    /* Tolerance: a field of n bits can only be off by half an LSB. */
    int tol = 0;
    if (pl->rloss > tol) tol = pl->rloss;
    if (pl->gloss > tol) tol = pl->gloss;
    if (pl->bloss > tol) tol = pl->bloss;

    bool ok = (r == 0 || got[0] > 0) && (g == 0 || got[1] > 0) && (b == 0 || got[2] > 0) &&
              abs((int)got[0] - (int)r) <= (1 << tol) &&
              abs((int)got[1] - (int)g) <= (1 << tol) &&
              abs((int)got[2] - (int)b) <= (1 << tol);
    if (!ok) {
        fprintf(stderr,
                "pixfmt: %s (%u,%u,%u) -> pixel 0x%06lx -> (%u,%u,%u)\n",
                what, r, g, b, px, got[0], got[1], got[2]);
    }
    return ok;
}

bool pixfmt_selftest(void) {
    struct rawfb_pl bgr32, rgb565, rgb101010, palette;
    bool ok = true;

    pixfmt_pl_from_masks(&bgr32, 0xff0000ul, 0x00ff00ul, 0x0000fful, 4);
    pixfmt_pl_from_masks(&rgb565, 0xf800ul, 0x07e0ul, 0x001ful, 2);
    pixfmt_pl_from_masks(&rgb101010, 0x3ff00000ul, 0x000ffc00ul, 0x000003fful, 4);
    pixfmt_pl_from_masks(&palette, 0, 0, 0, 1);

    /* The layout every ordinary X server uses. */
    ok &= check("24-bit BGR", &bgr32, 30, 31, 34);   /* #1e1f22, the app bg */
    ok &= check("24-bit BGR", &bgr32, 88, 101, 242); /* blurple accent */
    ok &= check("24-bit BGR", &bgr32, 219, 222, 225);
    ok &= check("24-bit BGR", &bgr32, 255, 255, 255);

    /* 565: only the coarse layout has to survive. */
    ok &= check("16-bit 565", &rgb565, 255, 255, 255);
    ok &= check("16-bit 565", &rgb565, 0, 128, 255);

    /* 10 bits per channel: nothing may be dropped. */
    ok &= check("30-bit 10:10:10", &rgb101010, 30, 31, 34);
    ok &= check("30-bit 10:10:10", &rgb101010, 88, 101, 242);

    /* A palette visual has no masks: everything becomes 0, and that is what
     * the platform code refuses to run on (see platform_x11.c). */
    if (pixfmt_loss(0) != 8 || pixfmt_shift(0) != 0) {
        fprintf(stderr, "pixfmt: empty mask should mean 'channel absent'\n");
        ok = false;
    }
    if (pixfmt_pack(&palette, 255, 255, 255) != 0) {
        fprintf(stderr, "pixfmt: a maskless layout packed a non-zero pixel\n");
        ok = false;
    }

    /* Spot-check the shifts themselves. */
    if (pixfmt_shift(0xff0000ul) != 16 || pixfmt_shift(0x00ff00ul) != 8 ||
        pixfmt_shift(0x0000fful) != 0 || pixfmt_shift(0xf800ul) != 11) {
        fprintf(stderr, "pixfmt: channel shift is wrong\n");
        ok = false;
    }
    if (pixfmt_loss(0xff0000ul) != 0 || pixfmt_loss(0xf800ul) != 3 ||
        pixfmt_loss(0x07e0ul) != 2 || pixfmt_loss(0x3ff00000ul) != 0) {
        fprintf(stderr, "pixfmt: channel loss is wrong\n");
        ok = false;
    }

    if (ok) printf("pixfmt self-test: ok (24-bit, 565, 10:10:10, palette)\n");
    return ok;
}
