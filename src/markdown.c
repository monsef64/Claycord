/*
 * markdown.c - Discord Markdown parser and line wrapper (see markdown.h).
 *
 * The parser works on one message at a time. It copies the visible characters
 * (markers removed) into a scratch buffer and records styled byte ranges. A
 * second pass turns those ranges into lines: words are measured with the real
 * shaper, moved to the next line when they no longer fit, and long words are
 * split at UTF-8 boundaries. Only the finished objects are copied into the
 * caller's arena, which keeps per-frame allocation to three exact-sized blocks
 * per text.
 */
#include "bidi.h"
#include "markdown.h"

#include "config.h"
#include "font.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MD_MAX_PARSED 256
#define MD_MAX_LAID 512
#define MD_MAX_LINES 192
#define MD_MAX_OUT (CONTENT_MAX + 512)
#define MD_MAX_DEPTH 8

typedef struct {
    char text[MD_MAX_OUT];
    int text_len;
    MdRun runs[MD_MAX_PARSED];
    int run_count;
    int base_px;
} Parser;

/* ---- arena --------------------------------------------------------------- */

static size_t align8(size_t n) { return (n + 7u) & ~(size_t)7u; }

void md_arena_init(MdArena *a, void *mem, size_t cap) {
    if (!a) return;
    a->mem = (char *)mem;
    a->cap = cap;
    a->used = 0;
}

void md_arena_reset(MdArena *a) {
    if (a) a->used = 0;
}

static void *arena_alloc(MdArena *a, size_t n) {
    if (!a || !a->mem || n == 0) return NULL;
    size_t at = align8(a->used);
    if (at > a->cap || n > a->cap - at) return NULL;
    a->used = at + n;
    return a->mem + at;
}

/* ---- tiny UTF-8 helpers -------------------------------------------------- */

static int utf8_len(const char *s, int len) {
    if (len <= 0) return 0;
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0 && len >= 2) return 2;
    if ((c & 0xF0) == 0xE0 && len >= 3) return 3;
    if ((c & 0xF8) == 0xF0 && len >= 4) return 4;
    return 1;
}

static bool is_space(char c) { return c == ' ' || c == '\t'; }

/* ---- parser -------------------------------------------------------------- */

static void emit(Parser *p, const char *s, int len, unsigned flags, int px) {
    if (!s || len <= 0) return;
    if (len > MD_MAX_OUT - p->text_len) len = MD_MAX_OUT - p->text_len;
    if (len <= 0) return;

    int start = p->text_len;
    memcpy(p->text + start, s, (size_t)len);
    p->text_len += len;

    MdRun *prev = p->run_count > 0 ? &p->runs[p->run_count - 1] : NULL;
    if (prev && prev->flags == flags && prev->px == (unsigned short)px &&
        prev->start + prev->len == start) {
        prev->len += len;
        return;
    }
    if (p->run_count < MD_MAX_PARSED) {
        MdRun *r = &p->runs[p->run_count++];
        r->start = start;
        r->len = len;
        r->flags = flags;
        r->px = (unsigned short)px;
        r->x = 0.0f;
    }
}

static void emit_char(Parser *p, char c, unsigned flags, int px) {
    emit(p, &c, 1, flags, px);
}

/* Find `needle` after `from`, without crossing the end of the line. */
static int find_marker(const char *s, int from, int len, const char *needle) {
    int n = (int)strlen(needle);
    if (n <= 0) return -1;
    for (int i = from; i + n <= len; i++) {
        if (s[i] == '\n') return -1;
        if (memcmp(s + i, needle, (size_t)n) == 0) {
            /* A backslash-escaped marker is literal text. */
            int backslashes = 0;
            for (int k = i - 1; k >= 0 && s[k] == '\\'; k--) backslashes++;
            if (backslashes & 1) continue;
            return i;
        }
    }
    return -1;
}

static int digits_until_gt(const char *s, int i, int len, int *out_end) {
    int j = i;
    while (j < len && s[j] >= '0' && s[j] <= '9') j++;
    if (j < len && s[j] == '>' && j > i) {
        *out_end = j;
        return j - i;
    }
    return 0;
}

