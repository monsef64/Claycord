/*
 * renderer.c - reports which raylib graphics backend is linked in.
 */
#include "renderer.h"

bool renderer_is_software(void) {
    return rlGetVersion() == CLAYCORD_RL_SOFTWARE;
}

const char *renderer_name(void) {
    switch (rlGetVersion()) {
        case CLAYCORD_RL_SOFTWARE:  return "raylib rlsw (software)";
        case CLAYCORD_RL_OPENGL_11: return "OpenGL 1.1";
        case CLAYCORD_RL_OPENGL_21: return "OpenGL 2.1";
        case CLAYCORD_RL_OPENGL_33: return "OpenGL 3.3";
        case CLAYCORD_RL_OPENGL_43: return "OpenGL 4.3";
        case CLAYCORD_RL_ES_20:     return "OpenGL ES 2.0";
        case CLAYCORD_RL_ES_30:     return "OpenGL ES 3.0";
        default:                    return "unknown";
    }
}
