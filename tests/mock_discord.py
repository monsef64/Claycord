#!/usr/bin/env python3
"""A tiny Discord stand-in for Claycord's offline end-to-end test.

It answers the way Discord (Cloudflare) actually does: HTTP/1.1,
Transfer-Encoding: chunked, no Content-Length, TLS. The gateway endpoint
upgrades to WebSocket, sends HELLO in the *same* write as the 101 response, and
answers IDENTIFY with READY, GUILD_CREATE and a couple of MESSAGE_CREATEs.

Usage: mock_discord.py --port N --cert cert.pem --key key.pem
"""
import base64
import hashlib
import json
import re
import urllib.parse
import zlib
import ssl
import struct
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ME = {
    "id": "424242424242424242",
    "username": "mockuser",
    "global_name": "Mock User",
    "discriminator": "0",
    "avatar": "abc123",
}
GUILDS = [{"id": "100", "name": "Mock Guild", "icon": "iconhash"}]
CHANNELS = [
    {"id": "200", "type": 0, "name": "general", "position": 0, "topic": "Everything and anything", "guild_id": "100"},
    {"id": "201", "type": 0, "name": "rendering", "position": 1, "guild_id": "100"},
    {"id": "202", "type": 0, "name": "off-topic", "position": 2, "guild_id": "100"},
]
DMS = [
    {"id": "900", "type": 1, "recipients": [
        {"id": "3", "username": "dmfriend", "global_name": "DM Friend", "discriminator": "0"}]},
    {"id": "901", "type": 3, "name": "study group", "recipients": [
        {"id": "3", "username": "dmfriend"}, {"id": "4", "username": "ada"}]},
]
# 301 is a reply to 300 and carries two reactions (one custom emoji, one
# unicode), so the reply line, the reaction chips and the custom-emoji picture
# fetch are all exercised by the end-to-end run.
MESSAGES = [
    {"id": "300", "channel_id": "200", "content": "hello from the mock", "timestamp": "2026-12-07T15:00:00.000000+00:00",
     "author": {"id": "1", "username": "ada", "global_name": "ada", "discriminator": "0",
                "avatar": "avhash1"}},
    {"id": "301", "channel_id": "200", "content": "the body is no longer empty <:kekw:4242>",
     "timestamp": "2026-12-07T15:01:00.000000+00:00",
     "type": 19,
     "author": {"id": "2", "username": "linus", "global_name": "linus", "discriminator": "0",
                "avatar": "avhash2"},
     "referenced_message": {
        "id": "300", "channel_id": "200", "content": "hello from the mock",
        "author": {"id": "1", "username": "ada", "global_name": "ada"},
     },
     "reactions": [
        {"count": 3, "me": False, "emoji": {"id": "4242", "name": "kekw"}},
        {"count": 1, "me": True, "emoji": {"id": None, "name": "\U0001F44D"}},
     ]},
    # 302 carries Markdown, three decodable pictures (PNG, GIF, JPEG), one
    # non-picture attachment and an embed whose picture and thumbnail also
    # come from the mock CDN. The "cdn.local" host is rewritten to the real
    # listener in encode_json().
    {"id": "302", "channel_id": "200",
     "content": "**bold** *italic* `code` ~~strike~~ ||spoiler||\n"
                "> quoted line\n- bullet one\n- bullet two",
     "timestamp": "2026-12-07T15:02:00.000000+00:00",
     "author": {"id": "3", "username": "grace", "global_name": "grace",
                "discriminator": "0", "avatar": "avhash3"},
     "attachments": [
        {"id": "a1", "filename": "pic.png", "content_type": "image/png",
         "width": 160, "height": 120, "size": 4321,
         "url": "https://cdn.local/attachments/1/pic.png",
         "proxy_url": "https://cdn.local/attachments/1/pic.png"},
        {"id": "a2", "filename": "anim.gif", "content_type": "image/gif",
         "width": 8, "height": 8, "size": 129,
         "url": "https://cdn.local/attachments/2/anim.gif"},
        {"id": "a3", "filename": "photo.jpg", "content_type": "image/jpeg",
         "width": 12, "height": 8, "size": 633,
         "url": "https://cdn.local/attachments/3/photo.jpg"},
        {"id": "a4", "filename": "notes.txt", "content_type": "text/plain",
         "size": 2048,
         "url": "https://cdn.local/attachments/4/notes.txt"},
     ],
     "embeds": [
        {"title": "Embed title",
         "description": "embed **description** with a [link](https://example.com)",
         "color": 5793266,
         "author": {"name": "mock bot"},
         "footer": {"text": "embedded footer"},
         "fields": [{"name": "Field", "value": "Value", "inline": False}],
         "image": {"url": "https://cdn.local/embeds/1/preview.png",
                   "width": 48, "height": 24},
         "thumbnail": {"url": "https://cdn.local/embeds/1/thumb.png",
                       "width": 8, "height": 8}},
     ]},
    # 303 is a bare GIF link: Discord answers with a "gifv" embed. The client
    # must show the GIF and hide the URL and the card chrome, exactly like a
    # picture, instead of printing the link and wrapping it in an embed card.
    {"id": "303", "channel_id": "200",
     "content": "https://cdn.local/gif/tenor.gif",
     "timestamp": "2026-12-07T15:03:00.000000+00:00",
     "author": {"id": "3", "username": "grace", "global_name": "grace",
                "discriminator": "0", "avatar": "avhash3"},
     "embeds": [
        {"type": "gifv",
         "url": "https://cdn.local/gif/tenor.gif",
         "title": "Tenor GIF",
         "description": "the card text must not be drawn",
         "image": {"url": "https://cdn.local/embeds/2/anim.gif",
                   "width": 8, "height": 8}},
     ]},
]


