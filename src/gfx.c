/*
 * gfx.c - software rasteriser primitives (see gfx.h).
 *
 * The clipping model is deliberately simple: one stack of intersecting
 * rectangles, and every draw call asks for the effective rectangle first. That
 * is what keeps text inside its field and out of the neighbouring pane, so the
 * clip is applied per primitive rather than at the end of the pipeline.
 */
#include "gfx.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define SCISSOR_MAX 16

static struct {
    int x[SCISSOR_MAX], y[SCISSOR_MAX];
    int w[SCISSOR_MAX], h[SCISSOR_MAX];
    int depth;
} g_clip = {.depth = 0};

Color gfx_rgba(uint32_t p) {
    return (Color){(unsigned char)(p >> 24), (unsigned char)(p >> 16),
                   (unsigned char)(p >> 8), (unsigned char)p};
}

uint32_t gfx_pack_rgb(Color c) {
    return ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
}

void gfx_scissor_reset(void) { g_clip.depth = 0; }

void gfx_scissor_push(int x, int y, int w, int h) {
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (g_clip.depth > 0) {
        int i = g_clip.depth - 1;
        int x0 = x > g_clip.x[i] ? x : g_clip.x[i];
        int y0 = y > g_clip.y[i] ? y : g_clip.y[i];
        int x1 = (x + w) < (g_clip.x[i] + g_clip.w[i]) ? (x + w) : (g_clip.x[i] + g_clip.w[i]);
        int y1 = (y + h) < (g_clip.y[i] + g_clip.h[i]) ? (y + h) : (g_clip.y[i] + g_clip.h[i]);
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    }
    if (g_clip.depth >= SCISSOR_MAX) return; /* keep the innermost clip */
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    g_clip.x[g_clip.depth] = x;
    g_clip.y[g_clip.depth] = y;
    g_clip.w[g_clip.depth] = w;
    g_clip.h[g_clip.depth] = h;
    g_clip.depth++;
}

void gfx_scissor_pop(void) {
    if (g_clip.depth > 0) g_clip.depth--;
}

bool gfx_scissor_rect(int *x, int *y, int *w, int *h) {
    if (g_clip.depth == 0) return false;
    int i = g_clip.depth - 1;
    if (x) *x = g_clip.x[i];
    if (y) *y = g_clip.y[i];
    if (w) *w = g_clip.w[i];
    if (h) *h = g_clip.h[i];
    return true;
}

void gfx_blend_px(Surface *s, int x, int y, Color c) {
    if (!s || !s->px) return;
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    if (g_clip.depth > 0) {
        int i = g_clip.depth - 1;
        if (x < g_clip.x[i] || y < g_clip.y[i] ||
            x >= g_clip.x[i] + g_clip.w[i] || y >= g_clip.y[i] + g_clip.h[i])
            return;
    }
    unsigned char *p = s->px + (size_t)y * (size_t)s->pitch + (size_t)x * 4;
    unsigned a = c.a;
    if (a == 0) return;
    if (a == 255) {
        p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = 255;
        return;
    }
    unsigned ia = 255u - a;
    p[0] = (unsigned char)((c.r * a + p[0] * ia) / 255u);
    p[1] = (unsigned char)((c.g * a + p[1] * ia) / 255u);
    p[2] = (unsigned char)((c.b * a + p[2] * ia) / 255u);
    p[3] = 255;
}

void gfx_clear(Surface *s, Color c) {
    if (!s || !s->px) return;
    for (int y = 0; y < s->h; y++)
        for (int x = 0; x < s->w; x++)
            gfx_blend_px(s, x, y, c);
}

/* Effective rectangle for a float rectangle: clipped to the surface and to the
 * scissor stack, rounded outwards so sub-pixel edges stay solid. */
