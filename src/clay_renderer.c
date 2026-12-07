/*
 * clay_renderer.c - Clay -> SDL2 render command implementation.
 *
 * Interprets Clay's render commands and draws them to an SDL2 2D renderer:
 *   - RECTANGLE  : solid (optionally rounded) filled rectangle
 *   - BORDER     : colored border inset into the bounding box (rounded corners)
 *   - TEXT       : TrueType text via SDL2_ttf (RGBA, alpha-blended)
 *   - SCISSOR_*  : SDL_RenderSetClipRect regions for clipping
 *   - IMAGE / CUSTOM / OVERLAY_COLOR : not used by the UI, ignored
 *
 * Fonts are opened on demand at the size Clay requests and cached by size,
 * since SDL2_ttf cannot resize a font after creation.
 */
#include "clay_renderer.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ---- renderer + font state ---------------------------------------------- */
static SDL_Renderer *g_renderer = NULL;
static const char  *g_font_path = NULL;

#define MAX_FONT_CACHE 24
typedef struct { uint16_t size; TTF_Font *font; } FontCacheEntry;
static FontCacheEntry g_font_cache[MAX_FONT_CACHE];
static int g_font_cache_count = 0;

void ClaySDL_SetRenderer(SDL_Renderer *renderer) { g_renderer = renderer; }

void ClaySDL_Init(const char *fontPath) {
    g_font_path = fontPath;
}

/* Return (and lazily open) the TTF_Font for a given pixel size. */
static TTF_Font *font_for_size(uint16_t fontSize) {
    if (!g_font_path) return NULL;
    for (int i = 0; i < g_font_cache_count; ++i) {
        if (g_font_cache[i].size == fontSize) return g_font_cache[i].font;
    }
    if (g_font_cache_count >= MAX_FONT_CACHE) return NULL;
    TTF_Font *f = TTF_OpenFont(g_font_path, (int)fontSize);
    if (!f) return NULL;
    g_font_cache[g_font_cache_count].size = fontSize;
    g_font_cache[g_font_cache_count].font = f;
    ++g_font_cache_count;
    return f;
}

/* ---- color + geometry helpers ------------------------------------------- */
static SDL_Color clay_to_sdl(Clay_Color c) {
    SDL_Color out;
    out.r = (uint8_t)fminf(fmaxf(c.r, 0.0f), 255.0f);
    out.g = (uint8_t)fminf(fmaxf(c.g, 0.0f), 255.0f);
    out.b = (uint8_t)fminf(fmaxf(c.b, 0.0f), 255.0f);
    out.a = (uint8_t)fminf(fmaxf(c.a, 0.0f), 255.0f);
    return out;
}

static void set_draw_color(SDL_Color c) {
    SDL_SetRenderDrawColor(g_renderer, c.r, c.g, c.b, c.a);
}

/* Filled circle (midpoint algorithm) drawn as points. */
static void fill_circle(int cx, int cy, int rad, SDL_Color c) {
    if (rad <= 0) return;
    set_draw_color(c);
    int r = rad, x = 0, y = r, d = 3 - 2 * r;
    while (x <= y) {
        for (int dx = -x; dx <= x; ++dx) {
            SDL_RenderDrawPoint(g_renderer, cx + dx, cy + y);
            SDL_RenderDrawPoint(g_renderer, cx + dx, cy - y);
        }
        for (int dx = -y; dx <= y; ++dx) {
            SDL_RenderDrawPoint(g_renderer, cx + dx, cy + x);
            SDL_RenderDrawPoint(g_renderer, cx + dx, cy - x);
        }
        if (d < 0) d += 4 * x + 6;
        else { d += 4 * (x - y) + 10; --y; }
        ++x;
    }
}

/* Filled rectangle with rounded corners. */
static void fill_rounded_rect(int x, int y, int w, int h, int rad, SDL_Color c) {
    if (w <= 0 || h <= 0) return;
    if (rad <= 0) {
        set_draw_color(c);
        SDL_RenderFillRect(g_renderer, &(SDL_Rect){x, y, w, h});
        return;
    }
    if (rad > w / 2) rad = w / 2;
    if (rad > h / 2) rad = h / 2;
    if (rad < 0) rad = 0;
    set_draw_color(c);
    /* Body: horizontal band + vertical band (avoids double-drawing the
     * corner squares, which the corner circles cover). */
    SDL_RenderFillRect(g_renderer, &(SDL_Rect){x, y + rad, w, h - 2 * rad});
    SDL_RenderFillRect(g_renderer, &(SDL_Rect){x + rad, y, w - 2 * rad, h});
    fill_circle(x + rad, y + rad, rad, c);
    fill_circle(x + w - rad, y + rad, rad, c);
    fill_circle(x + rad, y + h - rad, rad, c);
    fill_circle(x + w - rad, y + h - rad, rad, c);
}