static void parse_inline(Parser *p, const char *s, int len, unsigned flags,
                         int px, int depth);

static void parse_link(Parser *p, const char *s, int i, int len, unsigned flags,
                       int px, int depth) {
    int close = find_marker(s, i + 1, len, "]");
    if (close < 0 || close + 1 >= len || s[close + 1] != '(') return;
    int end = find_marker(s, close + 2, len, ")");
    if (end < 0) return;
    parse_inline(p, s + i + 1, close - i - 1, flags | MD_LINK, px, depth + 1);
    /* The URL is not drawn; the label is what Discord shows for a masked
     * link. Keeping it out of the text also means wrapping stays sane. */
    (void)0;
}

static void parse_mention(Parser *p, const char *s, int i, int len,
                          unsigned flags, int px, int *out_next) {
    int j = i + 1;
    unsigned extra = MD_MENTION;
    const char *word = "@user";
    if (j < len && (s[j] == '@' || s[j] == '#')) {
        char sigil = s[j++];
        if (sigil == '#' ) { word = "#channel"; extra |= MD_LINK; }
        if (j < len && s[j] == '!') j++;
        if (j < len && s[j] == '&') { word = "@role"; extra |= MD_LINK; }
        int end = 0;
        if (digits_until_gt(s, j, len, &end) > 0) {
            emit(p, word, (int)strlen(word), flags | extra, px);
            *out_next = end + 1;
            return;
        }
    }
    emit_char(p, '<', flags, px);
    *out_next = i + 1;
}

static bool starts_url(const char *s, int len) {
    if (len >= 7 && memcmp(s, "http://", 7) == 0) return true;
    if (len >= 8 && memcmp(s, "https://", 8) == 0) return true;
    return false;
}

