/*
 * main.c - entry point: window + Clay init, login, and the render loop.
 *
 * Claycord renders exclusively through raylib's software rasteriser (rlsw),
 * compiled in-tree from vendor/raylib with GRAPHICS_API_OPENGL_SOFTWARE (see
 * the Makefile). Nothing here needs an OpenGL context, a GPU driver, GLFW or
 * SDL: raylib's RGFW window backend hands the CPU framebuffer straight to the
 * window surface.
 *
 * Clay/to-raylib command rendering happens inside ui_frame(); main() owns the
 * BeginDrawing()/EndDrawing() pair, which is what actually flushes raylib's
 * vertex batch and presents the frame.
 */
#include "raylib.h"
#include "clay.h"
#include "clay_renderer.h"
#include "renderer.h"
#include "ui.h"
#include "state.h"
#include "discord.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

/* raylib 6.2's software backend returns screen captures with the rows in
 * bottom-up order and the red/blue channels swapped, because rlReadScreenPixels()
 * is written against an OpenGL framebuffer. The window blit path compensates for
 * that (RGFW asks for BGRA), so only captured PNGs need normalising. */
static void normalise_software_capture(Image *image) {
    if (!image->data || image->width <= 0 || image->height <= 0) return;
    if (image->format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8) return;

    unsigned char *px = (unsigned char *)image->data;
    size_t stride = (size_t)image->width * 4;
    unsigned char *row = malloc(stride);
    if (!row) return;

    for (int y = 0; y < image->height / 2; y++) {
        unsigned char *top = px + (size_t)y * stride;
        unsigned char *bot = px + (size_t)(image->height - 1 - y) * stride;
        memcpy(row, top, stride);
        memcpy(top, bot, stride);
        memcpy(bot, row, stride);
    }
    free(row);

    size_t pixels = stride * (size_t)image->height;
    for (size_t i = 0; i + 3 < pixels; i += 4) {
        unsigned char r = px[i];
        px[i] = px[i + 2];
        px[i + 2] = r;
    }
}

/* Number of distinct colours in a sparse sample of the captured image. Used by
 * the render self-test: 1 means nothing but the clear colour was drawn. */
static int captured_color_count(const Image *image) {
    if (!image->data || image->format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        return 0;
    const unsigned char *px = (const unsigned char *)image->data;
    size_t total = (size_t)image->width * (size_t)image->height;
    size_t step = total / 4096;
    if (step == 0) step = 1;

    unsigned char seen[64][3];
    int count = 0;
    for (size_t i = 0; i < total; i += step) {
        const unsigned char *c = px + i * 4;
        bool known = false;
        for (int k = 0; k < count; k++) {
            if (seen[k][0] == c[0] && seen[k][1] == c[1] && seen[k][2] == c[2]) {
                known = true;
                break;
            }
        }
        if (known) continue;
        if (count == 64) break;
        seen[count][0] = c[0];
        seen[count][1] = c[1];
        seen[count][2] = c[2];
        count++;
    }
    return count;
}

/* ---- responsiveness watchdog ---------------------------------------------
 * If the UI thread stops producing frames, report it on stderr together with
 * the phase it is stuck in. A stalled software-rendered window otherwise just
 * looks "frozen" and there is nothing to go on. */
enum { STAGE_IDLE = 0, STAGE_UI, STAGE_PRESENT, STAGE_SHUTDOWN, STAGE_CLOSE };

static const char *const STAGE_NAMES[] = {
    "waiting for the next frame",
    "inside ui_frame()",
    "presenting the frame",
    "shutting down the network thread",
    "closing the window",
};

static volatile unsigned g_heartbeat;
static volatile int      g_stage;
static volatile unsigned g_frames_drawn;

static void *watchdog_thread(void *arg) {
    (void)arg;
    unsigned seen = 0;
    int stalled = 0;

    for (;;) {
        struct timespec ts = { 1, 0 };
        nanosleep(&ts, NULL);

        unsigned now = g_heartbeat;
        if (now != seen) { seen = now; stalled = 0; continue; }

        stalled++;
        if (stalled == 5 || (stalled % 15) == 0) {
            int stage = g_stage;
            if (stage < STAGE_IDLE || stage > STAGE_CLOSE) stage = STAGE_IDLE;
            fprintf(stderr, "claycord: UI thread stalled for %ds (%s), %u frames drawn\n",
                    stalled, STAGE_NAMES[stage], g_frames_drawn);
        }
    }
    return NULL;
}

static void start_watchdog(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, watchdog_thread, NULL) == 0)
        pthread_detach(thread);
}

