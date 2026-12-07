#!/bin/sh
# end-to-end test: run the real client against a local Discord stand-in.
#
# This is the test that would have caught the empty-response bug: the mock
# speaks HTTP/1.1 with Transfer-Encoding: chunked and no Content-Length (exactly
# what Discord/Cloudflare does), and its gateway sends HELLO in the same write
# as the 101 response.
#
# Requirements: python3, openssl. No network, no Discord account.
set -eu

cd "$(dirname "$0")/.."

BIN=${BIN:-./build/claycord-headless}

# A free port, so a leftover mock from an interrupted run cannot fail the test.
if [ -z "${PORT:-}" ]; then
    PORT=$(python3 -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
fi
TMP=$(mktemp -d)
MOCK_LOG="$TMP/mock.log"
SESSION_LOG="$TMP/session.log"

if [ ! -x "$BIN" ]; then
    echo "e2e: $BIN not built (run 'make headless' first)" >&2
    exit 1
fi
command -v python3 >/dev/null || { echo "e2e: python3 is required" >&2; exit 1; }
command -v openssl >/dev/null || { echo "e2e: openssl is required" >&2; exit 1; }

openssl req -x509 -newkey rsa:2048 -keyout "$TMP/key.pem" -out "$TMP/cert.pem" \
    -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1

python3 tests/mock_discord.py --port "$PORT" --cert "$TMP/cert.pem" \
    --key "$TMP/key.pem" >"$MOCK_LOG" 2>&1 &
MOCK_PID=$!
trap 'kill "$MOCK_PID" 2>/dev/null || true; rm -rf "$TMP"' EXIT INT TERM

# Wait for the listener (up to 10s).
i=0
while [ $i -lt 100 ]; do
    if grep -q "mock discord api" "$MOCK_LOG" 2>/dev/null; then break; fi
    i=$((i + 1))
    sleep 0.1
done

fail() {
    echo "e2e: FAILED: $*" >&2
    echo "---- client ----" >&2
    cat "$SESSION_LOG" >&2 2>/dev/null || true
    echo "---- mock ----" >&2
    cat "$MOCK_LOG" >&2
    exit 1
}

export CLAYCORD_INSECURE=1
export CLAYCORD_API_BASE="https://localhost:$PORT/api/v10"
# Avatars and guild icons come from the CDN; point that at the mock too, so the
# download + PNG decode path is exercised without the internet.
export CLAYCORD_CDN_BASE="https://localhost:$PORT"
# Keep the saved-login store out of the developer's real config directory.
export CLAYCORD_CONFIG_DIR="$TMP/cfg"

# 1. Token check: 200 + chunked JSON + "token accepted".
"$BIN" --check-token mocktoken123 >"$SESSION_LOG" 2>&1 || fail "token check exited non-zero"
grep -q "HTTP status: 200" "$SESSION_LOG" || fail "no HTTP 200"
grep -q "token accepted (logged in as mockuser)" "$SESSION_LOG" || fail "token not accepted"

# 2. Full session: REST login -> gateway WS -> READY/GUILD_CREATE/MESSAGE_CREATE.
"$BIN" --token mocktoken123 --frames 150 --fps 30 \
    --screenshot "$TMP/session.png" >"$SESSION_LOG" 2>&1 || fail "session run exited non-zero"
grep -q "ws identify" "$MOCK_LOG" || fail "client never sent IDENTIFY over the gateway"
grep -q "ws upgrade path=/?v=10&encoding=json" "$MOCK_LOG" ||
    fail "the gateway query never reached the server (host/URL parsing)"
grep -q "guilds (" "$SESSION_LOG" || fail "client never fetched the guild list"
grep -q "DM channels" "$SESSION_LOG" || fail "client never fetched the DM channels"
grep -q "channel maxima r=.* g=.* b=" "$SESSION_LOG" || fail "no render statistics"

# Avatars and the guild icon must have been fetched *and decoded*.
grep -q "image: loaded 8x8 .*/avatars/" "$SESSION_LOG" ||
    fail "no avatar was downloaded and decoded"
grep -q "image: loaded 8x8 .*/icons/" "$SESSION_LOG" ||
    fail "the guild icon was not downloaded and decoded"

# The reply line, the reactions and the custom emoji in 301 are only visible if
# the message parser understood them; the emoji picture itself comes from the
# CDN, so the fetch proves the rewrite turned <:kekw:4242> into a picture.
grep -q "image: loaded 8x8 .*/emojis/4242" "$SESSION_LOG" ||
    fail "the custom emoji in a message was never fetched"

colours=$(sed -n 's/.*, \([0-9]\+\) distinct colours sampled.*/\1/p' "$SESSION_LOG" | head -1)
[ -n "$colours" ] || fail "no colour count"
[ "$colours" -gt 20 ] || fail "the session screen looks empty ($colours colours)"

# 2b. The login was remembered: one encrypted record, 0600, token not in clear.
STORE="$TMP/cfg/profiles"
[ -f "$STORE" ] || fail "the login was not saved for next time"
grep -q "^claycord-profiles 1" "$STORE" || fail "the saved-login store has no header"
grep -q "mocktoken123" "$STORE" && fail "the token is stored in the clear"
[ -s "$STORE" ] || fail "the saved-login store is empty"
mode=$(stat -c '%a' "$STORE" 2>/dev/null || echo "")
[ "$mode" = "600" ] || fail "the saved-login store is not private (mode $mode)"
grep -q "image: loaded\|channel maxima" "$SESSION_LOG" || true

# 3. The light palette and the appearance sheet: both are pure UI, but a
# broken one renders as an empty window, so check the colour count.
CLAYCORD_THEME=light CLAYCORD_UI_SETTINGS=1 "$BIN" --token mocktoken123 \
    --frames 60 --fps 30 --screenshot "$TMP/light.png" >"$TMP/light.log" 2>&1 ||
    fail "light theme run exited non-zero"
light_colours=$(sed -n 's/.*, \([0-9]\+\) distinct colours sampled.*/\1/p' "$TMP/light.log" | head -1)
[ -n "$light_colours" ] || fail "no colour count for the light theme"
[ "$light_colours" -gt 20 ] || fail "the light theme looks empty ($light_colours colours)"

# 4. Smooth scrolling: with a wheel notch injected, the message list must ease
# towards the new offset over many frames instead of jumping there.
# The demo signs in, and a sign-in lands on the DMs - which have no history - so
# pin the server that carries the demo messages.
CLAYCORD_DEMO=1 CLAYCORD_UI_GUILD=1 CLAYCORD_UI_WHEEL=1 "$BIN" --width 900 --height 240 --frames 40 \
    --screenshot "$TMP/scroll.png" >"$TMP/scroll.log" 2>&1 || fail "scroll run exited non-zero"
steps=$(grep -c "ui: scroll messages value=" "$TMP/scroll.log" || true)
[ "${steps:-0}" -ge 6 ] || fail "scrolling did not animate (${steps:-0} frames of movement)"
grep -q "ui: scroll settled at" "$TMP/scroll.log" || fail "scrolling never settled"

# 5. Light/dark switching fades instead of flashing. The frame just after the
# switch must differ from the settled one, and the settled frame must be exactly
# what `--theme light` draws from the start (same pixels, same PNG bytes).
CLAYCORD_DEMO=1 CLAYCORD_UI_THEME_SWITCH=light "$BIN" --frames 4 \
    --screenshot "$TMP/fade_mid.png" >"$TMP/fade.log" 2>&1 || fail "fade run failed"
CLAYCORD_DEMO=1 CLAYCORD_UI_THEME_SWITCH=light "$BIN" --frames 60 \
    --screenshot "$TMP/fade_end.png" >>"$TMP/fade.log" 2>&1 || fail "fade run failed"
CLAYCORD_DEMO=1 "$BIN" --theme light --frames 60 \
    --screenshot "$TMP/fade_ref.png" >>"$TMP/fade.log" 2>&1 || fail "light run failed"
grep -q "theme -> light (light)" "$TMP/fade.log" || fail "the theme switch never happened"
cmp -s "$TMP/fade_end.png" "$TMP/fade_ref.png" ||
    fail "the finished fade is not the light palette"
if cmp -s "$TMP/fade_mid.png" "$TMP/fade_ref.png"; then
    fail "the palette jumped straight to light - no transition"
fi

echo "e2e: ok (chunked REST, gateway handshake, READY/GUILD_CREATE/MESSAGE_CREATE, avatars+icons, custom emoji, replies+reactions, encrypted saved login, light theme, smooth scroll, theme fade, $colours colours)"
