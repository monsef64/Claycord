/*
 * gfx_gl.c - Claycord's renderer, drawn with OpenGL.
 *
 * The UI code and Clay's render commands only know the primitives in gfx.h:
 * solid and rounded rectangles, borders, glyph masks, pictures and a scissor
 * stack. This file implements those with OpenGL calls, so there is no
 * framebuffer to fill and nothing to convert or blit afterwards - the drawing
 * *is* what the window shows. The command walker in render.c, the layout, the
 * text shaping and the image decoding are untouched.
 *
 * The approach is the one ADBuddy's renderer takes (walk Clay's commands and
 * issue a draw call each), carried further: the primitives are real geometry
 * rather than a rasterised buffer, the glyph atlas is a texture sampled by the
 * GPU, pictures keep their rounded corners through tessellated UVs instead of a
 * per-pixel mask, and the palette reveal is composited as two rings of
 * geometry with a vertex-alpha feather. Multisampling does the antialiasing
 * that the software rasteriser had to compute.
 *
 * Only GL 1.1 is used - immediate-mode vertices, one texture unit, the
 * scissor box - so there is no loader, no shader compiler and no framebuffer
 * object in the way: the same code runs on llvmpipe in CI and on a real driver.
 */
#include "gfx.h"
#include "gfx_gl.h"
#include "font.h"

#include <GL/gl.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- state --------------------------------------------------------------- */

#define MAX_TEXTURES 96
#define TEXTURE_BUDGET (64u * 1024u * 1024u)
#define MAX_PATH 320            /* perimeter points a rounded rectangle needs */

typedef struct {
    const unsigned char *src;   /* the pixels the texture was made from */
    int w, h;
    /* Two pixels of the source, so a buffer that was freed and handed out
     * again for a different picture cannot be mistaken for the old one. */
    unsigned char sig[8];
    GLuint tex;
    size_t bytes;
    unsigned long used;
} TexEntry;

static struct {
    int w, h;                   /* the window, in pixels */
    bool ready;

    GLuint atlas_tex;
    const unsigned char *atlas_px;
    int atlas_w, atlas_h;
    unsigned atlas_gen;
    bool atlas_dirty;

    TexEntry tex[MAX_TEXTURES];
    unsigned long clock;
    size_t tex_bytes;

    /* The frame before this one, for the palette reveal. */
    GLuint prev_tex;
    int prev_w, prev_h;
    bool had_frame;

    int clip[16][4];
    int depth;
    bool clip_suspended;
} g;

typedef struct {
    float x, y;
} Pt;

/* ---- helpers ------------------------------------------------------------- */

static bool inside_clip(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (!g.depth || g.clip_suspended) return true;
    int cx = g.clip[g.depth - 1][0], cy = g.clip[g.depth - 1][1];
    int cw = g.clip[g.depth - 1][2], ch = g.clip[g.depth - 1][3];
    return x < cx + cw && y < cy + ch && x + w > cx && y + h > cy;
}

/* The scissor box is in window coordinates with the origin at the bottom left;
 * Clay's are top-left. Empty clips are as wide as the window. */
