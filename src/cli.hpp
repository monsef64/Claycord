/*
 * Claycord - a native Discord client written in C++.
 *
 * cli.hpp - the command line work that does not need a window.
 *
 * `claycord-selftest` is this file plus the engine, and `claycord` uses the same
 * functions for --self-test, --check-token and --probe. Keeping them here means
 * the end-to-end test can drive the whole network stack on a machine with no
 * display and no Slint library.
 */
#ifndef CLAYCORD_CLI_HPP
#define CLAYCORD_CLI_HPP

#include <cstdio>

namespace claycord {

void cli_usage(FILE *out, const char *program);

/* Every engine check; prints one line per module. */
bool cli_self_test();

/* GET /users/@me with the token and print what Discord answered. */
int cli_check_token(const char *token);

/* Sign in, pump the network thread for at most `seconds`, and report what the
 * model ended up holding. No window is created. */
int cli_probe(const char *token, double seconds);

}   // namespace claycord

#endif /* CLAYCORD_CLI_HPP */
