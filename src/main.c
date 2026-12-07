/*
 * main.c - entry point: open a framebuffer, log in, run the frame loop.
 *
 * The rendering stack is Nuklear (widgets, layout, input) over its raw
 * framebuffer backend (software rasteriser) and a plain Xlib window in the
 * windowed build. Every pixel is computed on the CPU and blitted with
 * XPutImage: no OpenGL, no GPU driver, no graphics toolkit.
 *
 * The headless build links platform_headless.c instead of platform_x11.c and
 * draws into the same memory buffer, which is what makes `make smoke`, the
 * PNG screenshots and the CI render check possible without a display.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "config.h"
#include "pixfmt.h"
#include "discord.h"
#include "http.h"
#include "websocket.h"
#include "json.h"
#include "textfield.h"
#include "nk_app.h"
#include "state.h"
#include "stb_image_write.h"  /* implementation lives in stb_impl.c */
#include "util.h"
#include "ui.h"

/* ---- responsiveness watchdog ---------------------------------------------
 * If the UI thread stops producing frames, say so on stderr together with the
 * phase it is stuck in: a stalled software-rendered window otherwise just looks
 * "frozen" and there is nothing to go on. */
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
 * Closing the window tears down the X connection (and the input method with
 * it); that can wedge against a hung IM or a busy X server and leave claycord
 * alive with a dead window on screen. Give the real teardown two seconds, then
 * leave regardless. */
static void *exit_guard_thread(void *arg) {
    (void)arg;
    struct timespec ts = { 2, 0 };
    nanosleep(&ts, NULL);

    fprintf(stderr, "claycord: window teardown is taking too long, exiting anyway\n");
    fflush(NULL);
    _Exit(0);
}

static void start_exit_guard(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, exit_guard_thread, NULL) == 0)
        pthread_detach(thread);
}

static void print_usage(void) {
    printf("Claycord %s - native Discord client (pure C)\n", CLAYCORD_VERSION);
    printf("UI: Nuklear, rasterised in software - CPU only, no GPU\n\n");
    printf("Usage: claycord [options]\n\n");
    printf("  --token TOKEN        log in with an access token\n");
    printf("  --width W            window width  (default 1280)\n");
    printf("  --height H           window height (default 800)\n");
    printf("  --scale F            force UI scale (default: from window height)\n");
    printf("  --fps N              frame rate cap (default 60)\n");
    printf("  --self-test          check the pixel-format maths and exit\n");
    printf("  --theme NAME         palette: discord (default), graphite, mono,\n");
    printf("                       discord; `--theme list` prints them\n");
    printf("  --debug-input        print mouse/keyboard state once a second\n");
    printf("  --check-token TOKEN  check a token against Discord and exit\n");
    printf("  --frames N           render N frames and exit (testing)\n");
    printf("  --screenshot FILE    write a PNG of the last frame (testing)\n");
    printf("  -h, --help           show this help\n");
}

/* Convert one framebuffer pixel to RGB using the visual's channel layout, so
 * the PNG looks the same on a 16-, 24- or 32-bit X server. */
static void pixel_rgb(const unsigned char *px, const struct rawfb_pl *pl, unsigned char out[3]) {
    int bpp = pl->bytesPerPixel > 0 ? pl->bytesPerPixel : 4;
    unsigned long v = 0;
    memcpy(&v, px, (size_t)bpp);
    pixfmt_unpack(pl, v, out);
}

/* Packed RGB copy of the framebuffer, used for both the PNG and the colour
 * count below. */
static unsigned char *framebuffer_rgb(const Platform *p) {
    if (!p->pixels || p->width <= 0 || p->height <= 0) return NULL;
    unsigned char *rgb = malloc((size_t)p->width * (size_t)p->height * 3);
    if (!rgb) return NULL;

    for (int y = 0; y < p->height; y++) {
        const unsigned char *row = p->pixels + (size_t)y * (size_t)p->pitch;
        unsigned char *dst = rgb + (size_t)y * (size_t)p->width * 3;
        for (int x = 0; x < p->width; x++, dst += 3)
            pixel_rgb(row + (size_t)x * (size_t)p->pl.bytesPerPixel, &p->pl, dst);
    }
    return rgb;
}

