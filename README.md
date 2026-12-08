# Claycord

A **native Discord client written in pure C**, laid out with
[Clay](https://github.com/nicbarker/clay), drawn by our own rasteriser and
presented through the **CPU blit by default** - or through **OpenGL** when the
settings sheet asks for it and the X server offers GLX.

- **Pure C** (C11) — no C++, Rust, or other languages.
- **Clay layout** (guild rail, channel list, chat view, composer) with a small
  renderer of our own on top: rounded rectangles, borders, clips, glyph masks
  and bitmaps into an RGBA buffer, which `platform_present()` either writes
  straight to the window (the default) or uploads to the GPU as **one texture**
  per frame (a choice in the settings sheet).
- **No widget toolkit**: no raylib, no SDL, no GLFW, no Qt/GTK. Clay is the
  layout engine and the drawing is ours.
- **Emoji** drawn as pictures - custom ones from the CDN, unicode ones from a
  bitmap (CBDT) colour emoji font - with a picker behind the `+` button, plus
  reaction chips and reply lines.
- **Markdown in messages**: bold, italic, underline, strikethrough, spoilers,
  inline and fenced code, quotes, lists, headings and masked links, parsed and
  wrapped by our own layout engine (`src/markdown.c`).
- **Pictures and animated GIFs**: PNG, JPEG and GIF attachments are decoded on
  the background thread, letterboxed in the conversation and clickable for a
  full-size preview (click outside or press Esc to close); GIF frames are timed
  from the wall clock. A bare GIF link is shown as the GIF, not as an embed
  card or a visible URL.
- **Embeds**: link previews and bot cards with author, title, description,
  fields, footer, thumbnail, picture and the embed's accent colour.
- **Sending**: one text box at the bottom of the conversation - `Enter` posts to
  whatever is open, a server channel or a direct message. The message appears
  the moment it is queued (greyed, with *sending...* until Discord answers), and
  a rejected send says why instead of losing the text. Links paste as text.
- **History on demand**: 50 messages arrive with the channel; scrolling to the
  top asks for the page before it, and the line you were reading stays put.
- **The server list from the last run**: guilds and channels are written to
  `<config>/cache-<user id>.json` after they arrive and read back the moment the
  token is accepted, so the rail and sidebar are never empty while the gateway
  connects; the fresh REST answer then corrects them in place.
- **The whole emoji keyboard**: the `+` menu lists the server's custom emoji
  first and then every emoji the colour font can draw, in one scrolling grid;
  a message that is nothing but emoji is drawn as pictures - big for two or
  three, smaller as the count grows.
- **A menu on every message**: right-click for Reply, Add Reaction, Copy Text
  and Copy Message Link - Delete Message joins them on messages you wrote - and
  a picture gets Open Full Size / Copy Image Link / Copy Image instead.
- **Profile cards**: click a message's avatar for a modal card with the name,
  the id and the actions that make sense for that person - Copy ID, Send Friend
  Request, Block - animated in, and never offering a request to someone who is
  already a friend or a block to yourself.
- **Attachments**: drag a file onto the window, pick one from the `+` menu, or
  paste with Ctrl+V - files copied in a file manager and pictures copied from a
  screenshot tool both land in the attachment strip; files upload with the
  message as a multipart POST.
- **Arabic, Persian and other RTL text**: letters join, the line is ordered
  right to left and laid out from the right margin, and Latin words or numbers
  inside Arabic stay left to right - with HarfBuzz + FriBidi when they are
  installed and with the built-in bidi/joining pass when they are not (see
  [Text](#text-arabic-and-rtl)).
- **Login** with an **access token** or **email + password** (incl. **2FA/TOTP**).
- Discord REST + Gateway (WebSocket) for channels, messages and real-time events,
  including DMs and servers fetched after `READY`.
- **Built for you if you want it**: every push to `main` builds both bitnesses
  on a clean Ubuntu container and uploads `claycord-linux-64.tar.gz` /
  `claycord-linux-32.tar.gz` as build artifacts (a `v*` tag attaches them to the
  release). `make` on your machine still works and is the faster loop.

## How a frame gets on screen

Clay computes the layout and hands back a list of render commands; `src/render.c`
turns those into primitives from `src/gfx.c`, which fills rounded rectangles,
draws borders, applies the scissor stack and blits glyph masks and bitmaps into a
malloc'd RGBA array. That part is CPU work and stays CPU work, and it is what
makes the headless screenshot path (`--screenshot`) draw exactly the same pixels
as the window.

There are two ways to put that buffer on screen, and **the CPU one is the
default**:

* **CPU** (`XPutImage`): the buffer is converted row by row into the server's
  TrueColor layout and pushed through a shared-memory image. No driver in the
  path, nothing to negotiate, works on every X server.
* **GPU** (OpenGL/GLX): `platform_present()` uploads the buffer as a texture
  (`glTexSubImage2D`) and draws it as a single quad, so the conversion loop and
  the socket copy disappear and the driver moves the pixels.

The choice lives in the settings sheet - *Appearance → Renderer* - and is saved
in `~/.config/claycord/renderer`; `--renderer cpu|gpu` overrides it for one run.
It is read before the window is made, because a GLX context belongs to the
window, so switching it takes effect on the next start and the sheet says so
instead of pretending otherwise. Asking for the GPU is never a promise: a build
without the headers, a server without GLX, or a driver that refuses a context
falls back to the CPU path and says which one is in use (the sheet shows it
under the two rows, and the banner prints it at startup).

The `Makefile` still compiles and links a two-line probe, and only when that
succeeds does it define `CLAYCORD_OPENGL` and add `-lGL` - without it the GPU
row is simply unavailable and the CPU path is all there is. The CI job (started
by hand) exercises both.

### What a frame costs

`--bench N` renders N frames with no pacing and prints the average, which is how
these were measured (headless, demo channel, 300 frames):

| scene | before | now |
| --- | --- | --- |
| 1280x800 transcript | 4.55 ms | **1.59 ms** |
| 1920x1080 transcript | 9.41 ms | **2.89 ms** |
| 1280x800 picture preview | 31.0 ms | **5.53 ms** |
| 1920x1080 picture preview | 63.1 ms | **10.91 ms** |

At 60 fps a frame has 16.7 ms, so even the worst of these leaves room - and an
idle window draws nothing at all. The three changes that got there:

* **spans, not pixels**: an opaque rectangle is a 32-bit fill and a clear is one
  per row; the translucent ones blend in place. Text was the worst offender - a
  glyph used to call a clipping blend once per pixel - so `gfx_mask()` clips the
  bitmap once and then runs a multiply-shift-store loop.
* **a scaled-picture cache**: a still picture is laid out at the same size every
  frame, and resampling it (four source pixels per output pixel) sixty times a
  second was most of the cost of a full-window lightbox. The scaled copy is kept
  - keyed by picture, frame and size, with a 32 MB budget - and the per-frame
  work becomes a straight copy. A GIF misses by design: its frame is part of the
  key.
* **a 1:1 blit**: when a picture is drawn at exactly its own size, `gfx_image()`
  copies it instead of sampling four neighbours per pixel.

`ldd claycord` shows `libX11`, `libGL`, `libssl`, `libcrypto` and libc (the
release build also has HarfBuzz and FriBidi linked statically) - and no widget
toolkit.

Frames only happen when something changes (`ui_need_frame()`): input, a model
change, an arriving picture, a scroll still easing, a spinner or a modal on its
way in. The cap defaults to **60** - the rate the whole client is held to - and
`--fps` raises it for a faster panel. Every animation advances by the frame's
`dt` rather than by a frame count, so the same 140 ms modal arrival looks the
same at 60 Hz as at 120. A run with a fixed frame count (`--frames`, used by the
tests and the screenshots) is handed the exact frame time instead of the
measured one, so two runs of the same length animate identically and their PNGs
can be compared byte for byte.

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
for a binary that runs anywhere.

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
./claycord --fps 30                          # cap the frame rate (default: 60)
./claycord --renderer gpu                    # OpenGL presenter for this run only
./claycord --bench 600                       # time 600 frames, no pacing
./claycord --theme light                     # or dark (default) / system
./claycord --theme list                      # show the palettes
./claycord --help
```

### Signing in

The login screen offers both ways in, and the **Login** button logs in - it
used to be wired to the same action as the "use a token instead" link, which
made it flip between the two forms instead of submitting anything. Choose:

* **a token** (`Login with a token`, the default) - pasted into the field;
* **email and password** - press the link above the button; Discord may then
  answer with a 2FA ticket, and the 2FA field replaces the password field.

Enter submits, Tab moves between the fields, and nothing blocks: validation
runs on the network thread, so the window keeps painting while the request is
in flight. If Discord wants a captcha, the client says so rather than
pretending the password was wrong.

**A successful login lands on your DMs**, not on the first server - the same
place the real client opens.

### Saved logins

After a successful login the account is remembered: the display name and the
token go into `~/.config/claycord/profiles`, and the login screen lists it
under *Saved profiles* so the next start is one click (and one `x` to forget).
`CLAYCORD_CONFIG_DIR` moves the store for tests.

The file is `0600`, and every record is sealed with **AES-256-GCM** under a key
derived from the machine name, the user id, and `CLAYCORD_PROFILE_KEY` if you
set one. That means:

| Copy the file to another machine | Cannot be decrypted |
| Copy it to another user account | Cannot be decrypted |
| `grep` it for your token | Nothing readable |
| Code running as **you** | Can derive the key - so can your own client |

So it keeps the token off casual eyes and off a stolen disk image, and it is
not a substitute for protecting your account. Set `CLAYCORD_PROFILE_KEY` to
something you keep in your head or your keyring if you want a secret that is
not on the disk at all. Deleting the file simply forgets every saved login;
`--self-test` round-trips the store in a temporary directory and fails if the
token is readable on disk.

### The server and DM list between runs

A login is followed by a round trip for the guild list and another for the DM
list, and both only start once the gateway has said `READY` - until they answer
the rail is empty, which looks a lot like a broken login. So after the lists
land they are written to `~/.config/claycord/cache-<user id>.json` (one file per
account, next to the profiles) and read back the moment Discord accepts the
token:

* the rail and the DM list are drawn from the previous run immediately;
* the REST answers that follow update the same entries in place
  (`state_add_guild()` / `state_add_channel()` are add-or-get by id), so a renamed
  server or a new channel appears without a restart and without a flash of
  empty sidebar;
* a channel that disappeared stays until the next save replaces the file.

The file is plain JSON - guild and channel *names* are not secrets, and the
token stays in the encrypted profile store. It is written atomically (temporary
file, then `rename()`), so a crash mid-write leaves the previous copy intact,
and a file that cannot be read is ignored: the client then waits for REST like
it always did. `--self-test` saves an empty model in a temporary config dir,
reads it back and checks the JSON.

### Names: display name or handle

Discord separates the two. `global_name` is what a person chose to be called
("Amal"), `username` is the handle they are reached at (`amal_97`). The DM list,
the DM header, the empty-DM line, the composer's `Message @...` hint and the
author on every message all read the same setting, so they never disagree with
each other.

Switch it in the app: the **Settings** button at the bottom of the sidebar opens
the same sheet as the theme picker, and the *Names* section has one row per
choice, with the other one shown greyed in the same row ("Display names
`Amal, not @amal_97`"). The choice is remembered in
`~/.config/claycord/names`, one word - `display` or `username` - so it survives a
restart, and `CLAYCORD_CONFIG_DIR` moves it along with the rest of the store.
`src/prefs.c` owns it; `prefs_person_name(display, username)` is the one place
that decides, and it falls back to whichever of the two is there, so a group DM
or a channel without a handle still shows something. `--self-test` toggles it,
checks both answers, reloads the file and checks it again.

Servers keep their names: the switch is about people.

### Appearance: light, dark, or the desktop

Pick it in the app: the button at the bottom-left of the sidebar opens the
Appearance sheet, and the choice is remembered in `~/.config/claycord/theme`.
That bottom strip is the *user panel* - your avatar, your name, the status line
and the button - and it owns every press inside it. It is pinned over the end of
the channel list, so without that rule a click on your own avatar would be read
as "the row that happens to sit at that height" and open a DM instead.
The same thing from the command line:

```sh
./claycord --theme light      # white chat, dark text, same blurple
./claycord --theme dark       # Discord's dark palette (the default)
./claycord --theme system     # follow the desktop
./claycord --theme list
```

The sheet is a modal and behaves like one: the window behind it is dimmed and
does nothing - a press on the channel list under it selects nothing and closes
the sheet instead of opening a DM - while its own rows still answer. It also
*arrives* rather than appearing: the backdrop fades in and the panel travels the
last few pixels up into the middle, over 140 ms driven by the frame's `dt`
(`pop_step()` / `pop_t()`), so the same motion looks the same whether the loop
is running at 60 or at 120 Hz.

Switching reveals the new palette in a growing, feathered circle from the
control you pressed instead of flashing: the previous frame is kept, the new
palette is drawn underneath, and `reveal_composite()` uncovers it over ~450 ms.
`theme_advance()` still provides the ordinary cross-fade when the UI cannot keep
a previous frame. `make e2e` pins that down — the frame right after a switch
must differ from the settled one, and the settled frame must be byte-identical
to what `--theme light` draws from the start.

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
height (0.85x-1.6x, clamped): text, padding and fixed sizes all grow together
instead of the text shrinking into the corner. `--scale` overrides the automatic
value.

Glyphs are rasterised on demand at exactly the pixel size the layout asks for
and packed into one shared 8-bit atlas. The same em size drives both HarfBuzz
shaping and stb_truetype rasterisation, so the advances and the bitmaps agree,
and each glyph is snapped to a whole pixel and blitted 1:1 - no resampling,
which is what makes CPU-rendered text look fuzzy.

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

It also sends messages (in a server channel and in a direct message, including a
rejected one that has to put the text back), pages back through a
124-message channel until the beginning is reached (checking that the line being
read stays where it was), and presses a reaction chip to prove the toggle sends
`PUT /channels/{c}/messages/{m}/reactions/{emoji}/@me` with the emoji properly
encoded.

It also serves the *CDN* - `CLAYCORD_CDN_BASE` points the client at the mock -
so avatars, guild icons and the pictures in a rich message are really downloaded
and decoded offline. That message carries Markdown, a PNG, a JPEG, an animated
GIF, a file chip and an embed with its own image and thumbnail, so the format
decoders, the Markdown layout and the embed card are all exercised. Run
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
and let the fade finish, paste and drop files, open the `+` picker, choose an
emoji, and check the drop frame appears while a drag is over the window - because
a screenshot cannot see whether the input handlers are still wired up. (They were silently dropped once during a
refactor; the window kept rendering perfectly.)

`CLAYCORD_DEMO=1` seeds a few guilds, channels and messages and skips the login
screen, which is how the main window is screenshotted without an account:

```sh
CLAYCORD_DEMO=1 ./claycord --frames 3 --screenshot build/main.png
```

## Resizing

Dragging the window edge must not flash black. Three things keep the picture on
screen: the window is created with `NorthWestGravity` bit gravity, so the X
server *moves* the pixels already in the window into the new area instead of
clearing it; a resize copies the previous framebuffer into the new one (clipped
to the overlap) rather than starting from zeroed memory; and the idle gate
forces the next three frames to repaint after a `ConfigureNotify` so the seam
is covered before the resize stream pauses. The GPU path reallocates the
texture on the first frame at the new size and still uploads the frame it just
drew, so it cannot present a stale or undefined buffer.

## Avatars, icons and scrolling

Discord sends avatars and server icons as *hashes*, not pixels; the images live
on the CDN. `src/imagecache.c` owns one worker thread: the UI asks for a URL with
`image_request()`, gets an id back immediately (0 = "not yet"), and the worker
downloads and decodes the picture in the background. `stb_image` is built with
PNG, JPEG and GIF support; oversized photos are scaled down with a bilinear
pass instead of being refused, so a 4000 px camera JPEG still previews. Clay has
no concept of a bitmap, so each picture is declared as an ordinary Clay element
- that is what gives it a position and a place inside the scroll containers -
and `gfx_image()` blits the pixels into the box after layout, clipped to the
same rectangle as the pane it lives in.

Server icons appear in the guild rail and next to the selected server's name;
user avatars on messages and in the user panel. Anything without an icon keeps
the coloured initial it always had, so nothing is ever an empty hole.

The cache is bounded by *bytes of decoded pixels*, not by a picture count: it
holds at most 96 MB (`IMAGE_BUDGET_BYTES`) and, when a new decode pushes it past
that, drops the least recently used pictures until it fits again. Counting
pictures was the wrong measure - 192 avatars are a couple of megabytes, 192
screenshots are gigabytes. The picture the current frame is drawing is never the
one that gets evicted, and the byte count is corrected when the worker replaces a
full-size decode with a scaled copy.

A picture *inside a message* is asked for with `image_request_scaled(url, 720)`:
the worker downloads it, decodes it and keeps only a box-filtered copy at most
720 px wide - about 0.8 MB for a 4000 px screenshot instead of 64 - and the full
resolution is decoded only when the picture is opened full size. Telegram-sized
channels of big PNGs are the case this is for: the transcript stays crisp, the
RAM does not. The cache key is the URL plus `#w720`, so the preview and the
inline copy never fight over one slot.

Four downloads run at once (`IMAGE_WORKERS`), because one worker meant a
channel of screenshots arrived one round trip at a time - and the pictures of
the open channel are asked for as soon as the channel opens (`prefetch_
channel_images()`), not when a row happens to scroll into view, so they are
usually already there when you reach them. A message picture keeps a 720 px
copy; the preview decodes at up to 2560 px, so "open full size" is full size.

Closing the preview hands its pixels back: `image_forget("<url>#full")` frees
the 2560 px copy the moment the lightbox closes, and opening another picture
releases the previous one first - that copy is the largest single allocation in
the client and nothing else is going to ask for it again.

An animated GIF keeps every frame and its delay. `image_frame_at()` picks the
frame that belongs to the current wall-clock time, so the picture loops, and
`image_animation_active()`/the UI's on-screen check keep the frame loop drawing
only while a GIF is actually in the message viewport. Still images ask for
frame 0 and cost nothing extra.

The user panel is pinned to the bottom of the sidebar, outside the scroll
container, so it stays put while the channel list scrolls under it.

The guild rail scrolls too - and the DMs button scrolls *with* the servers: one
`GuildScroll` holds the direct-messages tile, a hair line and every server, so
there is no pinned half with its own rules and no tile that stays behind while
the list under it moves. Clicks
are matched against the tile boxes Clay laid out, which already carry the scroll
offset, instead of arithmetic on the pointer's y; and when the selection changes
(Alt+Left/Right, a saved session) the rail scrolls just enough to show the tile
that is now open.

Scrolling is smoothed in `ui.c`: Clay decides which container the wheel is over
and clamps the offset, its result is read back as the target, and the offset
that actually gets drawn eases towards it (`util_scroll_ease()`, ~55 ms time
constant). Repeated notches accumulate onto the target rather than the lagging
drawn value, so a fast scroll does not stutter, and drag momentum still works.

## Sending, and scrolling back

The composer is one text field under the message list and it is the same box in
a server channel and in a direct message - nothing about sending depends on
where you are. `Enter` posts the text (and any attachments) to the channel that
is open. Focus is in the box from the moment a conversation opens, so typing
works without clicking first.

Opening a conversation is not instant - REST has to answer - so the list says
so: **Loading messages...** behind three dots that breathe in turn
(`spinner_dots()`), shown for the channel that was just selected until its first
page lands, or for twelve seconds if the connection is dead. Without it an empty
pane could not be told apart from a channel that has no history, which is the
worst thing an empty pane can say. The same dots sit under **Loading picture...**
in the lightbox.

The box is filled a shade off the chat pane (`T_BG_COMPOSER` in every palette)
and always carries its placeholder - "Message #general", "Message @someone" -
so it is visible as an input even in a direct message with no history at all,
where there is nothing else on screen to give it contrast. A DM with nothing in
it says "This is the beginning of your direct messages with ...", which is also
how you know the pane loaded.

The box is cleared when the message is handed to the network thread, and the
row is already in the list while the POST is in flight: the text is greyed and
the timestamp reads *sending...*, so a slow connection no longer looks like a
message that vanished. The server's answer replaces that row - the body comes
back from `POST /channels/{id}/messages` and is added straight away, and the
gateway echoes the same message a moment later; the duplicate is dropped by id,
so nothing shows twice. A rejection removes the greyed row and puts the text
back, so the optimistic row can never be the only copy of what you wrote. If the POST fails the text
is put back in the box, the caret goes to the end, and the reason appears above
it ("Message not sent: Missing Access", for example) - a send that reached
nobody must not look like a send, and must not eat what was typed either.

History is fetched lazily. Opening a channel asks for the newest 50
(`?limit=50`); `history_step()` in `ui.c` asks for the page before the oldest
message it has (`?before=<id>`) as soon as the top comes within about a screen
of the viewport - earlier than the old "only at the very top" trigger, which is
what made scrolling back feel like bumping into the end of the list. Discord answers newest-first and the client inserts the page
in front, sorted by timestamp, so a slow page cannot land out of order.

The page arriving must not throw the reader back to the top of the channel: the
height the list grew by is measured from the scroll container's content
dimensions, and the offset is shifted down by exactly that much before the next
frame is drawn (`scroll_shift()`), which is why the line you were reading stays
under the pointer. A short page (fewer than 50) means the beginning of the
channel; from then on no more requests are made. At the other end, a session
that runs for hours does not keep every message it ever saw: while the list sits
at the bottom, `state_trim_messages()` drops the oldest rows once there are more
than 400, so the model has a ceiling - and scrolling back re-fetches the page,
because the cursor is simply the oldest message still held. Rows are only built for what
is visible, so measuring the content - rather than the position of a particular
row - is what makes this work with the message list virtualisation.

## Emoji, reactions and replies

Discord writes its own emoji into message text as `<:name:id>` (or `<a:name:id>`
for animated ones). `src/emoji.c` rewrites those tokens once, when the message
arrives, into a private-use code point that names a slot in a small table; from
then on the text pipeline treats a custom emoji like any other character - it
measures as one emoji and draws as one picture, which is fetched from
`/emojis/<id>.png` through the same image cache the avatars use. Reaction chips
and the "replying to" line go through exactly the same path, so a custom emoji
looks the same everywhere.

Unicode emoji (👍 😀 ✨) are ordinary code points, and the text face has no glyph
for them. `src/emoji.c` therefore carries a reader for the **CBDT** table of a
colour emoji font - the PNG-per-glyph format Noto Color Emoji uses - and pulls
the picture out, scales it once to the size it is drawn at and caches it. If no
such font is installed the client says so once and lays the text out correctly
anyway; nothing crashes and nothing disappears from the line.

The picker behind the `+` button has three drawers, and the header says which
one is open: **Emoji**, **Custom** and **GIFs**. The custom drawer is the
**emoji of the server** (fetched with `GET /guilds/{id}/emojis` when the guild
is opened, drawn in the accent colour so they are easy to tell apart). The
emoji drawer is every emoji the loaded colour font can actually draw - about 1400 code points from `emoji_unicode_list()`,
walked in keyboard order: faces, people, animals, food, travel, activities,
objects, symbols. A cell is an ordinary text element holding one code point, so
it is the identical picture the message will show; the grid scrolls, and it owns
the wheel while the pointer is over it so a turn does not scroll the channel
list behind it. Clicking a cell inserts the character - or, for a custom emoji,
the `<:name:id>` token Discord understands, which is what makes it a native
Discord emoji rather than a picture of one. Below the grid sits **Attach a
file**, the dialog the button used to run straight away. Escape, the `+` button
again, or a click anywhere else closes the picker.

The **GIFs** drawer is a drawer of the GIFs somebody actually uses, because
there is no Tenor key to ship: right-click a GIF (or any picture) and pick
**Save to GIF Favourites**; the newest is first, the list is capped at 24, and
it lives in `<config>/gifs`, one URL per line. A click on a favourite puts its
URL in the message box - exactly the text Discord renders as the GIF.

A message that is *nothing but* emoji is drawn as emoji rather than as text
(`emoji_only()` + `draw_big_emoji()`): three of them fill a line at 40 px, and
the more there are the smaller they get - 32, 26, 21, 18 px - because a hundred
thumbs-up should not be a hundred big pictures. Anything with a letter or a
digit in it takes the normal text path, and a message of emoji with no colour
font installed falls back to text instead of drawing blank boxes.

Reactions come from the `reactions` array in a message and from
`MESSAGE_REACTION_ADD` / `_REMOVE` on the gateway, and are drawn as chips under
the message (accent-coloured when it was you who reacted). A chip is a button:
pressing one takes your reaction back when it was yours and adds it when it was
not, and the chip moves with the click rather than with the round trip -
`state_reaction_mine()` applies it, and the gateway's echo for your own reaction
finds it already counted and only clears the flag (`Reaction.pending`), so it is
never counted twice. A chip nobody is left on disappears. Clicking a message
sets it as the reply target: a strip appears above the composer, and Send posts
`message_reference` with the text. A message that is itself a reply shows the
parent's author and the start of its text on one quiet line above the body.

### Grouped messages

Consecutive messages from one person inside the same minute are drawn as one
block: the second and later ones have no avatar and no name, and their text is
indented to where the first line's text starts. The rule is deliberately the
narrow one - same author id, same `YYYY-MM-DDTHH:MM`, and neither row is a reply
or still sending, because those carry a header of their own. So a burst of short
lines reads as one thought, and the transcript stops repeating the same avatar
down the screen.

### The message menu and the profile card

Right-clicking a message opens the menu for that row: **Reply** (the same reply
strip a left click sets up), **Add Reaction** (which unfolds a row of the same
emoji the picker offers, and a click sends `PUT .../reactions/<emoji>/@me`),
**Copy Text**, **Copy Message Link** and - only on your own messages - **Delete
Message**, which asks Discord first and removes the row when it answers. The
menu opens at the pointer and is pushed back inside the window when it would
hang over an edge, so it is never half off-screen; Escape or a click anywhere
else closes it. Its first line names the author, so a right click in a busy
channel is never ambiguous about the row it belongs to.

Right-clicking a **picture** opens the picture's own menu instead: **Open Full
Size**, **Copy Image Link**, **Copy Image** and **Save to GIF Favourites**. The
lightbox is the top layer and has no menu of its own: a right click inside it
is ignored, and opening it closes whatever menu was up, because a menu can only
be drawn under it - which read as a menu attached to the wrong picture. The last one encodes the pixels
the cache already holds as a PNG (`src/pngwrite.c`, a stored-deflate writer, so
no zlib dependency) and puts them on the clipboard as `image/png`, which is what
lets a screenshot be pasted into an editor.

Right-clicking the **message box** opens the box's own small menu: **Paste**,
**Cut**, **Copy**, **Select All**, **Clear**. Paste is there because a shortcut
is only as reliable as the clipboard owner and the input method behind it;
`Ctrl+V` and the row go through the same function, so they cannot disagree.

A click on a message's avatar opens that user's **profile card**, and it is a
modal: a dimmed backdrop, a centred panel that fades and slides in over 160 ms
(`g_pc_anim`), Escape, **Close** or a click outside to go away. The rows are
part of the panel rather than a menu behind three dots - **Copy ID**, **Send
Friend Request**, **Block** (red, because this client cannot undo it) - and they
depend on who the card is about: your own card offers only Copy ID, and a friend
has no request left to send (the friend list comes from READY's
`relationships`). Copy ID puts the snowflake on the clipboard; the other two
call `POST /users/@me/relationships` and `PUT /users/@me/relationships/{id}` with
`{"type":2}` and report what Discord answered.

Everything here is an ordinary Clay element in the same frame as the rest of the
window - no second pass, no toolkit popup - which means the passes that run
*after* Clay (pictures, Markdown, text fields) draw over an open menu or card
unless they are told not to. Two rules cover it: a picture, a line of text or a
field that an *opaque* panel covers is left out (`panel_covers()`), and anything
under a modal's *scrim* is darkened to match the scrim - `gfx_image_dim()` inside
the picture's own circle or corners, `dim_color()` for text. The older rule was
to skip both, and painting a black rectangle over a round avatar's square box to
dim it is what made every profile picture look broken while a modal was up.


## Markdown, pictures and embeds

Discord messages are Markdown, but Clay draws one style per text element. Rather
than teach Clay about spans, `src/markdown.c` parses a message into styled byte
ranges (the markers never reach the screen), wraps those ranges with the same
HarfBuzz shaper the renderer uses, and returns lines that `md_draw()` paints
after Clay has laid the row out. Each body therefore gets a real height in the
scroll container while bold, italic, underline, strikethrough, spoiler, link,
quote, inline-code and code-block spans keep their own colours and decorations.
The parser also turns `<@id>`, `<#id>` and `<@&id>` into readable mentions,
handles escaped markers, bullets and headings, and splits a word that is wider
than the column at UTF-8 boundaries instead of letting it run off the edge.

Pictures attached to a message are declared as Clay elements whose size follows
the dimensions Discord reported (letterboxed with `gfx_image()`), so the row
height is right before the download finishes and an image never reflows the
conversation. Clicking one opens the same full-size preview the composer uses;
the preview overlay takes either a local path or a CDN URL and stays open while
you click the picture — a click outside it, or Escape, closes it. A non-picture
attachment is a chip with its filename and size.

An embed becomes a card with a 3 px accent rule in the embed's own colour (or
the theme accent): author, title, Markdown description, fields, picture,
footer, and a thumbnail on the right when the embed has one. `attachment://`
image URLs inside an embed are resolved against the message's attachments, which
is how a bot can upload a picture and show it in the card.

A media embed is the exception: `gifv`, `image` and `video` embeds (a Tenor or
Giphy link, a bare `.gif`) are drawn as a plain picture with no card, title,
footer or visible URL, exactly like an attachment. When the whole message body
is only that link, the text is hidden too, so a GIF message is just the GIF.

## Attachments

Three ways in, one list out:

* **drag and drop** - the window advertises `XdndAware` and reads `text/uri-list`
  on drop (XDND, in `platform_x11.c`), so a file manager can hand files over.
  A source that answers with nothing is asked for `text/plain` once, and a line
  that is already an absolute path is taken as a path - some drag sources send
  one form, never both, and the drop used to disappear when they did;
* **the `+` menu** - the button next to the input opens the emoji picker, and
  **Attach a file** in it runs `zenity` (or whatever `CLAYCORD_FILE_DIALOG`
  points at) and takes the paths it prints;
* **Ctrl+V** - the clipboard is asked what it holds (`TARGETS`) before anything
  is read:

  - `text/uri-list` (or `x-special/gnome-copied-files`) - files copied in a file
    manager. Each path becomes an attachment;
  - `image/png`, `image/jpeg` or `image/gif` - a picture copied from a
    screenshot tool or an image editor. It has no path of its own, so it is
    written to a temp file and attached from there;
  - otherwise `UTF8_STRING` - ordinary text, where a path or a `file://` URI
    still becomes an attachment instead of being typed into the message.

  A link is text and stays text. The text target is looked up through `TARGETS`
  and tried in order - `UTF8_STRING`, `text/plain;charset=utf-8`, `text/plain`,
  `STRING`, and finally `text/uri-list` (first line only) - because a browser
  offering only one of those used to paste nothing at all, which is why links
  "could not be pasted".

  Asking `TARGETS` first is what keeps a paste instant: a clipboard whose owner
  has exited cannot answer, and probing the types blindly would stall on each
  one's timeout.

A long file name is shortened in the chip (`holiday-photo-of-the-h...`) and the
extension moves into a small badge of its own, so a `.png` and a `.zip` are told
apart at a glance and one long name cannot push the rest of the strip off the
row. Message attachments use the same split.

Files show as chips above the input with their own remove button. While a drag
hovers the window it marks the window with a "drop to attach" frame and a
label - the data only arrives on release, so that is as much preview as XDND
allows before the drop. The frame follows the platform's own drag state
(`platform_drop_active()`), set from `XdndEnter`/`XdndPosition` and cleared by
the drop or a leave; the UI reads it once per frame, so a drag that leaves
takes the frame with it.

A file that is a picture (PNG, JPEG or GIF) gets a thumbnail in its chip
instead of a bare name, and clicking the chip opens the full-size preview on a
scrim - click anywhere or press Escape to close. Local pictures are decoded
through `image_load_file()` in `imagecache.c`, cached by path, and never touch
the network path avatars use. `CLAYCORD_UI_GUILD=n` opens server `n` (the DM list is skipped, so a restored
cache that put the DMs first does not turn that into an empty direct message),
`CLAYCORD_UI_ATTACH=a.png:b.png`
attaches files at startup, `CLAYCORD_UI_PREVIEW=1` opens the preview,
`CLAYCORD_UI_EMOJI=1` opens the picker and `CLAYCORD_UI_PASTE=a:b` /
`CLAYCORD_UI_DROP=a:b` pretend the clipboard and a drag brought files, which is
how the screenshots and the self-test cover all of it without a desktop.
`CLAYCORD_UI_CTX=1` right-clicks the newest row (`=2` then clicks Add Reaction to
show the emoji row, `=3` right-clicks an attached picture instead),
`CLAYCORD_UI_CARD=1` opens the newest author's profile card and
`CLAYCORD_UI_PENDING=1` puts a not-yet-sent message at the end of the list.
`CLAYCORD_CLIPBOARD_TEXT` seeds the headless clipboard, which is how the
link-paste path is covered. `CLAYCORD_UI_COMPOSER="text"` fills the input (a
right-to-left sentence, say, for a screenshot), `CLAYCORD_UI_WHEEL_AT="x,y"`
points the injected wheel at a particular spot - the emoji grid, to check that
it scrolls and the channel list does not - and `CLAYCORD_EMOJI_FONT` points at a
colour emoji font when the machine has none installed.

Send posts
them as `multipart/form-data` (`payload_json` plus one `files[n]` part each,
8 MB per file, four files), with `src/net/http.c` writing a length-delimited body
so binary parts survive. A file that cannot be read is reported and dropped
rather than failing the whole message.

## Long sessions: what is bounded, and what is owned

A chat client is left open for days, so nothing in it is allowed to grow with
the number of messages that scroll past. Three things are explicitly bounded and
one is explicitly owned:

| What | Rule |
| --- | --- |
| Decoded pictures | 96 MB budget, least-recently-used eviction, the picture being drawn this frame is protected (`src/imagecache.c`) |
| A channel's transcript | read to the bottom, the newest 400 rows are kept (`state_trim_messages()`); the hard ceiling for one channel is `MAX_MESSAGES` (1024) |
| Channels that are not open | leaving a channel keeps its newest 60 rows and gives the rest back (`state_trim_other_channels()`) |
| The whole model | 3000 messages; past that the biggest channel that is not on screen is halved (`state_trim_total_messages()`) |

Trimming halves the array as well, so a channel that once held a long history
does not keep the allocation after it is cut down. The open channel is never the
one trimmed: the rows in front of the reader do not move under them.

Strings are the other half of the problem, because Clay holds pointers, not
copies: every string handed to `CLAY_TEXT()` has to stay valid until the frame
is rendered. `fs()` (in `src/ui.c`) formats into a per-frame pool that is reset
once at the top of a frame - and the pool *grows by doubling* rather than being
reset in the middle of a frame, which is what used to turn a full pool into
dangling text and a heap overrun inside `Clay__MeasureTextCached()`. A stack
buffer is never passed to Clay; long-lived strings (the model, the preferences)
are owned by their module and freed in `*_shutdown()`.

The checks that matter here are asserted directly: `state_trim_*` /
`state_total_message_count()` by the UI self-test,
`image_cache_bytes()`/`image_forget_id()` by the image self-test (a decode is
accounted for, and dropping it returns exactly its bytes), and the names
preference by reloading the file it wrote.

The same self-test is the AddressSanitizer target, which is how the string-pool
overrun was found in the first place:

```sh
make BUILD=build-asan headless \
  CFLAGS="-std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -D_DEFAULT_SOURCE" \
  LDFLAGS="-fsanitize=address,undefined"
ASAN_OPTIONS=detect_leaks=1 ./build-asan/claycord-headless --self-test
```

That run has to be silent: no `AddressSanitizer` report, no `runtime error`, and
no `LeakSanitizer` summary when the process exits.

## How it works

| Area | File |
| --- | --- |
| Entry point, frame loop, PNG screenshots | `src/main.c` |
| UI: Clay element declarations, input routing | `src/ui.c` |
| Clay render commands -> primitives | `src/render.c` |
| Software rasteriser (rects, borders, clips, masks) | `src/gfx.c`, `src/gfx.h` |
| Text: shaping, glyph atlas, drawing | `src/font.c`, `src/font.h` |
| Bidi + Arabic/Persian joining (no library needed) | `src/bidi.c`, `src/bidi.h` |
| Markdown parser, span layout and drawing | `src/markdown.c`, `src/markdown.h` |
| Single-line text editor model | `src/textfield.c`, `src/textfield.h` |
| Palettes | `src/theme.c` |
| Window/event platform (X11) | `src/platform_x11.c` |
| Headless platform (memory buffer) | `src/platform_headless.c` |
| Shared app state | `src/state.c`, `src/state.h` |
| Saved logins, AES-256-GCM store | `src/profile.c`, `src/profile.h` |
| Preferences (display names vs handles) | `src/prefs.c`, `src/prefs.h` |
| Avatars/icons/local picture decode, worker pool | `src/imagecache.c` |
| Emoji: colour-font decode, custom tokens, list | `src/emoji.c`, `src/emoji.h` |
| PNG encoder for "Copy Image" | `src/pngwrite.c`, `src/pngwrite.h` |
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
  DMs arrive as `CHANNEL_CREATE`. "Direct Messages" sits at the top of the rail,
  and the conversations inside it are ordered by their most recent message,
  moving up as live messages arrive.

> Discord's user-account gateway requires the appropriate intents (see
> `src/config.h`). This project is an experiment and is not affiliated with Discord.

## Text: Arabic, Persian and RTL

Text goes through three stages in `src/font.c`:

1. **Direction and order** - the paragraph direction comes from its first
   strong letter (a digit or a quote is not evidence of anything), and the
   characters are then laid out in the order they are read: an Arabic line runs
   right to left, a Latin word stays left to right in the right place, numbers
   keep their own direction, and punctuation between two Arabic words belongs to
   the Arabic.
2. **Joining** - the Arabic letters are replaced by the presentation form the
   joining rules ask for (isolated, initial, medial, final) and lam + alef
   becomes one ligature, so `مرحبا` is one joined word instead of six loose
   shapes. Persian and Urdu letters - پ چ ژ ک گ ی - are in the same table.
3. **Raster** - stb_truetype rasterises each glyph once per (size, glyph) into
   a shared 8-bit atlas; drawing is then tinted blits.

All three are in the client: `src/bidi.c` is a small UAX#9 subset (levels,
neutral resolution, mirroring of brackets) plus the joining rules, and it needs
no library. When HarfBuzz and FriBidi are installed (`make HARFBUZZ=1`) they
take over instead, which adds full ligature shaping and mark positioning -
better typography, same direction and order.

