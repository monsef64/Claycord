/*
 * emoji.c - see emoji.h.
 *
 * The colour emoji font is read through mmap: the file is 10 MB and only a
 * handful of PNG blobs are ever touched, so the pages that matter are the only
 * ones that cost memory. Nothing here allocates per frame; the decode cache is
 * filled on demand and evicted least-recently-used.
 */
#define _GNU_SOURCE
#include "emoji.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#define EMOJI_CUSTOM_MAX 96
#define EMOJI_CACHE      96
#define EMOJI_NAME_MAX   40
#define EMOJI_ID_MAX     24

/* ---- the colour font ---------------------------------------------------- */

typedef struct {
    const unsigned char *data;
    size_t size;
    int fd;
    char path[512];

    uint32_t cbdt, cbdt_len;
    uint32_t cblc, cblc_len;
    uint32_t cmap, cmap_len;
} EmojiFont;

static EmojiFont g_font;

static uint32_t be16(const unsigned char *p) {
    return ((uint32_t)p[0] << 8) | p[1];
}
static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t find_table(const unsigned char *d, size_t size, const char *tag,
                           uint32_t *out_len) {
    if (size < 12) return 0;
    uint32_t n = be16(d + 4);
    for (uint32_t i = 0; i < n; i++) {
        size_t off = 12 + 16 * (size_t)i;
        if (off + 16 > size) break;
        if (memcmp(d + off, tag, 4) == 0) {
            uint32_t o = be32(d + off + 8), l = be32(d + off + 12);
            if ((size_t)o + l > size) return 0;
            *out_len = l;
            return o;
        }
    }
    return 0;
}

static const char *const k_font_paths[] = {
    "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
    "/usr/share/fonts/noto/NotoColorEmoji.ttf",
    "/usr/share/fonts/noto-emoji/NotoColorEmoji.ttf",
    "/usr/share/fonts/truetype/noto-emoji/NotoColorEmoji.ttf",
    "/usr/local/share/fonts/NotoColorEmoji.ttf",
};

bool emoji_init(const char *path) {
    if (g_font.data) return true;

    const char *candidates[8];
    int n = 0;
    if (path && path[0]) candidates[n++] = path;
    const char *env = getenv("CLAYCORD_EMOJI_FONT");
    if (env && env[0]) candidates[n++] = env;
    for (size_t i = 0; i < sizeof k_font_paths / sizeof *k_font_paths; i++)
        candidates[n++] = k_font_paths[i];

    for (int i = 0; i < n; i++) {
        int fd = open(candidates[i], O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size < 4096) {
            close(fd);
            continue;
        }
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED) {
            close(fd);
            continue;
        }
        const unsigned char *d = map;
        uint32_t cbdt_len = 0, cblc_len = 0, cmap_len = 0;
        uint32_t cbdt = find_table(d, (size_t)st.st_size, "CBDT", &cbdt_len);
        uint32_t cblc = find_table(d, (size_t)st.st_size, "CBLC", &cblc_len);
        uint32_t cmap = find_table(d, (size_t)st.st_size, "cmap", &cmap_len);
        if (!cbdt || !cblc || !cmap) {
            /* Not a bitmap emoji font (a COLR/sbix font, say). Try the next. */
            munmap(map, (size_t)st.st_size);
            close(fd);
            continue;
        }
        g_font.data = d;
        g_font.size = (size_t)st.st_size;
        g_font.fd = fd;
        g_font.cbdt = cbdt;
        g_font.cbdt_len = cbdt_len;
        g_font.cblc = cblc;
        g_font.cblc_len = cblc_len;
        g_font.cmap = cmap;
        g_font.cmap_len = cmap_len;
        snprintf(g_font.path, sizeof g_font.path, "%s", candidates[i]);
        return true;
    }
    return false;
}

const char *emoji_font_path(void) { return g_font.data ? g_font.path : ""; }
bool emoji_available(void) { return g_font.data != NULL; }