static void parse_inline(Parser *p, const char *s, int len, unsigned flags,
                         int px, int depth) {
    if (depth > MD_MAX_DEPTH || len <= 0) {
        emit(p, s, len, flags, px);
        return;
    }

    int i = 0;
    while (i < len) {
        char c = s[i];

        if (c == '\\' && i + 1 < len) {
            emit_char(p, s[i + 1], flags, px);
            i += 2;
            continue;
        }

        if (c == '`') {
            int close = find_marker(s, i + 1, len, "`");
            if (close > i + 1) {
                emit(p, s + i + 1, close - i - 1, flags | MD_CODE, px);
                i = close + 1;
                continue;
            }
        }

        /* ***bold italic*** has to be tried before ** and *. */
        if (i + 2 < len && memcmp(s + i, "***", 3) == 0) {
            int close = find_marker(s, i + 3, len, "***");
            if (close > i + 3) {
                parse_inline(p, s + i + 3, close - i - 3,
                             flags | MD_BOLD | MD_ITALIC, px, depth + 1);
                i = close + 3;
                continue;
            }
        }
        if (i + 1 < len && memcmp(s + i, "**", 2) == 0) {
            int close = find_marker(s, i + 2, len, "**");
            if (close > i + 2) {
                parse_inline(p, s + i + 2, close - i - 2, flags | MD_BOLD,
                             px, depth + 1);
                i = close + 2;
                continue;
            }
        }
        if (i + 1 < len && memcmp(s + i, "__", 2) == 0) {
            int close = find_marker(s, i + 2, len, "__");
            if (close > i + 2) {
                parse_inline(p, s + i + 2, close - i - 2, flags | MD_UNDERLINE,
                             px, depth + 1);
                i = close + 2;
                continue;
            }
        }
        if (i + 1 < len && memcmp(s + i, "~~", 2) == 0) {
            int close = find_marker(s, i + 2, len, "~~");
            if (close > i + 2) {
                parse_inline(p, s + i + 2, close - i - 2, flags | MD_STRIKE,
                             px, depth + 1);
                i = close + 2;
                continue;
            }
        }
        if (i + 1 < len && memcmp(s + i, "||", 2) == 0) {
            int close = find_marker(s, i + 2, len, "||");
            if (close > i + 2) {
                parse_inline(p, s + i + 2, close - i - 2, flags | MD_SPOILER,
                             px, depth + 1);
                i = close + 2;
                continue;
            }
        }
        if (c == '*') {
            int close = find_marker(s, i + 1, len, "*");
            if (close > i + 1) {
                parse_inline(p, s + i + 1, close - i - 1, flags | MD_ITALIC,
                             px, depth + 1);
                i = close + 1;
                continue;
            }
        }
        if (c == '_') {
            int close = find_marker(s, i + 1, len, "_");
            if (close > i + 1) {
                parse_inline(p, s + i + 1, close - i - 1, flags | MD_ITALIC,
                             px, depth + 1);
                i = close + 1;
                continue;
            }
        }
        if (c == '[') {
            int before = p->text_len;
            parse_link(p, s, i, len, flags, px, depth);
            if (p->text_len != before) {
                int close = find_marker(s, i + 1, len, "]");
                int end = close >= 0 ? find_marker(s, close + 2, len, ")") : -1;
                if (end >= 0) { i = end + 1; continue; }
            }
        }

        /* <https://...> is an explicit link; <@id>, <#id>, <@&id> mentions. */
        if (c == '<') {
            if (starts_url(s + i + 1, len - i - 1)) {
                int close = find_marker(s, i + 1, len, ">");
                if (close > i + 1) {
                    emit(p, s + i + 1, close - i - 1, flags | MD_LINK, px);
                    i = close + 1;
                    continue;
                }
            }
            int next = i + 1;
            parse_mention(p, s, i, len, flags, px, &next);
            if (next != i + 1) { i = next; continue; }
        }

        /* Bare URLs: paint them like links but leave the characters alone. */
        if ((i == 0 || is_space(s[i - 1])) && starts_url(s + i, len - i)) {
            int j = i;
            while (j < len && !is_space(s[j]) && s[j] != '\n') j++;
            while (j > i && (s[j - 1] == '.' || s[j - 1] == ',' ||
                             s[j - 1] == ')' || s[j - 1] == ';'))
                j--;
            emit(p, s + i, j - i, flags | MD_LINK, px);
            i = j;
            continue;
        }

        if (c == '\n' || c == '\r') {
            emit_char(p, '\n', flags, px);
            i++;
            if (c == '\r' && i < len && s[i] == '\n') i++;
            continue;
        }

        int step = utf8_len(s + i, len - i);
        emit(p, s + i, step, flags, px);
        i += step;
    }
}

/* ```` at the start of a line (up to three spaces of indentation). */
static bool fence_line(const char *line, int len) {
    int i = 0;
    while (i < 3 && i < len && line[i] == ' ') i++;
    return len - i >= 3 && memcmp(line + i, "```", 3) == 0;
}

static void parse_blocks(Parser *p, const char *src, int len, int px) {
    bool code = false;
    int i = 0;
    while (i <= len) {
        int eol = i;
        while (eol < len && src[eol] != '\n') eol++;
        int line_len = eol - i;
        const char *line = src + i;
        if (line_len > 0 && line[line_len - 1] == '\r') line_len--;

        if (code) {
            if (fence_line(line, line_len)) {
                code = false;
            } else {
                emit(p, line, line_len, MD_CODE_BLOCK, px);
                emit_char(p, '\n', MD_CODE_BLOCK, px);
            }
        } else if (fence_line(line, line_len)) {
            code = true;
        } else {
            unsigned flags = 0;
            int lpx = px;
            int pos = 0;

            /* Block quotes can nest: ">> text" is two quote levels to Discord;
             * one quiet bar and muted text is enough here. */
            while (pos < line_len && line[pos] == '>') {
                flags |= MD_QUOTE;
                pos++;
                if (pos < line_len && line[pos] == ' ') pos++;
            }

            int heading = 0;
            while (pos + heading < line_len && line[pos + heading] == '#' &&
                   heading < 6)
                heading++;
            if (heading > 0 &&
                (pos + heading == line_len || line[pos + heading] == ' ')) {
                pos += heading;
                if (pos < line_len && line[pos] == ' ') pos++;
                flags |= MD_HEADING | MD_BOLD;
                if (heading == 1) lpx = px + 4;
                else if (heading == 2) lpx = px + 2;
                else lpx = px + 1;
            }

            /* Bullet lists: the marker becomes a real bullet, which reads
             * better than a literal "-" and keeps the wrap point at the text. */
            if (!(flags & MD_QUOTE) && pos + 1 < line_len &&
                (line[pos] == '-' || line[pos] == '*' || line[pos] == '+') &&
                line[pos + 1] == ' ') {
                emit(p, "\xE2\x80\xA2 ", 4, flags, lpx);
                pos += 2;
            }

            parse_inline(p, line + pos, line_len - pos, flags, lpx, 0);
            emit_char(p, '\n', flags, lpx);
        }

        if (eol >= len) break;
        i = eol + 1;
    }
}

