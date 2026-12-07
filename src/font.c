/*
 * font.c - TrueType loading, glyph atlas, bidi + shaping, drawing.
 *
 * The atlas is a single 8-bit coverage bitmap shared by every size: each
 * (pixel size, glyph id) pair is rasterised once by stb_truetype and packed
 * into the next free shelf. Drawing is then a matter of blitting tinted copies
 * of those small bitmaps, which is why the renderer never needs a GPU.
 *
 * When HarfBuzz and FriBidi are available the text is shaped: FriBidi decides
 * the visual order of the characters of a line, and HarfBuzz turns each
 * directional run into glyph ids and advances, so Arabic joins and ligatures
 * form. Without them the same API still works, using one glyph per code point,
 * and font_shaping_available() tells the caller to warn.
 */
#include "font.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "stb_truetype.h"

#ifdef CLAYCORD_HAVE_HARFBUZZ
#include <fribidi.h>
#include <hb-ot.h>
#include <hb.h>
#endif

#define ATLAS_W 1024
#define ATLAS_H 1024
#define CACHE_CAP 8192          /* power of two */
#define MEASURE_CAP 512
#define MEASURE_TEXT_MAX 96
#define MAX_CP 2048
#define MAX_GLYPHS 4096

typedef struct GlyphEnt {
    uint32_t key;          /* (px << 21) | glyph id, 0 = empty */
    uint16_t ax, ay;       /* atlas position */
    uint16_t w, h;
    int16_t xoff;          /* bitmap left, relative to the pen */
    int16_t yoff;          /* bitmap top, relative to the baseline */
    float advance;
} GlyphEnt;

static struct {
    unsigned char *data;
    size_t size;
    char path[512];
    stbtt_fontinfo info;
    int upem;
    bool ready;
} g_font;

static unsigned char g_atlas[ATLAS_W * ATLAS_H];
static int g_atlas_x, g_atlas_y, g_atlas_row;

static GlyphEnt g_cache[CACHE_CAP];
static int g_cache_count;

static struct {
    uint32_t hash;
    int px;
    int len;
    float width;
    char text[MEASURE_TEXT_MAX];
} g_measure[MEASURE_CAP];

#ifdef CLAYCORD_HAVE_HARFBUZZ
static hb_face_t *g_hb_face;
static hb_font_t *g_hb_font_cache[8];
static int g_hb_font_px[8];
static int g_hb_font_n;

static hb_font_t *hb_font_for(int px) {
    for (int i = 0; i < g_hb_font_n; i++)
        if (g_hb_font_px[i] == px) return g_hb_font_cache[i];
    if (!g_hb_face) return NULL;
    hb_font_t *f = hb_font_create(g_hb_face);
    /* scale in 26.6 pixel units: one ascent of `px` pixels is px*64 */
    hb_font_set_scale(f, px * 64, px * 64);
    hb_ot_font_set_funcs(f);
    if (g_hb_font_n < (int)(sizeof g_hb_font_cache / sizeof g_hb_font_cache[0])) {
        g_hb_font_px[g_hb_font_n] = px;
        g_hb_font_cache[g_hb_font_n++] = f;
    }
    return f;
}
#endif

/* ---- font discovery ----------------------------------------------------- */

static const char *const FONT_CANDIDATES[] = {
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/noto/NotoSansArabic-Regular.ttf",
    "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/TTF/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
    "/Library/Fonts/Arial.ttf",
    "C:/Windows/Fonts/arial.ttf",
};

static unsigned char *read_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    unsigned char *buf = (unsigned char *)malloc((size_t)n);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_size = (size_t)n;
    return buf;
}

const char *font_path(void) { return g_font.ready ? g_font.path : ""; }

bool font_shaping_available(void) {
#ifdef CLAYCORD_HAVE_HARFBUZZ
    return g_hb_face != NULL;
#else
    return false;
#endif
}

