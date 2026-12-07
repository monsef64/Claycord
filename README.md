# Claycord

A **native Discord client written in pure C**, laid out with
[Clay](https://github.com/nicbarker/clay) and rasterised entirely on the CPU.

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Clay layout** (guild rail, channel list, chat view, composer) with a small
  renderer of our own on top: rounded rectangles, borders, clips and glyph
  masks straight into an RGBA buffer that Xlib blits with `XPutImage`.
- **Software rendering only** — no OpenGL, no GPU, no widget toolkit.
- **Arabic and other RTL text** through HarfBuzz + FriBidi: letters join, the
  line is ordered right to left, and Latin words or numbers inside Arabic stay
  left to right (see [Text](#text-arabic-and-rtl)).
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events,
  including DMs and servers fetched after `READY`.
- **A release per merge**: every merge to `main` is built, tested and published.

## Why software rendering?

Clay computes the layout and hands back a list of render commands; `src/render.c`
turns those into primitives from `src/gfx.c`, which fills rounded rectangles,
draws borders, applies the scissor stack and blits glyph masks with plain
integer/float loops into a malloc'd RGBA array. `src/platform_x11.c` hands that
array to the X server with a single `XPutImage` per frame (converting to the
server's TrueColor layout, including 16-bit 5:6:5 and 30-bit visuals). Nothing
in the stack needs a GPU, a GL driver, a compositor with acceleration, or even a
working `/dev/dri` — Claycord runs the same way in a VM, over SSH-forwarded X,
inside a container and in CI.

There is **no graphics-toolkit dependency at all** — `ldd claycord` shows only
`libX11`, `libssl`, `libcrypto` and libc (the release build also has HarfBuzz
and FriBidi linked statically). The window, the input method, the clipboard and
the rasteriser are the only platform-specific parts, and they all live in one
file.

The window needs a **TrueColor** visual (15, 16, 24 or 30 bits) — every normal
X session has one. A palette-mode server cannot show the UI's colours, so
Claycord says so at startup instead of drawing a window in which two channels
have collapsed; `--self-test` checks the packing maths for the layouts that do
work.

## Requirements

- A C11 compiler (`gcc` or `clang`) and `make`
- **OpenSSL** development headers (`libssl-dev`)
- **X11** development headers (window + input): `libx11-dev`
- **HarfBuzz** and **FriBidi** (optional, but needed for Arabic):
  `libharfbuzz-dev libfribidi-dev`

Clay, cJSON, `stb_image_write` and `stb_truetype` are vendored under `vendor/`,
so nothing is downloaded at build time. A TrueType font is looked up on the
system at runtime (DejaVu Sans, Liberation Sans, Noto Sans or `$CLAYCORD_FONT`);
without one the text layer refuses to start, because Claycord has no bitmap-font
fallback any more.

```sh
sudo apt install build-essential libssl-dev libx11-dev libharfbuzz-dev libfribidi-dev
```

`make` detects HarfBuzz with `pkg-config`. `make HARFBUZZ=0` builds without it
(text still draws, but Arabic is shown as isolated, unreordered letters and the
startup line says `Arabic shaping off`), `make HARFBUZZ=1` makes a missing
library a hard error, and `make STATIC_HB=1` links the two libraries statically
for a release binary that runs anywhere.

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
./claycord --theme light                     # or dark (default) / system
./claycord --theme list                      # show the palettes
./claycord --help
```

### Appearance: light, dark, or the desktop

Pick it in the app: the button at the bottom-left of the sidebar opens the
Appearance sheet, and the choice is remembered in `~/.config/claycord/theme`.
The same thing from the command line:

```sh
./claycord --theme light      # white chat, dark text, same blurple
./claycord --theme dark       # Discord's dark palette (the default)
./claycord --theme system     # follow the desktop
./claycord --theme list
```

Switching fades over ~220 ms instead of flashing: every colour goes through
`theme_color()`, which returns the current interpolation rather than a palette
entry, and `theme_advance()` moves it on once per frame. `make e2e` pins that
down — the frame right after a switch must differ from the settled one, and the
settled frame must be byte-identical to what `--theme light` draws from the
start.

`system` is resolved by asking the desktop, in order: `gsettings get
org.gnome.desktop.interface color-scheme`, `GTK_THEME`, `COLORFGBG`, then dark
as the fallback. `CLAYCORD_SYSTEM_THEME=light|dark` forces the answer for tests.
It is re-resolved on every switch, so it follows a desktop that changes its
mind. `--theme` / `CLAYCORD_THEME` always wins over the saved preference.

| Palette | Look |
| --- | --- |
| `dark` (`discord`) | Discord's dark palette with blurple accents |
| `light` | Discord's light palette, dark text on white |
| `graphite` | neutral dark grey surfaces, muted slate accent |
| `mono` | greys only, light accent, no chroma at all |
| `midnight` | cool blue-grey surfaces, soft steel accent |
| `system` | the two above, chosen by the desktop |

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
window), renders a frame with the Clay + software rasteriser and writes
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

It also serves the *CDN* - `CLAYCORD_CDN_BASE` points the client at the mock -
so avatars and guild icons are really downloaded and PNG-decoded offline. Run
`make e2e` and read its last line; each clause is a check that failed at least
once during development.

Pointing the client at another server is just an environment variable:

```sh
CLAYCORD_API_BASE=https://localhost:8443/api/v10 CLAYCORD_INSECURE=1 ./claycord
```

`CLAYCORD_INSECURE=1` disables certificate verification (self-signed test
certificates only).

`--self-test` includes a UI check that is worth knowing about: it drives the
real interface through a headless surface - click the composer, type,
Backspace, click a server in the rail, click Settings, Escape, switch palette
and let the fade finish - because a screenshot cannot see whether the input
handlers are still wired up. (They were silently dropped once during a
refactor; the window kept rendering perfectly.)

`CLAYCORD_DEMO=1` seeds a few guilds, channels and messages and skips the login
screen, which is how the main window is screenshotted without an account:

```sh
CLAYCORD_DEMO=1 ./claycord --frames 3 --screenshot build/main.png
```

## Avatars, icons and scrolling

Discord sends avatars and server icons as *hashes*, not pixels; the images live
on the CDN. `src/imagecache.c` owns one worker thread: the UI asks for a URL with
`image_request()`, gets an id back immediately (0 = "not yet"), and the worker
downloads and decodes the PNG in the background. Decoding is `stb_image` with
only the PNG codec compiled in. Clay has no concept of a bitmap, so each avatar
is declared as an ordinary Clay element - that is what gives it a position and a
place inside the scroll containers - and `gfx_image()` blits the pixels into the
box after layout, clipped to the same rectangle as the pane it lives in.

Server icons appear in the guild rail and next to the selected server's name;
user avatars on messages and in the user panel. Anything without an icon keeps
the coloured initial it always had, so nothing is ever an empty hole. The
64-bit cache holds 96 images and evicts the least recently used one.

The user panel is pinned to the bottom of the sidebar, outside the scroll
container, so it stays put while the channel list scrolls under it.

Scrolling is smoothed in `ui.c`: Clay decides which container the wheel is over
and clamps the offset, its result is read back as the target, and the offset
that actually gets drawn eases towards it (`util_scroll_ease()`, ~55 ms time
constant). Repeated notches accumulate onto the target rather than the lagging
drawn value, so a fast scroll does not stutter, and drag momentum still works.

## How it works

| Area | File |
| --- | --- |
| Entry point, frame loop, PNG screenshots | `src/main.c` |
| UI: Clay element declarations, input routing | `src/ui.c` |
| Clay render commands -> primitives | `src/render.c` |
| Software rasteriser (rects, borders, clips, masks) | `src/gfx.c`, `src/gfx.h` |
| Text: bidi, shaping, glyph atlas, drawing | `src/font.c`, `src/font.h` |
| Single-line text editor model | `src/textfield.c`, `src/textfield.h` |
| Palettes | `src/theme.c` |
| Window/event platform (X11) | `src/platform_x11.c` |
| Headless platform (memory buffer) | `src/platform_headless.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| HTTPS client (OpenSSL) | `src/net/http.c` |
| WebSocket client | `src/net/websocket.c` |
| cJSON helpers | `src/net/json.c` |
| Login + gateway + REST | `src/net/discord.c` |
| base64 / sha1 / url utils | `src/util.c` |
| Clay layout engine | `vendor/clay.h` (+ `src/clay_impl.c`) |
| PNG writer, TrueType rasteriser | `vendor/stb/stb_image_write.h`, `stb_truetype.h` |

The UI thread declares one Clay layout per frame (`Clay_BeginLayout()` →
elements → `Clay_EndLayout()`), `src/render.c` walks the resulting command list
and `src/gfx.c` paints it; a background thread owns all network I/O (REST +
gateway WebSocket) and pushes results into the shared `AppState` under a
mutex. No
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

## Text: Arabic and RTL

Text goes through three stages in `src/font.c`:

1. **Bidi** — FriBidi orders the characters of a line the way they are read:
   an Arabic line runs right to left, a Latin word or a number inside it runs
   left to right, and punctuation stays with the run it belongs to.
2. **Shaping** — HarfBuzz turns each directional run into glyph ids and
   advances, so letters join (`مرحبا` is not four isolated shapes), marks
   position themselves, and ligatures form.
3. **Raster** — stb_truetype rasterises each glyph once per (size, glyph) into
   a shared 8-bit atlas; drawing is then tinted blits.

Both libraries are optional at build time. Without them Claycord still draws
Latin, but it says `Arabic shaping off` at startup and Arabic appears as
isolated, left-to-right letters — visibly wrong rather than silently wrong.
`--self-test` checks the difference: the shaped form of a word must be
narrower than the sum of its isolated letters. The demo line
(`CLAYCORD_DEMO=1`) mixes Arabic, Latin and a number so CI can render the case
where bidi and shaping have to agree, and keeps the PNG as an artifact.

Screenshots are hard to assert on, so `--text-probe STRING` prints the same
stage outputs as numbers:

```
$ ./claycord --text-probe "مرحبا Claycord 0.2"
text-probe: px=16 shaping=on (HarfBuzz + FriBidi)
text-probe: 18 code points: U+0645 U+0631 ...
text-probe: base direction RTL
text-probe: visual order: U+0043 U+006C ... U+FE8E U+FE92 U+FEA3 U+FEAE U+FEE3
text-probe: shaped width 142.6 px
text-probe: isolated width 153.4 px (joined)
```

CI requires `shaping=on`, `(joined)`, `base direction RTL` and the Latin word
first in the visual order — i.e. the whole pipeline, not just "it compiled".

The release binary is supposed to run on a machine with no HarfBuzz installed,
so the 64-bit build links both libraries statically. Ubuntu's
`libharfbuzz-dev` ships no static archive, so CI builds a minimal one (no
freetype, glib, icu or cairo — the shaper needs none of them) plus a static
FriBidi into a prefix under `$RUNNER_TEMP`, and points `PKG_CONFIG_PATH` at it
before running `make STATIC_HB=1`:

```sh
meson setup build-hb harfbuzz-10.1.0 --default-library=static --libdir=lib \
  --prefix=/opt/static-text -Dtests=disabled -Ddocs=disabled \
  -Dutilities=disabled -Dfreetype=disabled -Dglib=disabled -Dicu=disabled \
  -Dcairo=disabled -Dgraphite2=disabled && ninja -C build-hb && ninja -C build-hb install
PKG_CONFIG_PATH=/opt/static-text/lib/pkgconfig make STATIC_HB=1
```

`verify` in CI fails if `ldd claycord-linux-64` mentions `libharfbuzz` or
`libfribidi` at all, so a silent fallback to the shared library cannot ship.

## Continuous Integration & Releases

`.github/workflows/build.yml` builds **two** Linux targets on every push / PR
and produces a GitHub Release on version tags (`v*`):

| Target | Runner | Renderer | Text |
| --- | --- | --- | --- |
| Linux 64-bit | `ubuntu-latest` | Clay + CPU rasteriser | HarfBuzz + FriBidi, linked statically |
| Linux 32-bit | `ubuntu-latest` (multilib) | Clay + CPU rasteriser | HarfBuzz + FriBidi when the 32-bit packages exist |

Each job:

1. Installs `libx11-dev`, `libssl-dev`, `libharfbuzz-dev`, `libfribidi-dev` and a
   TrueType font — no GL and no graphics toolkit.
2. Builds Claycord and the headless binary (`make`, `make headless`).
3. Fails if the binary links a graphics library (`libGL`, `libEGL`, `libSDL`,
   `libglfw`, `libraylib`), and checks that the software renderer string is
   compiled in.
4. Runs `--self-test` (pixel format, HTTP response framing, WebSocket frames,
   JSON helpers), the headless render self-test, the offline end-to-end test
   against a mock Discord (`tests/e2e.sh`), and a windowed `Xvfb` render test
   that asserts the frame is neither blank nor missing a colour channel.
5. Uploads the binary as a release artifact.

### A release per merge

Every merge to `main` is published automatically as `v0.2.<run number>` with
`claycord-linux-64` and `claycord-linux-32` attached, so `main` always has a
downloadable build and old builds stay available. The 64-bit binary links
HarfBuzz and FriBidi **statically**, so it runs without installing anything.

Pushing a tag instead (`git tag v0.2.10 && git push origin v0.2.10`) releases
that exact tag, which is the way to publish a hand-picked build.
