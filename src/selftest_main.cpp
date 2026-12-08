/*
 * Claycord - a native Discord client written in C++.
 *
 * engine_main.cpp - the entry point of `claycord-engine`, which is the client's
 * engine built without the window: no Slint, no display. It runs the checks,
 * validates a token, or pumps a real session for a few seconds, which is what
 * the end-to-end test drives.
 */
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "cli.hpp"
#include "config.hpp"

int main(int argc, char **argv) {
    const char *token = nullptr;
    const char *check = nullptr;
    double probe = 0.0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        auto next = [&](const char *what) -> const char * {
            if (i + 1 >= argc) {
                fprintf(stderr, "claycord-engine: %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!strcmp(a, "--self-test")) {
            return claycord::cli_self_test() ? 0 : 1;
        } else if (!strcmp(a, "--check-token")) {
            check = next("--check-token");
        } else if (!strcmp(a, "--probe")) {
            probe = atof(next("--probe"));
        } else if (!strcmp(a, "--token")) {
            token = next("--token");
        } else if (!strcmp(a, "--version")) {
            printf("Claycord %s (engine, C++)\n", CLAYCORD_VERSION);
            return 0;
        } else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            claycord::cli_usage(stdout, "claycord-engine");
            return 0;
        } else {
            fprintf(stderr, "claycord-engine: unknown option %s\n", a);
            return 2;
        }
    }

    if (check) return claycord::cli_check_token(check);
    if (probe > 0.0) {
        if (!token) {
            fprintf(stderr, "claycord-engine: --probe needs --token\n");
            return 2;
        }
        return claycord::cli_probe(token, probe);
    }
    claycord::cli_usage(stdout, "claycord-engine");
    return 2;
}