bool font_init(void) {
    const char *forced = getenv("CLAYCORD_FONT");
    char chosen[512] = "";

    if (forced && forced[0]) {
        str_cpy(chosen, sizeof chosen, forced);
    } else {
        for (size_t i = 0; i < sizeof FONT_CANDIDATES / sizeof FONT_CANDIDATES[0]; i++) {
            FILE *f = fopen(FONT_CANDIDATES[i], "rb");
            if (!f) continue;
            fclose(f);
            str_cpy(chosen, sizeof chosen, FONT_CANDIDATES[i]);
            break;
        }
    }
    if (!chosen[0]) {
        fprintf(stderr, "claycord: no TrueType font found; set CLAYCORD_FONT\n");
        return false;
    }

    size_t size = 0;
    unsigned char *data = read_file(chosen, &size);
    if (!data) {
        fprintf(stderr, "claycord: cannot read font %s\n", chosen);
        return false;
    }

    int off = stbtt_GetFontOffsetForIndex(data, 0);
    if (off < 0 || !stbtt_InitFont(&g_font.info, data, off)) {
        fprintf(stderr, "claycord: %s is not a usable TrueType font\n", chosen);
        free(data);
        return false;
    }

    g_font.data = data;
    g_font.size = size;
    str_cpy(g_font.path, sizeof g_font.path, chosen);
    g_font.upem = 2048;
    stbtt_GetFontVMetrics(&g_font.info, NULL, NULL, NULL);
    g_font.ready = true;

#ifdef CLAYCORD_HAVE_HARFBUZZ
    hb_blob_t *blob = hb_blob_create((const char *)data, (unsigned)size,
                                     HB_MEMORY_MODE_READONLY, NULL, NULL);
    g_hb_face = hb_face_create(blob, 0);
    hb_blob_destroy(blob);
#endif
    return true;
}

/* ---- metrics ------------------------------------------------------------ */

float font_ascent(int px) {
    if (!g_font.ready) return (float)px * 0.8f;
    int a = 0, d = 0, g = 0;
    stbtt_GetFontVMetrics(&g_font.info, &a, &d, &g);
    return stbtt_ScaleForPixelHeight(&g_font.info, (float)px) * (float)a;
}

float font_descent(int px) {
    if (!g_font.ready) return (float)px * 0.2f;
    int a = 0, d = 0, g = 0;
    stbtt_GetFontVMetrics(&g_font.info, &a, &d, &g);
    return stbtt_ScaleForPixelHeight(&g_font.info, (float)px) * (float)-d;
}

float font_line_height(int px) { return font_ascent(px) + font_descent(px); }

/* ---- glyph cache & atlas ------------------------------------------------ */

int font_cache_entries(void) { return g_cache_count; }

int font_atlas_height(void) { return g_atlas_y + g_atlas_row; }

static void atlas_reset(void) {
    memset(g_cache, 0, sizeof g_cache);
    g_cache_count = 0;
    g_atlas_x = g_atlas_y = g_atlas_row = 0;
}

static GlyphEnt *cache_slot(uint32_t key) {
    uint32_t i = (key * 2654435761u) & (CACHE_CAP - 1);
    for (int probe = 0; probe < 64; probe++) {
        GlyphEnt *e = &g_cache[(i + (uint32_t)probe) & (CACHE_CAP - 1)];
        if (e->key == 0 || e->key == key) return e;
    }
    return NULL;
}

/* Rasterise (px, gid) into the atlas and return its entry, or NULL when the
 * glyph has no outline (space, combining marks, missing glyphs). */
static GlyphEnt *glyph_get(int px, unsigned gid) {
    uint32_t key = ((uint32_t)px << 21) | (gid & 0x1FFFFFu);
    if (key == 0) return NULL;
    GlyphEnt *hit = cache_slot(key);
    if (hit && hit->key == key) return hit->w ? hit : NULL;

    float scale = stbtt_ScaleForPixelHeight(&g_font.info, (float)px);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&g_font.info, (int)gid, &adv, &lsb);
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphBitmapBox(&g_font.info, (int)gid, scale, scale, &x0, &y0, &x1, &y1);
    int w = x1 - x0, h = y1 - y0;

    if (w < 0) w = 0;
    if (h < 0) h = 0;

    if (w > 0 && h > 0) {
        if (g_atlas_x + w > ATLAS_W) {
            g_atlas_y += g_atlas_row + 1;
            g_atlas_x = 0;
            g_atlas_row = 0;
        }
        if (g_atlas_y + h > ATLAS_H) {
            atlas_reset(); /* pathological sizes: start the atlas over */
        }
        if (!hit) return NULL;
        hit->key = key;
        hit->ax = (uint16_t)g_atlas_x;
        hit->ay = (uint16_t)g_atlas_y;
        hit->w = (uint16_t)w;
        hit->h = (uint16_t)h;
        hit->xoff = (int16_t)x0;
        hit->yoff = (int16_t)y0;
        hit->advance = (float)adv * scale;
        unsigned char *dst = g_atlas + (size_t)g_atlas_y * ATLAS_W + (size_t)g_atlas_x;
        stbtt_MakeGlyphBitmap(&g_font.info, dst, w, h, ATLAS_W, scale, scale, (int)gid);
        g_atlas_x += w + 1;
        if (h > g_atlas_row) g_atlas_row = h;
        g_cache_count++;
        return hit->w ? hit : NULL;
    }

    /* No bitmap (space): keep the advance so measurement stays right. */
    if (hit && hit->key == 0) {
        hit->key = key;
        hit->w = hit->h = 0;
        hit->advance = (float)adv * scale;
        g_cache_count++;
    }
    return NULL;
}

