/*
 * Claycord - a native Discord client written in C++.
 *
 * cli.cpp - see cli.hpp.
 */
#include "cli.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>
#include <vector>

#include "cache.hpp"
#include "config.hpp"
#include "imagecache.hpp"
#include "net/discord.hpp"
#include "net/http.hpp"
#include "net/json.hpp"
#include "net/websocket.hpp"
#include "pngwrite.hpp"
#include "prefs.hpp"
#include "profile.hpp"
#include "state.hpp"
#include "util.hpp"

namespace claycord {

void cli_usage(FILE *out, const char *program) {
    fprintf(out,
        "Claycord %s - a native Discord client (C++ / Slint)\n"
        "\n"
        "Usage: %s [options]\n"
        "\n"
        "  --token TOKEN        sign in with an account token\n"
        "  --check-token TOKEN  validate a token and print what Discord says\n"
        "  --probe SECONDS      sign in, pump the engine, print what arrived\n"
        "                       (no window; this is what the e2e test drives)\n"
        "  --theme NAME         discord (default), light, graphite, mono, midnight\n"
        "  --scale N            scale every metric (1.0 = 100%%)\n"
        "  --demo               seed sample data and skip the login\n"
        "  --self-test          run the engine checks and exit\n"
        "  --version            print the version\n"
        "  --help               this text\n"
        "\n"
        "Environment: CLAYCORD_THEME, CLAYCORD_SCALE, CLAYCORD_TOKEN,\n"
        "             CLAYCORD_API_BASE, CLAYCORD_CDN_BASE, CLAYCORD_CONFIG_DIR\n"
        "             (the last three are there for the end-to-end test).\n",
        CLAYCORD_VERSION, program);
}

bool cli_self_test() {
    bool ok = true;
    ok = util_selftest() && ok;
    ok = json_selftest() && ok;
    ok = http_selftest() && ok;
    ok = ws_selftest() && ok;
    ok = state_selftest() && ok;
    ok = profile_selftest() && ok;
    ok = cache_selftest() && ok;
    ok = image_selftest() && ok;
    ok = pngwrite_selftest() && ok;
    printf("self-test: %s\n", ok ? "all checks passed" : "FAILED");
    return ok;
}

int cli_check_token(const char *token) {
    return discord_check_token(token) ? 0 : 1;
}

int cli_probe(const char *token, double seconds) {
    state_init();
    prefs_load();

    if (!discord_login_token(token)) {
        fprintf(stderr, "claycord: could not start the login\n");
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(static_cast<long>(seconds * 1000.0));
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (g_app.gateway_ready && g_app.logged_in) break;
    }

    /* Give the two REST lists a beat: they start when READY arrives. */
    if (g_app.logged_in) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }

    struct Counts {
        int servers;
        size_t channels;
    } counts{0, 0};
    state_for_each_guild(
        [](const Guild *g, size_t, void *ud) {
            auto *c = static_cast<Counts *>(ud);
            if (!g->is_dm) c->servers++;
            c->channels += g->channels.count;
        },
        &counts);
    const int guilds = counts.servers;
    const size_t channels = counts.channels;

    printf("claycord: probe %s: %d guild(s), %zu channel(s), gateway %s\n",
           g_app.logged_in ? "logged in" : "not logged in",
           guilds, channels,
           g_app.gateway_ready ? "READY" : "not ready");

    discord_shutdown();
    return g_app.logged_in ? 0 : 1;
}

}   // namespace claycord