/* ---- exit guard ----------------------------------------------------------
 * Closing the window tears down XIM, the clipboard hand-over and the whole X
 * connection inside RGFW; any of those can wedge against a hung input method
 * or a busy X server, and then claycord stays alive with a dead window on
 * screen - which is exactly what "frozen / not responding" looks like. Give
 * the real teardown two seconds, then leave regardless. */
static void *exit_guard_thread(void *arg) {
    (void)arg;
    struct timespec ts = { 2, 0 };
    nanosleep(&ts, NULL);

    fprintf(stderr, "claycord: window teardown is taking too long, exiting anyway\n");
    fflush(NULL);
    _Exit(0); /* nothing left to save: the OS reclaims sockets, threads, memory */
}

static void start_exit_guard(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, exit_guard_thread, NULL) == 0)
        pthread_detach(thread);
}

static void ClayError(Clay_ErrorData error) {
    /* Clay calls this when a layout error occurs (e.g. arena too small). */
    fprintf(stderr, "[clay] %.*s\n", error.errorText.length, error.errorText.chars);
}

static void print_usage(void) {
    printf("Claycord %s - native Discord client (pure C)\n", CLAYCORD_VERSION);
    printf("Rendering: raylib software renderer (rlsw) - no OpenGL/GPU/SDL\n\n");
    printf("Usage: claycord [options]\n\n");
    printf("  --token TOKEN        log in with an access token\n");
    printf("  --width W            window width  (default 1280)\n");
    printf("  --scale F            force UI scale (default: from window height)\n");
    printf("  --fps N              frame rate cap (default 60; lower it if the\n");
    printf("                       window feels sluggish on a slow X server)\n");
    printf("  --debug-input        print mouse/keyboard state once a second\n");
    printf("  --check-token TOKEN  check a token against Discord and exit\n");
    printf("  --height H           window height (default 800)\n");
    printf("  --frames N           render N frames and exit (testing)\n");
    printf("  --screenshot FILE    write a PNG of the last frame (testing)\n");
    printf("  --software           accepted for compatibility (always on)\n");
    printf("  -h, --help           show this help\n");
}

