Five things from the list.

**Arabic, Persian and RTL.** `src/bidi.c` is a new, dependency-free UAX#9
subset - paragraph direction from the first strong letter (digits and quotes do
not count), levels per character, resolution of the neutrals between two runs,
mirroring of brackets in right-to-left runs - plus the Arabic joining rules:
each letter becomes the isolated/initial/medial/final presentation form that its
neighbours ask for, lam + alef collapses into one ligature, and Persian/Urdu
پ چ ژ ک گ ی are in the table. `font.c` runs it when HarfBuzz/FriBidi are not
available (they still take over when they are, for full ligature shaping), and
`markdown.c` marks a right-to-left line so it is laid out from the right edge of
the column rather than the left. `--text-probe` shows the difference: the demo
sentence now measures 82.7 px instead of 119.2 and the glyph ids are
presentation forms.

**The whole emoji keyboard.** The `+` grid is no longer a fixed palette of 48.
It starts with the server's **custom emoji** - fetched from
`GET /guilds/{id}/emojis` when a guild opens, tinted in the accent colour,
inserted as `<:name:id>` - and then lists every emoji the loaded colour font can
draw: about 1400 code points, walked in keyboard order (faces, people, animals,
food, travel, activities, objects, symbols) and filtered by an actual cmap hit
so there are no holes. The grid scrolls, and it owns the wheel while the pointer
is over it.

**Bigger emoji in the chat.** A message that is nothing but emoji is drawn as
pictures: 40 px for one to three, then 32, 26, 21, 18 as the count grows.
Anything with a letter or digit in it keeps the normal text path, and without a
colour font the row falls back to text instead of drawing blank cells.

**Pictures load now.** The cache runs four workers instead of one, and the open
channel's images are requested when the channel opens rather than when a row
scrolls into view - the "lazy" part is gone. A scaled request no longer sends
`#w720` to the CDN (that suffix is a cache key, not a URL) which is why a remote
message picture could sit at 404 forever.

**Full size means full size, and the lightbox is a lightbox.** The preview
decodes at up to 2560 px while the inline copy stays at 720. The preview's own
picture is now painted *above* the scrim - it was being skipped, so a full-size
view showed a dark screen and a caption - and the pictures behind the scrim are
painted and dimmed instead of skipped, so the server icons and avatars stay
where they are when a picture is opened.

`--self-test` gained the bidi/joining width check, emoji-only detection, the
jumbo size curve, the custom-emoji picker path (token in, token out) and the
no-font fallback. Everything passes with and without a colour emoji font, and
the headless build is warning-clean.

Details and screenshots in the README.
