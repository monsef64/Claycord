# Claycord - native Discord client (pure C)
#
# Rendering
# ---------
# Claycord runs exclusively on the CPU:
#
#   * Clay (vendored, vendor/clay.h) computes the layout and emits a render
#     command list;
#   * src/render.c turns that list into primitives from src/gfx.c, which
#     rasterises rounded rectangles, borders, clips and glyph masks into a
#     plain RGBA buffer;
#   * src/font.c owns the text: stb_truetype rasterises glyphs into a shared
#     atlas, and - when available - FriBidi orders and HarfBuzz shapes them,
#     so Arabic joins and reads right to left;
#   * platform_x11.c blits that buffer to a plain Xlib window with XPutImage.
#
# No OpenGL, no GPU driver, no widget toolkit.
#
# Requirements
# ------------
#   - a C11 compiler (gcc or clang) and make
#   - OpenSSL development headers   e.g. sudo apt install libssl-dev
#   - X11 development headers       e.g. sudo apt install libx11-dev
#     (not needed for the headless target)
#   - HarfBuzz + FriBidi (optional, but required for Arabic):
#                                   e.g. sudo apt install libharfbuzz-dev libfribidi-dev
#
# Build
# -----
#   make              -> ./claycord                 (windowed, X11)
#   make headless     -> ./build/claycord-headless  (no window, renders to RAM)
#   make HARFBUZZ=0   -> force a build without text shaping
#   make STATIC_HB=1  -> link HarfBuzz/FriBidi statically (release binaries)
#   make smoke        -> headless render self-test, writes build/smoke.png
#   make clean

# gcc is used instead of cc: it is guaranteed present in both the Linux build
# environments and the MSYS2 MinGW toolchains used by CI.
CC       ?= gcc
BUILD    ?= build

# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS   ?= -std=c11 -O2 -g -Wall -Wextra -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
M32 ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

# ------------------------------------------------------- text shaping (HarfBuzz)
# Detected with pkg-config; HARFBUZZ=0 disables it explicitly and HARFBUZZ=1
# makes a missing library a hard error instead of a silent fallback.
HARFBUZZ ?= auto
HB_CFLAGS := $(shell pkg-config --cflags harfbuzz fribidi 2>/dev/null)
HB_LIBS   := $(shell pkg-config --libs harfbuzz fribidi 2>/dev/null)
HB_LIBDIR := $(shell pkg-config --variable=libdir harfbuzz 2>/dev/null)
FB_LIBDIR := $(shell pkg-config --variable=libdir fribidi 2>/dev/null)

ifeq ($(HARFBUZZ),0)
  HB_CFLAGS :=
  HB_LIBS   :=
endif
ifeq ($(HARFBUZZ),1)
  ifeq ($(strip $(HB_LIBS)),)
    $(error HARFBUZZ=1 but pkg-config cannot find harfbuzz and fribidi)
  endif
endif
ifneq ($(strip $(HB_LIBS)),)
  SHAPING_DEFS := -DCLAYCORD_HAVE_HARFBUZZ
endif
ifeq ($(STATIC_HB),1)
  # Release binaries: no libharfbuzz.so.0 / libfribidi.so.0 at run time.
  # The two libraries are pulled from their static archives; whatever they
  # themselves need (freetype, glib, ...) stays dynamic, because those are
  # present on every desktop that has a font stack at all, and bundling a
  # full glib too would be a different project.
  HB_STATIC_DEPS := $(shell pkg-config --libs --static harfbuzz fribidi 2>/dev/null \
                      | tr ' ' '\n' | grep -v -e '^-lharfbuzz$$' -e '^-lfribidi$$' \
                      | tr '\n' ' ')
  HB_LIBS := -L$(HB_LIBDIR) -Wl,-Bstatic -lharfbuzz -L$(FB_LIBDIR) -lfribidi \
             -Wl,-Bdynamic $(HB_STATIC_DEPS) -lm
endif

# Application include paths. -Isrc must come first so our config.h wins over any
# other config.h on the include path.
APP_CPPFLAGS := -Isrc -Isrc/net -Ivendor -Ivendor/cjson -Ivendor/stb \
                $(SHAPING_DEFS) $(HB_CFLAGS)

