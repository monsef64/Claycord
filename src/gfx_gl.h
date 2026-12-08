/*
 * gfx_gl.h - the OpenGL renderer's few entry points.
 *
 * gfx_gl.c implements the whole of gfx.h with OpenGL calls, so the renderer,
 * the UI code and Clay see the same primitives they did when the drawing
 * happened in a pixel buffer. What is different is the target: there is no
 * buffer any more, the primitives go straight to the window's back buffer.
 *
 * These four calls are the window's business, not the UI's: the context has to
 * exist before anything is drawn, the viewport has to follow the window, the
 * back buffer has to be kept for one frame (the theme reveal needs the frame
 * that is on screen, and a swap throws it away), and a screenshot needs the
 * pixels read back.
 */
#ifndef CLAYCORD_GFX_GL_H
#define CLAYCORD_GFX_GL_H

#include <stdbool.h>

/* Compile nothing and touch nothing: called once, after the GLX context is
 * current on the window. */
bool gfx_gl_init(void);
void gfx_gl_shutdown(void);

/* The window changed size. */
void gfx_gl_resize(int w, int h);

/* The frame is finished: keep a copy of the back buffer for the theme reveal.
 * Called by platform_present() just before the buffers are swapped. */
void gfx_gl_keep_frame(void);

/* Read the finished frame back as packed RGB (three bytes per pixel, top row
 * first), for --screenshot. */
bool gfx_gl_read_rgb(unsigned char *rgb, int w, int h);

#endif /* CLAYCORD_GFX_GL_H */
