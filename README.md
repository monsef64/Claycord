# Claycord

A native Discord client written in C++, with a [Slint](https://slint.dev) user
interface. No Electron, no browser, no JavaScript runtime: the window is a
compiled declarative layout, and the network, the model and the preferences are
plain C++.

```
$ make SLINT_DIR=$HOME/slint
$ ./build/claycord
```

## What it is, and what changed

The client used to draw itself: it laid out its own widgets with [Clay] and
painted them into a memory buffer with a hand-written software rasteriser, a
TrueType rasteriser, a bidi implementation and an emoji decoder. All of that is
gone. Slint draws the text (shaping, wrapping, right-to-left, colour emoji),
paints the window, handles the platform (X11/Wayland/Windows/macOS) and does the
input, so the repository no longer contains a renderer at all.

What is left is the part that makes it a Discord client:

| Area | File |
| --- | --- |
| The window (markup: layout, palette, widgets) | `ui/*.slint` |
| Engine ↔ window bridge | `src/ui/bridge.cpp`, `src/ui/bridge.hpp` |
| Command line, engine-only modes | `src/main.cpp`, `src/cli.cpp` |
| Model: guilds, channels, messages, selection | `src/state.cpp`, `src/state.hpp` |
| Discord REST + gateway | `src/net/discord.cpp` |
| HTTPS (OpenSSL) | `src/net/http.cpp` |
| WebSocket | `src/net/websocket.cpp` |
| JSON helpers (cJSON) | `src/net/json.cpp` |
| Saved logins, AES-256-GCM store | `src/profile.cpp` |
| Guild/DM cache between runs | `src/cache.cpp` |
| Preferences (display names vs handles) | `src/prefs.cpp` |
| Image download + decode (not wired to the window yet) | `src/imagecache.cpp` |
| Text helpers for Discord's message markup | `src/text.cpp` |
| PNG writer (for "copy image" and the checks) | `src/pngwrite.cpp` |
| Engine checks | `src/cli.cpp` |

[Clay]: https://github.com/nicbarker/clay

## Requirements

* A C++20 compiler (`g++` 12 or newer, or `clang++` 16+).
* **Slint C++ 1.19.1** - the release archive from
  [slint-ui/slint/releases](https://github.com/slint-ui/slint/releases)
  (`Slint-cpp-1.19.1-Linux-x86_64.tar.gz` and friends). It contains
  `include/slint`, `lib/libslint_cpp.so` and `bin/slint-compiler`, which is what
  turns `ui/*.slint` into C++ during the build.
* OpenSSL (`libssl-dev` / `openssl-devel`) and `make`.
* `python3` for the end-to-end test and the markup check.

Slint's generated header and the library must be the *same* version - the
generated code has a `static_assert` for it - so keep `SLINT_DIR` and the
compiler it ships with together.

## Build

```sh
tar xzf Slint-cpp-1.19.1-Linux-x86_64.tar.gz
make SLINT_DIR=$PWD/Slint-cpp-1.19.1-Linux-x86_64
```

Three binaries and targets come out of the Makefile:

| Target | What it does |
| --- | --- |
| `build/claycord` | the client (engine + Slint window) |
| `build/claycord-engine` | the engine with **no UI at all**: no Slint, no display |
| `make check-ui` | compiles the markup and checks it against the bridge |

`OPENSSL_DIR`, `OPENSSL_INC` and `OPENSSL_LIBS` are there for a distribution
where the headers and the runtime libraries live in different places, e.g.

```sh
make OPENSSL_INC=-I/opt/openssl/include OPENSSL_LIBS="-l:libssl.so.3 -l:libcrypto.so.3"
```

### Prebuilt binary

Every push builds both binaries on a clean Ubuntu container (workflow **Build**,
`.github/workflows/build.yml`) and uploads `claycord-linux-x86_64.tar.gz` as a
build artifact; a `v*` tag attaches it to the release. The tarball carries the
binary, the engine, `libslint_cpp.so` and this README:

```sh
tar xzf claycord-linux-x86_64.tar.gz
./claycord/claycord --demo
```

The binary looks for `libslint_cpp.so` next to itself, so unpack it whole. The
same job runs the engine checks, `make check-ui`, the end-to-end test and a
windowed run under Xvfb, so a green run means the markup compiled and the
window actually opened.

## Run

```sh
./build/claycord                      # sign in from the window
./build/claycord --token "$TOKEN"     # ... or straight from the shell
./build/claycord --demo               # sample servers and messages, no network
./build/claycord --theme light        # discord (default), light, graphite, mono, midnight
./build/claycord --scale 1.25         # everything 25% bigger
```

A login is remembered: the account name and the token go into
`~/.config/claycord/profiles`, sealed with AES-256-GCM under a key derived from
the machine, the user id and `CLAYCORD_PROFILE_KEY` (if set), and the next start
signs in from it without any typing. `CLAYCORD_CONFIG_DIR` moves the whole store
(profiles, the guild cache, the preferences) somewhere else, which is what the
tests do.

### Playing with it before signing in

`--demo` seeds two servers, a DM, and a transcript that exercises the things the
window has to draw (long lines, replies, a note row) and marks the app logged
in. It never touches the network.

## How the window and the engine meet

The engine is owned by the network thread and knows nothing about Slint. The
window is declarative markup and knows nothing about the engine. Neither calls
the other directly; `src/ui/bridge.cpp` is the only place they touch:

* **model → window.** The engine bumps a version counter whenever anything
  changes. A 100 ms `slint::Timer` on the UI thread compares it with the last
  value and, when it moved, rebuilds the row vectors (`UiGuild`, `UiChannel`,
  `UiMessage` in `ui/models.slint`) and hands them to the lists. Nothing is
  pushed into Slint from the network thread, because Slint properties may only
  be touched from the thread that runs the event loop - polling a counter is
  both safe and cheap.
* **window → engine.** The callbacks declared in `ui/app.slint` (`sign-in`,
  `pick-guild`, `pick-channel`, `send`, `load-older`, …) become engine calls:
  select a channel and fetch its history, add a pending row and POST it, ask for
  the page before the oldest message.

`make check-ui` runs `slint-compiler` on `ui/app.slint` and then checks every
`ui_->set_…/on_…` call and every row field in the bridge against the C++ it just
generated. A renamed property in the markup fails in a second, with a message
that says which one, instead of half-way through a build.

## The markup

| File | Contents |
| --- | --- |
| `ui/app.slint` | the window: login card, server rail, sidebar, transcript, composer |
| `ui/widgets.slint` | `Avatar`, `GuildTile`, `ChannelItem`, `MessageItem`, `FlatButton`, `TextField` |
| `ui/theme.slint` | the five palettes, the metrics, the avatar colours |
| `ui/models.slint` | the row structs the bridge fills |

The palette lives in the markup, not in C++: `--theme` only picks a value of
`Theme.mode`. The engine has no colours in it at all.

## Tests

```sh
make self-test     # engine checks, no display, no Slint
make e2e           # the engine against a local Discord stand-in; needs the client too
make check-ui      # markup ↔ bridge
```

`build/claycord-engine --self-test` runs the checks for base64/URL helpers, the
JSON helpers, the chunked HTTP parser, the WebSocket framing, the model, the
saved-login store, the guild cache, the image decoder and the PNG writer.

`tests/e2e.sh` starts `tests/mock_discord.py` - a stand-in that speaks TLS,
HTTP/1.1 with chunked bodies, and a gateway that sends `HELLO` in the same write
as the `101` - and drives it through `--check-token` and `--probe 8`: the token
is checked, `IDENTIFY` goes up the gateway, `READY` comes back, the guild and DM
lists are fetched, and the saved-login file is checked to be `0600` and not to
contain the token in the clear. It runs without a display, which is why the
probe exists.

## What is not ported yet

The engine survived the rewrite intact; the *screens* did not. These are the
pieces that still have to be rebuilt in Slint, in rough order:

1. avatars, server icons and message pictures (`src/imagecache.cpp` already
   downloads and decodes them; the bridge only has to hand Slint the pixels);
2. Markdown rendering for message bodies, and embeds;
3. the emoji picker, reactions and the message context menu;
4. attachments (chips in the composer, drag and drop, full-size preview);
5. the profile card and the settings sheet (`--theme` is a flag and the Settings
   button walks the palettes until the sheet exists);
6. reply-to, editing, deleting.

`--demo` plus `--scale` are the fastest way to see what the window does today.

## Licence and credits

Claycord is a personal client: it talks to Discord's private API with a user
token, which is against Discord's terms of service and can get an account
terminated. Use it on an account you can afford to lose.

The UI toolkit is [Slint](https://slint.dev) (GPLv3 for open source, or a
commercial licence). JSON parsing is [cJSON](https://github.com/DaveGamble/cJSON)
(MIT); image decoding is [stb](https://github.com/nothings/stb) (MIT/public
domain).