static void apply_scissor(void) {
    if (g.depth > 0 && !g.clip_suspended) {
        int x = g.clip[g.depth - 1][0], y = g.clip[g.depth - 1][1];
        int w = g.clip[g.depth - 1][2], h = g.clip[g.depth - 1][3];
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        glEnable(GL_SCISSOR_TEST);
        glScissor(x, g.h - (y + h), (GLsizei)(w < 0 ? 0 : w), (GLsizei)(h < 0 ? 0 : h));
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
}

static void set_flat(float alpha_scale) {
    (void)alpha_scale;
    glDisable(GL_TEXTURE_2D);
}

/* How many flats a corner gets: about one per pixel of radius, so a 28-pixel
 * avatar is smooth and a 4-pixel chip is not over-tessellated. */
static int arc_segments(float radius) {
    int seg = (int)(radius + 0.5f);
    if (seg < 4) seg = 4;
    if (seg > 48) seg = 48;
    return seg;
}

/* Rounded-rectangle perimeter, clockwise on screen, into `out`. Returns the
 * number of points. `r` is clamped to half the shorter side; `seg` is passed in
 * so an outline's two paths are built with the same number of points and can be
 * zipped into a strip. */
static int round_path_seg(float x, float y, float w, float h, float r,
                          int seg, Pt *out, int max) {
    if (w <= 0.0f || h <= 0.0f) return 0;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    if (r < 0.0f) r = 0.0f;
    if (r < 0.5f) {
        if (max < 4) return 0;
        out[0] = (Pt){x, y};
        out[1] = (Pt){x + w, y};
        out[2] = (Pt){x + w, y + h};
        out[3] = (Pt){x, y + h};
        return 4;
    }
    if (seg < 2) seg = 2;
    if (max < 4 * (seg + 1)) return 0;

    static const float cx0[4] = {0.0f, 1.0f, 1.0f, 0.0f};
    static const float cy0[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    int n = 0;
    for (int c = 0; c < 4; c++) {
        float ccx = x + (cx0[c] ? w - r : r);
        float ccy = y + (cy0[c] ? h - r : r);
        /* Corner arcs, going clockwise from the top-left corner: 180..270,
         * 270..360, 0..90, 90..180 degrees. */
        float a0 = (float)c * 90.0f + 180.0f;
        for (int i = 0; i <= seg; i++) {
            float a = (a0 + (float)i * 90.0f / (float)seg) * 3.14159265f / 180.0f;
            out[n].x = ccx + r * cosf(a);
            out[n].y = ccy + r * sinf(a);
            n++;
            if (n >= max) return n;
        }
    }
    return n;
}

static int round_path(float x, float y, float w, float h, float r,
                      Pt *out, int max) {
    float rc = r;
    if (rc > w * 0.5f) rc = w * 0.5f;
    if (rc > h * 0.5f) rc = h * 0.5f;
    return round_path_seg(x, y, w, h, r, arc_segments(rc), out, max);
}

static void fill_path(const Pt *p, int n, Color c) {
    if (n < 3) return;
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_TRIANGLE_FAN);
    /* The centre of the path: the average is exact enough for the convex
     * rectangles this draws. */
    float sx = 0.0f, sy = 0.0f;
    for (int i = 0; i < n; i++) { sx += p[i].x; sy += p[i].y; }
    glVertex2f(sx / (float)n, sy / (float)n);
    for (int i = 0; i < n; i++) glVertex2f(p[i].x, p[i].y);
    glVertex2f(p[0].x, p[0].y);
    glEnd();
}

/* The same path, textured, with the UV of each vertex taken from where it
 * lands inside the box: this is how a picture keeps a round corner without a
 * per-pixel mask. */
static void fill_path_textured(const Pt *p, int n, float x, float y,
                               float w, float h, float iw, float ih) {
    if (n < 3 || w <= 0.0f || h <= 0.0f) return;
    glBegin(GL_TRIANGLE_FAN);
    float sx = 0.0f, sy = 0.0f;
    for (int i = 0; i < n; i++) { sx += p[i].x; sy += p[i].y; }
    sx /= (float)n;
    sy /= (float)n;
    glTexCoord2f((sx - x) / w * iw, (sy - y) / h * ih);
    glVertex2f(sx, sy);
    for (int i = 0; i < n; i++) {
        glTexCoord2f((p[i].x - x) / w * iw, (p[i].y - y) / h * ih);
        glVertex2f(p[i].x, p[i].y);
    }
    glTexCoord2f((p[0].x - x) / w * iw, (p[0].y - y) / h * ih);
    glVertex2f(p[0].x, p[0].y);
    glEnd();
}

/* ---- glyph atlas --------------------------------------------------------- */

/* The atlas is one fixed 1024x1024 mask; new glyphs are rasterised into free
 * space as text appears, so the texture is re-uploaded when the font says it
 * changed. That is a handful of times per session, never per frame. */
static void sync_atlas(void) {
    const unsigned char *px = NULL;
    int w = 0, h = 0;
    unsigned gen = 0;
    font_atlas_info(&px, &w, &h, &gen);
    if (!px || w <= 0 || h <= 0) return;
    g.atlas_px = px;
    g.atlas_w = w;
    g.atlas_h = h;
    if (!g.atlas_tex) {
        glGenTextures(1, &g.atlas_tex);
        g.atlas_gen = (unsigned)-1;
    }
    if (gen == g.atlas_gen && !g.atlas_dirty) return;
    glBindTexture(GL_TEXTURE_2D, g.atlas_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (g.atlas_dirty && gen == g.atlas_gen) {
        /* Only the part that is already in use changed: re-upload it all, it is
         * one megabyte and this happens when a glyph is added. */
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, w, h, 0, GL_ALPHA,
                 GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g.atlas_gen = gen;
    g.atlas_dirty = false;
}

/* ---- picture textures ---------------------------------------------------- */

static GLuint texture_for(const unsigned char *rgba, int iw, int ih) {
    if (!rgba || iw <= 0 || ih <= 0) return 0;
    unsigned long now = ++g.clock;
    unsigned char sig[8];
    size_t npx = (size_t)iw * (size_t)ih * 4u;
    memcpy(sig, rgba, 4);
    memcpy(sig + 4, rgba + npx - 4, 4);
    int victim = -1;
    for (int i = 0; i < MAX_TEXTURES; i++) {
        TexEntry *t = &g.tex[i];
        if (t->tex && t->src == rgba && t->w == iw && t->h == ih &&
            memcmp(t->sig, sig, sizeof sig) == 0) {
            t->used = now;
            return t->tex;
        }
        if (!t->tex) {
            if (victim < 0) victim = i;
        } else if (victim < 0 || t->used < g.tex[victim].used) {
            victim = i;
        }
    }
    size_t need = (size_t)iw * (size_t)ih * 4u;
    /* Make room: the picture that has gone longest without being drawn loses
     * its copy first, and one that was used this frame never does. */
    while (g.tex_bytes + need > TEXTURE_BUDGET) {
        int oldest = -1;
        for (int i = 0; i < MAX_TEXTURES; i++) {
            if (!g.tex[i].tex || g.tex[i].used == now) continue;
            if (oldest < 0 || g.tex[i].used < g.tex[oldest].used) oldest = i;
        }
        if (oldest < 0) break;
        glDeleteTextures(1, &g.tex[oldest].tex);
        g.tex_bytes -= g.tex[oldest].bytes;
        memset(&g.tex[oldest], 0, sizeof g.tex[oldest]);
        if (oldest == victim) victim = -1;
    }
    if (victim < 0) {
        for (int i = 0; i < MAX_TEXTURES; i++)
            if (!g.tex[i].tex) { victim = i; break; }
        if (victim < 0) return 0;
    }
    TexEntry *t = &g.tex[victim];
    if (t->tex) {
        glDeleteTextures(1, &t->tex);
        g.tex_bytes -= t->bytes;
    }
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, iw, ih, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    t->src = rgba;
    t->w = iw;
    t->h = ih;
    memcpy(t->sig, sig, sizeof sig);
    t->tex = id;
    t->bytes = need;
    t->used = now;
    g.tex_bytes += need;
    return id;
}

/* ---- init / resize ------------------------------------------------------- */

bool gfx_gl_init(void) {
    if (g.ready) return true;
    memset(&g, 0, sizeof g);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glShadeModel(GL_SMOOTH);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    g.ready = true;
    return true;
}

void gfx_gl_shutdown(void) {
    if (g.atlas_tex) glDeleteTextures(1, &g.atlas_tex);
    for (int i = 0; i < MAX_TEXTURES; i++)
        if (g.tex[i].tex) glDeleteTextures(1, &g.tex[i].tex);
    if (g.prev_tex) glDeleteTextures(1, &g.prev_tex);
    memset(&g, 0, sizeof g);
}

void gfx_gl_resize(int w, int h) {
    if (w <= 0 || h <= 0) return;
    g.w = w;
    g.h = h;
    glViewport(0, 0, w, h);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    /* Top-left origin, y down: the same coordinates Clay hands out, so nothing
     * in the UI has to think about which way OpenGL counts. */
    glOrtho(0.0, (double)w, (double)h, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    /* The kept frame is window-sized; a new size needs new storage. */
    if (g.prev_tex && (g.prev_w != w || g.prev_h != h)) {
        glDeleteTextures(1, &g.prev_tex);
        g.prev_tex = 0;
        g.had_frame = false;
    }
}

/* ---- scissor ------------------------------------------------------------- */

void gfx_scissor_reset(void) {
    g.depth = 0;
    g.clip_suspended = false;
    glDisable(GL_SCISSOR_TEST);
}

void gfx_scissor_push(int x, int y, int w, int h) {
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    if (g.depth > 0) {
        int *c = g.clip[g.depth - 1];
        int x0 = x > c[0] ? x : c[0];
        int y0 = y > c[1] ? y : c[1];
        int x1 = (x + w) < (c[0] + c[2]) ? (x + w) : (c[0] + c[2]);
        int y1 = (y + h) < (c[1] + c[3]) ? (y + h) : (c[1] + c[3]);
        x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    }
    if (g.depth >= 16) return;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    g.clip[g.depth][0] = x;
    g.clip[g.depth][1] = y;
    g.clip[g.depth][2] = w;
    g.clip[g.depth][3] = h;
    g.depth++;
    apply_scissor();
}

void gfx_scissor_pop(void) {
    if (g.depth > 0) g.depth--;
    apply_scissor();
}

int gfx_scissor_suspend(void) {
    int depth = g.depth;
    g.clip_suspended = true;
    apply_scissor();
    return depth;
}

void gfx_scissor_restore(int depth) {
    (void)depth;
    g.clip_suspended = false;
    apply_scissor();
}

bool gfx_scissor_rect(int *x, int *y, int *w, int *h) {
    if (g.depth == 0) return false;
    int *c = g.clip[g.depth - 1];
    if (x) *x = c[0];
    if (y) *y = c[1];
    if (w) *w = c[2];
    if (h) *h = c[3];
    return true;
}

/* ---- primitives ---------------------------------------------------------- */

void gfx_clear(Surface *s, Color c) {
    (void)s;
    glClearColor((GLclampf)c.r / 255.0f, (GLclampf)c.g / 255.0f,
                 (GLclampf)c.b / 255.0f, 1.0f);
    glDisable(GL_SCISSOR_TEST);
    glClear(GL_COLOR_BUFFER_BIT);
    apply_scissor();
}

void gfx_rect(Surface *s, float x, float y, float w, float h, Color c) {
    (void)s;
    if (c.a == 0 || w <= 0.0f || h <= 0.0f) return;
    if (!inside_clip((int)x, (int)y, (int)(w + 0.5f), (int)(h + 0.5f))) return;
    glDisable(GL_TEXTURE_2D);
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_QUADS);
    glVertex2f(x, y);
    glVertex2f(x + w, y);
    glVertex2f(x + w, y + h);
    glVertex2f(x, y + h);
    glEnd();
}

void gfx_rect_i(Surface *s, int x, int y, int w, int h, Color c) {
    gfx_rect(s, (float)x, (float)y, (float)w, (float)h, c);
}

void gfx_round_rect(Surface *s, float x, float y, float w, float h,
                    float radius, Color c) {
    (void)s;
    if (c.a == 0 || w <= 0.0f || h <= 0.0f) return;
    if (!inside_clip((int)x, (int)y, (int)(w + 0.5f), (int)(h + 0.5f))) return;
    if (radius < 0.5f) {
        gfx_rect(s, x, y, w, h, c);
        return;
    }
    Pt path[MAX_PATH];
    int n = round_path(x, y, w, h, radius, path, MAX_PATH);
    if (n < 3) return;
    glDisable(GL_TEXTURE_2D);
    fill_path(path, n, c);
}

void gfx_round_border(Surface *s, float x, float y, float w, float h,
                      float radius, float t, Color c) {
    (void)s;
    if (c.a == 0 || w <= 0.0f || h <= 0.0f || t <= 0.0f) return;
    if (!inside_clip((int)x, (int)y, (int)(w + 0.5f), (int)(h + 0.5f))) return;
    /* An outline of thickness t inside the rectangle: the band between the
     * outer path and the same path inset by t. Drawing it as a strip means the
     * interior stays untouched, which is what "drawn inside" has to mean when
     * whatever is behind the border shows through. */
    Pt outer[MAX_PATH];
    Pt inner[MAX_PATH];
    float ix = x + t, iy = y + t, iw = w - 2.0f * t, ih = h - 2.0f * t;
    float ir = radius - t;
    if (iw <= 0.0f || ih <= 0.0f || ir < 0.0f) ir = 0.0f;
    float rc = radius;
    if (rc > w * 0.5f) rc = w * 0.5f;
    if (rc > h * 0.5f) rc = h * 0.5f;
    int seg = arc_segments(rc);
    int n = round_path_seg(x, y, w, h, radius, seg, outer, MAX_PATH);
    if (n < 4) return;
    /* Same number of points, so the two paths zip into one strip. */
    int m = round_path_seg(ix, iy, iw, ih, ir, seg, inner, MAX_PATH);
    if (m != n) return;
    glDisable(GL_TEXTURE_2D);
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_TRIANGLE_STRIP);
    for (int i = 0; i <= n; i++) {
        int k = i % n;
        glVertex2f(outer[k].x, outer[k].y);
        glVertex2f(inner[k].x, inner[k].y);
    }
    glEnd();
}

void gfx_mask(Surface *s, int x, int y, int w, int h, int stride,
              const unsigned char *mask, Color c) {
    (void)s;
    if (c.a == 0 || w <= 0 || h <= 0 || !mask) return;
    if (!inside_clip(x, y, w, h)) return;
    sync_atlas();
    if (!g.atlas_tex || !g.atlas_px) return;

    /* The masks are the glyph atlas: the texture coordinate falls straight out
     * of where the bitmap sits in it, so a glyph is one quad and no upload. */
    if ((uintptr_t)mask < (uintptr_t)g.atlas_px) return;
    size_t off = (size_t)((uintptr_t)mask - (uintptr_t)g.atlas_px);
    if (off + (size_t)(h - 1) * (size_t)stride + (size_t)w >
        (size_t)g.atlas_w * (size_t)g.atlas_h) {
        return;
    }
    float u0 = (float)(off % (size_t)g.atlas_w) / (float)g.atlas_w;
    float v0 = (float)(off / (size_t)g.atlas_w) / (float)g.atlas_h;
    float u1 = u0 + (float)w / (float)g.atlas_w;
    float v1 = v0 + (float)h / (float)g.atlas_h;

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g.atlas_tex);
    /* GL_ALPHA sampled only touches alpha, so the colour is the vertex colour
     * and the glyph is tinted by it - straight alpha, like the software mask. */
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_QUADS);
    glTexCoord2f(u0, v0); glVertex2f((float)x, (float)y);
    glTexCoord2f(u1, v0); glVertex2f((float)(x + w), (float)y);
    glTexCoord2f(u1, v1); glVertex2f((float)(x + w), (float)(y + h));
    glTexCoord2f(u0, v1); glVertex2f((float)x, (float)(y + h));
    glEnd();
    glDisable(GL_TEXTURE_2D);
}