static bool clip_rect(Surface *s, float fx, float fy, float fw, float fh,
                      int *ox, int *oy, int *ow, int *oh) {
    int x = (int)floorf(fx + 0.5f);
    int y = (int)floorf(fy + 0.5f);
    int x2 = (int)floorf(fx + fw + 0.5f);
    int y2 = (int)floorf(fy + fh + 0.5f);
    if (x2 <= x || y2 <= y) return false;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x2 > s->w) x2 = s->w;
    if (y2 > s->h) y2 = s->h;
    if (g_clip.depth > 0) {
        int i = g_clip.depth - 1;
        if (x < g_clip.x[i]) x = g_clip.x[i];
        if (y < g_clip.y[i]) y = g_clip.y[i];
        if (x2 > g_clip.x[i] + g_clip.w[i]) x2 = g_clip.x[i] + g_clip.w[i];
        if (y2 > g_clip.y[i] + g_clip.h[i]) y2 = g_clip.y[i] + g_clip.h[i];
    }
    if (x2 <= x || y2 <= y) return false;
    *ox = x; *oy = y; *ow = x2 - x; *oh = y2 - y;
    return true;
}

void gfx_rect_i(Surface *s, int x, int y, int w, int h, Color c) {
    gfx_rect(s, (float)x, (float)y, (float)w, (float)h, c);
}

void gfx_rect(Surface *s, float x, float y, float w, float h, Color c) {
    int ix, iy, iw, ih;
    if (!s || !s->px || c.a == 0) return;
    if (!clip_rect(s, x, y, w, h, &ix, &iy, &iw, &ih)) return;
    if (c.a == 255) {
        for (int row = 0; row < ih; row++) {
            unsigned char *p = s->px + (size_t)(iy + row) * (size_t)s->pitch +
                               (size_t)ix * 4;
            for (int col = 0; col < iw; col++) {
                p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = 255;
                p += 4;
            }
        }
        return;
    }
    for (int row = 0; row < ih; row++)
        for (int col = 0; col < iw; col++)
            gfx_blend_px(s, ix + col, iy + row, c);
}

/* Half-width of a rounded corner at distance `dy` from the corner centre. */
static float corner_dx(float radius, float dy) {
    if (dy >= radius) return 0.0f;
    float d = radius - dy;
    float v = radius * radius - d * d;
    if (v <= 0.0f) return radius;
    return radius - sqrtf(v);
}

void gfx_round_rect(Surface *s, float x, float y, float w, float h,
                    float radius, Color c) {
    if (!s || !s->px || c.a == 0) return;
    if (w <= 0.0f || h <= 0.0f) return;
    float maxr = (w < h ? w : h) * 0.5f;
    if (radius > maxr) radius = maxr;
    if (radius < 0.0f) radius = 0.0f;
    if (radius < 0.75f) { gfx_rect(s, x, y, w, h, c); return; }

    int iy = (int)floorf(y);
    int y2 = (int)ceilf(y + h);
    for (int row = iy; row < y2; row++) {
        float cy = (float)row + 0.5f;
        float inset = 0.0f;
        if (cy < y + radius) inset = corner_dx(radius, cy - y);
        else if (cy > y + h - radius) inset = corner_dx(radius, y + h - cy);
        if (inset > radius) inset = radius;
        gfx_rect(s, x + inset, (float)row, w - inset * 2.0f, 1.0f, c);
    }
}

/* Bilinear sample of an RGBA8 bitmap at normalised (u,v) in [0,1). */
static void sample_bilinear(const unsigned char *rgba, int iw, int ih,
                            float u, float v, float out[4]) {
    float fx = u * (float)iw - 0.5f, fy = v * (float)ih - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float tx = fx - (float)x0, ty = fy - (float)y0;
    int x1 = x0 + 1, y1 = y0 + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > iw - 1) x1 = iw - 1;
    if (y1 > ih - 1) y1 = ih - 1;
    if (x0 > iw - 1) x0 = iw - 1;
    if (y0 > ih - 1) y0 = ih - 1;
    const unsigned char *p00 = rgba + ((size_t)y0 * iw + x0) * 4;
    const unsigned char *p10 = rgba + ((size_t)y0 * iw + x1) * 4;
    const unsigned char *p01 = rgba + ((size_t)y1 * iw + x0) * 4;
    const unsigned char *p11 = rgba + ((size_t)y1 * iw + x1) * 4;
    for (int k = 0; k < 4; k++) {
        float a = p00[k] + (p10[k] - p00[k]) * tx;
        float b = p01[k] + (p11[k] - p01[k]) * tx;
        out[k] = a + (b - a) * ty;
    }
}

void gfx_image(Surface *s, float x, float y, float w, float h,
               const unsigned char *rgba, int iw, int ih, float radius) {
    gfx_image_dim(s, x, y, w, h, rgba, iw, ih, radius, 0.0f);
}

