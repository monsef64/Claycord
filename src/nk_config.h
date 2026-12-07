/*
 * nk_config.h - Nuklear build configuration, shared by every translation unit.
 *
 * Claycord uses Nuklear for widgets, layout and input, and Nuklear's raw
 * framebuffer backend (nuklear_rawfb.h) to rasterise the resulting command
 * buffer in software. Every file that includes Nuklear MUST go through this
 * header: the NK_* defines below change the layout of struct nk_context, so a
 * translation unit compiled against a different set would corrupt it.
 *
 * The NK_*_IMPLEMENTATION macros live in nk_impl.c only.
 */
#ifndef CLAYCORD_NK_CONFIG_H
#define CLAYCORD_NK_CONFIG_H

#define NK_INCLUDE_FIXED_TYPES
#define NK_INCLUDE_STANDARD_IO
#define NK_INCLUDE_STANDARD_VARARGS
#define NK_INCLUDE_DEFAULT_ALLOCATOR
#define NK_INCLUDE_FONT_BAKING   /* stb_truetype: bake real TTF fonts */
#define NK_INCLUDE_DEFAULT_FONT  /* 8x8 fallback when no TTF is installed */
#define NK_INCLUDE_SOFTWARE_FONT /* glyph structs used by the rawfb blitter */

#include "nuklear.h"
#include "nuklear_rawfb.h"

#endif /* CLAYCORD_NK_CONFIG_H */