# A channel long enough to need several pages: 120 filler messages (ids
# 100..219) *before* the interesting ones. The client asks for history with
# ?before=<id>&limit=50, so walking to the top takes three requests and the last
# one is short - which is exactly how "there is nothing older" is detected.
OLDER = [
    {"id": str(100 + i), "channel_id": "200",
     "content": "older message %d" % i,
     "timestamp": "2026-12-07T13:%02d:%02d.000000+00:00" % (i // 60, i % 60),
     "author": {"id": "1", "username": "ada", "global_name": "ada",
                "discriminator": "0", "avatar": "avhash1"}}
    for i in range(120)
]
HISTORY = OLDER + MESSAGES


def _png(w, h, pixel):
    """A tiny RGBA PNG, hand-built: no Pillow on CI runners."""
    raw = b""
    for y in range(h):
        raw += b"\x00" + pixel(y) * w

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


# 8x8 avatars/icons: a gradient in one channel, so "it decoded" and "it is the
# right picture" are both checkable by eye in the screenshot.
AVATAR_PNG = _png(8, 8, lambda y: bytes([255, (y * 32) & 0xFF, 60, 255]))
ICON_PNG = _png(8, 8, lambda y: bytes([60, (y * 30) & 0xFF, 255, 255]))
# A custom emoji picture: yellow, so it stands out in a screenshot.
EMOJI_PNG = _png(8, 8, lambda y: bytes([255, 210, (y * 5) & 0xFF, 255]))
# Message pictures: a large PNG attachment, an embed preview and its thumbnail.
PIC_PNG = _png(160, 120, lambda y: bytes([(y * 2) & 0xFF, 80, 200, 255]))
PREVIEW_PNG = _png(48, 24, lambda y: bytes([200, (y * 8) & 0xFF, 80, 255]))
THUMB_PNG = _png(8, 8, lambda y: bytes([80, 200, (y * 20) & 0xFF, 255]))
# An animated GIF (2 frames, 100 ms each) and a JPEG, generated once and
# embedded: CI has no Pillow, and stb_image must prove it decodes all three.
GIF = base64.b64decode(
    "R0lGODlhCAAIAIEAAP8AAAAAAAAAAAAAACH/C05FVFNDQVBFMi4wAwEAAAAh+QQACgAA"
    "ACwAAAAACAAIAAAIDwABCBxIsKDBgwgTKkwYEAAh+QQBCgABACwAAAAACAAIAIEA/wAA"
    "AAAAAAAAAAAIDwABCBxIsKDBgwgTKkwYEAA7")
JPEG = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYI"
    "DAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkF"
    "BQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQU"
    "FBQUFBT/wAARCAAIAAwDASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQF"
    "BgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEI"
    "I0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNk"
    "ZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLD"
    "xMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEB"
    "AQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJB"
    "UQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZH"
    "SElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaan"
    "qKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oA"
    "DAMBAAIRAxEAPwDTooor+cj99P/Z")

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
PORT = [8443]  # set by main(); the gateway URL has to point back at us

READY = {
    "op": 0, "t": "READY", "s": 1,
    "d": {
        "session_id": "mock-session",
        "user": ME,
        "guilds": [{"id": "100", "name": "Mock Guild"}],
        "private_channels": [],
    },
}
GUILD_CREATE = {
    "op": 0, "t": "GUILD_CREATE", "s": 2,
    "d": {"id": "100", "name": "Mock Guild", "icon": "iconhash", "channels": CHANNELS},
}
MESSAGE_CREATE = {
    "op": 0, "t": "MESSAGE_CREATE", "s": 3,
    "d": MESSAGES[0],
}


