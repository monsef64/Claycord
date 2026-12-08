/*
 * Claycord - a native Discord client written in C++.
 *
 * main.cpp - the entry point of the client itself: flags in, window up.
 *
 * Everything here that can run without a display (the engine checks, a token
 * check, a live probe) lives in src/cli.cpp, because the window needs Slint and
 * a display while those do not. `claycord-engine` is built from the same code
 * minus the window, and the end-to-end test drives that.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cli.hpp"
#include "config.hpp"
#include "net/discord.hpp"
#include "prefs.hpp"
#include "profile.hpp"
#include "state.hpp"
#include "ui/bridge.hpp"

int main(int argc, char **argv) {
    const char *token = nullptr;
    const char *theme = nullptr;
    const char *check_token = nullptr;
    float scale = 0.0f;
    double probe = 0.0;
    bool demo = false;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        auto next = [&](const char *what) -> const char * {
            if (i + 1 >= argc) {
                fprintf(stderr, "claycord: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            claycord::cli_usage(stdout, "claycord");
            return 0;
        } else if (!strcmp(a, "--version")) {
            printf("Claycord %s (C++ / Slint)\n", CLAYCORD_VERSION);
            return 0;
        } else if (!strcmp(a, "--self-test")) {
            return claycord::cli_self_test() ? 0 : 1;
        } else if (!strcmp(a, "--check-token")) {
            check_token = next("--check-token");
        } else if (!strcmp(a, "--probe")) {
            probe = atof(next("--probe"));
        } else if (!strcmp(a, "--token")) {
            token = next("--token");
        } else if (!strcmp(a, "--theme")) {
            theme = next("--theme");
        } else if (!strcmp(a, "--scale")) {
            scale = static_cast<float>(atof(next("--scale")));
        } else if (!strcmp(a, "--demo")) {
            demo = true;
        } else {
            fprintf(stderr, "claycord: unknown option %s (try --help)\n", a);
            return 2;
        }
    }

    /* The three headless modes never create a window. */
    if (check_token) return claycord::cli_check_token(check_token);
    if (probe > 0.0) {
        if (!token) {
            fprintf(stderr, "claycord: --probe needs --token\n");
            return 2;
        }
        return claycord::cli_probe(token, probe);
    }

    if (!theme || !theme[0]) theme = getenv("CLAYCORD_THEME");
    if (!token) token = getenv("CLAYCORD_TOKEN");
    if (scale <= 0.0f) {
        const char *env = getenv("CLAYCORD_SCALE");
        scale = env ? static_cast<float>(atof(env)) : 1.0f;
    }
    if (!theme || !theme[0]) theme = "discord";

    state_init();
    prefs_load();

    int rc = 1;
    {
        claycord::Bridge bridge;
        bridge.set_theme(theme);
        bridge.set_scale(scale);

        if (demo) {
            /* Offline screenshot/demo mode: sample servers and messages, no
             * network at all. */
            state_seed_demo();
            g_app.logged_in = true;
            snprintf(g_app.user_name, sizeof g_app.user_name, "%s", "you");
            bridge.refresh();
            fprintf(stderr, "claycord: demo data loaded\n");
        } else if (token) {
            fprintf(stderr, "claycord: signing in with a token from the command line\n");
            discord_login_token(token);
        } else {
            /* A saved login from a previous run is the normal way in: no
             * retyping, no token on the command line. */
            Profile saved[PROFILE_MAX];
            int count = profile_load_all(saved, PROFILE_MAX);
            if (count > 0) {
                fprintf(stderr, "claycord: signing in as %s from a saved profile\n",
                        saved[count - 1].name);
                discord_login_token(saved[count - 1].token);
            }
        }

        printf("Claycord %s - C++ / Slint, theme: %s\n", CLAYCORD_VERSION, theme);
        fflush(stdout);

        rc = bridge.run();
    }

    discord_shutdown();
    return rc;
}
