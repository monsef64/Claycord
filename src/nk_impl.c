/*
 * nk_impl.c - the single translation unit that instantiates Nuklear.
 *
 * Nuklear and its raw framebuffer backend are header-only: exactly one file
 * may define their implementations. Everything else (ui.c, nk_app.c, the X11
 * platform) includes nk_config.h for the declarations only.
 */
#define NK_IMPLEMENTATION
#define NK_RAWFB_IMPLEMENTATION

#include "nk_config.h"
