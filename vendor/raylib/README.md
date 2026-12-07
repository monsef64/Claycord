# vendor/raylib

A trimmed copy of [raylib](https://github.com/raysan5/raylib) **6.2**, compiled
as part of Claycord's own build so the client always renders through raylib's
**software rasteriser (`rlsw`)** and never through an OpenGL/GPU/GLFW/SDL
backend.

Vendoring is what makes "software renderer only" true at build time: the
prebuilt raylib release binaries are GLFW + OpenGL 3.3 builds, and rlsw is a
compile-time choice (`GRAPHICS_API_OPENGL_SOFTWARE`), not a runtime one.

## What is included

| Path | Why |
| --- | --- |
| `raylib.h`, `config.h`, `rlgl.h`, `raymath.h`, `rcamera.h`, `rgestures.h` | public headers |
| `rcore.c`, `rshapes.c`, `rtextures.c`, `rtext.c` | the modules Claycord uses |
| `platforms/rcore_desktop_rgfw.c` | window backend: RGFW → X11/XWayland (no GLFW, no SDL) |
| `platforms/rcore_memory.c` | headless backend used by `make headless` / `make smoke` |
| `external/rlsw.h` | the software renderer itself |
| `external/RGFW/RGFW.h`, `external/RGFW/deps/minigamepad.h` | bundled windowing library (+ gamepad support it uses) |
| `external/stb_*, qoi.h, rltexgpu.h, stb_perlin.h, sinfl.h, sdefl.h, rprand.h, dirent.h, win32_clipboard.h, fix_win32_compatibility.h` | dependencies of the modules above |
| `LICENSE` | raylib's zlib/libpng licence |

Audio (`raudio.c` + miniaudio) and 3D models (`rmodels.c` + m3d/cgltf) are left
out: Claycord uses neither, and together they are ~5 MB of third-party code.
The Makefile therefore builds with `-DSUPPORT_MODULE_RAUDIO=0
-DSUPPORT_MODULE_RMODELS=0`.

## Local change: `software-rgfw.patch`

Every other raylib file is byte-for-byte upstream 6.2.
`platforms/rcore_desktop_rgfw.c` carries one small patch (see
`software-rgfw.patch`) that matters a lot for this project:

> raylib's RGFW backend unconditionally builds RGFW with its OpenGL backend and
> creates a GLX context – even when `GRAPHICS_API_OPENGL_SOFTWARE` is
> selected. That pulls in `libGL`/Mesa and fails on machines without a GL
> driver, which defeats the purpose of software rendering.

The patch compiles RGFW without `RGFW_OPENGL` in software mode, guards the
handful of GL-only call sites (`swapInterval`, GL hints/AA, `makeCurrent`,
`rlLoadExtensions`) and drops the `RGFW_windowOpenGL` flag at window creation
(with that flag RGFW delegates window creation to a GL context that no longer
exists, so it would never create the window). rlsw then presents its CPU
framebuffer through an RGFW surface (`RGFW_window_blitSurface`), so the
resulting binary has **no GL symbols at all** – `ldd` shows only
libX11/libXrandr/libXi/libXcursor, libssl and libc.

## Refreshing

```sh
tools/sync-raylib.sh 6.2      # re-download + re-apply the patch
```

The script needs `curl`, `tar` and `patch`, and it is not used by the normal
build: `make` always uses the files committed here.