/* ---- layout -------------------------------------------------------------- */

typedef struct {
    const char *text;   /* the source, for direction detection */
    MdRun *laid;
    int laid_count;
    int laid_cap;
    MdLine *lines;
    int line_count;
    int line_cap;
    float x;
    float y;
    float max_width;
    int base_px;
    int line_first;
    int line_max_px;
    bool line_has_content;
    bool space_pending;
} Layout;

static void finish_line(Layout *l) {
    float h = (float)font_line_height(l->line_has_content ? l->line_max_px
                                                          : l->base_px);
    if (h < 1.0f) h = 1.0f;
    if (l->line_count < l->line_cap) {
        MdLine *ln = &l->lines[l->line_count++];
        ln->first = l->line_first;
        ln->count = l->laid_count - l->line_first;
        ln->y = l->y;
        ln->width = l->x;
        ln->height = h;
        ln->rtl = false;
        /* The first thing written on the line decides its direction, the same
         * way the font's own bidi decides the paragraph's. */
        for (int k = ln->first; k < ln->first + ln->count; k++) {
            const MdRun *r = &l->laid[k];
            if (r->len <= 0) continue;
            if (bidi_paragraph_rtl(l->text + r->start, r->len)) ln->rtl = true;
            break;
        }
    }
    l->y += h;
    l->line_first = l->laid_count;
    l->x = 0.0f;
    l->line_has_content = false;
    l->line_max_px = l->base_px;
    l->space_pending = false;
}

static void new_line(Layout *l) {
    finish_line(l);
}

static void add_laid(Layout *l, const char *text, int start, int len,
                     unsigned flags, int px, float width) {
    (void)text;
    if (len <= 0) return;
    if (!l->line_has_content) {
        /* Quoted text sits to the right of the bar the UI draws. */
        if (flags & MD_QUOTE) l->x = (float)px * 0.75f;
    }
    if (l->laid_count < l->laid_cap) {
        MdRun *r = &l->laid[l->laid_count++];
        r->start = start;
        r->len = len;
        r->flags = flags;
        r->px = (unsigned short)px;
        r->x = l->x;
        l->x += width;
    }
    l->line_has_content = true;
    if (px > l->line_max_px) l->line_max_px = px;
    l->space_pending = false;
}

/* A word too long for an empty line: place one UTF-8 code point at a time. */
static void add_broken_word(Layout *l, const char *text, int start, int len,
                            unsigned flags, int px) {
    int pos = start;
    int end = start + len;
    while (pos < end) {
        float room = l->max_width - l->x;
        int take = 0;
        while (pos + take < end) {
            int step = utf8_len(text + pos + take, end - pos - take);
            if (take + step > end - pos) step = end - pos - take;
            float w = font_measure(px, text + pos, take + step);
            if (w > room && take > 0) break;
            take += step;
            if (w > room) break;   /* a single glyph wider than the column */
        }
        if (take <= 0) take = utf8_len(text + pos, end - pos);
        float w = font_measure(px, text + pos, take);
        add_laid(l, text, pos, take, flags, px, w);
        pos += take;
        if (pos < end) new_line(l);
    }
}

