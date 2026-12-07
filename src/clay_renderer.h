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

/* Render a Clay layout result. `fonts` is an array indexed by
 * Clay_TextElementConfig.fontId (we use index 0). */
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