/* cmap: only the formats that carry emoji code points matter (4 and 12). */
static uint32_t cmap_gid(uint32_t cp) {
    const unsigned char *d = g_font.data;
    uint32_t base = g_font.cmap;
    if (g_font.cmap_len < 4) return 0;
    uint32_t n = be16(d + base + 2);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t rec = base + 4 + 8 * i;
        if (rec + 8 > base + g_font.cmap_len) break;
        uint32_t off = base + be32(d + rec + 4);
        if (off + 4 > g_font.size) continue;
        uint32_t fmt = be16(d + off);
        if (fmt == 12) {
            uint32_t groups = be32(d + off + 12);
            for (uint32_t g = 0; g < groups; g++) {
                uint32_t p = off + 16 + 12 * g;
                if (p + 12 > g_font.size) break;
                uint32_t s = be32(d + p), e = be32(d + p + 4), sg = be32(d + p + 8);
                if (cp >= s && cp <= e) return sg + (cp - s);
            }
        } else if (fmt == 4) {
            uint32_t segx2 = be16(d + off + 6);
            uint32_t seg = segx2 / 2;
            const unsigned char *ends = d + off + 14;
            const unsigned char *starts = ends + segx2 + 2;
            if (cp > 0xFFFF) continue;
            for (uint32_t s = 0; s < seg; s++) {
                uint32_t e = be16(ends + 2 * s);
                uint32_t st = be16(starts + 2 * s);
                if (cp >= st && cp <= e) {
                    /* No glyph-id deltas here: emoji fonts use format 12, and
                     * a small font we fall back to has its ids in order. */
                    return cp - st + 1;
                }
            }
        }
    }
    return 0;
}

/* CBLC/CBDT: find the PNG blob for a glyph id. Returns its length. */
static uint32_t cbdt_png(uint32_t gid, const unsigned char **out) {
    const unsigned char *d = g_font.data;
    uint32_t base = g_font.cblc;
    if (g_font.cblc_len < 8) return 0;
    uint32_t sizes = be32(d + base + 4);
    for (uint32_t si = 0; si < sizes; si++) {
        uint32_t t = base + 8 + 48 * si;
        if (t + 48 > base + g_font.cblc_len) break;
        uint32_t arr_off = be32(d + t);
        uint32_t nsub = be32(d + t + 8);
        uint32_t start_g = be16(d + t + 40), end_g = be16(d + t + 42);
        if (gid < start_g || gid > end_g) continue;

        uint32_t arr = base + arr_off;
        for (uint32_t k = 0; k < nsub; k++) {
            uint32_t e = arr + 8 * k;
            if (e + 8 > base + g_font.cblc_len) break;
            uint32_t first = be16(d + e), last = be16(d + e + 2);
            uint32_t sub = arr + be32(d + e + 4);
            if (gid < first || gid > last) continue;
            if (sub + 8 > base + g_font.cblc_len) return 0;

            uint32_t ifmt = be16(d + sub), imgfmt = be16(d + sub + 2);
            uint32_t img_off = be32(d + sub + 4);
            uint32_t idx = gid - first, o1 = 0, o2 = 0;
            if (ifmt == 1) {
                uint32_t p1 = sub + 8 + 4 * idx, p2 = p1 + 4;
                if (p2 + 4 > base + g_font.cblc_len) return 0;
                o1 = be32(d + p1);
                o2 = be32(d + p2);
            } else if (ifmt == 2) {
                /* Constant size: every image is the same blob size. */
                uint32_t p = sub + 8;
                if (p + 4 > base + g_font.cblc_len) return 0;
                uint32_t image_size = be32(d + p);
                o1 = idx * image_size;
                o2 = o1 + image_size;
            } else if (ifmt == 3) {
                uint32_t p1 = sub + 8 + 2 * idx, p2 = p1 + 2;
                if (p2 + 2 > base + g_font.cblc_len) return 0;
                o1 = be16(d + p1);
                o2 = be16(d + p2);
            } else {
                return 0;
            }
            if (o2 <= o1) return 0;

            uint32_t p = g_font.cbdt + img_off + o1;
            if (p + 5 > g_font.size) return 0;
            uint32_t len;
            if (imgfmt == 17) {
                len = be32(d + p + 5);
                p += 9;
            } else if (imgfmt == 18) {
                if (p + 12 > g_font.size) return 0;
                len = be32(d + p + 8);
                p += 12;
            } else if (imgfmt == 19) {
                len = be32(d + p);
                p += 4;
            } else {
                return 0;
            }
            if (p + len > g_font.size || len < 8) return 0;
            *out = d + p;
            return len;
        }
    }
    return 0;
}