static void add_word(Layout *l, const char *text, int start, int len,
                     unsigned flags, int px) {
    if (len <= 0) return;
    float w = font_measure(px, text + start, len);
    float space = l->space_pending ? font_measure(px, " ", 1) : 0.0f;

    if (l->line_has_content && l->x + space + w > l->max_width) {
        new_line(l);
        space = 0.0f;
    }
    if (l->space_pending && l->line_has_content) {
        l->x += space;
        l->space_pending = false;
    }
    if (w <= l->max_width - l->x) {
        add_laid(l, text, start, len, flags, px, w);
    } else {
        add_broken_word(l, text, start, len, flags, px);
    }
}

/* Code blocks keep their spaces: only newlines and the right edge cut them. */
static void add_code_line(Layout *l, const char *text, int start, int len,
                          unsigned flags, int px) {
    if (len <= 0) return;
    float w = font_measure(px, text + start, len);
    if (l->line_has_content && l->x + w > l->max_width) new_line(l);
    if (w <= l->max_width - l->x) {
        add_laid(l, text, start, len, flags, px, w);
    } else {
        add_broken_word(l, text, start, len, flags, px);
    }
}

static void layout_run(Layout *l, const char *text, const MdRun *run) {
    int start = run->start;
    int len = run->len;
    unsigned flags = run->flags;
    int px = run->px > 0 ? run->px : l->base_px;
    int i = 0;

    if (flags & MD_CODE_BLOCK) {
        while (i < len) {
            if (text[start + i] == '\n') {
                new_line(l);
                i++;
                continue;
            }
            int j = i;
            while (j < len && text[start + j] != '\n') j++;
            add_code_line(l, text, start + i, j - i, flags, px);
            i = j;
        }
        return;
    }

    while (i < len) {
        char c = text[start + i];
        if (c == '\r') { i++; continue; }
        if (c == '\n') {
            new_line(l);
            i++;
            continue;
        }
        if (is_space(c)) {
            l->space_pending = true;
            i++;
            continue;
        }
        int j = i;
        while (j < len) {
            char n = text[start + j];
            if (is_space(n) || n == '\n' || n == '\r') break;
            j++;
        }
        add_word(l, text, start + i, j - i, flags, px);
        i = j;
    }
}

MdText *md_layout(MdArena *a, const char *src, int len, int px,
                  float max_width) {
    if (!a || !src || !src[0] || px <= 0 || max_width < 4.0f) return NULL;
    if (len < 0) len = (int)strlen(src);
    if (len <= 0) return NULL;

    Parser p;
    memset(&p, 0, sizeof p);
    p.base_px = px;
    parse_blocks(&p, src, len, px);

    /* Drop a trailing newline: Discord does not draw an empty line for it. */
    while (p.text_len > 0 && p.text[p.text_len - 1] == '\n') p.text_len--;
    if (p.text_len <= 0 || p.run_count <= 0) return NULL;

    MdRun laid[MD_MAX_LAID];
    MdLine lines[MD_MAX_LINES];
    Layout l;
    memset(&l, 0, sizeof l);
    l.text = p.text;
    l.laid = laid;
    l.laid_cap = MD_MAX_LAID;
    l.lines = lines;
    l.line_cap = MD_MAX_LINES;
    l.max_width = max_width;
    l.base_px = px;
    l.line_first = 0;
    l.line_max_px = px;

    for (int i = 0; i < p.run_count; i++) {
        if (p.runs[i].start >= p.text_len) break;
        if (p.runs[i].start + p.runs[i].len > p.text_len)
            p.runs[i].len = p.text_len - p.runs[i].start;
        layout_run(&l, p.text, &p.runs[i]);
    }
    if (l.line_has_content || l.laid_count > l.line_first) finish_line(&l);
    if (l.line_count <= 0) return NULL;

    size_t text_bytes = (size_t)p.text_len + 1;
    size_t run_bytes = (size_t)p.run_count * sizeof(MdRun);
    size_t laid_bytes = (size_t)l.laid_count * sizeof(MdRun);
    size_t line_bytes = (size_t)l.line_count * sizeof(MdLine);
    char *text = arena_alloc(a, text_bytes);
    MdRun *runs = arena_alloc(a, run_bytes);
    MdRun *laid_out = arena_alloc(a, laid_bytes ? laid_bytes : 1);
    MdLine *lines_out = arena_alloc(a, line_bytes);
    MdText *t = arena_alloc(a, sizeof *t);
    if (!text || !runs || !laid_out || !lines_out || !t) return NULL;

    memcpy(text, p.text, text_bytes);
    memcpy(runs, p.runs, run_bytes);
    memcpy(laid_out, laid, laid_bytes);
    memcpy(lines_out, lines, line_bytes);
    memset(t, 0, sizeof *t);
    t->text = text;
    t->runs = runs;
    t->run_count = p.run_count;
    t->laid = laid_out;
    t->laid_count = l.laid_count;
    t->lines = lines_out;
    t->line_count = l.line_count;
    for (int i = 0; i < t->line_count; i++)
        if (lines_out[i].width > t->width) t->width = lines_out[i].width;
    t->max_width = max_width;
    t->height = l.y;
    return t;
}

