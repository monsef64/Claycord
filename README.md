# Claycord

A **native Discord client written in pure C**, with a modern UI built on the
[Clay](https://github.com/nicbarker/clay) immediate-mode UI library and rendered
entirely by **raylib's software rasteriser (`rlsw`)**.

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Modern UI** via Clay (guild rail, channel list, chat view, composer).
- **Software rendering only** — raylib is compiled in-tree with
  `GRAPHICS_API_OPENGL_SOFTWARE`; no OpenGL, GPU, Mesa, GLFW or SDL involved.
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events.

## Why software rendering?

raylib's `rlsw` backend rasterises every triangle, glyph and scissor rectangle
on the CPU and blits the finished framebuffer into an X11/XWayland window
(through raylib's bundled RGFW window backend). That means Claycord runs on
machines with no GPU, no working GL driver and no compositor acceleration —
including VMs, remote sessions and CI containers.

This is a build-time property, not a command-line flag: `vendor/raylib` is a
trimmed copy of raylib 6.2 that the Makefile compiles with
`-DGRAPHICS_API_OPENGL_SOFTWARE` (see [vendor/raylib/README.md](vendor/raylib/README.md)).
`src/renderer.c` asserts at startup that the linked renderer really is `rlsw`
and refuses to run otherwise, so a stray hardware-GL raylib cannot sneak in.

There is **no SDL dependency at all** (SDL replaced our earlier windowing
plumbing and was then removed in favour of RGFW, which raylib ships as a single
header) — `ldd claycord` shows only X11, OpenSSL and libc.

## Requirements

- A C11 compiler (`gcc` or `clang`) and `make`
- **OpenSSL** development headers (`libssl-dev`)
- **X11** development headers for the window backend:
  `libx11-dev libxrandr-dev libxi-dev libxcursor-dev`

Clay, cJSON and raylib are vendored under `vendor/`, so nothing is downloaded at
build time.

```sh
sudo apt install build-essential libssl-dev \
                 libx11-dev libxrandr-dev libxi-dev libxcursor-dev
```

## Build

```sh
make            # -> ./claycord          (window, software renderer)
make headless   # -> ./build/claycord-headless (no window, renders to RAM)
make smoke      # headless render self-test -> build/smoke.png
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
./claycord --help
```

### Keyboard

The token field (or email field) has focus as soon as the window opens, shown by
a blinking caret, so typing works immediately:

| Key | Action |
| --- | --- |
| `Ctrl+V` | paste the token from the clipboard |
| `Ctrl+U` | clear the focused input |
| `Tab` | switch between the email / password fields |
| `Enter` | log in (or send, in the message composer) |
| `Left` / `Right` | previous / next guild |
| `Up` / `Down` | previous / next channel |
| `Backspace` | delete the last character |

If a window ever receives no pointer events, the arrow keys still navigate the
guild and channel lists. `--debug-input` prints the mouse position, button
state, window focus and how many hover/click/key/text events reached the UI
once a second - that distinguishes "the window gets no events" from "events
arrive but nothing reacts":

```
claycord: input mouse=(640,400) mouseDown=0 windowFocused=1 field=6 hovers=12 clicks=1 chars=24 keys=24 textEvents=1
```

If `textEvents` stays 0, the X input method is not delivering characters and
claycord falls back to mapping key codes to US-layout characters, so typing
still works.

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

Every text element gets its own glyph atlas rasterised at exactly its pixel
size (up to 16 sizes), and glyphs are drawn at whole-pixel positions. Text is
therefore blitted 1:1 out of the atlas instead of being scaled down from a
single 32px atlas by the CPU rasteriser, which is what made it look small and
fuzzy.

Testing / scripting options (no user-facing effect on normal use):

```sh
./claycord --frames 120 --screenshot shot.png   # render 120 frames, save a PNG
```

`--software` is still accepted for compatibility, but the software renderer is
now the only backend, so it does nothing.

### Headless / CI render check

`make smoke` builds the headless target (raylib's `PLATFORM_MEMORY` backend),
renders the login screen with `rlsw` and writes `build/smoke.png`. CI runs it
for both architectures and also runs the windowed binary under `Xvfb`, which
proves the rasteriser and the window path work without any GPU.

## How it works

| Area | File |
| --- | --- |
| Entry point, window + render loop | `src/main.c` |
| Software-renderer guard | `src/renderer.c`, `src/renderer.h` |
| UI (Clay layout + input) | `src/ui.c` |
| Clay single-TU implementation | `src/clay_impl.c` |
| Clay → raylib renderer | `src/clay_renderer.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| HTTPS client (OpenSSL) | `src/net/http.c` |
| WebSocket client | `src/net/websocket.c` |
| cJSON helpers | `src/net/json.c` |
| Login + gateway + REST | `src/net/discord.c` |
| base64 / sha1 / url utils | `src/util.c` |
| vendored raylib + rlsw + RGFW | `vendor/raylib/` |

The UI thread draws with Clay every frame (`Clay_BeginLayout()` →
`Clay_EndLayout()` → Clay render commands → raylib draw calls →
`EndDrawing()`); a background thread owns all network I/O (REST + gateway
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

Closing the window tears down XIM, the clipboard hand-over and the X connection
inside RGFW; any of those can wedge against a hung input method or a busy X
server, which leaves a dead window on screen that looks exactly like a frozen
app. Teardown therefore runs behind a two-second guard: if it does not finish,
claycord prints `window teardown is taking too long, exiting anyway` and exits.

### Supported flows

- **Token login:** GET the gateway, IDENTIFY, receive `READY`, then stream messages.
- **Email/password login:** POST to `/auth/login`; if MFA is required the UI asks
  for a TOTP code and posts `/auth/mfa/totp` with the returned ticket.
- **Channels:** guild list, channel list, message history (`GET /channels/{id}/messages`)
  and sending (`POST /channels/{id}/messages`), plus live `MESSAGE_CREATE` events.

> Discord's user-account gateway requires the appropriate intents (see
> `src/config.h`). This project is an experiment and is not affiliated with Discord.

## Continuous Integration & Releases

`.github/workflows/build.yml` builds **two** Linux targets on every push / PR
and produces a GitHub Release on version tags (`v*`):

| Target | Runner | Renderer |
| --- | --- | --- |
| Linux 64-bit | `ubuntu-latest` | raylib `rlsw` (vendored, CPU) |
| Linux 32-bit | `ubuntu-latest` (multilib) | raylib `rlsw` (vendored, CPU) |

Each job:

1. Installs only the X11 + OpenSSL development headers — no GL, GLFW or SDL.
2. Builds the vendored raylib software backend and Claycord (`make`).
3. Fails if the binary links `libGL`, `libEGL`, `libSDL`, `libglfw` or a shared
   `libraylib`, and checks that the `rlsw` renderer string is compiled in.
4. Runs the headless render self-test and a windowed `Xvfb` render test,
   asserting the frame is not blank and uploading the PNGs.
5. Uploads the binary as a release artifact.

To cut a release, push a tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

The workflow then builds both targets and publishes a release with
`claycord-linux-64` and `claycord-linux-32`.