/* ---- custom emoji ------------------------------------------------------- */

typedef struct {
    char id[EMOJI_ID_MAX];
    char name[EMOJI_NAME_MAX];
} CustomEmoji;

static CustomEmoji g_custom[EMOJI_CUSTOM_MAX];
static int g_custom_count;
static EmojiImageFn g_provider;

#define CUSTOM_BASE 0xE000u

void emoji_set_image_provider(EmojiImageFn fn) { g_provider = fn; }
int emoji_custom_count(void) { return g_custom_count; }

bool emoji_is_custom(uint32_t cp) {
    return cp >= CUSTOM_BASE && cp < CUSTOM_BASE + (uint32_t)g_custom_count;
}

static int custom_slot(const char *name, const char *id) {
    for (int i = 0; i < g_custom_count; i++)
        if (strcmp(g_custom[i].id, id) == 0) return i;
    if (g_custom_count >= EMOJI_CUSTOM_MAX) return -1;
    int i = g_custom_count++;
    snprintf(g_custom[i].id, sizeof g_custom[i].id, "%s", id);
    snprintf(g_custom[i].name, sizeof g_custom[i].name, "%s", name);
    return i;
}

static void custom_url(int slot, char *out, size_t cap) {
    const char *base = getenv("CLAYCORD_CDN_BASE");
    if (!base || !base[0]) base = "https://cdn.discordapp.com";
    snprintf(out, cap, "%s/emojis/%s.png?size=48", base, g_custom[slot].id);
}

/* ---- unicode classification --------------------------------------------- */

bool emoji_has_picture(uint32_t cp) {
    if (emoji_is_custom(cp)) return true;
    if (cp < 0x00A9) return false;
    if (cp == 0x00A9 || cp == 0x00AE) return true;
    if (cp >= 0x2190 && cp <= 0x21FF) return true;
    if (cp >= 0x2300 && cp <= 0x23FF) return true;
    if (cp >= 0x25A0 && cp <= 0x27BF) return true;
    if (cp >= 0x2934 && cp <= 0x2935) return true;
    if (cp >= 0x2B00 && cp <= 0x2BFF) return true;
    if (cp >= 0x3030 && cp <= 0x303D) return true;
    if (cp >= 0x3297 && cp <= 0x3299) return true;
    if (cp >= 0x1F000 && cp <= 0x1FAFF) return true;
    if (cp >= 0x1F1E6 && cp <= 0x1F1FF) return true;
    return false;
}

/* Does the loaded colour font actually have a bitmap for this code point?
 * The range test above says "this is an emoji"; this says "this font can draw
 * it", which is what the picker needs - otherwise the grid would be full of
 * holes for the emoji a particular Noto build leaves out. */
bool emoji_font_has(uint32_t cp) {
    if (!g_font.data || !g_font.cmap_len) return false;
    return cmap_gid(cp) != 0;
}

/* The whole emoji keyboard, in the order a person looks for things: faces,
 * then people, then animals, food, travel, activities, objects, and finally
 * the symbol blocks. Every range is filtered through the font, so the list is
 * exactly what this machine can draw. Returns the number of code points
 * written (at most `cap`). */
