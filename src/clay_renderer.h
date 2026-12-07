/*
 * clay_renderer.h - draws Clay's render commands with raylib (modern 2D).
 */
#ifndef CLAYCORD_CLAY_RENDERER_H
#define CLAYCORD_CLAY_RENDERER_H

#include "raylib.h"
#include "clay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Clay text is only crisp when the glyph atlas is rasterised at exactly the
 * pixel size it is drawn at: scaling a 32px atlas down to 15px with a point
 * filter (the old behaviour) rounds every stem to a different width and
 * produces the "blurry, uneven" text. ClayRaylib_FontForSize() keeps a small
 * cache of fonts, one per requested pixel size, and returns the Clay fontId to
 * put in Clay_TextElementConfig. Sizes outside the cache limit fall back to the
 * nearest loaded size. */
#define CLAYCORD_MAX_FONT_SIZES 16

/* Scan the usual font locations; call once after InitWindow(). */
void ClayRaylib_InitFonts(void);

/* Clay fontId whose atlas is rasterised at `px` (loads it on first use). */
uint16_t ClayRaylib_FontForSize(int px);

/* Font array indexed by Clay fontId, for Clay_SetMeasureTextFunction(). */
Font *ClayRaylib_Fonts(void);

/* Render a Clay layout result. `fonts` is the array from ClayRaylib_Fonts(). */
void ClayRaylib_Render(Clay_RenderCommandArray renderCommands, Font *fonts);

/* Convert a Clay color (0-255 floats) into a raylib Color. */
Color ClayRaylib_ToColor(Clay_Color color);

/* Text measurement callback to register with Clay_SetMeasureTextFunction(). */
Clay_Dimensions ClayRaylib_MeasureText(Clay_StringSlice text,
                                       Clay_TextElementConfig *config,
                                       void *userData);

#ifdef __cplusplus
}
#endif

#endif /* CLAYCORD_CLAY_RENDERER_H */