COMMON_SRC := \
    src/main.c \
    src/ui.c \
    src/markdown.c \
    src/render.c \
    src/font.c \
    src/bidi.c \
    src/prefs.c \
    src/emoji.c \
    src/theme.c \
    src/pixfmt.c \
    src/textfield.c \
    src/imagecache.c \
    src/clay_impl.c \
    src/stb_impl.c \
    src/util.c \
    src/state.c \
    src/profile.c \
    src/cache.c \
    src/pngwrite.c \
    src/net/http.c \
    src/net/websocket.c \
    src/net/json.c \
    src/net/discord.c \
    vendor/cjson/cJSON.c

# The two binaries differ in their platform file and in CLAYCORD_HEADLESS, which
# main.c uses to decide whether a window is expected; keep their objects apart.
# The UI has to be compiled for the backend it will run on: the window build
# gets -DCLAYCORD_GL (no software scaled-picture cache, GPU picture drawing), the
# headless one gets the software rasteriser. So they share no objects either.
COMMON_OBJ := $(patsubst %.c,$(BUILD)/obj-win/%.o,$(COMMON_SRC))
COMMON_OBJ_HL := $(patsubst %.c,$(BUILD)/obj-hl/%.o,$(COMMON_SRC))
WINDOW_OBJ := $(BUILD)/obj-win/src/platform_x11.o $(BUILD)/obj-win/src/gfx_gl.o
HL_OBJ     := $(BUILD)/obj-hl/src/platform_headless.o $(BUILD)/obj-hl/src/gfx.o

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

# The windowed build draws with OpenGL (src/gfx_gl.c): Clay's commands become
# real geometry on the GPU, with multisampling for the edges. There is no
# software fallback - a build without the GL/GLX headers has no window at all,
# and `make` says so instead of producing a client that draws nothing.
# Probe with the real compiler flags and a real link, so a missing 32-bit
# libGL cannot turn into a link error later. `-include` rather than a #include
# line: make would hand the shell a literal backslash-hash.
GL_PROBE := $(shell printf 'int main(void){return 0;}\n' | $(CC) $(CFLAGS) -include GL/glx.h -x c - -lGL -o /dev/null >/dev/null 2>&1 && echo yes)
ifeq ($(GL_PROBE),yes)
  GL_CFLAGS := -DCLAYCORD_GL
  GL_LIBS   := -lGL
else
  GL_CFLAGS :=
endif

WINDOW_LDLIBS  := $(CRYPTO_LIBS) $(WINDOW_LIBS) -lpthread -lm $(HB_LIBS) $(GL_LIBS)
HEADLESS_LIBS  := $(CRYPTO_LIBS) -lpthread -lm $(HB_LIBS)

.PHONY: all headless smoke e2e clean

all: $(BIN)

# --------------------------------------------------------------- windowed app
ifeq ($(GL_PROBE),yes)
$(BIN): $(COMMON_OBJ) $(WINDOW_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(WINDOW_LDLIBS)
else
$(BIN):
	@echo "claycord: the window needs OpenGL and the GL/GLX headers were not found."
	@echo "          Install them (Debian/Ubuntu: libgl1-mesa-dev libglx-dev) and run make again."
	@echo "          The headless binary (make headless) needs none of that."
	@exit 1
endif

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
# Separate rules on purpose: one pattern rule with two peer targets makes make
# warn that the recipe "did not update peer target", and a -j build can then
# build the same object twice.
$(BUILD)/obj-win/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(APP_CPPFLAGS) $(GL_CFLAGS) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/obj-hl/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(APP_CPPFLAGS) $(CPPFLAGS) $(CFLAGS) -DCLAYCORD_HEADLESS -MMD -MP -c $< -o $@

# Third-party code (Clay, cJSON, stb) is not warning-clean under -Wall -Wextra;
# keep the noise out of the log without relaxing warnings for Claycord's own
# sources. src/clay_impl.c and src/stb_impl.c exist only to host the
# implementations, so they inherit this too.
THIRD_PARTY_WARN := -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare \
                    -Wno-missing-field-initializers -Wno-unused-variable \
                    -Wno-unused-but-set-variable -Wno-unknown-pragmas \
                    -Wno-missing-braces -Wno-type-limits

$(BUILD)/obj-win/src/clay_impl.o $(BUILD)/obj-win/src/stb_impl.o \
$(BUILD)/obj-win/vendor/cjson/cJSON.o \
$(BUILD)/obj-hl/src/clay_impl.o $(BUILD)/obj-hl/src/stb_impl.o \
$(BUILD)/obj-hl/vendor/cjson/cJSON.o: CFLAGS += $(THIRD_PARTY_WARN)

clean:
	rm -rf $(BUILD) $(BIN)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
