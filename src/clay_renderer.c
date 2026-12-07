/*
 * clay_renderer.c - Clay -> raylib render command implementation.
 *
 * Adapted from Clay's official raylib renderer, trimmed to the command types a
 * Discord-style UI needs: rectangles (rounded), borders (rounded), text,
 * images and scissor regions. The unhandled-command branch is a no-op rather
 * than a hard exit so the client keeps running if Clay adds new commands.
 */
#include "clay_renderer.h"
#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define CLAY_RECTANGLE_TO_RAYLIB_RECTANGLE(rectangle)                          \
    (Rectangle) { .x = rectangle.x, .y = rectangle.y, .width = rectangle.width, \
                  .height = rectangle.height }
#define CLAY_COLOR_TO_RAYLIB_COLOR(color) ClayRaylib_ToColor(color)

static char g_text_buf[8192]; /* reused scratch buffer for text rendering */

/* ---- font cache ---------------------------------------------------------
 * One atlas per pixel size, so DrawTextEx() always runs at scale 1.0 and every
 * glyph is blitted 1:1 from the atlas: that is what makes the text sharp.
 * Before, a single 32px atlas was scaled to the requested size by the CPU
 * rasteriser and small text looked blurry and uneven.
 */
static Font g_fonts[CLAYCORD_MAX_FONT_SIZES];
static int  g_font_px[CLAYCORD_MAX_FONT_SIZES];
static int  g_font_count;
static char g_font_path[512];

void ClayRaylib_InitFonts(void) {
    static const char *candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "C:/Windows/Fonts/arial.ttf",
        NULL,
    };

    for (int i = 0; i < CLAYCORD_MAX_FONT_SIZES; i++) {
        g_fonts[i] = (Font){0};
        g_font_px[i] = 0;
    }
    g_font_count = 0;
    g_font_path[0] = '\0';

    for (int i = 0; candidates[i]; i++) {
        if (FileExists(candidates[i])) {
            strncpy(g_font_path, candidates[i], sizeof(g_font_path) - 1);
            g_font_path[sizeof(g_font_path) - 1] = '\0';
            break;
        }
    }
}

uint16_t ClayRaylib_FontForSize(int px) {
    if (px < UI_FONT_MIN_PX) px = UI_FONT_MIN_PX;
    if (px > UI_FONT_MAX_PX) px = UI_FONT_MAX_PX;

    for (int i = 0; i < g_font_count; i++)
        if (g_font_px[i] == px) return (uint16_t)i;

    if (g_font_count < CLAYCORD_MAX_FONT_SIZES) {
        Font f = (Font){0};
        if (g_font_path[0]) f = LoadFontEx(g_font_path, px, NULL, 0);
        if (!f.glyphs) f = GetFontDefault();
        int id = g_font_count++;
        g_fonts[id] = f;
        g_font_px[id] = px;
        return (uint16_t)id;
    }

    /* Cache full (the user resized the window a lot): reuse the closest size
     * rather than dropping text; only that text is scaled. */
    int best = 0, best_delta = 1 << 30;
    for (int i = 0; i < g_font_count; i++) {
        int delta = g_font_px[i] - px;
        if (delta < 0) delta = -delta;
        if (delta < best_delta) { best_delta = delta; best = i; }
    }
    return (uint16_t)best;
}

Font *ClayRaylib_Fonts(void) { return g_fonts; }

Color ClayRaylib_ToColor(Clay_Color color) {
    return (Color){ .r = (unsigned char)roundf(color.r),
                    .g = (unsigned char)roundf(color.g),
                    .b = (unsigned char)roundf(color.b),
                    .a = (unsigned char)roundf(color.a) };
}

