/*
 * clay_renderer.h - draws Clay's render commands with SDL2 (2D renderer) +
 * SDL2_ttf (TrueType text).
 *
 * Clay computes layouts and emits abstract render commands (rectangles,
 * borders, text, scissor regions). This module interprets those commands and
 * draws them to an SDL2 renderer. It owns the font cache (TTF_Font objects
 * opened at the requested sizes) and the text measurement callback Clay uses
 * for layout.
 */
#ifndef CLAYCORD_CLAY_RENDERER_H
#define CLAYCORD_CLAY_RENDERER_H

#include "SDL.h"
#include "SDL_ttf.h"
#include "clay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Set the TTF font file to use for all text. Opens fonts on demand at the
 * sizes Clay requests (cached by size). Call once during startup. */
void ClaySDL_Init(const char *fontPath);

/* Hand the SDL2 renderer to the renderer module (created by main). */
void ClaySDL_SetRenderer(SDL_Renderer *renderer);

/* Render a Clay layout result to the SDL2 renderer. */
void ClaySDL_Render(Clay_RenderCommandArray renderCommands);

/* Present the rendered frame to the screen. */
void ClaySDL_Present(void);

/* Text measurement callback to register with Clay_SetMeasureTextFunction().
 * Uses the internal font cache; userData is ignored. */
Clay_Dimensions ClaySDL_MeasureText(Clay_StringSlice text,
                                    Clay_TextElementConfig *config,
                                    void *userData);

#ifdef __cplusplus
}
#endif

#endif /* CLAYCORD_CLAY_RENDERER_H */