/* ---- drawing ------------------------------------------------------------- */

static Color run_color(const MdRun *r, const MdColors *c) {
    if (r->flags & MD_LINK) return c->accent;
    if (r->flags & MD_QUOTE) return c->muted;
    if (r->flags & (MD_CODE | MD_CODE_BLOCK)) return c->code_text;
    return c->text;
}

void md_draw(const MdText *t, Surface *surf, float x, float y,
             const MdColors *colors) {
    if (!t || !surf || !colors) return;

    for (int li = 0; li < t->line_count; li++) {
        const MdLine *line = &t->lines[li];
        float ly = y + line->y;

        /* One background for a whole code line reads better than a chip per
         * wrapped fragment. */
        bool code_line = false;
        for (int k = 0; k < line->count; k++) {
            if (t->laid[line->first + k].flags & MD_CODE_BLOCK) {
                code_line = true;
                break;
            }
        }
        if (code_line) {
            gfx_round_rect(surf, x, ly, t->width + 12.0f, line->height,
                           3.0f, colors->code_bg);
        }

        bool quoted = false;
        for (int k = 0; k < line->count; k++) {
            if (t->laid[line->first + k].flags & MD_QUOTE) {
                quoted = true;
                break;
            }
        }
        if (quoted) {
            float bar_h = line->height - 4.0f;
            if (bar_h > 0.0f)
                gfx_rect(surf, x + 2.0f, ly + 2.0f, 3.0f, bar_h,
                         colors->quote_bar);
        }

        for (int k = 0; k < line->count; k++) {
            const MdRun *r = &t->laid[line->first + k];
            if (r->len <= 0) continue;
            const char *s = t->text + r->start;
            int px = r->px > 0 ? r->px : 15;
            float w = font_measure(px, s, r->len);
            /* A right-to-left line starts at the right edge of the column and
             * grows leftwards, which is what makes Arabic look like Arabic
             * instead of a left-aligned paragraph of the right words. */
            float rx = line->rtl ? x + (t->max_width - (r->x + w))
                                 : x + r->x;
            float line_h = font_line_height(px);
            float baseline = ly + (line->height - line_h) * 0.5f +
                             font_ascent(px);
            Color col = run_color(r, colors);

            if ((r->flags & MD_CODE) && !(r->flags & MD_CODE_BLOCK)) {
                gfx_round_rect(surf, rx - 2.0f, ly + 1.0f, w + 4.0f,
                               line->height - 2.0f, 3.0f, colors->code_bg);
            }
            if (r->flags & MD_SPOILER) {
                float bar_h = font_ascent(px) + font_descent(px) * 0.6f;
                gfx_round_rect(surf, rx, baseline - font_ascent(px),
                               w > 2.0f ? w : 2.0f, bar_h, 2.0f,
                               colors->spoiler);
                continue;
            }

            font_draw_styled(surf, rx, baseline, px, col, s, r->len,
                             (r->flags & MD_BOLD) != 0,
                             (r->flags & MD_ITALIC) != 0);

            if (r->flags & (MD_UNDERLINE | MD_LINK)) {
                float th = px >= 20 ? 1.6f : 1.0f;
                gfx_rect(surf, rx, baseline + 2.0f, w, th, col);
            }
            if (r->flags & MD_STRIKE) {
                gfx_rect(surf, rx, baseline - font_ascent(px) * 0.32f, w,
                         px >= 20 ? 1.6f : 1.0f, col);
            }
        }
    }
}

