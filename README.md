# Claycord

A **native Discord client written in pure C**, with a modern UI built on the
[Clay](https://github.com/nicbarker/clay) immediate-mode UI library and rendered
with **raylib** (software renderer supported).

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Modern UI** via Clay (guild rail, channel list, chat view, composer).
- **raylib renderer** with a `--software` mode for headless / software-only GL.
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events.

## Requirements

- A C11 compiler (`gcc` or `clang`)
- **raylib** development package (`libraylib-dev` on Debian/Ubuntu)
- **OpenSSL** development headers (`libssl-dev`)
- pthreads (ships with libc on most systems)

Clay and cJSON are vendored under `vendor/`, so no extra downloads are needed.

## Build

```sh
make            # builds ./claycord
make software   # same binary; run it with --software for the software renderer
make clean
```

## Run

```sh
./claycord                                   # GUI login screen
./claycord --token <YOUR_DISCORD_TOKEN>      # login directly with a token
./claycord --software                        # force the software renderer
./claycord --width 1440 --height 900         # pick a window size
./claycord --help
```

## How it works

| Area | File |
| --- | --- |
| Entry point, window + render loop | `src/main.c` |
| UI (Clay layout + input) | `src/ui.c` |
| Clay single-TU implementation | `src/clay_impl.c` |
| Clay → raylib renderer | `src/clay_renderer.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| HTTPS client (OpenSSL) | `src/net/http.c` |
| WebSocket client | `src/net/websocket.c` |
| cJSON helpers | `src/net/json.c` |
| Login + gateway + REST | `src/net/discord.c` |
| base64 / sha1 / url utils | `src/util.c` |

The UI thread draws with Clay every frame; a background thread owns all network
I/O (REST + gateway WebSocket) and pushes results into the shared `AppState`
under a mutex.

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
| Linux 64-bit | `ubuntu-latest` | raylib (static) |
| Linux 32-bit | `ubuntu-latest` (multilib) | raylib (static) |

Each job:

1. Downloads the official **prebuilt static raylib** release tarball for the
   matching architecture (`raylib-<ver>_linux_amd64.tar.gz` /
   `raylib-<ver>_linux_i386.tar.gz`) — no raylib source build needed. The
   prebuilt lib ships with bundled GLFW (X11 backend) compiled in.
2. Builds Claycord against it via `make RAYLIB_PREFIX=<raylib dir>`, then
   uploads the binary as a release artifact.
3. On a `v*` tag push, a final job gathers both binaries and attaches them to
   a GitHub Release.

To cut a release, push a tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

The workflow then builds both targets and publishes a release with
`claycord-linux-64` and `claycord-linux-32`.
