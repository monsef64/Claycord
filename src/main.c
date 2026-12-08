/*
 * main.c - entry point: open a framebuffer, log in, run the frame loop.
 *
 * The rendering stack is Clay (layout) over our own software rasteriser
 * (src/gfx.c). Every pixel is computed on the CPU; a windowed build with GLX
 * uploads the finished frame as one texture (platform_x11.c, CLAYCORD_OPENGL)
 * and falls back to XPutImage when there is no usable GL, so the GPU is never
 * required and never draws anything itself.
 *
 * The headless build links platform_headless.c instead of platform_x11.c and
 * draws into the same memory buffer, which is what makes `make smoke`, the
 * PNG screenshots and the CI render check possible without a display.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "config.h"
#include "font.h"
#include "emoji.h"
#include "gfx.h"
#include "imagecache.h"
#include "markdown.h"
#include "pixfmt.h"
#include "discord.h"
#include "http.h"
#include "websocket.h"
#include "json.h"
#include "textfield.h"
#include "state.h"
#include "cache.h"
#include "pngwrite.h"
#include "prefs.h"
#include "profile.h"
#include "stb_image_write.h"  /* implementation lives in stb_impl.c */
#include "util.h"
#include "platform.h"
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
    printf("UI: Clay layout, software rasteriser%s\n",
#ifdef CLAYCORD_OPENGL
           ", CPU presenter by default (GPU presenter switchable)"
#else
           " (XPutImage)"
#endif
    );
    printf("Text: stb_truetype%s\n\n",
           font_shaping_available() ? " + HarfBuzz shaping + FriBidi" : " (no shaping)");
    printf("Usage: claycord [options]\n\n");
    printf("  --token TOKEN        log in with an access token\n");
    printf("                       (a successful login is saved, encrypted, in\n");
    printf("                       ~/.config/claycord/profiles and offered on the\n");
    printf("                       login screen next time)\n");
    printf("  --width W            window width  (default 1280)\n");
    printf("  --height H           window height (default 800)\n");
    printf("  --scale F            force UI scale (default: from window height)\n");
    printf("  --renderer WHICH     cpu (default) or gpu for this run only\n");
    printf("  --fps N              frame rate cap (default 60)\n");
    printf("  --bench N            render N frames unpaced and report ms/frame\n");
    printf("  --self-test          run the unit checks (pixel format, HTTP, WS,\n");
    printf("                       JSON, the text editor, the rasteriser, fonts,\n");
    printf("                       PNG decoding, the saved-login store, the login\n");
    printf("                       screen, attachments, scroll easing)\n");
    printf("  --theme NAME         appearance: dark (default), light, system;\n");
    printf("                       also graphite, mono, midnight;\n");
    printf("                       `--theme list` prints them\n");
    printf("  --debug-input        print mouse/keyboard state once a second\n");
    printf("  --check-token TOKEN  check a token against Discord and exit\n");
    printf("  --text-probe STRING  print how STRING is shaped and exit\n");
    printf("  --frames N           render N frames and exit (testing)\n");
    printf("  --screenshot FILE    write a PNG of the last frame (testing)\n");
    printf("  -h, --help           show this help\n");
}