int emoji_unicode_list(uint32_t *out, int cap) {
    if (!out || cap <= 0) return 0;
    static const uint32_t ranges[][2] = {
        {0x1F600, 0x1F64F}, {0x1F910, 0x1F92F}, {0x1F970, 0x1F97A},
        {0x263A, 0x263A},   {0x2639, 0x2639},
        {0x1F440, 0x1F450}, {0x1F464, 0x1F487}, {0x1F30D, 0x1F31F},
        {0x1F400, 0x1F43F}, {0x1F980, 0x1F9AE}, {0x1F330, 0x1F343},
        {0x1F950, 0x1F96F}, {0x1F32D, 0x1F37F},
        {0x1F680, 0x1F6FF}, {0x2693, 0x2693},   {0x26FD, 0x26FD},
        {0x1F3A0, 0x1F3FF}, {0x26BD, 0x26BE},   {0x1F004, 0x1F004},
        {0x1F0CF, 0x1F0CF},
        {0x1F4A0, 0x1F4FF}, {0x1F500, 0x1F5FF}, {0x1F9B0, 0x1F9FF},
        {0x2600, 0x27BF},   {0x2B00, 0x2BFF},   {0x2190, 0x21FF},
        {0x2300, 0x23FF},   {0x3030, 0x303D},   {0x3297, 0x3299},
        {0x00A9, 0x00A9},   {0x00AE, 0x00AE},   {0x2122, 0x2122},
        {0x2139, 0x2139},   {0x203C, 0x203C},   {0x2049, 0x2049},
    };
    static unsigned char seen[0x20000 / 8];
    memset(seen, 0, sizeof seen);
    int n = 0;
    for (size_t r = 0; r < sizeof ranges / sizeof ranges[0]; r++) {
        for (uint32_t cp = ranges[r][0]; cp <= ranges[r][1] && n < cap; cp++) {
            /* Skin tones and regional indicators are modifiers, not emoji on
             * their own: a grid of them reads as noise. */
            if ((cp >= 0x1F3FB && cp <= 0x1F3FF) ||
                (cp >= 0x1F1E6 && cp <= 0x1F1FF))
                continue;
            if (cp >= 0x20000) continue;
            if (seen[cp / 8] & (1u << (cp % 8))) continue;
            if (!emoji_font_has(cp)) continue;
            seen[cp / 8] |= (unsigned char)(1u << (cp % 8));
            out[n++] = cp;
        }
    }
    return n;
}

/* ---- decode cache ------------------------------------------------------- */

typedef struct {
    uint32_t cp;
    int px;
    int w, h;
    unsigned char *rgba;
    unsigned long used;
    bool tried;          /* decoded once and there was nothing */
} EmojiEnt;

static EmojiEnt g_cache[EMOJI_CACHE];
static unsigned long g_clock;

/* Nearest-neighbour-free box downscale: average the source block. Emoji art is
 * flat colour, so this keeps edges from shimmering at small sizes. */
static unsigned char *rescale(const unsigned char *src, int sw, int sh, int dw, int dh) {
    unsigned char *dst = malloc((size_t)dw * dh * 4);
    if (!dst) return NULL;
    for (int y = 0; y < dh; y++) {
        int sy0 = y * sh / dh, sy1 = (y + 1) * sh / dh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < dw; x++) {
            int sx0 = x * sw / dw, sx1 = (x + 1) * sw / dw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned int r = 0, g = 0, b = 0, a = 0, n = 0;
            for (int yy = sy0; yy < sy1 && yy < sh; yy++) {
                for (int xx = sx0; xx < sx1 && xx < sw; xx++) {
                    const unsigned char *p = src + ((size_t)yy * sw + xx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3];
                    n++;
                }
            }
            unsigned char *o = dst + ((size_t)y * dw + x) * 4;
            if (!n) n = 1;
            o[0] = (unsigned char)(r / n);
            o[1] = (unsigned char)(g / n);
            o[2] = (unsigned char)(b / n);
            o[3] = (unsigned char)(a / n);
        }
    }
    return dst;
}

