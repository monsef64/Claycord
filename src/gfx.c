/*
 * gfx.c - the software rasteriser: the headless backend of gfx.h.
 *
 * The window draws with OpenGL (src/gfx_gl.c) and links none of this. This file
 * exists for claycord-headless - no display, no driver - which is what makes
 * --screenshot, --self-test and tests/e2e.sh possible, and it doubles as a
 * second opinion on what the GPU renderer should be drawing.
 *
 * The clipping model is deliberately simple: one stack of intersecting
 * rectangles, and every draw call asks for the effective rectangle first. That
 * is what keeps text inside its field and out of the neighbouring pane, so the
 * clip is applied per primitive rather than at the end of the pipeline.
 */
#include "gfx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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

int gfx_scissor_suspend(void) {
    int depth = g_clip.depth;
    g_clip.depth = 0;
    return depth;
}

void gfx_scissor_restore(int depth) {
    if (depth < 0) depth = 0;
    if (depth > g_clip.depth && depth <= 32) g_clip.depth = depth;
}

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
    if (!s || !s->px || c.a == 0) return;
    /* The frame starts with one full-window fill, so it must not be a
     * per-pixel function call: an opaque clear is 32-bit stores, a translucent
     * one reads the pixels once and blends them in place. */
    uint32_t opaque = ((uint32_t)c.a << 24) | ((uint32_t)c.b << 16) |
                      ((uint32_t)c.g << 8) | (uint32_t)c.r;
    unsigned a = c.a;
    for (int y = 0; y < s->h; y++) {
        unsigned char *p = s->px + (size_t)y * (size_t)s->pitch;
        if (a == 255) {
            uint32_t *w = (uint32_t *)p;
            for (int x = 0; x < s->w; x++) w[x] = opaque;
        } else {
            unsigned ia = 255u - a;
            for (int x = 0; x < s->w; x++, p += 4) {
                p[0] = (unsigned char)((c.r * a + p[0] * ia) / 255u);
                p[1] = (unsigned char)((c.g * a + p[1] * ia) / 255u);
                p[2] = (unsigned char)((c.b * a + p[2] * ia) / 255u);
                p[3] = 255;
            }
        }
    }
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
    /* Already clipped, so neither branch has to look at the scissor again. The
     * opaque one writes 32-bit words; the translucent one blends in place. */
    if (c.a == 255) {
        uint32_t packed = 0xFF000000u | ((uint32_t)c.b << 16) |
                          ((uint32_t)c.g << 8) | (uint32_t)c.r;
        for (int row = 0; row < ih; row++) {
            unsigned char *p = s->px + (size_t)(iy + row) * (size_t)s->pitch +
                               (size_t)ix * 4;
            uint32_t *w = (uint32_t *)p;
            for (int col = 0; col < iw; col++) w[col] = packed;
        }
        return;
    }
    unsigned a = c.a, ia = 255u - a;
    for (int row = 0; row < ih; row++) {
        unsigned char *p = s->px + (size_t)(iy + row) * (size_t)s->pitch +
                           (size_t)ix * 4;
        for (int col = 0; col < iw; col++, p += 4) {
            p[0] = (unsigned char)((c.r * a + p[0] * ia) / 255u);
            p[1] = (unsigned char)((c.g * a + p[1] * ia) / 255u);
            p[2] = (unsigned char)((c.b * a + p[2] * ia) / 255u);
            p[3] = 255;
        }
    }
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

    /* No scaling at all (the common case once a picture has been cached at the
     * size it is drawn): copy the pixels instead of sampling four of them per
     * output pixel. The rounded corner still comes from the coverage term. */
    bool one_to_one = (int)(w + 0.5f) == iw && (int)(h + 0.5f) == ih;
    if (one_to_one) {
        int ox = (int)floorf(x + 0.5f), oy = (int)floorf(y + 0.5f);
        for (int py = cy0; py < cy1; py++) {
            int sy = py - oy;
            if (sy < 0 || sy >= ih) continue;
            float pcy = (float)py + 0.5f;
            for (int px = cx0; px < cx1; px++) {
                int sx2 = px - ox;
                if (sx2 < 0 || sx2 >= iw) continue;
                float cov = 1.0f;
                if (radius > 0.0f) {
                    float pcx = (float)px + 0.5f;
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
                const unsigned char *sp = rgba + ((size_t)sy * (size_t)iw +
                                                (size_t)sx2) * 4;
                /* Blended in place: this loop is the whole cost of showing a
                 * cached picture, so it must not call out or re-test bounds. */
                unsigned a = (unsigned)((float)sp[3] * cov + 0.5f);
                if (a == 0) continue;
                unsigned char *dp = s->px + (size_t)py * (size_t)s->pitch +
                                    (size_t)px * 4;
                unsigned char r = (unsigned char)((float)sp[0] * keep + 0.5f);
                unsigned char g = (unsigned char)((float)sp[1] * keep + 0.5f);
                unsigned char b = (unsigned char)((float)sp[2] * keep + 0.5f);
                if (a >= 255) {
                    dp[0] = r; dp[1] = g; dp[2] = b; dp[3] = 255;
                } else {
                    unsigned ia = 255u - a;
                    dp[0] = (unsigned char)((r * a + dp[0] * ia) / 255u);
                    dp[1] = (unsigned char)((g * a + dp[1] * ia) / 255u);
                    dp[2] = (unsigned char)((b * a + dp[2] * ia) / 255u);
                    dp[3] = 255;
                }
            }
        }
        return;
    }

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
    if (!s || !s->px || !mask || c.a == 0) return;
    /* One call per glyph: the clip is worked out once for the whole bitmap, so
     * the inner loop is a multiply, a shift and three stores and no function
     * call or bounds test per pixel. */
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (g_clip.depth > 0) {
        int i = g_clip.depth - 1;
        if (x0 < g_clip.x[i]) x0 = g_clip.x[i];
        if (y0 < g_clip.y[i]) y0 = g_clip.y[i];
        if (x1 > g_clip.x[i] + g_clip.w[i]) x1 = g_clip.x[i] + g_clip.w[i];
        if (y1 > g_clip.y[i] + g_clip.h[i]) y1 = g_clip.y[i] + g_clip.h[i];
    }
    if (x1 <= x0 || y1 <= y0) return;

    const unsigned ca = c.a;
    for (int py = y0; py < y1; py++) {
        const unsigned char *m = mask + (size_t)(py - y) * (size_t)stride +
                                 (size_t)(x0 - x);
        unsigned char *p = s->px + (size_t)py * (size_t)s->pitch + (size_t)x0 * 4;
        for (int i = 0; i < x1 - x0; i++, m++, p += 4) {
            unsigned a = (unsigned)m[0] * ca / 255u;
            if (a == 0) continue;
            if (a >= 255) {
                p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = 255;
                continue;
            }
            unsigned ia = 255u - a;
            p[0] = (unsigned char)((c.r * a + p[0] * ia) / 255u);
            p[1] = (unsigned char)((c.g * a + p[1] * ia) / 255u);
            p[2] = (unsigned char)((c.b * a + p[2] * ia) / 255u);
            p[3] = 255;
        }
    }
}