static void draw_image(float x, float y, float w, float h,
                       const unsigned char *rgba, int iw, int ih,
                       float radius, float dim) {
    if (w <= 0.0f || h <= 0.0f) return;
    if (!inside_clip((int)x, (int)y, (int)(w + 0.5f), (int)(h + 0.5f))) return;
    GLuint tex = texture_for(rgba, iw, ih);
    if (!tex) return;
    /* Dimming happens inside the shape: multiplying the vertex colour by the
     * keep factor darkens the picture and leaves the corners alone. */
    float keep = 1.0f - dim;
    if (keep < 0.0f) keep = 0.0f;
    if (keep > 1.0f) keep = 1.0f;
    unsigned char k = (unsigned char)(keep * 255.0f + 0.5f);

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);
    glColor4ub(k, k, k, 255);
    if (radius >= 0.5f) {
        Pt path[MAX_PATH];
        int n = round_path(x, y, w, h, radius, path, MAX_PATH);
        if (n >= 3) fill_path_textured(path, n, x, y, w, h, (float)iw, (float)ih);
    } else {
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(x, y);
        glTexCoord2f((float)iw, 0.0f); glVertex2f(x + w, y);
        glTexCoord2f((float)iw, (float)ih); glVertex2f(x + w, y + h);
        glTexCoord2f(0.0f, (float)ih); glVertex2f(x, y + h);
        glEnd();
    }
    glDisable(GL_TEXTURE_2D);
}

