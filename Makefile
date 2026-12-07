# Claycord - native Discord client (pure C)
#
# Rendering
# ---------
# Claycord runs *only* on raylib's software renderer (rlsw), the CPU
# rasteriser that ships with raylib 6.x. raylib itself is vendored under
# vendor/raylib and compiled as part of this build with
#
#     GRAPHICS_API_OPENGL_SOFTWARE
#
# so no OpenGL driver, GPU, Mesa/llvmpipe, GLFW or SDL library is involved at
# any point. The window is opened through raylib's bundled RGFW backend
# (PLATFORM_DESKTOP_RGFW), which talks to X11/XWayland directly and blits the
# software framebuffer straight into the window surface.
#
# Requirements
# ------------
#   - a C11 compiler (gcc or clang) and make
#   - OpenSSL development headers   e.g. sudo apt install libssl-dev
#   - X11 development headers        e.g. sudo apt install libx11-dev \
#                                          libxrandr-dev libxi-dev \
#                                          libxcursor-dev
#
# Build
# -----
#   make              -> ./claycord               (windowed, software renderer)
#   make headless     -> ./build/claycord-headless (no window, renders to RAM)
#   make smoke        -> headless render self-test, writes build/smoke.png
#   make clean

# gcc is used instead of cc: it is guaranteed present in both the Linux build
# environments and the MSYS2 MinGW toolchains used by CI.
CC       ?= gcc
BUILD    ?= build
RAYLIB   := vendor/raylib

# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS   ?= -std=c11 -O2 -g -Wall -Wextra -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
# (Windows 32-bit is handled by the native i686 MinGW toolchain, so no flag needed.)
M32 ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

# Application include paths.
# NOTE: -Isrc must precede -I$(RAYLIB); raylib ships its own config.h and our
# own src/config.h has to win for "#include "config.h"".
APP_CPPFLAGS := -Ivendor -Ivendor/cjson -Isrc -Isrc/net -I$(RAYLIB)

# raylib build configuration: software rasteriser only, window backend RGFW
# (no GLFW, no SDL), audio and 3D-model modules disabled (Claycord uses
# neither and they drag in large third-party dependencies).
RAYLIB_DEFS := \
    -DGRAPHICS_API_OPENGL_SOFTWARE \
    -DSUPPORT_MODULE_RAUDIO=0 \
    -DSUPPORT_MODULE_RMODELS=0

# Third-party code is not warning-clean under -Wall -Wextra; keep the noise out
# of the build log without hiding anything in Claycord's own sources.
RAYLIB_CFLAGS := $(filter-out -Werror,$(CFLAGS)) -Wno-unused-parameter \
                 -Wno-missing-field-initializers -Wno-sign-compare \
                 -Wno-unused-variable -Wno-unused-but-set-variable \
                 -Wno-unused-function

RAYLIB_SRC := rcore.c rshapes.c rtextures.c rtext.c

UNAME := $(shell uname 2>/dev/null || echo Windows)

ifeq ($(UNAME),Linux)
  DESKTOP_DEFS  := -DPLATFORM_DESKTOP_RGFW -DRGFW_X11 -DRGFW_UNIX
  DESKTOP_LIBS  := -lX11 -lXrandr -lXi -lXcursor -ldl -lpthread -lm
else ifneq (,$(findstring MINGW,$(UNAME)))
  # Windows: RGFW handles the window itself (GDI + winmm); no OpenGL needed.
  DESKTOP_DEFS  := -DPLATFORM_DESKTOP_RGFW
  DESKTOP_LIBS  := -lgdi32 -lwinmm -lshell32 -luser32 -lws2_32
else
  # macOS: RGFW uses Cocoa; the software framebuffer is blitted via a surface.
  DESKTOP_DEFS  := -DPLATFORM_DESKTOP_RGFW
  DESKTOP_LIBS  := -framework Cocoa -framework IOKit -framework CoreVideo \
                   -framework QuartzCore
endif

# Headless target: raylib's "memory" platform (no window at all).
HEADLESS_DEFS := -DPLATFORM_MEMORY

APP_SRC := \
    src/main.c \
    src/renderer.c \
    src/util.c \
    src/state.c \
    src/ui.c \
    src/clay_impl.c \
    src/clay_renderer.c \
    src/net/http.c \
    src/net/websocket.c \
    src/net/json.c \
    src/net/discord.c \
    vendor/cjson/cJSON.c

APP_OBJ      := $(patsubst %.c,$(BUILD)/app/%.o,$(APP_SRC))
RL_OBJ       := $(patsubst %.c,$(BUILD)/raylib/%.o,$(RAYLIB_SRC))
RL_OBJ_HL    := $(patsubst %.c,$(BUILD)/raylib-headless/%.o,$(RAYLIB_SRC))

BIN      := claycord
BIN_HL   := $(BUILD)/claycord-headless

# OpenSSL is required by the network layer (HTTPS + WSS) in both targets.
CRYPTO_LIBS := -lssl -lcrypto

LDLIBS        := $(CRYPTO_LIBS) $(DESKTOP_LIBS)
HEADLESS_LIBS := $(CRYPTO_LIBS) -lpthread -lm

.PHONY: all headless smoke clean

all: $(BIN)

# --------------------------------------------------------------- windowed app
$(BIN): $(APP_OBJ) $(RL_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# ---------------------------------------------------------------- headless app
headless: $(BIN_HL)

$(BIN_HL): $(APP_OBJ) $(RL_OBJ_HL)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(HEADLESS_LIBS)

# ------------------------------------------------------- render self-test
# Renders a handful of frames of the login screen with rlsw and dumps a PNG.
# Used by CI to prove that the software renderer actually produces pixels.
smoke: $(BIN_HL)
	$(BIN_HL) --width 1280 --height 800 --frames 5 --screenshot $(BUILD)/smoke.png
	@test -s $(BUILD)/smoke.png || { echo "smoke test: no screenshot produced"; exit 1; }
	@echo "smoke test: wrote $(BUILD)/smoke.png"

# ------------------------------------------------------------------- objects
# Clay's single-header implementation and cJSON are third-party code: keep their
# warnings out of the log without relaxing warnings for Claycord's own sources.
$(BUILD)/app/src/clay_impl.o: CFLAGS += -Wno-unused-parameter -Wno-unused-variable \
    -Wno-sign-compare -Wno-missing-field-initializers -Wno-unknown-pragmas
$(BUILD)/app/vendor/cjson/cJSON.o: CFLAGS += -Wno-unused-parameter -Wno-sign-compare

$(BUILD)/app/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(APP_CPPFLAGS) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

# raylib sources are compiled from inside vendor/raylib: rlsw.h re-includes
# itself through __FILE__, and the platform files use paths relative to that
# directory.
$(BUILD)/raylib/%.o: $(RAYLIB)/%.c
	@mkdir -p $(dir $@)
	cd $(RAYLIB) && $(CC) -I. $(CPPFLAGS) $(RAYLIB_CFLAGS) $(RAYLIB_DEFS) $(DESKTOP_DEFS) \
	    -MMD -MP -MF $(abspath $(@:.o=.d)) -c $*.c -o $(abspath $@)

$(BUILD)/raylib-headless/%.o: $(RAYLIB)/%.c
	@mkdir -p $(dir $@)
	cd $(RAYLIB) && $(CC) -I. $(CPPFLAGS) $(RAYLIB_CFLAGS) $(RAYLIB_DEFS) $(HEADLESS_DEFS) \
	    -MMD -MP -MF $(abspath $(@:.o=.d)) -c $*.c -o $(abspath $@)

clean:
	rm -rf $(BUILD) $(BIN)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