/* Border: four inset side rectangles + rounded corner caps. */
static void draw_border(int x, int y, int w, int h,
                        Clay_BorderRenderData *b, SDL_Color c) {
    float tl = b->cornerRadius.topLeft, tr = b->cornerRadius.topRight;
    float bl = b->cornerRadius.bottomLeft, br = b->cornerRadius.bottomRight;
    int tl_i = (int)tl, tr_i = (int)tr, bl_i = (int)bl, br_i = (int)br;
    set_draw_color(c);

    uint16_t lw = b->width.left, rw = b->width.right;
    uint16_t tw = b->width.top, bw = b->width.bottom;

    if (lw) SDL_RenderFillRect(g_renderer, &(SDL_Rect){x, y + tl_i, lw, h - tl_i - bl_i});
    if (rw) SDL_RenderFillRect(g_renderer, &(SDL_Rect){x + w - rw, y + tr_i, rw, h - tr_i - br_i});
    if (tw) SDL_RenderFillRect(g_renderer, &(SDL_Rect){x + tl_i, y, w - tl_i - tr_i, tw});
    if (bw) SDL_RenderFillRect(g_renderer, &(SDL_Rect){x + bl_i, y + h - bw, w - bl_i - br_i, bw});

    if (tl_i > 0) fill_circle(x + tl_i, y + tl_i, tl_i, c);
    if (tr_i > 0) fill_circle(x + w - tr_i, y + tr_i, tr_i, c);
    if (bl_i > 0) fill_circle(x + bl_i, y + h - bl_i, bl_i, c);
    if (br_i > 0) fill_circle(x + w - br_i, y + h - br_i, br_i, c);
}

/* ---- text measurement --------------------------------------------------- */
Clay_Dimensions ClaySDL_MeasureText(Clay_StringSlice text,
                                    Clay_TextElementConfig *config,
                                    void *userData) {
    (void)userData;
    Clay_Dimensions size = {0, 0};
    TTF_Font *font = font_for_size(config->fontSize);
    if (!font || text.length <= 0) {
        size.width = (float)config->fontSize * 0.5f * (text.length ? text.length : 1);
        size.height = (float)config->fontSize;
        return size;
    }

    float maxWidth = 0.0f, lineWidth = 0.0f;
    int lines = 1;
    for (int32_t i = 0; i < text.length; ++i) {
        if (text.chars[i] == '\n') {
            if (lineWidth > maxWidth) maxWidth = lineWidth;
            lineWidth = 0;
            ++lines;
            continue;
        }
        char tmp[2] = { text.chars[i], '\0' };
        lineWidth += (float)TTF_GetStringWidth(font, tmp);
    }
    if (lineWidth > maxWidth) maxWidth = lineWidth;

    size.width = maxWidth;
    size.height = (float)lines * (float)TTF_FontHeight(font);
    return size;
}

/* ---- text rendering ---------------------------------------------------- */
static void render_text(const Clay_TextRenderData *t, Clay_BoundingBox bb) {
    if (!g_renderer) return;
    TTF_Font *font = font_for_size(t->fontSize);
    if (!font || t->stringContents.length <= 0) return;

    /* Copy to a NUL-terminated buffer (Clay strings are not guaranteed to be). */
    int need = (int)t->stringContents.length + 1;
    if (need > 8192) need = 8192;
    char *buf = (char *)malloc((size_t)need);
    if (!buf) return;
    memcpy(buf, t->stringContents.chars, (size_t)t->stringContents.length);
    buf[t->stringContents.length] = '\0';

    SDL_Color color = clay_to_sdl(t->textColor);

    /* Render line by line so multi-line text stacks correctly. */
    char *line = buf;
    int yy = (int)roundf(bb.y);
    int lineHeight = TTF_FontHeight(font);
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        SDL_Surface *surf = TTF_RenderUTF8_Blended(font, line, color);
        if (surf) {
            SDL_Texture *tex = SDL_CreateTextureFromSurface(g_renderer, surf);
            if (tex) {
                SDL_Rect r = { (int)roundf(bb.x), yy, surf->w, surf->h };
                SDL_RenderTexture(g_renderer, tex, &r, NULL);
                SDL_DestroyTexture(tex);
            }
            SDL_FreeSurface(surf);
        }
        if (!nl) break;
        line = nl + 1;
        yy += lineHeight;
    }
    free(buf);
}

/* ---- main render loop over commands -------------------------------------- */
void ClaySDL_Render(Clay_RenderCommandArray renderCommands) {
    if (!g_renderer) return;
    for (int32_t j = 0; j < renderCommands.length; ++j) {
        Clay_RenderCommand *cmd = Clay_RenderCommandArray_Get(&renderCommands, j);
        Clay_BoundingBox bb = cmd->boundingBox;
        int x = (int)roundf(bb.x), y = (int)roundf(bb.y);
        int w = (int)roundf(bb.width), h = (int)roundf(bb.height);

        switch (cmd->commandType) {
            case CLAY_RENDER_COMMAND_TYPE_TEXT:
                render_text(&cmd->renderData.text, bb);
                break;

            case CLAY_RENDER_COMMAND_TYPE_RECTANGLE: {
                Clay_RectangleRenderData *r = &cmd->renderData.rectangle;
                int rad = (int)roundf(r->cornerRadius.topLeft);
                fill_rounded_rect(x, y, w, h, rad, clay_to_sdl(r->backgroundColor));
                break;
            }

            case CLAY_RENDER_COMMAND_TYPE_BORDER:
                draw_border(x, y, w, h, &cmd->renderData.border,
                            clay_to_sdl(cmd->renderData.border.color));
                break;

            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START:
                SDL_RenderSetClipRect(g_renderer, &(SDL_Rect){x, y, w, h});
                break;

            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END:
                SDL_RenderSetClipRect(g_renderer, NULL);
                break;

            case CLAY_RENDER_COMMAND_TYPE_IMAGE:
            case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            case CLAY_RENDER_COMMAND_TYPE_OVERLAY_COLOR_START:
            case CLAY_RENDER_COMMAND_TYPE_OVERLAY_COLOR_END:
            case CLAY_RENDER_COMMAND_TYPE_NONE:
            default:
                /* Not used by the UI; ignore. */
                break;
        }
    }
}

void ClaySDL_Present(void) {
    if (g_renderer) SDL_RenderPresent(g_renderer);
}