void gfx_image(Surface *s, float x, float y, float w, float h,
               const unsigned char *rgba, int iw, int ih, float radius) {
    (void)s;
    draw_image(x, y, w, h, rgba, iw, ih, radius, 0.0f);
}

void gfx_image_dim(Surface *s, float x, float y, float w, float h,
                   const unsigned char *rgba, int iw, int ih, float radius,
                   float dim) {
    (void)s;
    draw_image(x, y, w, h, rgba, iw, ih, radius, dim);
}

void gfx_blend_px(Surface *s, int x, int y, Color c) {
    if (c.a == 0) return;
    gfx_rect(s, (float)x, (float)y, 1.0f, 1.0f, c);
}

/* ---- the palette reveal --------------------------------------------------
 * The frame that was on screen is kept in a texture (glCopyTexSubImage2D of the
 * back buffer, once per frame, before the swap). The circle is drawn as two
 * rings of geometry over that texture: the outer one is the old palette, and
 * the ring between `inner` and `outer` feathers from transparent to opaque, so
 * the change reads as light spreading rather than a hard wipe.
 *
 * This is the whole of what the software backend does with the same call, minus
 * the per-pixel loop. */

bool gfx_reveal_begin(Surface *s) {
    (void)s;
    return g.prev_tex != 0 && g.had_frame;
}