/* ---- shaping ------------------------------------------------------------ */

typedef struct ShapedGlyph {
    unsigned gid;
    float xa; /* advance */
    float xo, yo;
} ShapedGlyph;

static int utf8_decode(const char *s, int len, uint32_t *out, int cap) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    size_t bytes = (len < 0) ? strlen(s) : (size_t)len;
    const unsigned char *end = p + bytes;
    while (p < end && n < cap) {
        uint32_t c = *p++;
        if (c < 0x80) {
            out[n++] = c;
        } else if ((c & 0xE0) == 0xC0 && p < end) {
            out[n++] = ((c & 0x1F) << 6) | (*p++ & 0x3F);
        } else if ((c & 0xF0) == 0xE0 && p + 1 < end) {
            uint32_t c2 = *p++, c3 = *p++;
            out[n++] = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);
        } else if ((c & 0xF8) == 0xF0 && p + 2 < end) {
            uint32_t c2 = *p++, c3 = *p++, c4 = *p++;
            out[n++] = ((c & 0x07) << 18) | ((c2 & 0x3F) << 12) |
                       ((c3 & 0x3F) << 6) | (c4 & 0x3F);
        } else {
            out[n++] = 0xFFFD;
        }
    }
    return n;
}

#ifdef CLAYCORD_HAVE_HARFBUZZ
/* Shape one run of `cp[start..start+len)` in the given direction. */
static int shape_run(uint32_t *cp, int start, int len, int px, bool rtl,
                     ShapedGlyph *out, int cap) {
    if (len <= 0 || cap <= 0) return 0;
    hb_font_t *font = hb_font_for(px);
    if (!font) return 0;

    hb_buffer_t *buf = hb_buffer_create();
    hb_buffer_add_utf32(buf, cp, len + start, (unsigned)start, len);
    hb_buffer_set_direction(buf, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_guess_segment_properties(buf);
    hb_shape(font, buf, NULL, 0);

    unsigned count = 0;
    hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, &count);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(buf, &count);
    int n = 0;
    for (unsigned i = 0; i < count && n < cap; i++) {
        out[n].gid = info[i].codepoint;
        out[n].xa = (float)pos[i].x_advance / 64.0f;
        out[n].xo = (float)pos[i].x_offset / 64.0f;
        out[n].yo = (float)pos[i].y_offset / 64.0f;
        n++;
    }
    hb_buffer_destroy(buf);
    return n;
}

/* Full paragraph: FriBidi for order, HarfBuzz for shape. */
static int shape_text(const char *s, int len, int px, ShapedGlyph *out, int cap) {
    uint32_t cp[MAX_CP];
    int n = utf8_decode(s, len, cp, MAX_CP);
    if (n <= 0) return 0;

    uint32_t visual[MAX_CP];
    FriBidiStrIndex v2l[MAX_CP], l2v[MAX_CP];
    FriBidiLevel levels[MAX_CP];
    FriBidiParType par = FRIBIDI_PAR_ON;
    memset(levels, 0, sizeof levels);
    memset(v2l, 0, sizeof v2l);

    if (!fribidi_log2vis(cp, n, &par, visual, l2v, v2l, levels)) {
        /* bidi failed: shape as one left-to-right run rather than nothing */
        return shape_run(cp, 0, n, px, false, out, cap);
    }

    int written = 0;
    int i = 0;
    while (i < n && written < cap) {
        int level = levels[v2l[i]];
        int j = i;
        while (j + 1 < n && levels[v2l[j + 1]] == level) j++;

        /* The run covers visual positions [i..j]; its logical start is the
         * lowest logical index inside it, which works for both directions. */
        int start = v2l[i], count = j - i + 1;
        for (int k = i; k <= j; k++)
            if (v2l[k] < start) start = v2l[k];

        bool rtl = (level & 1) != 0;
        written += shape_run(cp, start, count, px, rtl, out + written, cap - written);
        i = j + 1;
    }
    return written;
}
#else
/* No HarfBuzz: one glyph per code point, in logical order. */
static int shape_text(const char *s, int len, int px, ShapedGlyph *out, int cap) {
    uint32_t cp[MAX_CP];
    int n = utf8_decode(s, len, cp, MAX_CP);
    float scale = stbtt_ScaleForPixelHeight(&g_font.info, (float)px);
    int written = 0;
    for (int i = 0; i < n && written < cap; i++) {
        int gid = stbtt_FindGlyphIndex(&g_font.info, (int)cp[i]);
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&g_font.info, gid, &adv, &lsb);
        out[written].gid = (unsigned)gid;
        out[written].xa = (float)adv * scale;
        out[written].xo = out[written].yo = 0.0f;
        written++;
    }
    return written;
}
#endif

