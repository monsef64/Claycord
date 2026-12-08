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
# The log of the run in flight: `fail` prints this one, not the first session's,
# so a failing step shows the output of the client that actually failed.
LAST_LOG="$SESSION_LOG"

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

# Byte comparison that says what it found when the answer is no: how big the
# two files are and where they first differ, which tells a blinking caret (a few
# bytes) from a wrong palette (the whole file).
same() {
    cmp -s "$1" "$2" && return 0
    echo "e2e: $1 and $2 differ - $(wc -c <"$1") vs $(wc -c <"$2") bytes; $(cmp "$1" "$2" 2>&1 | head -1)" >&2
    return 1
}

fail() {
    st=$?
    echo "e2e: FAILED: $* (last command exited $st)" >&2
    echo "---- client ($LAST_LOG) ----" >&2
    cat "$LAST_LOG" >&2 2>/dev/null || true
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

# 2a. Rich messages: message 302 carries Markdown, PNG/JPEG attachments, an
# animated GIF, a file chip and an embed whose picture and thumbnail are also
# downloaded. Each decode logs its dimensions, which proves the format parsed.
# A config directory of its own: with the cache the session run left behind,
# the client restores the DM list first and a `CLAYCORD_UI_GUILD=0` pick lands
# on the DM pseudo-guild - the rich channel never opens and none of the pictures
# below are requested. A fresh directory makes this scenario start like a first
# run, which is what it is about.
CLAYCORD_CONFIG_DIR="$TMP/cfg-rich" CLAYCORD_UI_GUILD=0 "$BIN" \
    --token mocktoken123 --width 1100 --height 800 \
    --frames 150 --fps 30 --screenshot "$TMP/rich.png" >"$TMP/rich.log" 2>&1 ||
    fail "rich-content run exited non-zero"
grep -q "image: loaded 160x120 .*/attachments/1/pic.png" "$TMP/rich.log" ||
    fail "the PNG attachment was not downloaded and decoded"
grep -q "image: loaded 8x8 .*/attachments/2/anim.gif" "$TMP/rich.log" ||
    fail "the animated GIF attachment was not downloaded and decoded"
grep -q "image: loaded 12x8 .*/attachments/3/photo.jpg" "$TMP/rich.log" ||
    fail "the JPEG attachment was not downloaded and decoded"
grep -q "image: loaded 48x24 .*/embeds/1/preview.png" "$TMP/rich.log" ||
    fail "the embed image was not downloaded and decoded"
grep -q "image: loaded 8x8 .*/embeds/1/thumb.png" "$TMP/rich.log" ||
    fail "the embed thumbnail was not downloaded and decoded"
grep -q "image: loaded 8x8 .*/embeds/2/anim.gif" "$TMP/rich.log" ||
    fail "the GIF embed was not downloaded and decoded as a picture"
rich_colours=$(sed -n 's/.*, \([0-9]\+\) distinct colours sampled.*/\1/p' "$TMP/rich.log" | head -1)
[ -n "$rich_colours" ] || fail "no colour count for the rich message screen"
[ "$rich_colours" -gt 30 ] ||
    fail "the rich message screen looks empty ($rich_colours colours)"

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
# Signing in lands on a conversation and loads it: the transcript used to be
# empty until the DM was clicked, because the one history request went out
# before the adapter was READY and nothing asked again.
grep -q "claycord: history: loading older messages" "$SESSION_LOG" ||
    fail "signing in did not ask for the first conversation's messages"

LAST_LOG="$TMP/send.log"
# 2c. Sending: the client posts to the channel that is open, and shows its own
# message straight away (the REST answer is added to the model instead of being
# dropped, so the sender does not wait for the gateway echo).
mark=$(wc -l < "$MOCK_LOG")
CLAYCORD_UI_GUILD=0 CLAYCORD_UI_SEND="hello from claycord" "$BIN" \
    --token mocktoken123 --frames 120 --fps 30 --screenshot "$TMP/send.png" \
    >"$TMP/send.log" 2>&1 || fail "send run exited non-zero"
sent_log=$(tail -n +"$((mark + 1))" "$MOCK_LOG")
printf '%s\n' "$sent_log" | grep -q "mock: POST message channel=200" ||
    fail "the client never posted a message"
printf '%s\n' "$sent_log" | grep -q "content=hello from claycord" ||
    fail "the sent text did not reach the server"
grep -q "claycord: sent message" "$TMP/send.log" ||
    fail "the client did not add its own message to the view"

LAST_LOG="$TMP/send-dm.log"
# 2c-2. The same box in a direct message: no server, same path.
mark=$(wc -l < "$MOCK_LOG")
CLAYCORD_UI_SEND="hi from a dm" CLAYCORD_UI_SEND_DM=1 "$BIN" \
    --token mocktoken123 --frames 240 --fps 60 --screenshot "$TMP/send-dm.png" \
    >"$TMP/send-dm.log" 2>&1 || fail "dm send run exited non-zero"
dm_posted=$(tail -n +"$((mark + 1))" "$MOCK_LOG")
printf '%s\n' "$dm_posted" | grep -q "mock: POST message channel=900" ||
    fail "no message was sent from a DM"
grep -q "claycord: sent message" "$TMP/send-dm.log" ||
    fail "the DM message was not added to the view"

LAST_LOG="$TMP/send-fail.log"
# 2c-3. A refused send: the reason is shown, the text is not lost.
CLAYCORD_UI_GUILD=0 CLAYCORD_UI_SEND="please fail" "$BIN" \
    --token mocktoken123 --frames 150 --fps 60 --screenshot "$TMP/send-fail.png" \
    >"$TMP/send-fail.log" 2>&1 || fail "failed-send run exited non-zero"
grep -q "send to 200 failed (HTTP 403: Missing Access)" "$TMP/send-fail.log" ||
    fail "a refused send was not reported"
grep -q "put the\|unsent text back" "$TMP/send-fail.log" ||
    fail "the refused text was not handed back to the composer"
grep -q 'the window says "Message not sent: Missing Access"' "$TMP/send-fail.log" ||
    fail "the window never showed why the message was not sent"

LAST_LOG="$TMP/history.log"
# 2d. Scrolling up walks back through the channel: a page per request, older
# messages inserted in front, and the reading position kept where it was.
mark=$(wc -l < "$MOCK_LOG")
CLAYCORD_UI_GUILD=0 CLAYCORD_UI_WHEEL=1 CLAYCORD_UI_WHEEL_FRAMES=600 "$BIN" \
    --token mocktoken123 --width 900 --height 300 --frames 240 --fps 30 \
    --screenshot "$TMP/history.png" >"$TMP/history.log" 2>&1 ||
    fail "history run exited non-zero"
history_log=$(tail -n +"$((mark + 1))" "$MOCK_LOG")
printf '%s\n' "$history_log" | grep -q "mock: history before=" ||
    fail "no older page was requested when the list reached the top"
pages=$(printf '%s\n' "$history_log" | grep -c "mock: history before=" || true)
[ "${pages:-0}" -ge 2 ] || fail "paging stopped after ${pages:-0} page(s)"
grep -q "claycord: history: loading older messages before" "$TMP/history.log" ||
    fail "the client never asked for older messages"
grep -q "(beginning of channel)" "$TMP/history.log" ||
    fail "paging never reached the start of the channel"
grep -q "claycord: history: kept the view" "$TMP/history.log" ||
    fail "older messages arrived without pinning the reading position"

LAST_LOG="$TMP/light.log"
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
# --fps 60 on purpose: the frame budget below is counted in frames, and the
# default cap follows the panel now (120), which would leave the animation only
# a third of the time it needs.
CLAYCORD_DEMO=1 CLAYCORD_UI_GUILD=1 CLAYCORD_UI_WHEEL=1 "$BIN" --width 900 --height 240 --frames 40 \
    --fps 60 --screenshot "$TMP/scroll.png" >"$TMP/scroll.log" 2>&1 ||
    fail "scroll run exited non-zero"
steps=$(grep -c "ui: scroll messages value=" "$TMP/scroll.log" || true)
[ "${steps:-0}" -ge 6 ] || fail "scrolling did not animate (${steps:-0} frames of movement)"
grep -q "ui: scroll settled at" "$TMP/scroll.log" || fail "scrolling never settled"

# 5. Light/dark switching reveals instead of flashing. The frame just after the
# switch must differ from the settled one, and the settled frame must be exactly
# what `--theme light` draws from the start (same pixels, same PNG bytes).
CLAYCORD_DEMO=1 CLAYCORD_UI_THEME_SWITCH=light "$BIN" --frames 4 --fps 60 \
    --screenshot "$TMP/fade_mid.png" >"$TMP/fade.log" 2>&1 || fail "fade run failed"
CLAYCORD_DEMO=1 CLAYCORD_UI_THEME_SWITCH=light "$BIN" --frames 60 --fps 60 \
    --screenshot "$TMP/fade_end.png" >>"$TMP/fade.log" 2>&1 || fail "fade run failed"
CLAYCORD_DEMO=1 "$BIN" --theme light --frames 60 --fps 60 \
    --screenshot "$TMP/fade_ref.png" >>"$TMP/fade.log" 2>&1 || fail "light run failed"
grep -q "theme -> light (light)" "$TMP/fade.log" || fail "the theme switch never happened"
same "$TMP/fade_end.png" "$TMP/fade_ref.png" ||
    fail "the finished reveal is not the light palette"
if cmp -s "$TMP/fade_mid.png" "$TMP/fade_ref.png"; then
    fail "the palette jumped straight to light - no transition"
fi

# 6. Pressing a reaction chip toggles it: the client sends the reaction (the
# chip itself has already moved) and a second press takes it back. The mock
# records the request line, which is where the emoji's percent-encoding shows.
LAST_LOG="$TMP/react.log"
mark=$(wc -l < "$MOCK_LOG")
CLAYCORD_CONFIG_DIR="$TMP/cfg-react" CLAYCORD_UI_GUILD=0 CLAYCORD_UI_REACT=1 "$BIN" \
    --token mocktoken123 --frames 40 --fps 30 --screenshot "$TMP/react.png" \
    >"$TMP/react.log" 2>&1 || fail "reaction run exited non-zero"
react_log=$(tail -n +"$((mark + 1))" "$MOCK_LOG")
printf '%s\n' "$react_log" | grep -q "mock: reaction put" ||
    fail "pressing a chip never sent the reaction"
grep -q "claycord: reacted with" "$TMP/react.log" ||
    fail "the client did not report the reaction it sent"

# 7. The renderer is a saved choice, and the CPU one is what a fresh install
# uses. The GPU row is pressed through the sheet's own handler, so this covers
# the preference file as well as the renderer the process reports.
rm -rf "$TMP/cfg-renderer"
CLAYCORD_CONFIG_DIR="$TMP/cfg-renderer" CLAYCORD_DEMO=1 CLAYCORD_UI_RENDERER=gpu \
    "$BIN" --frames 8 --fps 60 --screenshot "$TMP/renderer.png" \
    >"$TMP/renderer.log" 2>&1 || fail "renderer run exited non-zero"
[ "$(cat "$TMP/cfg-renderer/renderer" 2>/dev/null)" = "gpu" ] ||
    fail "the GPU renderer was not saved to the preferences"
CLAYCORD_CONFIG_DIR="$TMP/cfg-renderer" CLAYCORD_DEMO=1 "$BIN" --frames 4 --fps 60 \
    >>"$TMP/renderer.log" 2>&1 || fail "the second renderer run exited non-zero"
grep -q "renderer: CPU" "$TMP/renderer.log" ||
    fail "the headless build did not report the CPU renderer"

echo "e2e: ok (chunked REST, gateway handshake, READY/GUILD_CREATE/MESSAGE_CREATE, avatars+icons, custom emoji, replies+reactions, pictures/GIFs/embeds, sending, history paging, encrypted saved login, light theme, smooth scroll, theme reveal, reaction toggle, CPU-default renderer choice, $colours colours)"