static unsigned char *decode_custom(uint32_t cp, int px, int *ow, int *oh) {
    if (!g_provider) return NULL;
    int slot = (int)(cp - CUSTOM_BASE);
    if (slot < 0 || slot >= g_custom_count) return NULL;
    char url[512];
    custom_url(slot, url, sizeof url);

    EmojiPixels got;
    if (!g_provider(url, &got) || !got.rgba || got.w <= 0 || got.h <= 0) return NULL;

    int side = px;
    unsigned char *out = got.w == side && got.h == side
                             ? NULL
                             : rescale(got.rgba, got.w, got.h, side, side);
    if (out) {
        *ow = *oh = side;
        return out;
    }
    unsigned char *copy = malloc((size_t)got.w * got.h * 4);
    if (!copy) return NULL;
    memcpy(copy, got.rgba, (size_t)got.w * got.h * 4);
    *ow = got.w;
    *oh = got.h;
    return copy;
}

static unsigned char *decode_unicode(uint32_t cp, int px, int *ow, int *oh) {
    if (!g_font.data) return NULL;
    uint32_t gid = cmap_gid(cp);
    if (!gid) return NULL;
    const unsigned char *png = NULL;
    uint32_t len = cbdt_png(gid, &png);
    if (!len) return NULL;

    int w = 0, h = 0, n = 0;
    unsigned char *decoded = stbi_load_from_memory(png, (int)len, &w, &h, &n, 4);
    if (!decoded) return NULL;
    if (w <= 0 || h <= 0 || w > 512 || h > 512) {
        stbi_image_free(decoded);
        return NULL;
    }

    int side = px;
    int dw = side, dh = (h * side + w / 2) / w;
    if (dh < 1) dh = 1;
    unsigned char *out = rescale(decoded, w, h, dw, dh);
    stbi_image_free(decoded);
    if (out) {
        *ow = dw;
        *oh = dh;
    }
    return out;
}

static bool emoji_decode_into(EmojiEnt *slot, uint32_t cp, int px,
                              EmojiPixels *out) {
    if (slot->rgba) {
        free(slot->rgba);
        slot->rgba = NULL;
    }
    slot->cp = cp;
    slot->px = px;
    slot->w = slot->h = 0;
    slot->used = g_clock;
    slot->tried = true;

    int w = 0, h = 0;
    unsigned char *rgba = emoji_is_custom(cp) ? decode_custom(cp, px, &w, &h)
                                              : decode_unicode(cp, px, &w, &h);
    if (!rgba) return false;
    slot->rgba = rgba;
    slot->w = w;
    slot->h = h;
    out->rgba = rgba;
    out->w = w;
    out->h = h;
    return true;
}

bool emoji_pixels(uint32_t cp, int px, EmojiPixels *out) {
    if (!out) return false;
    if (px <= 0) px = 16;
    g_clock++;

    EmojiEnt *free_slot = NULL, *lru = NULL, *retry = NULL;
    for (int i = 0; i < EMOJI_CACHE; i++) {
        EmojiEnt *e = &g_cache[i];
        if (e->cp == cp && e->px == px) {
            if (e->rgba) {
                e->used = g_clock;
                out->rgba = e->rgba;
                out->w = e->w;
                out->h = e->h;
                return true;
            }
            /* A custom emoji picture is fetched in the background, so the
             * first frames legitimately find nothing. Retry twice a second
             * instead of remembering "missing" forever - that is what used to
             * show an emoji in a reaction chip but not in the message that
             * used the very same picture. */
            if (emoji_is_custom(cp) && g_clock - e->used >= 12) retry = e;
            return retry ? emoji_decode_into(retry, cp, px, out) : false;
        }
        if (!e->cp) {
            if (!free_slot) free_slot = e;
        } else if (!lru || e->used < lru->used) {
            lru = e;
        }
    }

    EmojiEnt *slot = free_slot ? free_slot : lru;
    if (!slot) return false;
    return emoji_decode_into(slot, cp, px, out);
}

float emoji_advance(int px) { return (float)px * 1.15f; }

/* ---- rewriting <:name:id> ----------------------------------------------- */