/* The UI renders straight RGBA; the PNG needs RGB. */
static unsigned char *framebuffer_rgb(const Platform *p) {
    if (!p->pixels || p->width <= 0 || p->height <= 0) return NULL;
    unsigned char *rgb = malloc((size_t)p->width * (size_t)p->height * 3);
    if (!rgb) return NULL;
    for (int y = 0; y < p->height; y++) {
        const unsigned char *row = p->pixels + (size_t)y * (size_t)p->pitch;
        unsigned char *dst = rgb + (size_t)y * (size_t)p->width * 3;
        for (int x = 0; x < p->width; x++, dst += 3, row += 4) {
            dst[0] = row[0];
            dst[1] = row[1];
            dst[2] = row[2];
        }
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
    /* Sixty a second is the target the renderer is held to, and the loop sleeps
     * whenever it has nothing to draw, so an idle window costs nothing at all.
     * --fps raises the cap for a faster panel (or pins it for a test): the
     * animations advance by dt, so they look the same at either rate. */
    int fps = 60;
    int bench = 0;
    /* The CPU renderer is the default, and the settings sheet can pick the GPU
     * instead; --renderer overrides both for one run. */
    const char *renderer = NULL;
    bool debug_input = getenv("CLAYCORD_DEBUG_INPUT") != NULL;
    bool self_test = false;
    const char *check_token = NULL;
    const char *text_probe = NULL;
    const char *theme = getenv("CLAYCORD_THEME");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--software") == 0) {
            /* Everything is software rendered now; keep accepting the flag so
             * older launch scripts keep working. */
        } else if (strcmp(argv[i], "--text-probe") == 0 && i + 1 < argc) {
            text_probe = argv[++i];
        } else if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            scale = (float)atof(argv[++i]);
        } else if (strcmp(argv[i], "--bench") == 0 && i + 1 < argc) {
            /* Render N frames as fast as the renderer goes, no pacing, and
             * report the cost of one. This is how a change to the rasteriser is
             * measured instead of guessed at. */
            bench = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--renderer") == 0 && i + 1 < argc) {
            const char *which = argv[++i];
            if (strcasecmp(which, "gpu") == 0) renderer = "gpu";
            else if (strcasecmp(which, "cpu") == 0) renderer = "cpu";
            else {
                fprintf(stderr, "claycord: --renderer takes cpu or gpu\n");
                return 2;
            }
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
        ok = state_selftest() && ok;
        ok = gfx_selftest() && ok;
        ok = image_selftest() && ok;
        ok = profile_selftest() && ok;
        ok = cache_selftest() && ok;
        ok = pngwrite_selftest() && ok;
#ifdef CLAYCORD_HEADLESS
        /* Needs a window; only the headless build can conjure one anywhere. */
        ok = ui_selftest() && ok;
#endif
        /* Text needs a font; CI installs one, and CLAYCORD_FONT can point at
         * any TrueType file. Without one the drawing checks are skipped. */
        if (font_init()) {
            ok = font_selftest() && ok;
            ok = markdown_selftest() && ok;
            emoji_init(NULL);
            ok = emoji_selftest() && ok;
        } else {
            fprintf(stderr, "self-test: no font found, text checks skipped "
                            "(set CLAYCORD_FONT)\n");
        }
        printf("self-test: %s\n", ok ? "all checks passed" : "FAILURES above");
        return ok ? 0 : 1;
    }

    if (width < 320) width = 320;
    if (height < 240) height = 240;
    if (fps < 1) fps = 1;
    if (fps > 240) fps = 240;

    /* Text probe: no window either, just the bidi + shaping pipeline. */
    if (text_probe) {
        if (!font_init()) return 1;
        bool ok = font_probe(text_probe, 16);
        if (!font_shaping_available())
            fprintf(stderr, "claycord: no HarfBuzz/FriBidi - using the built-in "
                            "bidi + Arabic joining (no ligature shaping)\n");
        return ok ? 0 : 1;
    }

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

    /* Read the saved renderer choice before the window is made: the GLX context
     * is created with it. --renderer wins over the saved preference. */
    prefs_load();
    bool want_gpu = renderer ? strcasecmp(renderer, "gpu") == 0
                             : prefs_renderer_gpu();
    platform_set_renderer(want_gpu ? PLATFORM_RENDERER_GPU
                                   : PLATFORM_RENDERER_CPU);

    Platform app;
    bool headless =
#ifdef CLAYCORD_HEADLESS
        true;
#else
        false;