Right-to-left paragraphs are also *laid out* from the right: `src/markdown.c`
marks a line whose first run is RTL and `md_draw()` starts that line at the
right edge of the column, so an Arabic message is a right-aligned paragraph
rather than Arabic words stuck to the left margin. The composer, the reply line
and every other string go through the same shaper, so a right-to-left sentence
reads correctly wherever it is typed.

`--self-test` checks the difference: the shaped form of a word must be narrower
than the sum of its isolated letters. The demo line (`CLAYCORD_DEMO=1`) mixes
Arabic, Latin and a number so CI can render the case where the direction and the
joining have to agree, and keeps the PNG as an artifact.

Screenshots are hard to assert on, so `--text-probe STRING` prints the same
stage outputs as numbers:

```
$ ./claycord --text-probe "مرحبا Claycord 0.2"
text-probe: px=16 shaping=off
text-probe: 13 code points: U+0645 U+0631 ...
text-probe: 13 glyphs in visual order: 5339 5337 5255 5317 ...
text-probe: shaped width 82.7 px
text-probe: isolated width 119.2 px (joined)
```

`(joined)` with a width well under the isolated one is the whole pipeline
working: the glyph ids are presentation forms (U+FE70..U+FEFF), which is what
joining produces, and the order is the visual one.

A binary built with `STATIC_HB=1` is meant to run on a machine with no HarfBuzz
installed, so the 64-bit CI target links both libraries statically. Ubuntu's
`libharfbuzz-dev` ships no static archive, so CI builds a minimal one (no
freetype, glib, icu or cairo - the shaper needs none of them) plus a static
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

