# Claycord

A **native Discord client written in pure C**, with a modern UI built on the
[Nuklear](https://github.com/Immediate-Mode-UI/Nuklear) immediate-mode UI library
and rasterised entirely on the CPU.

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Modern UI** via Nuklear (guild rail, channel list, chat view, composer).
- **Software rendering only** — Nuklear's raw framebuffer backend paints every
  rectangle, circle, line and glyph into a memory buffer that is blitted to a
  plain Xlib window with `XPutImage`. No OpenGL, no GPU: the CPU draws it all.
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events.

## Why software rendering?

Nuklear's raw framebuffer backend (`nuklear_rawfb.h`) turns the UI command
buffer into pixels itself: filled and rounded rectangles, circles, lines,
scissors and glyph blits, all plain integer/float loops writing into a malloc'd
array. `src/platform_x11.c` hands that array to the X server with a single
`XPutImage` per frame. Nothing in the stack needs a GPU, a GL driver, a
compositor with acceleration, or even a working `/dev/dri` — Claycord runs the
same way in a VM, over SSH-forwarded X, inside a container and in CI.

There is **no graphics-toolkit dependency at all** — `ldd claycord` shows only
`libX11`, `libssl`, `libcrypto` and libc. The window, the input method, the
clipboard and the rasteriser are the only platform-specific parts, and they all
live in one 400-line file.

The window needs a **TrueColor** visual (15, 16, 24 or 30 bits) — every normal
X session has one. A palette-mode server cannot show the UI's colours, so
Claycord says so at startup instead of drawing a window in which two channels
have collapsed; `--self-test` checks the packing maths for the layouts that do
work.

## Requirements

- A C11 compiler (`gcc` or `clang`) and `make`
- **OpenSSL** development headers (`libssl-dev`)
- **X11** development headers (window + input): `libx11-dev`

Nuklear, cJSON, `stb_image_write` and the raw framebuffer backend are vendored
under `vendor/`, so nothing is downloaded at build time. A TrueType font is
looked up on the system at runtime (DejaVu Sans, Liberation Sans, Noto Sans or
`$CLAYCORD_FONT`); without one, Nuklear's built-in bitmap font is used
(`CLAYCORD_NO_FONT=1` forces that fallback, which is handy for testing).

```sh
sudo apt install build-essential libssl-dev libx11-dev
```

## Build

```sh
make            # -> ./claycord                 (X11 window, CPU rasteriser)
make headless   # -> ./build/claycord-headless  (no window, renders to RAM)
make smoke      # headless render self-test -> build/smoke.png
make e2e        # run the client against a local mock Discord (python3 + openssl)
./build/claycord-headless --self-test   # unit checks: pixel format, HTTP, WS, JSON
make clean
make M32=1      # 32-bit build
```

## Run

```sh
./claycord                                   # GUI login screen
./claycord --token <YOUR_DISCORD_TOKEN>      # login directly with a token
./claycord --width 1440 --height 900         # pick a window size
./claycord --scale 1.5                       # force the UI scale
./claycord --fps 30                          # cap the frame rate (default 60)
./claycord --theme graphite                  # pick a palette (discord is default)
./claycord --theme list                      # show the palettes
./claycord --help
```

### Theme

The palette is resolved at runtime, so it can be changed without a rebuild
(`--theme NAME`, or `CLAYCORD_THEME=NAME`). The default, `discord`, is
Discord's own dark palette with blurple accents. The alternatives are there for
when a saturated accent on every button, focus ring and selected row makes the
whole window read as blue — `graphite` is the neutral one.

| Theme | Look |
| --- | --- |
| `discord` (default) | Discord's dark palette with blurple accents |
| `graphite` | neutral dark grey surfaces, muted slate accent |
| `mono` | greys only, light accent, no chroma at all |
| `midnight` | cool blue-grey surfaces, soft steel accent |

### Keyboard

The token field (or email field) has focus as soon as the window opens, shown by
a blinking caret, so typing works immediately:

The login fields are a real single-line editor: the caret goes where you click,
long values scroll instead of running out of the box, and the usual editing keys
work.

| Key | Action |
| --- | --- |
| `Ctrl+V` / `Ctrl+C` / `Ctrl+X` | paste / copy / cut (a selection, otherwise nothing) |
| `Ctrl+A` | select all |
| `Shift+Left/Right`, `Shift+Home/End` | extend the selection |
| `Ctrl+Left/Right` | jump a word |
| `Backspace` / `Delete` | delete the selection, or one character / the word with `Ctrl` |
| `Home` / `End` | start / end |
| `Tab` | switch between the email / password fields |
| `Enter` | log in (or send, in the message composer) |
| `Alt+Left` / `Alt+Right` | previous / next guild while the composer has focus |
| `Alt+Up` / `Alt+Down` | previous / next channel while the composer has focus |

Plain arrow keys move the caret inside the composer, so guild/channel
navigation sits on `Alt` once you are typing (there is no composer on the login
screen, where the arrows move between fields instead).

If a window ever receives no pointer events, the arrow keys still navigate the
guild and channel lists. `--debug-input` prints the mouse position, button
state, window focus and how many hover/click/key/text events reached the UI
once a second - that distinguishes "the window gets no events" from "events
arrive but nothing reacts":

```
claycord: input mouse=(640,400) mouseDown=0 windowFocused=1 field=6 hovers=12 clicks=1 chars=24 keys=24 textEvents=1
```

`chars` counts characters the X input method delivered; if it stays 0 the IM is
not producing text and `keys` (raw key presses) is the only input arriving -
which is the first thing to look at when typing appears dead.

### When the token is rejected

A "token rejected" message used to cover every possible failure, including a
machine with no network. Claycord now reports what actually happened, both in
the window and on stderr:

| Message | Meaning |
| --- | --- |
| `invalid or expired (HTTP 401)` | Discord got the request and refused the token |
| `refused the request (HTTP 403)` | token blocked, or a Cloudflare/human check |
| `rate limited (HTTP 429)` | too many attempts, wait a minute |
| `cannot reach discord.com` | DNS, TLS handshake or timeout - nothing reached Discord |
| `HTTP 5xx` / `HTTP 000` | Discord is down or answered with a non-JSON body |

To check a token without opening a window:

```sh
./claycord --check-token <YOUR_DISCORD_TOKEN>
```

```
token: 72 characters, embedded whitespace: no, non-ASCII: no
checking https://discord.com/api/v10/users/@me ...
HTTP status: 200
result: token accepted (logged in as alice)
```

The check also prints a warning when the token is shorter than the usual
59-80 characters (a paste that lost its tail), when it looks like an `mfa.`
ticket, and when stray whitespace, quotes, or a `Bearer `/`Bot ` prefix had to
be stripped. Those are stripped automatically before the request is sent, since
any of them would otherwise produce a genuine 401.

If the terminal shows `connect failed` or `TLS handshake failed`, the problem is
the network, not the token. `CLAYCORD_INSECURE=1` skips certificate
verification for a proxy that re-signs traffic, and `HTTPS_PROXY` is not used -
Claycord connects to discord.com directly.

### Text size and sharpness

The layout is authored for a ~620px-tall window and scaled with the window
height (quarter steps, 1.0x-2.0x), so a 1280x800 window runs at 1.25x and a
1080p window at 1.75x: text, padding and fixed sizes all grow together instead
of the text shrinking into the corner. `--scale` overrides the automatic value.

Seven pixel sizes (11, 13, 15, 17, 20, 26, 34) are baked from one TrueType font
into a single glyph atlas at startup, with oversampling and pixel snapping off:
each glyph is rasterised at exactly the size it is drawn at, so the software
blitter copies it 1:1 instead of scaling (which is what makes CPU-rendered text
look fuzzy). `nk_app_font()` snaps every request to the nearest baked size.

Testing / scripting options (no user-facing effect on normal use):

```sh
./claycord --frames 120 --screenshot shot.png   # render 120 frames, save a PNG
```

`--software` is still accepted for compatibility, but the software renderer is
now the only backend, so it does nothing.

### Headless / CI render check

`make smoke` builds the headless target (a memory framebuffer instead of an X11
window), renders the login screen with the Nuklear rasteriser and writes
`build/smoke.png`. CI runs it for both architectures and also runs the windowed
binary under `Xvfb`, which proves the rasteriser *and* the X11 path work without
any GPU.

`CLAYCORD_TRACE=1` prints one line per startup step (display, window, input
method, framebuffer, first present), which is how a windowed crash is localised
on a machine without a debugger.

### Offline end-to-end test

`make e2e` (needs `python3` and `openssl`, no network and no account) starts
`tests/mock_discord.py` on localhost behind a throwaway certificate and drives
the real binary against it. The mock behaves like Discord's edge: TLS,
`Transfer-Encoding: chunked`, no `Content-Length`, and a gateway that sends
`HELLO` in the same write as the `101` response. The test fails unless the token
check returns `200` with a parsed user, the client sends `IDENTIFY`, and the
session screen actually renders content.

Pointing the client at another server is just an environment variable:

```sh
CLAYCORD_API_BASE=https://localhost:8443/api/v10 CLAYCORD_INSECURE=1 ./claycord
```

`CLAYCORD_INSECURE=1` disables certificate verification (self-signed test
certificates only).

`CLAYCORD_DEMO=1` seeds a few guilds, channels and messages and skips the login
screen, which is how the main window is screenshotted without an account:

```sh
CLAYCORD_DEMO=1 ./claycord --frames 3 --screenshot build/main.png
```

## How it works

| Area | File |
| --- | --- |
| Entry point, frame loop, PNG screenshots | `src/main.c` |
| Nuklear context, fonts, framebuffer | `src/nk_app.c`, `src/nk_app.h` |
| Nuklear configuration | `src/nk_config.h`, `src/nk_impl.c` |
| UI (Nuklear widgets, layout, input) | `src/ui.c` |
| Window/event platform (X11) | `src/platform_x11.c` |
| Headless platform (memory buffer) | `src/platform_headless.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| HTTPS client (OpenSSL) | `src/net/http.c` |
| WebSocket client | `src/net/websocket.c` |
| cJSON helpers | `src/net/json.c` |
| Login + gateway + REST | `src/net/discord.c` |
| base64 / sha1 / url utils | `src/util.c` |
| vendored Nuklear + rawfb backend | `vendor/nuklear/` |
| PNG writer | `vendor/stb/stb_image_write.h` |

The UI thread builds one Nuklear window per frame (`nk_begin` → widgets and
canvas draws → `nk_end`), and `nk_rawfb_render()` turns the resulting command
buffer into pixels; a background thread owns all network I/O (REST + gateway
WebSocket) and pushes results into the shared `AppState` under a mutex. No
network call ever runs on the UI thread - token *and* email/password login are
handed to worker threads - so a slow or unreachable Discord can never freeze
the window. The model is only reachable through `src/state.h`: collections are
visited with `state_for_each_*()` callbacks that run under the mutex, so no
pointer into the realloc'able arrays can escape and dangle.

At most `MAX_RENDERED_MESSAGES` (200) messages are laid out per frame, and only
for the selected channel, which keeps the layout cost flat for long histories.

If the UI thread ever stops producing frames for five seconds, claycord prints
the phase it is stuck in on stderr, e.g.

```
claycord: UI thread stalled for 5s (inside ui_frame()), 214 frames drawn
```

Closing the window tears down the input method and the X connection; either can
wedge against a hung IM or a busy X server, which leaves a dead window on screen
that looks exactly like a frozen app. Teardown therefore runs behind a two-second guard: if it does not finish,
claycord prints `window teardown is taking too long, exiting anyway` and exits.

### Supported flows

- **Token login:** GET the gateway, IDENTIFY, receive `READY`, then stream messages.
- **Email/password login:** POST to `/auth/login`; if MFA is required the UI asks
  for a TOTP code and posts `/auth/mfa/totp` with the returned ticket.
- **Channels:** guild list, channel list, message history (`GET /channels/{id}/messages`)
  and sending (`POST /channels/{id}/messages`), plus live `MESSAGE_CREATE` events.
- **Servers and DMs:** `READY` only carries guild *ids* (names come later with
  `GUILD_CREATE`) and no longer lists DM channels at all, so after `READY` the
  client also asks REST for `/users/@me/guilds` and `/users/@me/channels`. New
  DMs arrive as `CHANNEL_CREATE`. "Direct Messages" sits at the top of the rail.

> Discord's user-account gateway requires the appropriate intents (see
> `src/config.h`). This project is an experiment and is not affiliated with Discord.

## Continuous Integration & Releases

`.github/workflows/build.yml` builds **two** Linux targets on every push / PR
and produces a GitHub Release on version tags (`v*`):

| Target | Runner | Renderer |
| --- | --- | --- |
| Linux 64-bit | `ubuntu-latest` | Nuklear raw framebuffer (CPU only) |
| Linux 32-bit | `ubuntu-latest` (multilib) | Nuklear raw framebuffer (CPU only) |

Each job:

1. Installs only `libx11-dev` and `libssl-dev` — no GL and no graphics toolkit.
2. Builds Claycord and the headless binary (`make`, `make headless`).
3. Fails if the binary links a graphics library (`libGL`, `libEGL`, `libSDL`,
   `libglfw`, `libraylib`), and checks that the software renderer string is
   compiled in.
4. Runs `--self-test` (pixel format, HTTP response framing, WebSocket frames,
   JSON helpers), the headless render self-test, the offline end-to-end test
   against a mock Discord (`tests/e2e.sh`), and a windowed `Xvfb` render test
   that asserts the frame is neither blank nor missing a colour channel.
5. Uploads the binary as a release artifact.

To cut a release, push a tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

The workflow then builds both targets and publishes a release with
`claycord-linux-64` and `claycord-linux-32`.