/* ---- self test ----------------------------------------------------------- */

static bool has_flags(const MdText *t, unsigned flags, const char *needle) {
    for (int i = 0; i < t->run_count; i++) {
        const MdRun *r = &t->runs[i];
        if ((r->flags & flags) == flags &&
            (int)strlen(needle) <= r->len &&
            memmem_portable(t->text + r->start, (size_t)r->len, needle,
                            strlen(needle)) != NULL)
            return true;
    }
    return false;
}

bool markdown_selftest(void) {
    static char mem[256 * 1024];
    MdArena arena;
    md_arena_init(&arena, mem, sizeof mem);
    bool ok = true;

    const char *src =
        "**bold** and *italic* and __under__ and ~~gone~~ and `code`\n"
        "||secret|| [label](https://example.com) <@123>\n"
        "> quoted line\n"
        "# Heading\n"
        "```\nint x = 1;\n```\n";
    MdText *t = md_layout(&arena, src, -1, 15, 260.0f);
    if (!t) {
        fprintf(stderr, "markdown: layout returned nothing\n");
        return false;
    }
    if (!has_flags(t, MD_BOLD, "bold") || !has_flags(t, MD_ITALIC, "italic") ||
        !has_flags(t, MD_UNDERLINE, "under") ||
        !has_flags(t, MD_STRIKE, "gone") || !has_flags(t, MD_CODE, "code") ||
        !has_flags(t, MD_SPOILER, "secret") ||
        !has_flags(t, MD_LINK, "label") ||
        !has_flags(t, MD_MENTION, "@user") ||
        !has_flags(t, MD_QUOTE, "quoted")) {
        fprintf(stderr, "markdown: one of the styles was not parsed\n");
        ok = false;
    }
    if (strstr(t->text, "**") || strstr(t->text, "](https")) {
        fprintf(stderr, "markdown: markers leaked into the visible text: %s\n",
                t->text);
        ok = false;
    }

    /* Wrapping: no line may run past the column, and a long paragraph has to
     * produce more than one line. */
    const char *longtext =
        "one two three four five six seven eight nine ten eleven twelve "
        "thirteen fourteen fifteen sixteen seventeen eighteen nineteen twenty";
    md_arena_reset(&arena);
    MdText *w = md_layout(&arena, longtext, -1, 15, 120.0f);
    if (!w || w->line_count < 4) {
        fprintf(stderr, "markdown: long text did not wrap (%d lines)\n",
                w ? w->line_count : -1);
        ok = false;
    } else {
        for (int i = 0; i < w->line_count; i++) {
            if (w->lines[i].width > 121.5f) {
                fprintf(stderr, "markdown: line %d is %.1f px wide\n", i,
                        w->lines[i].width);
                ok = false;
            }
        }
    }

    /* A very long token must still fit, split at code point boundaries. */
    md_arena_reset(&arena);
    MdText *u = md_layout(&arena, "abcdefghijklmnopqrstuvwxyz0123456789", -1,
                          15, 60.0f);
    if (!u || u->line_count < 2) {
        fprintf(stderr, "markdown: long word was not split\n");
        ok = false;
    }

    if (ok)
        printf("markdown self-test: ok (styles, wrapping, links, quotes)\n");
    return ok;
}