/* ---- measuring & drawing ------------------------------------------------ */

float font_measure(int px, const char *s, int len) {
    if (!s || !s[0] || px <= 0) return 0.0f;
    if (!g_font.ready) return 0.0f;
    if (len < 0) len = (int)strlen(s);

    uint32_t hash = 2166136261u;
    for (int i = 0; i < len; i++) {
        hash ^= (unsigned char)s[i];
        hash *= 16777619u;
    }
    uint32_t slot = hash & (MEASURE_CAP - 1);
    if (g_measure[slot].hash == hash && g_measure[slot].px == px &&
        g_measure[slot].len == len && g_measure[slot].text[0] &&
        memcmp(g_measure[slot].text, s, (size_t)len) == 0)
        return g_measure[slot].width;

    ShapedGlyph glyphs[MAX_GLYPHS];
    int n = shape_text(s, len, px, glyphs, MAX_GLYPHS);
    float w = 0.0f;
    for (int i = 0; i < n; i++) w += glyphs[i].xa;
    if (w < 0.0f) w = 0.0f;

    if (len < MEASURE_TEXT_MAX) {
        g_measure[slot].hash = hash;
        g_measure[slot].px = px;
        g_measure[slot].len = len;
        g_measure[slot].width = w;
        memcpy(g_measure[slot].text, s, (size_t)len);
        g_measure[slot].text[len] = '\0';
    }
    return w;
}

void font_draw(Surface *surf, float x, float baseline, int px, Color c,
               const char *s, int len) {
    if (!surf || !s || !s[0] || px <= 0 || !g_font.ready || c.a == 0) return;
    if (len < 0) len = (int)strlen(s);

    ShapedGlyph glyphs[MAX_GLYPHS];
    int n = shape_text(s, len, px, glyphs, MAX_GLYPHS);
    float pen = x;
    for (int i = 0; i < n; i++) {
        GlyphEnt *g = glyph_get(px, glyphs[i].gid);
        if (g) {
            const unsigned char *mask = g_atlas + (size_t)g->ay * ATLAS_W + g->ax;
            /* yoff is negative for a bitmap above the baseline (the usual
             * case), so it is added, not subtracted. */
            gfx_mask(surf, (int)floorf(pen + glyphs[i].xo + (float)g->xoff + 0.5f),
                     (int)floorf(baseline + (float)g->yoff - glyphs[i].yo + 0.5f),
                     g->w, g->h, ATLAS_W, mask, c);
        }
        pen += glyphs[i].xa;
    }
}

/* ---- probe -------------------------------------------------------------- */

/* Encode one code point as UTF-8 into `out` (4 bytes max). Returns the length. */
static int utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