int main(int argc, char **argv) {
    int width = 1280, height = 800;
    int frames = 0;                 /* 0 = run until the window is closed */
    const char *screenshot = NULL;
    const char *token = NULL;
    float scale = 0.0f;             /* 0 = derive from the window height */
    int fps = 60;
    bool debug_input = getenv("CLAYCORD_DEBUG_INPUT") != NULL;
    const char *check_token = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--software") == 0) {
            /* The software renderer is the only backend now; keep accepting the
             * flag so existing launch scripts do not break. */
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            scale = (float)atof(argv[++i]);
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            fps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--debug-input") == 0) {
            debug_input = true;
        } else if (strcmp(argv[i], "--check-token") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "claycord: --check-token needs a token\n");
                return 2;
            }
            check_token = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else {
            fprintf(stderr, "claycord: unknown option '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }

    if (width < 320) width = 320;
    if (height < 240) height = 240;

    /* Token check: no window, no raylib, just the HTTP round trip. */
    if (check_token) return discord_check_token(check_token) ? 0 : 1;

    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(width, height, "Claycord");

    if (!IsWindowReady()) {
        fprintf(stderr, "claycord: could not open a window "
                        "(is a display/X server available?)\n");
        return 1;
    }

    /* Refuse to run on anything but rlsw: this build has no GL backend. */
    if (!renderer_is_software()) {
        fprintf(stderr,
                "claycord: linked raylib uses '%s', but Claycord must run on "
                "raylib's software renderer (rlsw).\n"
                "Rebuild with `make` so the vendored software raylib is used.\n",
                renderer_name());
        CloseWindow();
        return 1;
    }

    if (fps < 1) fps = 1;
    if (fps > 240) fps = 240;
    SetTargetFPS(fps);

    if (scale > 0.0f) {
        if (scale < UI_SCALE_MIN) scale = UI_SCALE_MIN;
        if (scale > UI_SCALE_MAX) scale = UI_SCALE_MAX;
        ui_set_scale(scale);
    }

    printf("Claycord %s - renderer: %s\n", CLAYCORD_VERSION, renderer_name());
    printf("claycord: token screen is focused - type or Ctrl+V, Enter logs in; "
           "arrow keys move between guilds/channels\n");
    printf("claycord: run with --debug-input to print mouse/keyboard state\n");
    fflush(stdout);
    start_watchdog();

    /* ---- Clay initialisation ---- */
    uint32_t minBytes = Clay_MinMemorySize();
    size_t arenaSize = (minBytes > (1u << 20)) ? minBytes : (1u << 20);
    char *arenaMem = malloc(arenaSize);
    if (!arenaMem) {
        fprintf(stderr, "Out of memory allocating Clay arena\n");
        CloseWindow();
        return 1;
    }
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(arenaSize, arenaMem);
    Clay_Initialize(arena, (Clay_Dimensions){(float)width, (float)height},
                    (Clay_ErrorHandler){ClayError, 0});
    /* Must come *after* Clay_Initialize(): the measure callback is stored in
     * the context that Clay_Initialize() creates. */
    Clay_SetMeasureTextFunction(ClayRaylib_MeasureText, ClayRaylib_Fonts());

    ui_load_fonts();
    state_init();

    if (token) {
        if (!discord_login_token(token))
            fprintf(stderr, "Token login failed: %s\n", g_app.error);
    }

    int drawn = 0;
    while (!WindowShouldClose()) {
        g_stage = STAGE_UI;
        BeginDrawing();
        /* Clay always paints the whole window, but clear first so a partially
         * covered frame cannot leave stale pixels behind after a resize. */
        ClearBackground(ClayRaylib_ToColor(COLOR_BG_APP));
        ui_frame(GetFrameTime());
        g_stage = STAGE_PRESENT;
        EndDrawing();
        g_stage = STAGE_IDLE;
        g_heartbeat++;
        g_frames_drawn = (unsigned)drawn + 1u;
        drawn++;

        if (debug_input && (drawn % (unsigned)fps) == 0) {
            UiInputStats stats;
            ui_input_stats(&stats);
            fprintf(stderr,
                    "claycord: input mouse=(%.0f,%.0f) mouseDown=%d windowFocused=%d "
                    "field=%d hovers=%u clicks=%u chars=%u keys=%u textEvents=%d\n",
                    stats.mouse.x, stats.mouse.y, stats.mouseDown,
                    stats.windowFocused, stats.focusedField,
                    stats.hovers, stats.clicks, stats.chars, stats.keys,
                    stats.textEventsWork);
        }

        if (frames > 0 && drawn >= frames) break;
    }

    if (screenshot) {
        Image shot = LoadImageFromScreen();
        normalise_software_capture(&shot);
        if (!shot.data || shot.width <= 0 || shot.height <= 0) {
            fprintf(stderr, "claycord: could not read the framebuffer\n");
        } else if (!ExportImage(shot, screenshot)) {
            fprintf(stderr, "claycord: could not write '%s'\n", screenshot);
        } else {
            printf("Wrote %s (%dx%d), %d distinct colours sampled\n",
                   screenshot, shot.width, shot.height,
                   captured_color_count(&shot));
        }
        UnloadImage(shot);
    }

    printf("claycord: closing after %d frames\n", drawn);
    fflush(stdout);

    g_stage = STAGE_SHUTDOWN;
    discord_shutdown();

    g_stage = STAGE_CLOSE;
    start_exit_guard();
    CloseWindow();
    free(arenaMem);

    g_stage = STAGE_IDLE;
    return 0;
}