Clay_Dimensions ClayRaylib_MeasureText(Clay_StringSlice text,
                                       Clay_TextElementConfig *config,
                                       void *userData) {
    Clay_Dimensions size = {0, 0};
    Font *fonts = (Font *)userData;
    Font font = fonts[config->fontId];
    if (!font.glyphs) font = GetFontDefault();

    float scale = config->fontSize / (float)font.baseSize;
    float maxWidth = 0.0f, lineWidth = 0.0f;
    int lines = 1;
    for (int i = 0; i < text.length; ++i) {
        if (text.chars[i] == '\n') {
            if (lineWidth > maxWidth) maxWidth = lineWidth;
            lineWidth = 0;
            lines++;
            continue;
        }
        int idx = text.chars[i] - 32;
        if (idx < 0 || idx >= font.glyphCount) {
            lineWidth += config->fontSize * 0.5f; /* unknown glyph approximation */
            continue;
        }
        if (font.glyphs[idx].advanceX != 0) lineWidth += font.glyphs[idx].advanceX;
        else lineWidth += (font.recs[idx].width + font.glyphs[idx].offsetX);
    }
    if (lineWidth > maxWidth) maxWidth = lineWidth;

    /* raylib adds letterSpacing between every pair of glyphs. */
    size.width = maxWidth * scale +
                 (float)(text.length > 1 ? config->letterSpacing * (text.length - 1) : 0);
    size.height = (float)lines * config->fontSize;
    return size;
}