/* Copy the finished frame into the ring texture. The storage is allocated once
 * per window size - glCopyTexImage2D would re-specify it on every frame, and a
 * driver is free to throw the old contents away when that happens. */
void gfx_gl_keep_frame(void) {
    if (!g.ready || g.w <= 0 || g.h <= 0) return;
    if (!g.prev_tex) {
        glGenTextures(1, &g.prev_tex);
        glBindTexture(GL_TEXTURE_2D, g.prev_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g.w, g.h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
        g.prev_w = g.w;
        g.prev_h = g.h;
    } else {
        glBindTexture(GL_TEXTURE_2D, g.prev_tex);
    }
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, g.w, g.h);
    g.had_frame = true;
}

/* One ring of geometry between two radii, textured with the kept frame. */
static void reveal_ring(float ox, float oy, float r0, float r1,
                        unsigned char a0, unsigned char a1) {
    const int seg = 96;
    glBegin(GL_TRIANGLE_STRIP);
    for (int i = 0; i <= seg; i++) {
        float a = (float)i * 2.0f * 3.14159265f / (float)seg;
        float cx = cosf(a), cy = sinf(a);
        float x0 = ox + cx * r0, y0 = oy + cy * r0;
        float x1 = ox + cx * r1, y1 = oy + cy * r1;
        glColor4ub(255, 255, 255, a0);
        /* v runs the other way: the copy of the frame put the window's bottom
         * row at v = 0, while these coordinates count y downwards. */
        glTexCoord2f(x0 / (float)g.w, 1.0f - y0 / (float)g.h);
        glVertex2f(x0, y0);
        glColor4ub(255, 255, 255, a1);
        glTexCoord2f(x1 / (float)g.w, 1.0f - y1 / (float)g.h);
        glVertex2f(x1, y1);
    }
    glEnd();
}

