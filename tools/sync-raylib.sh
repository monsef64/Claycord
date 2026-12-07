#!/usr/bin/env bash
#
# Re-vendor raylib's software-renderer sources into vendor/raylib.
#
#   tools/sync-raylib.sh [TAG]        # TAG defaults to the version in use
#
# Downloads the raylib source tarball from codeload.github.com, copies only the
# files Claycord needs (see vendor/raylib/README.md), then re-applies
# vendor/raylib/software-rgfw.patch. The normal build never runs this script -
# it uses the files committed in vendor/raylib.
#
set -euo pipefail

VERSION="${1:-6.2}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/vendor/raylib"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

echo "==> downloading raylib $VERSION"
curl -fsSL -o "$TMP/raylib.tar.gz" \
    "https://codeload.github.com/raysan5/raylib/tar.gz/refs/tags/$VERSION"
tar xzf "$TMP/raylib.tar.gz" -C "$TMP"
SRC="$TMP/raylib-$VERSION/src"
[ -d "$SRC" ] || { echo "unexpected tarball layout: $SRC" >&2; exit 1; }

echo "==> copying sources"
mkdir -p "$DEST/platforms" "$DEST/external/RGFW"
for f in raylib.h raymath.h rlgl.h config.h rcamera.h rgestures.h \
         rcore.c rshapes.c rtextures.c rtext.c; do
    cp "$SRC/$f" "$DEST/$f"
done
for f in rcore_desktop_rgfw.c rcore_memory.c; do
    cp "$SRC/platforms/$f" "$DEST/platforms/$f"
done
cp "$SRC/external/RGFW/RGFW.h" "$DEST/external/RGFW/RGFW.h"
mkdir -p "$DEST/external/RGFW/deps"
cp "$SRC/external/RGFW/deps/minigamepad.h" "$DEST/external/RGFW/deps/minigamepad.h"
for f in rlsw.h stb_image.h stb_image_write.h stb_truetype.h stb_rect_pack.h \
         stb_image_resize2.h qoi.h stb_perlin.h sinfl.h sdefl.h rprand.h \
         rltexgpu.h dirent.h win32_clipboard.h fix_win32_compatibility.h; do
    cp "$SRC/external/$f" "$DEST/external/$f"
done
cp "$TMP/raylib-$VERSION/LICENSE" "$DEST/LICENSE"

echo "==> applying software-renderer patch"
( cd "$ROOT" && patch -p1 --forward < "$DEST/software-rgfw.patch" )

echo "==> done: vendor/raylib is raylib $VERSION + software-rgfw.patch"
echo "    (update the version string in vendor/raylib/README.md and the Makefile comment if it changed)"
