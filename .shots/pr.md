Three things, one head branch.

### The server and DM list is cached between runs

`READY` only carries guild ids; the names and the DM list arrive from REST after
it, and the rail stayed empty until they did. `src/cache.c` now writes the tree
to `<config>/cache-<user id>.json` once those answers land and reads it back the
moment Discord accepts the token:

* the rail and DM list are drawn from the previous run immediately, so a login
  no longer starts on an empty sidebar;
* the REST answers that follow update the same entries in place
  (`state_add_guild()` / `state_add_channel()` are add-or-get by id), so the
  cache is corrected rather than re-fetched from scratch;
* the write is atomic (temp file + `rename`), one file per account, next to the
  saved logins; an unreadable file is ignored.

`cache_selftest()` runs in `--self-test` (path, empty write, round trip, broken
file).

### A menu on every message

Right-click: **Reply**, **Add Reaction**, **Copy Text**, **Copy Message Link**,
and **Delete Message** on your own. Add Reaction unfolds the picker's emoji and
a click sends `PUT /channels/{c}/messages/{m}/reactions/<emoji>/@me`; Copy
Message Link builds `https://discord.com/channels/<guild|@me>/<channel>/<msg>`;
Delete asks Discord (`DELETE`) and drops the row when it answers. The menu opens
at the pointer, is pushed back inside the window at an edge, names the author on
its first line, and closes on Escape or any other click.

### Profile cards

Clicking a message avatar opens a card with the name, `id: ...` and a three-dot
menu: **Copy ID**, **Send Friend Request** (`POST /users/@me/relationships`),
**Block** (`PUT /users/@me/relationships/{id}` with `{"type":2}`). The card
reserves the height of its open menu so the last row is never cut off.

### One rendering fix the screenshots found

The picture and Markdown passes run after Clay, so a message under an open menu
was painted on top of it - two texts in one box. Both passes now skip whatever
falls under an open menu or card (`overlay_covers()`).

### Testing

`--self-test` covers the cache round trip and drives the UI: right-click a row,
click Reply and check the target, Escape, click the avatar, open the card, press
the three dots, Escape. `CLAYCORD_UI_CTX=1|2` and `CLAYCORD_UI_CARD=1|2` render
the menus for screenshots. The headless build is warning-clean and every suite
passes.

Merge is yours to call - say the word and I will merge it.