void gfx_reveal_draw(Surface *s, float ox, float oy, float inner, float outer) {
    (void)s;
    if (!g.prev_tex || !g.had_frame || g.w <= 0 || g.h <= 0) return;
    if (outer <= inner) return;
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g.prev_tex);
    glDisable(GL_SCISSOR_TEST);
    /* Beyond the feathered edge the old palette is whole; the far ring is far
     * enough out that it covers every corner of the window. */
    reveal_ring(ox, oy, outer, outer + (float)(g.w + g.h), 255, 255);
    reveal_ring(ox, oy, inner, outer, 0, 255);
    glDisable(GL_TEXTURE_2D);
    apply_scissor();
}

/* ---- screenshots --------------------------------------------------------- */

bool gfx_gl_read_rgb(unsigned char *rgb, int w, int h) {
    if (!rgb || w <= 0 || h <= 0) return false;
    unsigned char *rgba = malloc((size_t)w * (size_t)h * 4u);
    if (!rgba) return false;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if (g.prev_tex && g.had_frame && g.prev_w == w && g.prev_h == h) {
        /* Read the frame that was presented, which platform_present() copied
         * before the swap: what a drawable holds after a swap is undefined. */
        glBindTexture(GL_TEXTURE_2D, g.prev_tex);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    } else {
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    }
    /* Either way the rows come bottom-up; a PNG wants the top row first. */
    for (int y = 0; y < h; y++) {
        const unsigned char *src = rgba + (size_t)(h - 1 - y) * (size_t)w * 4u;
        unsigned char *dst = rgb + (size_t)y * (size_t)w * 3u;
        for (int x = 0; x < w; x++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            dst += 3;
            src += 4;
        }
    }
    free(rgba);
    return true;
}