#endif

    if (!platform_open(&app, width, height, "Claycord")) {
#ifndef CLAYCORD_HEADLESS
        fprintf(stderr, "claycord: could not open a window "
                        "(is a display/X server available?)\n");
#endif
        return 1;
    }

    /* Load the font before the banner: it is what makes font_path() and the
     * shaping status meaningful, and ui_init() then reuses this instance. */
    font_init();

    printf("Claycord %s - renderer: %s, theme: %s\n", CLAYCORD_VERSION,
           platform_renderer_name(), theme_name());
    printf("claycord: font %s; Arabic shaping %s\n", font_path(),
           font_shaping_available() ? "on (HarfBuzz + FriBidi)"
                                    : "off (built without HarfBuzz)");
    if (!headless)
        printf("claycord: token screen is focused - type or Ctrl+V, Enter logs in; "
               "arrow keys move between guilds/channels\n");
    printf("claycord: run with --debug-input to print mouse/keyboard state\n");
    fflush(stdout);

    state_init();
    /* Colour emoji: optional. Without a font the text still lays out right,
     * it just does not draw the pictures. */
    if (!emoji_init(NULL) && getenv("CLAYCORD_EMOJI_FONT"))
        fprintf(stderr, "claycord: CLAYCORD_EMOJI_FONT did not load\n");

    if (!ui_init(&app)) {
        fprintf(stderr, "claycord: UI initialisation failed (no font?)\n");
        platform_shutdown(&app);
        return 1;
    }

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

    if (bench > 0) frames = bench;
    if (headless && frames <= 0) frames = 1; /* nothing to wait for */
    start_watchdog();

    const double frame_time = 1.0 / (double)fps;
    double last = now_seconds();
    int drawn = 0;
    double bench_total = 0.0, bench_worst = 0.0, bench_first = 0.0;

    for (;;) {
        double now = now_seconds();
        float dt = (float)(now - last);
        last = now;
        if (dt <= 0.0f) dt = 1.0f / 60.0f;
        if (dt > 0.25f) dt = 0.25f;   /* a stall must not jump the UI */
        /* A run with a fixed frame count is a test or a screenshot: give it the
         * exact frame time so two runs of the same length animate identically
         * (a spinner phase or a modal fade read from the wall clock would make
         * the images differ by a few pixels). */
        if (frames > 0) dt = (float)frame_time;

        g_stage = STAGE_UI;
        if (!platform_poll(&app) || app.quit) {
            g_stage = STAGE_IDLE;
            break;
        }

        /* An idle window does not redraw: no layout, no compositing, no
         * texture upload. Any click, key, wheel notch, model change or
         * animation wakes it up (and it refreshes twice a second regardless). */
        if (frames > 0 || ui_need_frame(&app)) {
            ui_frame(&app, dt);

            g_stage = STAGE_PRESENT;
            platform_present(&app);
            g_stage = STAGE_IDLE;

            drawn++;
            g_frames_drawn = (unsigned)drawn;
        }

        /* The watchdog asks "is the loop still turning", not "is it drawing":
         * an idle window draws nothing on purpose, and that is not a stall. */
        g_heartbeat++;

        if (debug_input && drawn > 0 && ((unsigned)drawn % (unsigned)fps) == 0) {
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
        if (bench > 0) {
            if (drawn == 1) bench_first = spent;
            if (spent > bench_worst) bench_worst = spent;
            bench_total += spent;
        }
        if (bench > 0) continue;
        if (spent < frame_time) {
            struct timespec ts;
            double wait = frame_time - spent;
            ts.tv_sec = (time_t)wait;
            ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
            nanosleep(&ts, NULL);
        }
    }

    if (bench > 0 && drawn > 0) {
        double avg = (bench_total - bench_first) * 1000.0 / (double)(drawn - 1);
        fprintf(stderr, "bench: %d frames, %.2f ms/frame, worst %.2f ms, "
                        "first (startup) %.2f ms\n",
                drawn, avg, bench_worst * 1000.0, bench_first * 1000.0);
    }

    if (screenshot) {
        unsigned char *rgb = framebuffer_rgb(&app);
        if (!rgb) {
            fprintf(stderr, "claycord: no framebuffer to save\n");
        } else if (!stbi_write_png(screenshot, app.width, app.height, 3, rgb,
                                   app.width * 3)) {
            fprintf(stderr, "claycord: could not write '%s'\n", screenshot);
        } else {
            unsigned char maxima[3];
            int colours = sample_colors(rgb, app.width, app.height, maxima);
            printf("Wrote %s (%dx%d), %d distinct colours sampled, "
                   "channel maxima r=%u g=%u b=%u\n",
                   screenshot, app.width, app.height, colours,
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
    ui_shutdown();
    platform_shutdown(&app);

    g_stage = STAGE_IDLE;
    return 0;
}
