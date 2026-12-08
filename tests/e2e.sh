#!/bin/sh
# end-to-end test: the engine against a local Discord stand-in.
#
# The client itself needs a window (it is Slint, which needs a display), so this
# test drives the two things that do *not*: the engine checks, and `--probe`,
# which signs in and pumps the network thread without ever creating a window.
# That keeps the REST, TLS, chunked-response and gateway paths covered in a
# container.
#
# Requirements: python3, openssl. No network, no Discord account.
set -eu

cd "$(dirname "$0")/.."

BIN=${BIN:-./build/claycord}
ENGINE=${ENGINE:-./build/claycord-engine}

TMP=$(mktemp -d)
MOCK_LOG="$TMP/mock.log"
trap 'kill "${MOCK_PID:-0}" 2>/dev/null || true; rm -rf "$TMP"' EXIT INT TERM

fail() {
    echo "e2e: FAILED: $*" >&2
    echo "---- mock ----" >&2
    cat "$MOCK_LOG" >&2 2>/dev/null || true
    exit 1
}

# ---------------------------------------------------------------------------
# 1. The engine checks. These need nothing but the binary and a temporary
#    directory, and they cover the part of the client that has no UI.
# ---------------------------------------------------------------------------
[ -x "$ENGINE" ] || fail "$ENGINE not built (run 'make claycord-engine')"
"$ENGINE" --self-test >"$TMP/selftest.log" 2>&1 || {
    cat "$TMP/selftest.log" >&2
    fail "the engine checks failed"
}
grep -q "self-test: all checks passed" "$TMP/selftest.log" ||
    fail "the engine checks did not report success"

# ---------------------------------------------------------------------------
# 2. The mock: TLS, HTTP/1.1 with chunked bodies, and a gateway that sends HELLO
#    in the same write as the 101.
# ---------------------------------------------------------------------------
command -v python3 >/dev/null || fail "python3 is required"
command -v openssl >/dev/null || fail "openssl is required"
[ -x "$BIN" ] || BIN=$ENGINE

if [ -z "${PORT:-}" ]; then
    PORT=$(python3 -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
fi

openssl req -x509 -newkey rsa:2048 -keyout "$TMP/key.pem" -out "$TMP/cert.pem" \
    -days 1 -nodes -subj "/CN=localhost" >/dev/null 2>&1

python3 tests/mock_discord.py --port "$PORT" --cert "$TMP/cert.pem" \
    --key "$TMP/key.pem" >"$MOCK_LOG" 2>&1 &
MOCK_PID=$!

i=0
while [ $i -lt 100 ]; do
    if grep -q "mock discord api" "$MOCK_LOG" 2>/dev/null; then break; fi
    i=$((i + 1))
    sleep 0.1
done
grep -q "mock discord api" "$MOCK_LOG" || fail "the mock did not start"

export CLAYCORD_INSECURE=1
export CLAYCORD_API_BASE="https://localhost:$PORT/api/v10"
export CLAYCORD_CDN_BASE="https://localhost:$PORT"
# Keep the saved-login store out of the developer's real config directory.
export CLAYCORD_CONFIG_DIR="$TMP/cfg"

# ---------------------------------------------------------------------------
# 3. Token check: 200 + chunked JSON + "token accepted".
# ---------------------------------------------------------------------------
"$ENGINE" --check-token mocktoken123 >"$TMP/token.log" 2>&1 || fail "token check exited non-zero"
grep -q "HTTP status: 200" "$TMP/token.log" || fail "no HTTP 200"
grep -q "token accepted (logged in as mockuser)" "$TMP/token.log" || fail "token not accepted"

# ---------------------------------------------------------------------------
# 4. A full session without a window: IDENTIFY goes up the gateway, READY and
#    the two REST lists come back, and the model ends up with the guild and the
#    direct messages.
# ---------------------------------------------------------------------------
"$ENGINE" --probe 8 --token mocktoken123 >"$TMP/probe.log" 2>&1 || {
    cat "$TMP/probe.log" >&2
    fail "the probe run exited non-zero"
}
grep -q "ws identify" "$MOCK_LOG" || fail "the client never sent IDENTIFY over the gateway"
grep -q "ws upgrade path=/?v=10&encoding=json" "$MOCK_LOG" ||
    fail "the gateway query never reached the server (host/URL parsing)"
grep -q "guilds (" "$TMP/probe.log" || fail "the client never fetched the guild list"
grep -q "DM channels" "$TMP/probe.log" || fail "the client never fetched the DM channels"
grep -q "gateway READY" "$TMP/probe.log" || fail "the gateway never reached READY"
grep -q "logged in" "$TMP/probe.log" || fail "the probe did not end up logged in"
grep -q "1 guild(s)" "$TMP/probe.log" || fail "the guild never reached the model"

# 5. The login was remembered: one encrypted record, 0600, token not in clear.
STORE="$TMP/cfg/profiles"
[ -f "$STORE" ] || fail "the login was not saved for next time"
grep -q "^claycord-profiles 1" "$STORE" || fail "the saved-login store has no header"
if grep -q "mocktoken123" "$STORE"; then fail "the token is stored in the clear"; fi
[ -s "$STORE" ] || fail "the saved-login store is empty"
mode=$(stat -c '%a' "$STORE" 2>/dev/null || echo "")
[ "$mode" = "600" ] || fail "the saved-login store is not private (mode $mode)"

echo "e2e: ok (engine checks, chunked REST, TLS, gateway handshake, READY,"
echo "         guild + DM lists, encrypted saved login)"