void gfx_image_dim(Surface *s, float x, float y, float w, float h,
                   const unsigned char *rgba, int iw, int ih, float radius,
                   float dim) {
    if (!s || !s->px || !rgba || iw <= 0 || ih <= 0) return;
    if (dim < 0.0f) dim = 0.0f;
    if (dim > 1.0f) dim = 1.0f;
    float keep = 1.0f - dim;
    if (w <= 0.0f || h <= 0.0f) return;

    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    int x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    float maxr = (w < h ? w : h) * 0.5f;
    if (radius > maxr) radius = maxr;
    if (radius < 0.0f) radius = 0.0f;

    /* Clip once, up front: an avatar inside a scrolled pane must not paint over
     * the header above it. */
    int cx0 = x0, cy0 = y0, cx1 = x1, cy1 = y1;
    int sx = 0, sy = 0, sw = 0, sh = 0;
    if (gfx_scissor_rect(&sx, &sy, &sw, &sh)) {
        if (cx0 < sx) cx0 = sx;
        if (cy0 < sy) cy0 = sy;
        if (cx1 > sx + sw) cx1 = sx + sw;
        if (cy1 > sy + sh) cy1 = sy + sh;
    }
    if (cx1 <= cx0 || cy1 <= cy0) return;

    for (int py = cy0; py < cy1; py++) {
        float pcy = (float)py + 0.5f;
        float v = (pcy - y) / h;
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        for (int px = cx0; px < cx1; px++) {
            float pcx = (float)px + 0.5f;
            float cov = 1.0f;
            if (radius > 0.0f) {
                /* Distance to the rounded rectangle's spine: one pixel of
                 * antialiasing at the boundary, exact circles for r = w/2. */
                float ix = pcx < x + radius ? x + radius
                           : (pcx > x + w - radius ? x + w - radius : pcx);
                float iy = pcy < y + radius ? y + radius
                           : (pcy > y + h - radius ? y + h - radius : pcy);
                float dx = pcx - ix, dy = pcy - iy;
                float dist = sqrtf(dx * dx + dy * dy);
                cov = radius - dist + 0.5f;
                if (cov <= 0.0f) continue;
                if (cov > 1.0f) cov = 1.0f;
            }
            float u = (pcx - x) / w;
            if (u < 0.0f) u = 0.0f;
            if (u > 1.0f) u = 1.0f;
            float rgba_px[4];
            sample_bilinear(rgba, iw, ih, u, v, rgba_px);
            rgba_px[0] *= keep;
            rgba_px[1] *= keep;
            rgba_px[2] *= keep;
            float a = rgba_px[3] * cov;
            if (a <= 0.5f) continue;
            gfx_blend_px(s, px, py,
                         (Color){(unsigned char)(rgba_px[0] + 0.5f),
                                 (unsigned char)(rgba_px[1] + 0.5f),
                                 (unsigned char)(rgba_px[2] + 0.5f),
                                 (unsigned char)(a + 0.5f)});
        }
    }
}

void gfx_round_border(Surface *s, float x, float y, float w, float h,
                      float radius, float t, Color c) {
    if (!s || !s->px || c.a == 0 || t <= 0.0f) return;
    float maxr = (w < h ? w : h) * 0.5f;
    if (radius > maxr) radius = maxr;
    if (radius < 0.0f) radius = 0.0f;

    /* Top and bottom bands, then the left/right columns between them: always
     * cheaper and crisper than an outline mask, and exact for rounded corners. */
    gfx_rect(s, x + radius, y, w - radius * 2.0f, t, c);
    gfx_rect(s, x + radius, y + h - t, w - radius * 2.0f, t, c);
    gfx_rect(s, x, y + radius, t, h - radius * 2.0f, c);
    gfx_rect(s, x + w - t, y + radius, t, h - radius * 2.0f, c);

    /* Corners: walk the quarter arc and stamp a t x t block along it. */
    int steps = (int)(radius * 2.0f) + 2;
    for (int i = 0; i <= steps; i++) {
        float a = (float)i * (3.14159265f * 0.5f) / (float)steps;
        float dx = radius - cosf(a) * radius;
        float dy = radius - sinf(a) * radius;
        gfx_rect(s, x + dx, y + dy, t, t, c);                       /* top-left */
        gfx_rect(s, x + w - dx - t, y + dy, t, t, c);               /* top-right */
        gfx_rect(s, x + dx, y + h - dy - t, t, t, c);               /* bottom-left */
        gfx_rect(s, x + w - dx - t, y + h - dy - t, t, t, c);       /* bottom-right */
    }
}

