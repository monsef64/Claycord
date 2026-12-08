/*
 * gfx.h - the drawing primitives the UI and Clay's render commands use.
 *
 * Two backends implement this contract and neither knows about the other:
 * src/gfx_gl.c draws it with OpenGL (the window), and src/gfx.c is the software
 * rasteriser kept for the headless binary, which has no display and is what
 * --screenshot, --self-test and the offline end-to-end run are built on.
 *
 * A Surface is only meaningful to the software backend: it carries the pixel
 * buffer to fill. The GL one ignores it and draws into the window's back
 * buffer, so UI code must not read or write those pixels itself.
 *
 * Colours are straight (non-premultiplied) RGBA.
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

/* ---- the palette reveal --------------------------------------------------
 * Switching theme uncovers the new palette in a growing circle instead of
 * flashing. The backend keeps the frame that is on screen - a memcpy of the
 * pixels in the software one, a texture on the GPU - and composites it back
 * outside the circle with a feathered edge. The caller works out where the
 * circle is, because that is timing and geometry, not drawing. */
bool gfx_reveal_begin(Surface *s);
void gfx_reveal_draw(Surface *s, float ox, float oy, float inner, float outer);

/* ---- self test ---------------------------------------------------------- */
bool gfx_selftest(void);

#endif /* CLAYCORD_GFX_H */