void ClayRaylib_Render(Clay_RenderCommandArray renderCommands, Font *fonts) {
    for (int32_t j = 0; j < renderCommands.length; ++j) {
        Clay_RenderCommand *cmd = Clay_RenderCommandArray_Get(&renderCommands, j);
        Clay_BoundingBox bb = {cmd->boundingBox.x, cmd->boundingBox.y,
                               cmd->boundingBox.width, cmd->boundingBox.height};
        switch (cmd->commandType) {
            case CLAY_RENDER_COMMAND_TYPE_TEXT: {
                Clay_TextRenderData *t = &cmd->renderData.text;
                Font font = fonts[t->fontId];
                if (!font.glyphs) font = GetFontDefault();

                /* Clamp to the scratch buffer: Clay strings can be arbitrarily
                 * long (message bodies, topics) and copying the full length
                 * would overflow g_text_buf. */
                int len = t->stringContents.length;
                if (len < 0) len = 0;
                if (len > (int)sizeof(g_text_buf) - 1)
                    len = (int)sizeof(g_text_buf) - 1;
                if (len > 0 && t->stringContents.chars)
                    memcpy(g_text_buf, t->stringContents.chars, (size_t)len);
                g_text_buf[len] = '\0';
                /* Snap the glyph origin to whole pixels: fractional positions
                 * make the rasteriser land glyph pixels on different columns
                 * from glyph to glyph, which reads as "fuzzy" text. */
                DrawTextEx(font, g_text_buf,
                           (Vector2){roundf(bb.x), roundf(bb.y)},
                           (float)t->fontSize,
                           (float)t->letterSpacing,
                           CLAY_COLOR_TO_RAYLIB_COLOR(t->textColor));
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_IMAGE: {
                Texture2D img = *(Texture2D *)cmd->renderData.image.imageData;
                Clay_Color tint = cmd->renderData.image.backgroundColor;
                if (tint.r == 0 && tint.g == 0 && tint.b == 0 && tint.a == 0)
                    tint = (Clay_Color){255, 255, 255, 255};
                DrawTexturePro(img, (Rectangle){0, 0, (float)img.width, (float)img.height},
                               (Rectangle){bb.x, bb.y, bb.width, bb.height},
                               (Vector2){0, 0}, 0.0f,
                               CLAY_COLOR_TO_RAYLIB_COLOR(tint));
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START: {
                BeginScissorMode((int)roundf(bb.x), (int)roundf(bb.y),
                                (int)roundf(bb.width), (int)roundf(bb.height));
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END: {
                EndScissorMode();
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_RECTANGLE: {
                Clay_RectangleRenderData *r = &cmd->renderData.rectangle;
                if (r->cornerRadius.topLeft > 0) {
                    float radius = (r->cornerRadius.topLeft * 2.0f) /
                        (float)((bb.width > bb.height) ? bb.height : bb.width);
                    DrawRectangleRounded(
                        (Rectangle){bb.x, bb.y, bb.width, bb.height}, radius, 8,
                        CLAY_COLOR_TO_RAYLIB_COLOR(r->backgroundColor));
                } else {
                    DrawRectangle((int)roundf(bb.x), (int)roundf(bb.y),
                                  (int)roundf(bb.width), (int)roundf(bb.height),
                                  CLAY_COLOR_TO_RAYLIB_COLOR(r->backgroundColor));
                }
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_BORDER: {
                Clay_BorderRenderData *b = &cmd->renderData.border;
                Color c = CLAY_COLOR_TO_RAYLIB_COLOR(b->color);
                if (b->width.left > 0)
                    DrawRectangleV((Vector2){bb.x, bb.y + b->cornerRadius.topLeft},
                                   (Vector2){b->width.left,
                                    bb.height - b->cornerRadius.topLeft - b->cornerRadius.bottomLeft}, c);
                if (b->width.right > 0)
                    DrawRectangleV((Vector2){bb.x + bb.width - b->width.right,
                                             bb.y + b->cornerRadius.topRight},
                                   (Vector2){b->width.right,
                                    bb.height - b->cornerRadius.topRight - b->cornerRadius.bottomRight}, c);
                if (b->width.top > 0)
                    DrawRectangleV((Vector2){bb.x + b->cornerRadius.topLeft, bb.y},
                                   (Vector2){bb.width - b->cornerRadius.topLeft - b->cornerRadius.topRight,
                                    (int)b->width.top}, c);
                if (b->width.bottom > 0)
                    DrawRectangleV((Vector2){bb.x + b->cornerRadius.bottomLeft,
                                             bb.y + bb.height - b->width.bottom},
                                   (Vector2){bb.width - b->cornerRadius.bottomLeft - b->cornerRadius.bottomRight,
                                    (int)b->width.bottom}, c);
                if (b->cornerRadius.topLeft > 0)
                    DrawRing((Vector2){roundf(bb.x + b->cornerRadius.topLeft),
                                      roundf(bb.y + b->cornerRadius.topLeft)},
                             roundf(b->cornerRadius.topLeft - b->width.top),
                             b->cornerRadius.topLeft, 180, 270, 10, c);
                if (b->cornerRadius.topRight > 0)
                    DrawRing((Vector2){roundf(bb.x + bb.width - b->cornerRadius.topRight),
                                      roundf(bb.y + b->cornerRadius.topRight)},
                             roundf(b->cornerRadius.topRight - b->width.top),
                             b->cornerRadius.topRight, 270, 360, 10, c);
                if (b->cornerRadius.bottomLeft > 0)
                    DrawRing((Vector2){roundf(bb.x + b->cornerRadius.bottomLeft),
                                      roundf(bb.y + bb.height - b->cornerRadius.bottomLeft)},
                             roundf(b->cornerRadius.bottomLeft - b->width.bottom),
                             b->cornerRadius.bottomLeft, 90, 180, 10, c);
                if (b->cornerRadius.bottomRight > 0)
                    DrawRing((Vector2){roundf(bb.x + bb.width - b->cornerRadius.bottomRight),
                                      roundf(bb.y + bb.height - b->cornerRadius.bottomRight)},
                             roundf(b->cornerRadius.bottomRight - b->width.bottom),
                             b->cornerRadius.bottomRight, 0.1f, 90, 10, c);
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            case CLAY_RENDER_COMMAND_TYPE_OVERLAY_COLOR_START:
            case CLAY_RENDER_COMMAND_TYPE_OVERLAY_COLOR_END:
            default:
                /* Unknown / unused command: ignore. */
                break;
        }
    }
}