void gfx_mask(Surface *s, int x, int y, int w, int h, int stride,
              const unsigned char *mask, Color c) {
    if (!s || !s->px || !mask) return;
    for (int row = 0; row < h; row++) {
        int py = y + row;
        if (py < 0 || py >= s->h) continue;
        const unsigned char *m = mask + (size_t)row * (size_t)stride;
        for (int col = 0; col < w; col++) {
            unsigned a = m[col];
            if (!a) continue;
            Color cc = c;
            cc.a = (unsigned char)((a * c.a) / 255u);
            gfx_blend_px(s, x + col, py, cc);
        }
    }
}

/* ---- self test ---------------------------------------------------------- */

static bool px_is(Surface *s, int x, int y, Color c) {
    const unsigned char *p = s->px + (size_t)y * (size_t)s->pitch + (size_t)x * 4;
    return p[0] == c.r && p[1] == c.g && p[2] == c.b;
}

bool gfx_selftest(void) {
    enum { W = 32, H = 32 };
    static unsigned char buf[W * H * 4];
    Surface s = {.px = buf, .w = W, .h = H, .pitch = W * 4};
    bool ok = true;
    Color bg = gfx_color(10, 20, 30, 255);
    Color fg = gfx_color(200, 100, 50, 255);

    gfx_scissor_reset();
    gfx_clear(&s, bg);
    if (!px_is(&s, 0, 0, bg)) { fprintf(stderr, "gfx: clear missed\n"); ok = false; }

    /* Scissor has to stop a draw from leaving the box. */
    gfx_scissor_push(4, 4, 8, 8);
    gfx_rect(&s, 0, 0, W, H, fg);
    gfx_scissor_pop();
    if (!px_is(&s, 5, 5, fg)) { fprintf(stderr, "gfx: scissor dropped inside fill\n"); ok = false; }
    if (!px_is(&s, 2, 2, bg)) { fprintf(stderr, "gfx: scissor leaked outside\n"); ok = false; }
    if (!px_is(&s, 13, 13, bg)) { fprintf(stderr, "gfx: scissor leaked past the right edge\n"); ok = false; }

    /* Rounded corners must not paint the corner pixel, but must paint the
     * middle of the edge. */
    gfx_clear(&s, bg);
    gfx_round_rect(&s, 4, 4, 20, 20, 8, fg);
    if (px_is(&s, 4, 4, fg)) { fprintf(stderr, "gfx: rounded corner is square\n"); ok = false; }
    if (!px_is(&s, 14, 4, fg)) { fprintf(stderr, "gfx: rounded rect lost its top edge\n"); ok = false; }
    if (!px_is(&s, 14, 14, fg)) { fprintf(stderr, "gfx: rounded rect lost its centre\n"); ok = false; }

    /* A border leaves the inside alone. */
    gfx_clear(&s, bg);
    gfx_round_border(&s, 4, 4, 20, 20, 4, 2, fg);
    if (!px_is(&s, 14, 5, fg)) { fprintf(stderr, "gfx: border missing on the top edge\n"); ok = false; }
    if (!px_is(&s, 14, 14, bg)) { fprintf(stderr, "gfx: border filled its inside\n"); ok = false; }

    /* 50% alpha over black has to land halfway. */
    gfx_clear(&s, gfx_color(0, 0, 0, 255));
    gfx_rect(&s, 0, 0, 4, 4, gfx_color(255, 255, 255, 128));
    if (!px_is(&s, 1, 1, gfx_color(128, 128, 128, 255))) {
        fprintf(stderr, "gfx: alpha blend is wrong (got %u,%u,%u)\n",
                s.px[(1 * W + 1) * 4], s.px[(1 * W + 1) * 4 + 1],
                s.px[(1 * W + 1) * 4 + 2]);
        ok = false;
    }

    if (ok) printf("gfx self-test: ok (clip, rounded rect, border, alpha)\n");
    return ok;
}
