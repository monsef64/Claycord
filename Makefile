# Claycord - native Discord client (pure C)
#
# Requirements to build:
#   - A C11 compiler (gcc or clang)
#   - SDL2 development library   e.g. sudo apt install libsdl2-dev libsdl2-ttf-dev
#   - OpenSSL development headers e.g. sudo apt install libssl-dev
#   - pkg-config, pthreads
#
# Build:
#   make                  -> builds ./claycord
#   make SDL_PREFIX=/path  # if SDL2 is installed in a non-standard prefix
#
# SDL2 (windowing + 2D rendering) and SDL2_ttf (TrueType text) are resolved
# through pkg-config, which automatically provides the correct -I/-L flags and
# every transitive link dependency (X11, ...) on Linux. Clay provides the
# layout engine only. Set SDL_PREFIX to point pkg-config at an SDL2
# installation in a non-standard location.

# gcc is used instead of cc: it is guaranteed present in the Linux build
# environments used by CI.
CC      ?= gcc
# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -g -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
M32     ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

# SDL2 dependencies (windowing, 2D render, TrueType text).
#
# SDL_PREFIX is optional; when set it is prepended to PKG_CONFIG_PATH so
# pkg-config can find SDL2 installed outside the default location.
#
# sdl2 is resolved via pkg-config when available (it supplies the include
# paths and transitive X11 deps). SDL2_ttf is always linked directly
# (-lSDL2_ttf): its dev package does not always ship a pkg-config .pc file,
# and a combined "sdl2 sdl2_ttf" query fails all-or-nothing, linking no SDL
# libraries at all. If sdl2.pc is unavailable (pkg-config missing or the
# package does not ship it), fall back to hardcoded flags for a standard
# system install.
ifneq ($(SDL_PREFIX),)
  export PKG_CONFIG_PATH := $(SDL_PREFIX)/lib/pkgconfig:$(PKG_CONFIG_PATH)
endif
SDL_PKG_CFLAGS := $(shell pkg-config --cflags sdl2 2>/dev/null)
SDL_PKG_LIBS   := $(shell pkg-config --libs   sdl2 2>/dev/null)
ifeq ($(strip $(SDL_PKG_LIBS)),)
  SDL_CFLAGS := -I/usr/include/SDL2
  SDL_LIBS   := -lSDL2 -lSDL2_ttf
else
  SDL_CFLAGS := $(SDL_PKG_CFLAGS)
  SDL_LIBS   := $(SDL_PKG_LIBS) -lSDL2_ttf
endif
CPPFLAGS += $(SDL_CFLAGS)
LDLIBS   += $(SDL_LIBS)

CPPFLAGS += -Ivendor -Ivendor/cjson -Isrc -Isrc/net
LDLIBS   += -lssl -lcrypto -lpthread -lm

UNAME := $(shell uname 2>/dev/null || echo Windows)
ifneq (,$(findstring MINGW,$(UNAME)))
  LDLIBS += -lws2_32 -lcrypt32 -lgdi32 -lwinmm -ladvapi32
endif

SRC := \\
    src/main.c \\
    src/util.c \\
    src/state.c \\
    src/ui.c \\
    src/clay_impl.c \\
    src/clay_renderer.c \\
    src/net/http.c \\
    src/net/websocket.c \\
    src/net/json.c \\
    src/net/discord.c \\
    vendor/cjson/cJSON.c

OBJ := $(SRC:.c=.o)
BIN := claycord

.PHONY: all software clean

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

# `make software` is a build-time alias: the software renderer is selected at
# runtime. This target just makes the intent explicit.
software: $(BIN)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(BIN)
