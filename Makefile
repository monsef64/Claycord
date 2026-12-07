# Claycord - native Discord client (pure C)
#
# Rendering
# ---------
# Claycord runs exclusively on the CPU:
#
#   * Nuklear (vendored, vendor/nuklear) provides the widgets, the layout and
#     the input handling;
#   * Nuklear's raw framebuffer backend (nuklear_rawfb.h) rasterises the
#     command buffer - rounded rectangles, circles, lines, glyph blitting -
#     into a plain pixel array;
#   * platform_x11.c blits that array to a plain Xlib window with XPutImage.
#
# Everything is software: no OpenGL, no GPU driver and no graphics toolkit are
# involved at any point.
#
# Requirements
# ------------
#   - a C11 compiler (gcc or clang) and make
#   - OpenSSL development headers   e.g. sudo apt install libssl-dev
#   - X11 development headers       e.g. sudo apt install libx11-dev
#     (not needed for the headless target)
#
# Build
# -----
#   make              -> ./claycord                 (windowed, X11)
#   make headless     -> ./build/claycord-headless  (no window, renders to RAM)
#   make smoke        -> headless render self-test, writes build/smoke.png
#   make clean

# gcc is used instead of cc: it is guaranteed present in both the Linux build
# environments and the MSYS2 MinGW toolchains used by CI.
CC       ?= gcc
BUILD    ?= build

# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS   ?= -std=c11 -O2 -g -Wall -Wextra -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
# (Windows 32-bit is handled by the native i686 MinGW toolchain, so no flag needed.)
M32 ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

# Application include paths. -Isrc must come first so our config.h wins over any
# other config.h on the include path.
APP_CPPFLAGS := -Isrc -Isrc/net -Ivendor -Ivendor/cjson -Ivendor/nuklear -Ivendor/stb

COMMON_SRC := \
    src/main.c \
    src/ui.c \
    src/theme.c \
    src/nk_app.c \
    src/pixfmt.c \
    src/textfield.c \
    src/nk_impl.c \
    src/stb_impl.c \
    src/util.c \
    src/state.c \
    src/net/http.c \
    src/net/websocket.c \
    src/net/json.c \
    src/net/discord.c \
    vendor/cjson/cJSON.c

# The two binaries differ in their platform file and in CLAYCORD_HEADLESS, which
# main.c uses to decide whether a window is expected; keep their objects apart.
COMMON_OBJ := $(patsubst %.c,$(BUILD)/obj/%.o,$(COMMON_SRC))
COMMON_OBJ_HL := $(patsubst %.c,$(BUILD)/obj-hl/%.o,$(COMMON_SRC))
WINDOW_OBJ := $(BUILD)/obj-win/src/platform_x11.o
HL_OBJ     := $(BUILD)/obj-hl/src/platform_headless.o

BIN    := claycord
BIN_HL := $(BUILD)/claycord-headless

# OpenSSL is required by the network layer (HTTPS + WSS) in both targets.
CRYPTO_LIBS := -lssl -lcrypto

UNAME := $(shell uname -s 2>/dev/null || echo Windows)

ifeq ($(UNAME),Windows)
  WINDOW_LIBS := -lws2_32 -lgdi32
else
  WINDOW_LIBS := -lX11
endif

WINDOW_LDLIBS  := $(CRYPTO_LIBS) $(WINDOW_LIBS) -lpthread -lm
HEADLESS_LIBS  := $(CRYPTO_LIBS) -lpthread -lm

.PHONY: all headless smoke e2e clean

all: $(BIN)

# --------------------------------------------------------------- windowed app
$(BIN): $(COMMON_OBJ) $(WINDOW_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(WINDOW_LDLIBS)

# ---------------------------------------------------------------- headless app
headless: $(BIN_HL)

$(BIN_HL): $(COMMON_OBJ_HL) $(HL_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(HEADLESS_LIBS)

# ------------------------------------------------------------ render self-test
# Renders a few frames of the login screen and dumps a PNG, so CI can prove the
# software rasteriser produced pixels without needing a display.
smoke: $(BIN_HL)
	$(BIN_HL) --width 1280 --height 800 --frames 5 --screenshot $(BUILD)/smoke.png
	@test -s $(BUILD)/smoke.png || { echo "smoke test: no screenshot produced"; exit 1; }
	@echo "smoke test: wrote $(BUILD)/smoke.png"

# ----------------------------------------------------- offline end-to-end test
# Runs the real client against a local Discord stand-in (chunked REST + a
# gateway that sends HELLO with the handshake). Needs python3 and openssl.
e2e: $(BIN_HL)
	@sh tests/e2e.sh

# ------------------------------------------------------------------- objects
$(BUILD)/obj/%.o $(BUILD)/obj-win/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(APP_CPPFLAGS) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/obj-hl/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(APP_CPPFLAGS) $(CPPFLAGS) $(CFLAGS) -DCLAYCORD_HEADLESS -MMD -MP -c $< -o $@

# Third-party single-header code is not warning-clean under -Wall -Wextra; keep
# the noise out of the log without relaxing warnings for Claycord's sources.
THIRD_PARTY_WARN := -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare \
                    -Wno-missing-field-initializers -Wno-unused-variable \
                    -Wno-unused-but-set-variable -Wno-unknown-pragmas

$(BUILD)/obj/src/nk_impl.o $(BUILD)/obj/src/stb_impl.o $(BUILD)/obj/vendor/cjson/cJSON.o \
$(BUILD)/obj-hl/src/nk_impl.o $(BUILD)/obj-hl/src/stb_impl.o \
$(BUILD)/obj-hl/vendor/cjson/cJSON.o: CFLAGS += $(THIRD_PARTY_WARN)

clean:
	rm -rf $(BUILD) $(BIN)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
