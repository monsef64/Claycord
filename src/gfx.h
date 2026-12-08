/*
 * gfx.h - the software rasteriser Claycord draws into.
 *
 * Everything is CPU: the window is a plain RGBA pixel buffer that Xlib blits
 * with XPutImage, and in headless mode the same buffer is just memory. This
 * file owns that buffer's primitives - solid and rounded rectangles, borders,
 * 8-bit alpha masks (glyphs) and a scissor stack - so the renderer, the UI code
 * and the screenshot path are identical in both builds.
 *
 * Colours are straight (non-premultiplied) RGBA; alpha is honoured when
 * blending and ignored by the window, which has no alpha channel.
 */
#ifndef CLAYCORD_GFX_H
#define CLAYCORD_GFX_H

#include <stdbool.h>
#include <stdint.h>

typedef struct Color {
    unsigned char r, g, b, a;
} Color;

typedef struct Surface {
    unsigned char *px; /* w*h pixels, 4 bytes each, R,G,B,A */
    int w, h;
    int pitch;         /* bytes per row */
} Surface;

/* ---- colours ------------------------------------------------------------ */

static inline Color gfx_color(unsigned char r, unsigned char g,
                              unsigned char b, unsigned char a) {
    return (Color){r, g, b, a};
}

Color gfx_rgba(uint32_t packed);          /* 0xRRGGBBAA */
uint32_t gfx_pack_rgb(Color c);           /* 0x00RRGGBB, alpha dropped */

/* ---- scissor ------------------------------------------------------------
 * Every primitive is clipped to the intersection of all pushed rectangles.
 * The UI pushes one per clipped pane, so text can never escape its box. */
void gfx_scissor_push(int x, int y, int w, int h);
void gfx_scissor_pop(void);
void gfx_scissor_reset(void);

/* Turn clipping off for a draw that must cover its whole box (a picture being
 * scaled into an offscreen copy), and back on afterwards. */
int  gfx_scissor_suspend(void);
void gfx_scissor_restore(int depth);
bool gfx_scissor_rect(int *x, int *y, int *w, int *h);

/* ---- primitives --------------------------------------------------------- */

void gfx_clear(Surface *s, Color c);
void gfx_rect(Surface *s, float x, float y, float w, float h, Color c);
void gfx_rect_i(Surface *s, int x, int y, int w, int h, Color c);

/* Rounded rectangle. radius is clamped to half the shorter side. */
void gfx_round_rect(Surface *s, float x, float y, float w, float h,
                    float radius, Color c);

/* Rounded outline of thickness t drawn *inside* the rectangle. */
void gfx_round_border(Surface *s, float x, float y, float w, float h,
                      float radius, float t, Color c);

/* 8-bit coverage mask (one byte per pixel, `stride` bytes per row), tinted. */
void gfx_mask(Surface *s, int x, int y, int w, int h, int stride,
              const unsigned char *mask, Color c);

/* Draw an RGBA8 bitmap scaled into the rectangle (x,y,w,h). `radius` rounds
 * the corners (use w/2 for a circle); pixels outside it are not drawn, and the
 * edge is antialiased over one pixel. This is how avatars and server icons get
 * on screen - they arrive as PNGs from the CDN. */
void gfx_image(Surface *s, float x, float y, float w, float h,
               const unsigned char *rgba, int iw, int ih, float radius);

/* The same picture, darkened by `dim` (0 = as-is, 1 = black) *inside its own
 * shape*. This is how something behind a modal's scrim is dimmed: painting a
 * black rectangle over the picture afterwards would darken the square around
 * a round avatar too, which is what made the avatars look broken. */
void gfx_image_dim(Surface *s, float x, float y, float w, float h,
                   const unsigned char *rgba, int iw, int ih, float radius,
                   float dim);

/* Blend a single colour over the destination. */
void gfx_blend_px(Surface *s, int x, int y, Color c);

/* ---- self test ---------------------------------------------------------- */
bool gfx_selftest(void);

#endif /* CLAYCORD_GFX_H */