## Continuous integration

`.github/workflows/build.yml` runs on every push to `main`, on every pull
request, and can be started by hand from the Actions tab. Each run uploads
`claycord-linux-64.tar.gz` and `claycord-linux-32.tar.gz` - the client, the
headless renderer, the README and the screenshots the run produced - and a `v*`
tag attaches the same tarballs to the release.

It builds **two** Linux targets from a clean container:

| Target | Runner | Renderer | Text |
| --- | --- | --- | --- |
| Linux 64-bit | `ubuntu-latest` | Clay + our rasteriser, CPU blit by default, OpenGL presenter built in | HarfBuzz + FriBidi, linked statically |
| Linux 32-bit | `ubuntu-latest` (multilib) | Clay + our rasteriser, CPU blit by default, OpenGL presenter built in | HarfBuzz + FriBidi when the 32-bit packages exist |

Each job:

1. Installs `libx11-dev`, `libssl-dev`, `libharfbuzz-dev`, `libfribidi-dev`, a
   TrueType font, a colour emoji font and the GL/GLX headers — no graphics
   toolkit.
2. Builds Claycord and the headless binary (`make`, `make headless`).
3. Fails if the binary links somebody else's renderer or GUI (`libEGL`,
   `libSDL2`, `libglfw`, `libraylib`) - `libGL` is allowed and expected, it
   uploads the frame we drew - and checks that the CPU renderer the client
   defaults to is compiled in, with the GPU presenter behind it.
