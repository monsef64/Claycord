/*
 * renderer.h - guard that keeps Claycord on raylib's software renderer.
 *
 * Claycord is linked against a raylib that was compiled in-tree with
 * GRAPHICS_API_OPENGL_SOFTWARE (see the Makefile), so every frame is
 * rasterised on the CPU by rlsw and blitted into the window surface. No
 * OpenGL driver, GPU, GLFW or SDL is involved.
 *
 * rlGetVersion() (provided by raylib's rlgl) reports which backend is really
 * linked. main() refuses to start when that is not rlsw, which turns an
 * accidental link against a stock OpenGL raylib into a clear error instead of
 * a driver-dependent crash.
 */
#ifndef CLAYCORD_RENDERER_H
#define CLAYCORD_RENDERER_H

#include <stdbool.h>

/* Mirrors rlgl.h's rlGlVersion enum values (RL_OPENGL_SOFTWARE == 0). */
#define CLAYCORD_RL_SOFTWARE   0
#define CLAYCORD_RL_OPENGL_11  1
#define CLAYCORD_RL_OPENGL_21  2
#define CLAYCORD_RL_OPENGL_33  3
#define CLAYCORD_RL_OPENGL_43  4
#define CLAYCORD_RL_ES_20      5
#define CLAYCORD_RL_ES_30      6

/* Exported by raylib (rlgl). */
int rlGetVersion(void);

/* True when the linked raylib uses the CPU (rlsw) renderer. */
bool renderer_is_software(void);

/* Human readable name of the linked renderer, e.g. "raylib rlsw (software)". */
const char *renderer_name(void);

#endif /* CLAYCORD_RENDERER_H */
