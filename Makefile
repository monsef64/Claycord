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

# gcc is used instead of cc: it is guaranteed present in both the Linux
# build environments and the MSYS2 MinGW toolchains used by CI.
CC      ?= gcc
# _DEFAULT_SOURCE exposes POSIX APIs (setenv, nanosleep, ...) under strict -std=c11
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -g -D_DEFAULT_SOURCE

# Build a 32-bit binary: `make M32=1`. Adds -m32 to compile + link flags.
# (Windows 32-bit is handled by the native i686 MinGW toolchain, so no flag needed.)
M32     ?=
ifeq ($(M32),1)
  CFLAGS  += -m32
  LDFLAGS += -m32
endif

# raylib dependencies.
#
# When RAYLIB_PREFIX points at a prebuilt raylib release tarball (the layout
# is include/ + lib/libraylib.a and ships no raylib.pc), add the include/lib
# paths and -lraylib directly. Otherwise fall back to pkg-config for a system
# raylib installed in the usual locations.
RAYLIB_PREFIX ?=
ifneq ($(RAYLIB_PREFIX),)
  CPPFLAGS += -I$(RAYLIB_PREFIX)/include
  LDFLAGS  += -L$(RAYLIB_PREFIX)/lib
  # raylib is linked as a *static* archive (libraylib.a). -Wl,-Bstatic forces
  # the linker to pick the .a and never a shared libraylib.so, so the final
  # binary carries raylib (and its bundled GLFW) in-process with no runtime
  # dependency on it. -Wl,-Bdynamic restores normal (dynamic) resolution for
  # the system libraries that follow.
  LDLIBS   += -Wl,-Bstatic -lraylib -Wl,-Bdynamic
else
  RAYLIB_CFLAGS := $(shell pkg-config --cflags raylib 2>/dev/null)
  RAYLIB_LIBS   := $(shell pkg-config --libs   raylib 2>/dev/null)
  CPPFLAGS += $(RAYLIB_CFLAGS)
  LDLIBS   += $(RAYLIB_LIBS)
endif

CPPFLAGS += -Ivendor -Ivendor/cjson -Isrc -Isrc/net
LDLIBS   += -lssl -lcrypto -lpthread -lm

# On Windows (MinGW) OpenSSL's static libs and GLFW's windowing need extra
# system libraries. Detected via uname so it never affects Linux builds.
UNAME := $(shell uname 2>/dev/null || echo Windows)
ifneq (,$(findstring MINGW,$(UNAME)))
  LDLIBS += -lws2_32 -lcrypt32 -lgdi32 -lwinmm -lopengl32 -ladvapi32
else ifeq ($(UNAME),Linux)
  # The prebuilt static raylib ships with its *bundled* GLFW (rglfw) compiled
  # into libraylib.a (USE_EXTERNAL_GLFW=FALSE, X11 backend only). A static
  # archive does not carry its dependencies, so the bundled-GLFW objects'
  # X11/GL/pthread/dl/atomic symbols must be resolved at final link time.
  # Link them explicitly. (With a shared/system raylib these are harmless:
  # --as-needed drops any that are not referenced.)
  LDLIBS += -lGL -ldl -latomic \
            -lX11 -lXrandr -lXcursor -lXinerama -lXi -lXfixes -lXext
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
