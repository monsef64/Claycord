## Two things in one branch

1. **Display names in DMs, switchable** (previous commits) - see below.
2. **Clay is gone. The client is C++ on Slint now.**

---

## The rewrite (last commit)

The window used to be drawn by hand: Clay for layout, a software rasteriser for
pixels, a TrueType rasteriser for text, a bidi implementation, an emoji decoder.
All of it is removed - about **24k lines deleted** - and the UI is now Slint
markup:

| File | Contents |
| --- | --- |
| `ui/app.slint` | the window: login card, server rail, sidebar, transcript, composer |
| `ui/widgets.slint` | `Avatar`, `GuildTile`, `ChannelItem`, `MessageItem`, `FlatButton`, `TextField` |
| `ui/theme.slint` | five palettes, metrics, avatar colours (the palette lives in the markup; `--theme` only picks a value) |
| `ui/models.slint` | the row structs the bridge fills |

The engine is ported to C++ (`state`, `util`, `text`, `prefs`, `profile`,
`cache`, `imagecache`, `pngwrite`, `net/{http,websocket,json,discord}`, cJSON)
and no longer depends on the UI at all. `src/ui/bridge.cpp` is the only join:
a 100 ms timer on the UI thread polls the model's version counter and rebuilds
the row models only when it moved, and the markup's callbacks become engine
calls. Nothing is pushed into Slint from the network thread.

### What works now
sign in with a token or e-mail/password · saved logins (encrypted, auto sign-in
on the next run) · server rail and DM list · channel list · transcript with
times, handles and pending rows · composer with optimistic send · history paging
at the top · five palettes · `--scale` · `--demo` for a window with sample data
and no network.

### Not rebuilt yet (listed in the README)
avatars and pictures (the decoder is there and tested; the bridge has to hand
Slint the pixels) · Markdown bodies and embeds · emoji picker, reactions, context
menu · attachments · profile card · settings sheet (the Settings button walks
the palettes until the sheet exists).

## Build and tests

```
tar xzf Slint-cpp-1.19.1-Linux-x86_64.tar.gz
make SLINT_DIR=$PWD/Slint-cpp-1.19.1-Linux-x86_64
```

* `build/claycord` - the client (Slint + a display).
* `build/claycord-engine` - the engine with **no UI**, so the checks and the
  end-to-end probe run in a container.
* `make check-ui` - compiles `ui/*.slint` and checks every `ui_->set_/on_` call
  and row field in the bridge against the C++ Slint generated.

## What was verified here, and what was not

Verified in this sandbox: `make self-test` (all engine checks pass), `make
check-ui` (Slint compiler 1.19.1, 58 properties/callbacks and 14 struct fields
agree), `tests/e2e.sh` against the mock (TLS, chunked REST, gateway IDENTIFY,
READY, guild + DM lists, `0600` encrypted profile with no token in the clear).

**Not verified:** linking and running the client. This sandbox cannot fetch
GitHub release assets (the `Slint-cpp` archive is on
`release-assets.githubusercontent.com`, which is blocked), has no Rust/cargo and
cannot reach crates.io, so `libslint_cpp.so` cannot be obtained here. The
windowed build therefore has to be confirmed on your machine or by the CI job,
which now downloads the release archive, builds both binaries, runs `make
check-ui`, the e2e test and a windowed Xvfb run.

## The earlier part of the branch (already reviewed)

Display names in DMs with a settings toggle persisted to
`~/.config/claycord/names`; the fixed-size per-frame string pool that reset
itself mid-frame (the heap overrun in `Clay__MeasureTextCached`) replaced with a
growing one; the image cache bounded by decoded bytes with LRU eviction; content
caps (400 rows at the bottom, 60 kept when leaving a channel, 3000 for the
model); file-thumbnail ring. That code is deleted by the rewrite, but its
lessons - ownership, bounds, the checks - carried into the C++ port.

Not merged until you say so.