def encode_json(obj):
    """JSON with the mock CDN hostname filled in; the port is only known once
    the listener is up, so fixtures use https://cdn.local as a placeholder."""
    text = json.dumps(obj)
    return text.replace("https://cdn.local", "https://localhost:%d" % PORT[0])


def ws_frame(opcode, payload):
    data = payload.encode() if isinstance(payload, str) else payload
    head = bytes([0x80 | opcode])
    n = len(data)
    if n < 126:
        head += bytes([n])
    elif n < 65536:
        head += bytes([126]) + struct.pack(">H", n)
    else:
        head += bytes([127]) + struct.pack(">Q", n)
    return head + data


def ws_read_frame(rfile):
    b = rfile.read(2)
    if len(b) < 2:
        return None, None
    opcode = b[0] & 0x0F
    masked = bool(b[1] & 0x80)
    n = b[1] & 0x7F
    if n == 126:
        n = struct.unpack(">H", rfile.read(2))[0]
    elif n == 127:
        n = struct.unpack(">Q", rfile.read(8))[0]
    key = rfile.read(4) if masked else b"\0\0\0\0"
    data = rfile.read(n) if n else b""
    if masked:
        data = bytes(c ^ key[i & 3] for i, c in enumerate(data))
    return opcode, data


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        sys.stderr.write("mock: %s %s\n" % (self.command, self.path))

    def send_chunked(self, code, obj):
        body = encode_json(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Connection", "close")
        self.end_headers()
        # deliberate split: header line and payload in separate writes
        for start in range(0, len(body), 7):
            piece = body[start:start + 7]
            self.wfile.write(b"%x\r\n" % len(piece) + piece + b"\r\n")
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")

    def do_GET(self):
        if self.headers.get("Upgrade", "").lower() == "websocket":
            self.websocket()
            return
        path = self.path.split("?")[0]
        routes = {
            "/api/v10/users/@me": ME,
            "/api/v10/users/@me/guilds": GUILDS,
            "/api/v10/guilds/100/channels": CHANNELS,
            "/api/v10/channels/200/messages": MESSAGES,
            "/api/v10/channels/900/messages": [],
            "/api/v10/users/@me/channels": DMS,
        }
        # The client is pointed at us with CLAYCORD_CDN_BASE, so avatar and
        # icon URLs land here: /avatars/<id>/<hash>.png?size=64 and
        # /icons/<id>/<hash>.png?size=64.
        if path.startswith("/attachments/") or path.startswith("/embeds/"):
            if path.endswith(".gif"):
                body, ctype = GIF, "image/gif"
            elif path.endswith(".jpg") or path.endswith(".jpeg"):
                body, ctype = JPEG, "image/jpeg"
            elif "thumb" in path:
                body, ctype = THUMB_PNG, "image/png"
            elif path.startswith("/embeds/"):
                body, ctype = PREVIEW_PNG, "image/png"
            else:
                body, ctype = PIC_PNG, "image/png"
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            return

        if path.startswith("/avatars/") or path.startswith("/icons/") or \
                path.startswith("/emojis/"):
            if path.startswith("/icons/"):
                body = ICON_PNG
            elif path.startswith("/emojis/"):
                body = EMOJI_PNG
            else:
                body = AVATAR_PNG
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            return

        if path in ("/api/v10/channels/200/messages", "/api/v10/channels/900/messages"):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            limit = int(q.get("limit", ["50"])[0])
            before = (q.get("before") or [None])[0]
            items = HISTORY if path.endswith("/200/messages") else []
            if before:
                idx = next((i for i, m in enumerate(items) if m["id"] == before),
                           len(items))
                items = items[:idx]
            page = items[-limit:]
            sys.stderr.write("mock: history before=%s limit=%d -> %d message(s)\n"
                             % (before, limit, len(page)))
            # Discord answers newest-first; the client reverses the page.
            self.send_chunked(200, list(reversed(page)))
            return

        if path in routes:
            self.send_chunked(200, routes[path])
        elif path == "/api/v10/gateway":
            # Discord really answers with a bare host and no path; the client
            # has to turn that into "wss://host/?v=10&encoding=json" or the
            # query ends up inside the hostname.
            self.send_chunked(200, {"url": "wss://localhost:%d" % PORT[0]})
        elif path == "/api/v10/experiments":
            self.send_chunked(200, {"fingerprint": "mockfingerprint"})
        else:
            self.send_chunked(404, {"message": "404: Not Found", "code": 0})

    def websocket(self):
        """101 + HELLO in ONE write, so the client has to keep the bytes that
        follow the handshake (Discord sends HELLO straight away too)."""
        # Discord's gateway is "wss://gateway.discord.gg" plus a query; if the
        # client drops or mangles that query the request line arrives as "/".
        sys.stderr.write("mock: ws upgrade path=%s host=%s\n"
                         % (self.path, self.headers.get("Host", "")))
        if "encoding=json" not in self.path:
            sys.stderr.write("mock: ws upgrade WITHOUT the gateway query\n")
            self.send_chunked(400, {"message": "missing gateway query"})
            return
        key = self.headers.get("Sec-WebSocket-Key", "")
        accept = base64.b64encode(
            hashlib.sha1((key + GUID).encode()).digest()).decode()
        head = ("HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: %s\r\n\r\n" % accept).encode()
        hello = ws_frame(0x1, json.dumps({"op": 10, "d": {"heartbeat_interval": 45000}}))
        self.connection.sendall(head + hello)
        sys.stderr.write("mock: ws upgrade\n")

        self.close_connection = True
        while True:
            opcode, data = ws_read_frame(self.rfile)
            if opcode is None or opcode == 0x8:
                return
            if opcode == 0x1:
                try:
                    msg = json.loads(data.decode())
                except Exception:
                    continue
                op = msg.get("op")
                if op == 2:  # IDENTIFY
                    sys.stderr.write("mock: ws identify\n")
                    self.connection.sendall(ws_frame(0x1, encode_json(READY)))
                    self.connection.sendall(ws_frame(0x1, encode_json(GUILD_CREATE)))
                    for m in MESSAGES:
                        ev = {"op": 0, "t": "MESSAGE_CREATE", "s": 4, "d": m}
                        self.connection.sendall(ws_frame(0x1, encode_json(ev)))
                elif op == 1:  # heartbeat
                    self.connection.sendall(ws_frame(0x1, json.dumps({"op": 11, "d": None})))
            elif opcode == 0x9:  # ping
                self.connection.sendall(ws_frame(0xA, data))

    # put_reaction / delete_reaction: the chip toggle. Answering 204 is what
    # Discord does; the client has already moved its own chip by then, so the
    # point of these routes is the request line the client builds (the emoji
    # arrives percent-encoded in the path).
    def do_PUT(self):
        self.react_request("put")

    def do_DELETE(self):
        self.react_request("delete")

    def react_request(self, how):
        path = self.path.split("?")[0]
        m = re.match(r"^/api/v10/channels/([^/]+)/messages/([^/]+)/reactions/(.+)/@me$",
                     urllib.parse.unquote(path))
        if not m:
            self.send_chunked(404, {"message": "Unknown route", "code": 0})
            return
        sys.stderr.write("mock: reaction %s channel=%s message=%s emoji=%s\n"
                         % (how, m.group(1), m.group(2), m.group(3)))
        self.send_response(204)
        self.send_header("Connection", "close")
        self.end_headers()

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        path = self.path.split("?")[0]

        # Sending a message: /channels/<id>/messages. The client adds the
        # message it gets back to the model (and dedupes the gateway echo), so
        # answering with the created object is what makes "sent" visible.
        if path.startswith("/api/v10/channels/") and path.endswith("/messages"):
            parts = path.split("/")
            cid = parts[4] if len(parts) > 5 else "?"
            content = ""
            try:
                j = json.loads(body.decode("utf-8", "replace"))
                content = j.get("content") or ""
            except Exception:
                # multipart: the text lives in the payload_json part
                m = re.search(r'"content"\s*:\s*"([^"]*)"',
                              body.decode("utf-8", "replace"))
                content = m.group(1) if m else ""
            # A message containing "fail" is refused, so the client's failure
            # path (error line + the text handed back to the composer) can be
            # exercised without a second account.
            if "fail" in content:
                sys.stderr.write("mock: refusing a message in channel=%s\n" % cid)
                self.send_chunked(403, {"message": "Missing Access", "code": 50001})
                return
            has_files = b"Content-Disposition: form-data; name=\"files[" in body
            sys.stderr.write("mock: POST message channel=%s files=%s content=%s\n"
                             % (cid, "yes" if has_files else "no", content))
            self.send_chunked(200, {
                "id": "9001", "channel_id": cid, "content": content,
                "timestamp": "2026-12-07T16:00:00.000000+00:00",
                "author": ME,
            })
            return

        self.send_chunked(404, {"message": "404: Not Found", "code": 0})


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8443)
    ap.add_argument("--cert", required=True)
    ap.add_argument("--key", required=True)
    args = ap.parse_args()
    port = args.port
    PORT[0] = port
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(args.cert, args.key)
    httpd = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
    print("mock discord api on https://localhost:%d" % port, flush=True)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