/* ---- the palette reveal --------------------------------------------------
 * The software backend keeps the frame in a buffer of its own and blends the
 * two together pixel by pixel; the GPU one keeps a texture and draws two rings
 * of geometry instead (gfx_gl.c). Same two calls either way. */

static unsigned char *g_reveal_px;
static size_t g_reveal_cap;
static int g_reveal_w, g_reveal_h;

bool gfx_reveal_begin(Surface *s) {
    if (!s || !s->px || s->w <= 0 || s->h <= 0 || s->pitch <= 0) return false;
    size_t need = (size_t)s->w * 4u * (size_t)s->h;
    if (need != g_reveal_cap) {
        unsigned char *nb = realloc(g_reveal_px, need);
        if (!nb) return false;
        g_reveal_px = nb;
        g_reveal_cap = need;
    }
    for (int y = 0; y < s->h; y++)
        memcpy(g_reveal_px + (size_t)y * (size_t)s->w * 4u,
               s->px + (size_t)y * (size_t)s->pitch, (size_t)s->w * 4u);
    g_reveal_w = s->w;
    g_reveal_h = s->h;
    return true;
}

void gfx_reveal_draw(Surface *s, float ox, float oy, float inner, float outer) {
    if (!s || !s->px || !g_reveal_px) return;
    if (s->w != g_reveal_w || s->h != g_reveal_h) return;
    float span = outer - inner;
    if (span <= 0.0f) return;
    for (int y = 0; y < s->h; y++) {
        const unsigned char *old_row = g_reveal_px + (size_t)y * (size_t)s->w * 4u;
        unsigned char *new_row = s->px + (size_t)y * (size_t)s->pitch;
        float dy = (float)y - oy;
        for (int x = 0; x < s->w; x++) {
            float dx = (float)x - ox;
            float d = sqrtf(dx * dx + dy * dy);
            if (d <= inner) continue;            /* new palette shows here */
            unsigned char *np = new_row + (size_t)x * 4u;
            const unsigned char *op = old_row + (size_t)x * 4u;
            if (d >= outer) {                     /* old palette still here */
                memcpy(np, op, 4u);
                continue;
            }
            /* Feathered edge: 0 at the inner edge (new), 1 at the outer (old). */
            float k = (d - inner) / span;
            k = k * k * (3.0f - 2.0f * k);
            float keep = 1.0f - k;
            for (int c = 0; c < 4; c++)
                np[c] = (unsigned char)((float)np[c] * keep +
                                        (float)op[c] * (1.0f - keep) + 0.5f);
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

    /* A picture drawn at its own size must come back pixel for pixel: that is
     * the path a cached, pre-scaled picture takes, and it is what makes the
     * cache invisible. */
    {
        static const unsigned char src[4 * 4 * 4] = {
            255, 0, 0, 255,   0, 255, 0, 128,   0, 0, 255, 255,   9, 9, 9, 0,
            1, 2, 3, 200,     4, 5, 6, 255,     7, 8, 9, 40,      10, 11, 12, 255,
            13, 14, 15, 255,  16, 17, 18, 255,  19, 20, 21, 255,  22, 23, 24, 255,
            25, 26, 27, 255,  28, 29, 30, 255,  31, 32, 33, 255,  34, 35, 36, 255,
        };
        /* A surface of its own: this must not touch the one the rest of the
         * test uses. */
        static unsigned char pbuf[8 * 8 * 4];
        Surface ps = {.px = pbuf, .w = 8, .h = 8, .pitch = 8 * 4};
        gfx_scissor_reset();
        gfx_clear(&ps, gfx_color(0, 0, 0, 255));
        gfx_image(&ps, 2.0f, 3.0f, 4.0f, 4.0f, src, 4, 4, 0.0f);
        /* Opaque pixels are the source colour; the translucent one is blended
         * over black. */
        if (!px_is(&ps, 2, 3, gfx_color(255, 0, 0, 255))) {
            fprintf(stderr, "gfx: a 1:1 picture was not copied as-is\n");
            ok = false;
        }
        const unsigned char *pp = ps.px + (size_t)3 * (size_t)ps.pitch + 3 * 4;
        if (pp[0] != 0 || pp[1] != 128 || pp[2] != 0) {
            fprintf(stderr, "gfx: a 1:1 picture blended the wrong alpha (%u,%u,%u)\n",
                    pp[0], pp[1], pp[2]);
            ok = false;
        }
        /* A pixel with zero alpha leaves the background alone. */
        if (!px_is(&ps, 5, 3, gfx_color(0, 0, 0, 255))) {
            fprintf(stderr, "gfx: a transparent pixel painted over the surface\n");
            ok = false;
        }
    }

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
