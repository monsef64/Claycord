# Claycord

A **native Discord client written in pure C**, with a modern UI built on the
[Clay](https://github.com/nicbarker/clay) immediate-mode UI library and rendered
with **SDL2** (software renderer).

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Modern UI** via Clay (guild rail, channel list, chat view, composer).
- **SDL2 renderer** using the software 2D renderer — no GPU / OpenGL needed.
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events.

## Requirements

- A C11 compiler (`gcc` or `clang`)
- **SDL2** + **SDL2_ttf** development packages (`libsdl2-dev libsdl2-ttf-dev` on Debian/Ubuntu)
- **OpenSSL** development headers (`libssl-dev`)
- pkg-config, pthreads (ships with libc on most systems)

Clay and cJSON are vendored under `vendor/`, so no extra downloads are needed.

## Build

```sh
make            # builds ./claycord
make clean
```

## Run

```sh
./claycord                                   # GUI login screen
./claycord --token <YOUR_DISCORD_TOKEN>      # login directly with a token
./claycord --width 1440 --height 900         # pick a window size
./claycord --help
```

## How it works

| Area | File |
| --- | --- |
| Entry point, SDL2 window + render loop | `src/main.c` |
| UI (Clay layout + SDL2 input) | `src/ui.c` |
| Clay single-TU implementation | `src/clay_impl.c` |
| Clay → SDL2 renderer | `src/clay_renderer.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| HTTPS client (OpenSSL) | `src/net/http.c` |
| WebSocket client | `src/net/websocket.c` |
| cJSON helpers | `src/net/json.c` |
| Login + gateway + REST | `src/net/discord.c` |
| base64 / sha1 / url utils | `src/util.c` |

Clay computes the layout and emits render commands (rectangles, borders, text,
scissor regions); `src/clay_renderer.c` interprets them with SDL2's 2D renderer
and SDL2_ttf. The UI thread draws with Clay every frame; a background thread
owns all network I/O (REST + gateway WebSocket) and pushes results into the
shared `AppState` under a mutex.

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
| Linux 64-bit | `ubuntu-latest` | SDL2 (system) |
| Linux 32-bit | `ubuntu-latest` (multilib) | SDL2 (system) |

Each job:

1. Installs the **system SDL2 + SDL2_ttf** development packages (plus the
   i386 multilib variants for the 32-bit target) via apt — no library
   download or source build needed.
2. Builds Claycord with `make` (`make M32=1` for 32-bit), resolved through
   pkg-config, then uploads the binary as a release artifact.
3. On a `v*` tag push, a final job gathers both binaries and attaches them to
   a GitHub Release.

To cut a release, push a tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

The workflow then builds both targets and publishes a release with
`claycord-linux-64` and `claycord-linux-32`.
