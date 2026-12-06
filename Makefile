# Claycord - native Discord client (pure C)
#
# Requirements to build:
#   - A C11 compiler (gcc or clang)
#   - raylib (development)        e.g. sudo apt install libraylib-dev
#   - OpenSSL development headers  e.g. sudo apt install libssl-dev
#   - pkg-config, pthreads
#
# Build:
#   make                 -> builds ./claycord
#   make RAYLIB_PREFIX=/path/to/raylib   # if raylib is installed in a prefix
#
# raylib is resolved through pkg-config, which automatically provides the
# correct -I/-L flags and every transitive link dependency (X11, OpenGL, ...)
# on every platform. Set RAYLIB_PREFIX to point pkg-config at a raylib
# installed in a non-standard location (used by CI).

CC      ?= cc
# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -g -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
# (Windows 32-bit is handled by the native i686 MinGW toolchain, so no flag needed.)
M32     ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

RAYLIB_PREFIX ?=
ifneq ($(RAYLIB_PREFIX),)
  CPPFLAGS += -I$(RAYLIB_PREFIX)/include
  export PKG_CONFIG_PATH := $(RAYLIB_PREFIX)/lib/pkgconfig:$(PKG_CONFIG_PATH)
endif

# --static pulls in raylib's private/transitive libs (X11, OpenGL, ...)
# which are required to link against the static raylib.
RAYLIB_CFLAGS := $(shell pkg-config --cflags --static raylib 2>/dev/null)
RAYLIB_LIBS   := $(shell pkg-config --libs   --static raylib 2>/dev/null)

CPPFLAGS += $(RAYLIB_CFLAGS) -Ivendor -Ivendor/cjson -Isrc -Isrc/net
LDLIBS   += $(RAYLIB_LIBS) -lssl -lcrypto -lpthread -lm

# On Windows (MinGW) OpenSSL's static libs and GLFW's windowing need extra
# system libraries. Detected via uname so it never affects Linux builds.
UNAME := $(shell uname 2>/dev/null || echo Windows)
ifneq (,$(findstring MINGW,$(UNAME)))
  LDLIBS += -lws2_32 -lcrypt32 -lgdi32 -lwinmm -lopengl32 -ladvapi32
endif

SRC := \
    src/main.c \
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

OBJ := $(SRC:.c=.o)
BIN := claycord

.PHONY: all software clean

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

# `make software` is a build-time alias: the software renderer is selected at
# runtime via --software. This target just makes the intent explicit.
software: $(BIN)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(BIN)