/* Number of distinct colours in a sparse sample: 1 means nothing but the
 * clear colour was drawn, which is how the render self-test fails loudly.
 *
 * `maxima` (optional) gets the highest value seen in each channel. A frame
 * where one channel never rises above zero is not blank, but it is broken -
 * that is what a botched pixel layout looks like from the outside (an
 * all-blue window). */
static int sample_colors(const unsigned char *rgb, int w, int h, unsigned char maxima[3]) {
    size_t total = (size_t)w * (size_t)h;
    size_t step = total / 4096;
    if (step == 0) step = 1;

    unsigned char seen[64][3];
    int count = 0;
    if (maxima) maxima[0] = maxima[1] = maxima[2] = 0;
    for (size_t i = 0; i < total; i += step) {
        const unsigned char *c = rgb + i * 3;
        if (maxima) {
            for (int ch = 0; ch < 3; ch++)
                if (c[ch] > maxima[ch]) maxima[ch] = c[ch];
        }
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

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    int width = 1280, height = 800;
    int frames = 0;                 /* 0 = run until the window is closed */
    const char *screenshot = NULL;
    const char *token = NULL;
    float scale = 0.0f;
    int fps = 60;
    bool debug_input = getenv("CLAYCORD_DEBUG_INPUT") != NULL;
    bool self_test = false;
    const char *check_token = NULL;
    const char *theme = getenv("CLAYCORD_THEME");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--software") == 0) {
            /* Everything is software rendered now; keep accepting the flag so
             * older launch scripts keep working. */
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
        } else if (strcmp(argv[i], "--theme") == 0 && i + 1 < argc) {
            theme = argv[++i];
            if (strcmp(theme, "list") == 0) {
                printf("Available themes:\n");
                theme_list();
                return 0;
            }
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
        } else if (strcmp(argv[i], "--self-test") == 0) {
            self_test = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        } else {
            fprintf(stderr, "claycord: unknown option '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }

    if (self_test) {
        /* Every check runs even when an earlier one fails, so one CI log line
         * shows all the damage. */
        bool ok = pixfmt_selftest();
        ok = util_selftest() && ok;
        ok = http_selftest() && ok;
        ok = ws_selftest() && ok;
        ok = json_selftest() && ok;
        ok = tf_selftest() && ok;
        printf("self-test: %s\n", ok ? "all checks passed" : "FAILURES above");
        return ok ? 0 : 1;
    }

    if (width < 320) width = 320;
    if (height < 240) height = 240;
    if (fps < 1) fps = 1;
    if (fps > 240) fps = 240;

    /* Token check: no window, no renderer, just the HTTP round trip. */
    if (check_token) return discord_check_token(check_token) ? 0 : 1;

    if (theme && theme[0] && !theme_set(theme)) {
        fprintf(stderr, "claycord: unknown theme '%s' (try --theme list)\n", theme);
        return 2;
    }

    if (scale > 0.0f) {
        if (scale < UI_SCALE_MIN) scale = UI_SCALE_MIN;
        if (scale > UI_SCALE_MAX) scale = UI_SCALE_MAX;
        ui_set_scale(scale);
    }

    NkApp app;
    bool headless =
#ifdef CLAYCORD_HEADLESS
        true;
#else
        false;
#endif

    if (!nk_app_init(&app, width, height, headless)) {
#ifndef CLAYCORD_HEADLESS
        fprintf(stderr, "claycord: could not open a window "
                        "(is a display/X server available?)\n");
#endif
        return 1;
    }

    printf("Claycord %s - renderer: Nuklear raw framebuffer (software, CPU only), "
           "theme: %s\n", CLAYCORD_VERSION, theme_name());
    if (!headless)
        printf("claycord: token screen is focused - type or Ctrl+V, Enter logs in; "
               "arrow keys move between guilds/channels\n");
    printf("claycord: run with --debug-input to print mouse/keyboard state\n");
    fflush(stdout);

    state_init();
    ui_init(&app);

    /* CLAYCORD_DEMO=1 seeds sample guilds/messages and marks the app logged in,
     * so the main screen can be rendered (and screenshotted) offline. */
    if (getenv("CLAYCORD_DEMO")) {
        state_seed_demo();
        g_app.logged_in = true;
        str_cpy(g_app.user_name, sizeof g_app.user_name, "you");
    }

    if (token) {
        if (!discord_login_token(token))
            fprintf(stderr, "Token login failed: %s\n", g_app.error);
    }

    if (headless && frames <= 0) frames = 1; /* nothing to wait for */
    start_watchdog();

    const double frame_time = 1.0 / (double)fps;
    double last = now_seconds();
    int drawn = 0;

    for (;;) {
        double now = now_seconds();
        float dt = (float)(now - last);
        last = now;
        if (dt <= 0.0f) dt = 1.0f / 60.0f;
        if (dt > 0.25f) dt = 0.25f;   /* a stall must not jump the UI */

        g_stage = STAGE_UI;
        nk_app_begin(&app);
        if (app.plat.quit) {
            g_stage = STAGE_IDLE;
            break;
        }

        ui_frame(&app, dt);

        g_stage = STAGE_PRESENT;
        nk_app_end(&app);
        g_stage = STAGE_IDLE;

        g_heartbeat++;
        drawn++;
        g_frames_drawn = (unsigned)drawn;

        if (debug_input && ((unsigned)drawn % (unsigned)fps) == 0) {
            UiInputStats stats;
            ui_input_stats(&stats);
            fprintf(stderr,
                    "claycord: input mouse=(%.0f,%.0f) mouseDown=%d windowFocused=%d "
                    "field=%d hovers=%u clicks=%u chars=%u keys=%u textEvents=%d\n",
                    stats.mouseX, stats.mouseY, stats.mouseDown, stats.windowFocused,
                    stats.focusedField, stats.hovers, stats.clicks, stats.chars,
                    stats.keys, stats.textEventsWork);
        }

        if (frames > 0 && drawn >= frames) break;

        /* Pace the loop: a software renderer will otherwise spin a core for no
         * visible benefit. */
        double spent = now_seconds() - now;
        if (spent < frame_time) {
            struct timespec ts;
            double wait = frame_time - spent;
            ts.tv_sec = (time_t)wait;
            ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
            nanosleep(&ts, NULL);
        }
    }

    if (screenshot) {
        unsigned char *rgb = framebuffer_rgb(&app.plat);
        if (!rgb) {
            fprintf(stderr, "claycord: no framebuffer to save\n");
        } else if (!stbi_write_png(screenshot, app.plat.width, app.plat.height, 3, rgb,
                                   app.plat.width * 3)) {
            fprintf(stderr, "claycord: could not write '%s'\n", screenshot);
        } else {
            unsigned char maxima[3];
            int colours = sample_colors(rgb, app.plat.width, app.plat.height, maxima);
            printf("Wrote %s (%dx%d), %d distinct colours sampled, "
                   "channel maxima r=%u g=%u b=%u\n",
                   screenshot, app.plat.width, app.plat.height, colours,
                   maxima[0], maxima[1], maxima[2]);
        }
        free(rgb);
    }

    printf("claycord: closing after %d frames\n", drawn);
    fflush(stdout);

    g_stage = STAGE_SHUTDOWN;
    discord_shutdown();

    g_stage = STAGE_CLOSE;
    start_exit_guard();
    nk_app_shutdown(&app);

    g_stage = STAGE_IDLE;
    return 0;
}