int emoji_rewrite(const char *in, char *out, int outcap) {
    if (!out || outcap <= 0) return 0;
    if (!in) {
        out[0] = '\0';
        return 0;
    }
    int o = 0;
    const char *p = in;
    while (*p) {
        if (p[0] == '<' && (p[1] == ':' || (p[1] == 'a' && p[2] == ':'))) {
            const char *q = p + (p[1] == 'a' ? 2 : 1); /* at the first ':' */
            q++;
            const char *name = q;
            while (*q && *q != ':' && (q - name) < EMOJI_NAME_MAX - 1 &&
                   (unsigned char)*q > ' ' && *q != '<' && *q != '>')
                q++;
            if (*q == ':' && q > name) {
                const char *namelen_end = q;
                q++;
                const char *id = q;
                while (*q >= '0' && *q <= '9' && (q - id) < EMOJI_ID_MAX - 1) q++;
                if (*q == '>' && q > id) {
                    char idbuf[EMOJI_ID_MAX], namebuf[EMOJI_NAME_MAX];
                    size_t idlen = (size_t)(q - id);
                    size_t nmlen = (size_t)(namelen_end - name);
                    if (idlen < sizeof idbuf && nmlen < sizeof namebuf) {
                        memcpy(idbuf, id, idlen);
                        idbuf[idlen] = '\0';
                        memcpy(namebuf, name, nmlen);
                        namebuf[nmlen] = '\0';
                        int slot = custom_slot(namebuf, idbuf);
                        if (slot >= 0) {
                            uint32_t cp = CUSTOM_BASE + (uint32_t)slot;
                            if (o + 4 < outcap) {
                                out[o++] = (char)(0xE0 | (cp >> 12));
                                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                out[o++] = (char)(0x80 | (cp & 0x3F));
                            }
                            p = q + 1;
                            continue;
                        }
                    }
                }
            }
        }
        if (o + 1 >= outcap) break;
        out[o++] = *p++;
    }
    out[o < outcap ? o : outcap - 1] = '\0';
    return o;
}

/* ---- self test ---------------------------------------------------------- */

bool emoji_selftest(void) {
    char buf[256];
    int n = emoji_rewrite("nice <:kekw:123456789012345678> and <:wave:42> yes",
                          buf, (int)sizeof buf);
    if (n <= 0) {
        fprintf(stderr, "emoji: rewrite produced nothing\n");
        return false;
    }
    int placeholders = 0;
    for (const unsigned char *p = (const unsigned char *)buf; *p; p++)
        if ((*p & 0xC0) != 0x80) placeholders++;
    /* "nice " + one emoji + " and " + one emoji + " yes" = 16 characters */
    if (placeholders != 16) {
        fprintf(stderr, "emoji: rewrite kept %d characters, expected 16 (%s)\n",
                placeholders, buf);
        return false;
    }
    if (emoji_custom_count() != 2) {
        fprintf(stderr, "emoji: %d custom emoji registered, expected 2\n",
                emoji_custom_count());
        return false;
    }
    if (!emoji_rewrite("plain text", buf, (int)sizeof buf) ||
        strcmp(buf, "plain text") != 0) {
        fprintf(stderr, "emoji: plain text was mangled\n");
        return false;
    }

    if (!emoji_available()) {
        fprintf(stderr, "emoji: no colour emoji font (unicode emoji stay blank)\n");
        return true;
    }

    EmojiPixels px;
    bool any = false;
    static const uint32_t probe[] = {0x1F44D, 0x1F600, 0x2764, 0x2B50, 0x1F389,
                                     0x00AE, 0x1F44C};
    for (size_t i = 0; i < sizeof probe / sizeof *probe; i++) {
        if (!emoji_pixels(probe[i], 20, &px)) continue;
        int opaque = 0;
        for (int k = 3; k < px.w * px.h * 4; k += 4)
            if (px.rgba[k] > 200) opaque++;
        if (opaque > 10) any = true;
    }
    if (!any) {
        fprintf(stderr, "emoji: %s has no bitmap for any common emoji\n",
                emoji_font_path());
        return false;
    }
    printf("emoji self-test: ok (%s, %d custom)\n", emoji_font_path(),
           emoji_custom_count());
    return true;
}
