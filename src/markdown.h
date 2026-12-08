/*
 * markdown.h - Discord-flavoured rich text for message bodies.
 *
 * Discord messages are Markdown: **bold**, *italic*, __underline__,
 * ~~strike~~, `code`, ```code blocks```, > quotes, # headings, ||spoilers||
 * and [masked links](https://example.com). Clay only understands plain text
 * runs, so this module does the two jobs Clay cannot:
 *
 *   1. parse the markers into styled runs (the markers themselves never reach
 *      the screen);
 *   2. wrap those runs into lines at the width the message column actually
 *      has, measuring each piece with the same shaper the renderer uses.
 *
 * The result is a MdText whose lines and runs can be drawn directly with
 * md_draw(). It is immutable after md_layout() returns, so the UI can lay out
 * every row first and draw the text after Clay has finished.
 */
#ifndef CLAYCORD_MARKDOWN_H
#define CLAYCORD_MARKDOWN_H

#include <stdbool.h>
#include <stddef.h>

#include "gfx.h"

/* Inline styles. A run can carry several (bold + italic, link + bold, ...). */
enum {
    MD_BOLD       = 1u << 0,
    MD_ITALIC     = 1u << 1,
    MD_UNDERLINE  = 1u << 2,
    MD_STRIKE     = 1u << 3,
    MD_CODE       = 1u << 4,
    MD_SPOILER    = 1u << 5,
    MD_LINK       = 1u << 6,
    MD_QUOTE      = 1u << 7,
    MD_MENTION    = 1u << 8,
    MD_CODE_BLOCK = 1u << 9,
    MD_HEADING    = 1u << 10,
};

/* One shaped piece of text: byte range into MdText.text, the styles that apply
 * and where it sits on its line. */
typedef struct {
    int start;
    int len;
    unsigned flags;
    unsigned short px;
    float x;
} MdRun;

typedef struct {
    int first;       /* first run in MdText.laid */
    int count;
    float y;         /* top of the line, relative to the text box */
    float width;     /* widest point reached by this line */
    float height;
    bool rtl;        /* the line starts with a right-to-left letter: it is
                      * laid out from the right edge, the way Arabic and
                      * Hebrew paragraphs read */
} MdLine;

typedef struct {
    char *text;
    MdRun *runs;     /* parsed runs, before wrapping */
    int run_count;
    MdRun *laid;     /* wrapped runs, grouped by MdLine */
    int laid_count;
    MdLine *lines;
    int line_count;
    float width;
    float height;
    float max_width;   /* the width the text was wrapped at (the column) */
} MdText;

/* A bump allocator for the per-frame text objects. Reset once per frame. */
typedef struct {
    char *mem;
    size_t cap;
    size_t used;
} MdArena;

void md_arena_init(MdArena *a, void *mem, size_t cap);
void md_arena_reset(MdArena *a);

/* Parse `src` and wrap it at `max_width` pixels. The text is drawn at `px`
 * pixels (headings and code may adjust that slightly). Returns NULL when there
 * is nothing to draw or the arena is full. */
MdText *md_layout(MdArena *a, const char *src, int len, int px, float max_width);

/* Colours used by md_draw(). Keeping them in one struct lets the UI map the
 * active theme without the parser knowing anything about themes. */
typedef struct {
    Color text;
    Color muted;
    Color accent;
    Color code_bg;
    Color code_text;
    Color spoiler;
    Color quote_bar;
} MdColors;

/* Draw a laid-out text box with its top-left at (x, y). The caller clips to the
 * message viewport; md_draw itself only draws inside the text's own bounds. */
void md_draw(const MdText *t, Surface *surf, float x, float y,
             const MdColors *colors);

/* Parser/layout checks for --self-test (markers, wrapping, quotes, links). */
bool markdown_selftest(void);

#endif /* CLAYCORD_MARKDOWN_H */
