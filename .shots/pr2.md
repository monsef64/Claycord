Thirteen things from the list, in one pass.

**Layering (the "z-fighting" and "text over the menu" reports).** Pictures,
Markdown bodies and text fields are painted *after* Clay, so a menu was drawn
under the message that opened it and the composer's placeholder ran across the
bottom rows of every menu near the input. All three passes now skip whatever an
open menu, card or scrim covers (`overlay_covers()`), the settings sheet and the
picture preview moved to zIndex 40/45, and opening Settings closes any popup.

**Profile card is a modal.** Dimmed backdrop, centred panel, fades and slides in
over 160 ms. The actions are rows in the panel instead of a menu behind three
dots, and they depend on who the card is about: your own card offers only Copy
ID, and someone who is already a friend has no "Send Friend Request" (the friend
and blocked lists come from READY's `relationships`, and a successful block
updates them immediately).

**The rail is one column.** The DMs tile scrolls with the servers instead of
sitting pinned above a list that moved under it.

**Menus never lose their bottom rows.** The context menu's height is counted
from the rows it is about to declare, not measured from the previous frame, so
the clamp at the window edge is right the first time - and the picture menu has
its own three rows.

**Attachments.** A long name shortens (`holiday-photo-of-th…`) and the
extension gets its own little badge, in the composer chips and in message
attachments.

**Paste.** A link is text: the clipboard's text target is negotiated through
`TARGETS` - `UTF8_STRING`, `text/plain;charset=utf-8`, `text/plain`, `STRING`,
then `text/uri-list` - because a browser offering only one of those pasted
nothing at all before.

**Sending.** The message appears in the list the moment it is queued, greyed
with *sending...*, and the server's answer replaces it; a rejection removes the
grey row and puts the text back.

**History.** Older pages are fetched about a screen before the top instead of
only at it, and a channel keeps at most 400 messages once you are at the bottom
- scrolling back re-fetches, so a long session has a ceiling instead of growing.

**Pictures.** Inline attachments are decoded to a 720 px copy (`image_request_
scaled`, box filter, keyed `url#w720`), and the full resolution is decoded only
when the picture is opened full size. Right-clicking a picture offers **Open
Full Size**, **Copy Image Link** and **Copy Image**; the last one encodes the
pixels with a new `src/pngwrite.c` (stored-deflate PNG, no zlib) and puts them on
the clipboard as `image/png`.

**Testing.** `--self-test` gained: the profile modal's rows (stranger vs friend
vs yourself), a Ctrl+V of a link into the composer, the pending row appearing and
being removed, a PNG encode/decode round trip, and the picture menu's rows.
`CLAYCORD_UI_CTX=3` right-clicks an attached picture and `CLAYCORD_UI_PENDING=1`
puts an unsent message in the list, for screenshots. Everything passes; the
headless build is warning-clean.

Merge is yours to call.
