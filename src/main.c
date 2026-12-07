/*
 * main.c - entry point: SDL2 window + Clay init, login, and the render loop.
 *
 * Build: see the top-level Makefile. Requires SDL2 + SDL2_ttf (windowing and
 * 2D rendering), OpenSSL (TLS for Discord's REST + gateway) and a C11 toolchain.
 */
#include "SDL.h"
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
    const char *token = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Claycord %s - native Discord client (pure C)\n", CLAYCORD_VERSION);
            printf("Usage: claycord [--token TOKEN] [--width W] [--height H]\n");
            return 0;
        }
    }

    /* ---- SDL2 initialisation ---- */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow(
        "Claycord",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Renderer *renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) {
        fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    ui_set_window(window);

    /* ---- Clay initialisation ---- */
    uint32_t minBytes = Clay_MinMemorySize();
    size_t arenaSize = (minBytes > (1u << 20)) ? minBytes : (1u << 20);
    char *arenaMem = malloc(arenaSize);
    if (!arenaMem) {
        fprintf(stderr, "Out of memory allocating Clay arena\n");
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(arenaSize, arenaMem);
    Clay_SetMeasureTextFunction(ClaySDL_MeasureText, NULL);
    Clay_Initialize(arena, (Clay_Dimensions){(float)width, (float)height},
                    (Clay_ErrorHandler){ClayError, 0});

    /* Font + renderer for the Clay renderer. */
    ui_load_fonts();
    ClaySDL_SetRenderer(renderer);
    state_init();

    if (token) {
        if (!discord_login_token(token))
            fprintf(stderr, "Token login failed: %s\n", g_app.error);
    }

    /* ---- Main loop ---- */
    bool running = true;
    while (running)
        running = ui_frame();

    discord_shutdown();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    free(arenaMem);
    return 0;
}
