/*
 * render.c - Clay render command list -> gfx primitives (see render.h).
 */
#include "render.h"
#include "font.h"

#include <math.h>
#include <string.h>

static RenderStats g_stats;

RenderStats render_stats(void) { return g_stats; }
void render_stats_reset(void) { memset(&g_stats, 0, sizeof g_stats); }

static Color clay_color(Clay_Color c) {
    return (Color){(unsigned char)c.r, (unsigned char)c.g,
                   (unsigned char)c.b, (unsigned char)c.a};
}

Clay_Dimensions render_measure_text(Clay_StringSlice text,
                                    Clay_TextElementConfig *config,
                                    void *userData) {
    (void)userData;
    Clay_Dimensions d = {0};
    int px = config ? (int)config->fontSize : 14;
    if (px <= 0) px = 14;
    float w = font_measure(px, text.chars, (int)text.length);
    if (config && config->letterSpacing && text.length > 1)
        w += (float)(text.length - 1) * (float)config->letterSpacing;
    d.width = w;
    d.height = font_line_height(px);
    if (config && config->lineHeight > d.height) d.height = (float)config->lineHeight;
    return d;
}

static void draw_border(Surface *s, Clay_BoundingBox bb, const Clay_BorderRenderData *b) {
    Color c = clay_color(b->color);
    if (c.a == 0) return;
    float wl = (float)b->width.left, wr = (float)b->width.right;
    float wt = (float)b->width.top, wb = (float)b->width.bottom;
    float r = b->cornerRadius.topLeft;
    if (r > 0.0f && wl == wr && wt == wb)
        gfx_round_border(s, bb.x, bb.y, bb.width, bb.height, r, wl, c);
    else {
        if (wt > 0) gfx_rect(s, bb.x, bb.y, bb.width, wt, c);
        if (wb > 0) gfx_rect(s, bb.x, bb.y + bb.height - wb, bb.width, wb, c);
        if (wl > 0) gfx_rect(s, bb.x, bb.y, wl, bb.height, c);
        if (wr > 0) gfx_rect(s, bb.x + bb.width - wr, bb.y, wr, bb.height, c);
    }
}

void render_clay(Clay_RenderCommandArray commands, Surface *surf) {
    if (!surf) return;
    for (int32_t i = 0; i < commands.length; i++) {
        Clay_RenderCommand *cmd = Clay_RenderCommandArray_Get(&commands, i);
        Clay_BoundingBox bb = cmd->boundingBox;
        switch (cmd->commandType) {
            case CLAY_RENDER_COMMAND_TYPE_RECTANGLE: {
                Clay_RectangleRenderData *r = &cmd->renderData.rectangle;
                Color c = clay_color(r->backgroundColor);
                float radius = r->cornerRadius.topLeft;
                if (radius > 0.0f)
                    gfx_round_rect(surf, bb.x, bb.y, bb.width, bb.height, radius, c);
                else
                    gfx_rect(surf, bb.x, bb.y, bb.width, bb.height, c);
                g_stats.rectangles++;
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_BORDER:
                draw_border(surf, bb, &cmd->renderData.border);
                g_stats.borders++;
                break;
            case CLAY_RENDER_COMMAND_TYPE_TEXT: {
                Clay_TextRenderData *t = &cmd->renderData.text;
                int px = t->fontSize > 0 ? (int)t->fontSize : 14;
                /* Vertically centre the glyph box inside the line box Clay
                 * allocated, then sit the baseline on top of the ascent. */
                float line = font_line_height(px);
                float top = bb.y + (bb.height - line) * 0.5f;
                float baseline = top + font_ascent(px);
                Color c = clay_color(t->textColor);
                if (t->letterSpacing == 0) {
                    font_draw(surf, bb.x, baseline, px, c, t->stringContents.chars,
                              (int)t->stringContents.length);
                } else {
                    /* Letter spacing: draw glyph by glyph so each advance can
                     * grow by the extra gap. */
                    float pen = bb.x;
                    for (int k = 0; k < (int)t->stringContents.length; k++) {
                        char ch[2] = {t->stringContents.chars[k], '\0'};
                        font_draw(surf, pen, baseline, px, c, ch, 1);
                        pen += font_measure(px, ch, 1) + (float)t->letterSpacing;
                    }
                }
                g_stats.texts++;
                break;
            }
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START:
                gfx_scissor_push((int)floorf(bb.x), (int)floorf(bb.y),
                                 (int)ceilf(bb.width), (int)ceilf(bb.height));
                g_stats.scissors++;
                break;
            case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END:
                gfx_scissor_pop();
                break;
            case CLAY_RENDER_COMMAND_TYPE_IMAGE:
            case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            default:
                /* Claycord draws avatars as coloured circles rather than
                 * textures, so there is nothing to blit here yet. */
                if (cmd->commandType == CLAY_RENDER_COMMAND_TYPE_IMAGE)
                    g_stats.images++;
                break;
        }
    }
}