/* ---- colours ------------------------------------------------------------- */

Color gfx_rgba(uint32_t packed) {
    return (Color){(unsigned char)(packed >> 24), (unsigned char)(packed >> 16),
                   (unsigned char)(packed >> 8), (unsigned char)packed};
}

uint32_t gfx_pack_rgb(Color c) {
    return ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b;
}

/* ---- self test -----------------------------------------------------------
 * There is no pixel buffer to compare against any more, so this checks the
 * renderer the way a window does: draw, read the frame back, look at the
 * pixels. It runs inside --self-test, which has a window (or a GLX surface)
 * made by then. */
bool gfx_selftest(void) {
    if (!g.ready || g.w < 16 || g.h < 16) {
        fprintf(stderr, "gfx self-test: the GL renderer has no surface to test\n");
        return false;
    }
    bool ok = true;
    unsigned char px[4] = {0, 0, 0, 0};

    gfx_scissor_reset();
    gfx_clear(NULL, gfx_color(10, 20, 30, 255));
    gfx_round_rect(NULL, 4.0f, 4.0f, 8.0f, 8.0f, 3.0f,
                   gfx_color(200, 100, 50, 255));
    glReadPixels(8, g.h - 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (px[0] != 200 || px[1] != 100 || px[2] != 50) {
        fprintf(stderr, "gfx self-test: a rounded rectangle did not reach the frame "
                        "(%u,%u,%u)\n", px[0], px[1], px[2]);
        ok = false;
    }

    /* The corner of that rectangle is rounded, so it must still be background. */
    gfx_round_rect(NULL, 40.0f, 40.0f, 16.0f, 16.0f, 8.0f,
                   gfx_color(255, 255, 255, 255));
    glReadPixels(41, g.h - 41, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (px[0] > 40) {
        fprintf(stderr, "gfx self-test: a rounded corner was not rounded (%u)\n", px[0]);
        ok = false;
    }

    /* And the scissor has to stop a draw from leaving its box. */
    gfx_scissor_push(60, 60, 8, 8);
    gfx_rect(NULL, 0.0f, 0.0f, (float)g.w, (float)g.h,
             gfx_color(0, 255, 0, 255));
    gfx_scissor_pop();
    glReadPixels(62, g.h - 62, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (px[1] < 200) {
        fprintf(stderr, "gfx self-test: the scissor dropped a fill inside the box\n");
        ok = false;
    }
    glReadPixels(2, g.h - 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    if (px[1] > 40) {
        fprintf(stderr, "gfx self-test: the scissor let a fill escape\n");
        ok = false;
    }
    gfx_scissor_reset();
    if (ok) printf("gfx self-test: ok (rounded rect, rounded corner, scissor)\n");
    return ok;
}
