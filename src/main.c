/*
 * main.c - entry point: window + Clay init, login, and the render loop.
 *
 * Build: see the top-level Makefile. Requires raylib (rendering), OpenSSL
 * (TLS for Discord's REST + gateway) and a C11 toolchain.
 */
#include "raylib.h"
#include "clay.h"
#include "clay_renderer.h"
#include "ui.h"
#include "state.h"
#include "discord.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ClayError(Clay_ErrorData error) {
    /* Clay calls this when a layout error occurs (e.g. arena too small). */
    fprintf(stderr, "[clay] %.*s\n", error.errorText.length, error.errorText.chars);
}

int main(int argc, char **argv) {
    int width = 1280, height = 800;
    bool software = false;
    const char *token = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--software") == 0) {
            software = true;
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Claycord %s - native Discord client (pure C)\n", CLAYCORD_VERSION);
            printf("Usage: claycord [--token TOKEN] [--software] [--width W] [--height H]\n");
            return 0;
        }
    }

    /* raylib can run on a pure-software (Mesa llvmpipe) GL stack. */
    if (software) {
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        setenv("GALLIUM_DRIVER", "llvmpipe", 1);
    }

    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(width, height, "Claycord");
    SetTargetFPS(60);

    /* ---- Clay initialisation ---- */
    uint32_t minBytes = Clay_MinMemorySize();
    size_t arenaSize = (minBytes > (1u << 20)) ? minBytes : (1u << 20);
    char *arenaMem = malloc(arenaSize);
    if (!arenaMem) {
        fprintf(stderr, "Out of memory allocating Clay arena\n");
        return 1;
    }
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(arenaSize, arenaMem);
    Clay_SetMeasureTextFunction(ClayRaylib_MeasureText, g_fonts);
    Clay_Initialize(arena, (Clay_Dimensions){(float)width, (float)height},
                    (Clay_ErrorHandler){ClayError, 0});

    ui_load_fonts();
    state_init();

    if (token) {
        if (!discord_login_token(token))
            fprintf(stderr, "Token login failed: %s\n", g_app.error);
    }

    while (!WindowShouldClose()) {
        float dt = GetFrameTime();
        ui_frame(dt);
    }

    discord_shutdown();
    CloseWindow();
    free(arenaMem);
    return 0;
}