bool font_probe(const char *s, int px) {
    if (!g_font.ready || !s) return false;
    if (px <= 0) px = 16;

    printf("text-probe: px=%d shaping=%s\n", px,
           font_shaping_available() ? "on (HarfBuzz + FriBidi)" : "off");

    uint32_t cp[MAX_CP];
    int n = utf8_decode(s, -1, cp, MAX_CP);
    printf("text-probe: %d code points:", n);
    for (int i = 0; i < n; i++) printf(" U+%04X", (unsigned)cp[i]);
    printf("\n");

#ifdef CLAYCORD_HAVE_HARFBUZZ
    /* What the bidi pass decided: the visual order is what gets drawn, so this
     * is the part worth printing. */
    {
        uint32_t visual[MAX_CP];
        FriBidiStrIndex v2l[MAX_CP];
        FriBidiLevel levels[MAX_CP];
        FriBidiParType par = FRIBIDI_PAR_ON;
        memset(levels, 0, sizeof levels);
        memset(v2l, 0, sizeof v2l);
        if (fribidi_log2vis(cp, n, &par, visual, NULL, v2l, levels)) {
            printf("text-probe: base direction %s\n",
                   FRIBIDI_IS_RTL(par) ? "RTL" : "LTR");
            printf("text-probe: visual order:");
            for (int i = 0; i < n; i++) printf(" U+%04X", (unsigned)visual[i]);
            printf("\n");
            /* fribidi_log2vis is the legacy call: it reorders *and* applies
             * FriBidi's own Arabic shaping, which is why the letters above show
             * up as presentation forms (U+FE70..U+FEFF). What is drawn uses the
             * original code points from HarfBuzz instead; this line is only
             * here so a CI step can assert that bidi ordering happened. */
            printf("text-probe: note: the order above is FriBidi's, "
                   "HarfBuzz shaped the original letters\n");
        }
    }
#endif

    ShapedGlyph glyphs[MAX_GLYPHS];
    int g = shape_text(s, -1, px, glyphs, MAX_GLYPHS);
    float total = 0.0f;
    for (int i = 0; i < g; i++) total += glyphs[i].xa;
    printf("text-probe: %d glyphs in visual order:", g);
    for (int i = 0; i < g && i < 24; i++) printf(" %u", glyphs[i].gid);
    printf("%s\n", g > 24 ? " ..." : "");
    printf("text-probe: shaped width %.1f px\n", total);

    /* The same characters shaped one at a time, i.e. what a missing shaper
     * looks like. Joining makes a word narrower than its isolated letters. */
    float isolated = 0.0f;
    for (int i = 0; i < n; i++) {
        char one[4];
        int len = utf8_encode(cp[i], one);
        ShapedGlyph tmp[16];
        int k = shape_text(one, len, px, tmp, 16);
        for (int j = 0; j < k; j++) isolated += tmp[j].xa;
    }
    printf("text-probe: isolated width %.1f px (%s)\n", isolated,
           total < isolated ? "joined" : "NOT joined");
    return g > 0;
}

/* ---- self test ---------------------------------------------------------- */

bool font_selftest(void) {
    if (!g_font.ready) {
        fprintf(stderr, "font: no font loaded (set CLAYCORD_FONT)\n");
        return false;
    }
    bool ok = true;

    float w = font_measure(15, "Hello", 5);
    if (w < 10.0f) {
        fprintf(stderr, "font: 'Hello' measured %.1f px\n", w);
        ok = false;
    }
    if (!(font_ascent(15) > 0.0f) || !(font_descent(15) > 0.0f)) {
        fprintf(stderr, "font: metrics are missing\n");
        ok = false;
    }

    /* 32x32 scratch surface: drawing has to leave ink behind. */
    unsigned char buf[32 * 32 * 4];
    memset(buf, 0, sizeof buf);
    Surface s = {.px = buf, .w = 32, .h = 32, .pitch = 32 * 4};
    gfx_scissor_reset();
    font_draw(&s, 1.0f, 22.0f, 16, gfx_color(255, 255, 255, 255), "Hg", 2);
    int lit = 0;
    for (int i = 0; i < 32 * 32; i++)
        if (buf[i * 4] > 0) lit++;
    if (lit < 12) {
        fprintf(stderr, "font: drawing 'Hg' lit only %d pixels\n", lit);
        ok = false;
    }

    /* Arabic: the shaped form must be narrower than the sum of the isolated
     * letters, because joining pulls them together. */
    const char *arabic = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7"; /* مرحبا */
    float shaped = font_measure(16, arabic, -1);
    if (shaped <= 0.0f) {
        fprintf(stderr, "font: Arabic text measured %.1f px\n", shaped);
        ok = false;
    }
#ifdef CLAYCORD_HAVE_HARFBUZZ
    if (!font_shaping_available()) {
        fprintf(stderr, "font: built with HarfBuzz but no face was created\n");
        ok = false;
    } else {
        /* Isolated letters: 5 separate shapes, deliberately unshaped. */
        float isolated = 0.0f;
        for (int i = 0; i < 5; i++) {
            uint32_t cp = 0;
            utf8_decode(arabic + i * 2, 2, &cp, 1);
            ShapedGlyph g[4];
            int n = shape_run(&cp, 0, 1, 16, true, g, 4);
            for (int k = 0; k < n; k++) isolated += g[k].xa;
        }
        if (!(shaped < isolated)) {
            fprintf(stderr, "font: Arabic did not join (%.1f >= %.1f px)\n",
                    shaped, isolated);
            ok = false;
        }
    }
#endif

    if (ok) {
        printf("font self-test: ok (%s, %d glyphs, atlas %dpx, bidi+shaping %s)\n",
               g_font.path, font_cache_entries(), font_atlas_height(),
               font_shaping_available() ? "on" : "off");
    }
    return ok;
}
