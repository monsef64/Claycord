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

colours=$(sed -n 's/.*, \([0-9]\+\) distinct colours sampled.*/\1/p' "$SESSION_LOG" | head -1)
[ -n "$colours" ] || fail "no colour count"
[ "$colours" -gt 20 ] || fail "the session screen looks empty ($colours colours)"

echo "e2e: ok (chunked REST, gateway handshake, READY/GUILD_CREATE/MESSAGE_CREATE, $colours colours)"