4. Runs `--self-test` (pixel format, HTTP response framing, WebSocket frames,
   JSON helpers, emoji decoding, the saved-login store, and a UI self-test that
   drives a real headless surface through logging in, clicking, typing,
   replying, attaching, previewing, pasting, dropping and the emoji picker), the
   headless render self-test, the
   offline end-to-end test against a mock Discord (`tests/e2e.sh`, which also
   checks the encrypted saved login), and a windowed `Xvfb` render test that
   asserts the frame is neither blank nor missing a colour channel, that the
   default run says `renderer: CPU`, and - when the display offers GLX - that a
   `--renderer gpu` run really presents through OpenGL.
5. Prints the interesting logs into the run when something fails, so a red run
   can be read without downloading anything.
6. Uploads `claycord-<target>.tar.gz`: the client, the headless renderer, this
   README and the screenshots the run produced.

**The 32-bit end-to-end run is advisory.** The suite drives the client by frame
counts against a live mock, and on the 32-bit build it fails at a different
place from run to run - once a `SIGSEGV` (exit 139) in the refused-send path,
right after `send to 200 failed (HTTP 403: Missing Access)`, once a settled
theme-reveal frame that did not match the reference byte for byte. The 32-bit
build still has to compile, link, pass `--self-test` and render; only that last
test can fail without failing the job. Fixing it needs a way to reproduce on
32-bit (no 32-bit toolchain was available when it was found); a 64-bit
AddressSanitizer run of the same test showed no memory error, only leaks.

### Building a binary yourself

```sh
git clone https://github.com/monsef64/Claycord && cd Claycord
make -j"$(nproc)"          # ./claycord
make headless              # ./build/claycord-headless (no X server needed)
sudo ./claycord            # needs X11; libGL is optional
```

`make` links HarfBuzz and FriBidi when the dev packages are installed (Arabic
joins and reads right to left), and quietly builds without them when they are
not. Nothing is downloaded at run time.
