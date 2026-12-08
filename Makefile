# Claycord - a native Discord client written in C++ on top of Slint.
#
# The UI is markup (ui/*.slint), compiled to C++ by `slint-compiler` during the
# build; the engine (src/) is plain C++ with no UI dependency.
#
# Two binaries come out of here:
#
#   build/claycord         the client: engine + Slint window
#   build/claycord-engine  the engine with no UI at all, so the checks and the
#                          end-to-end probe run on a machine with no display and
#                          no Slint library
#
# You need the Slint C++ library for the first one. Either unpack the release
# archive and point SLINT_DIR at it, or install it system-wide:
#
#   tar xzf Slint-cpp-1.19.1-Linux-x86_64.tar.gz
#   make SLINT_DIR=$PWD/Slint-cpp-1.19.1-Linux-x86_64
#
# SLINT_DIR is the directory that holds `include/slint` and `lib/libslint_cpp.so`
# (the top directory of the release archive). With it empty, the build looks for
# slint.h and libslint_cpp.so on the normal system paths.

CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra
BUILD    ?= build
BIN      := $(BUILD)/claycord
ENGINE   := $(BUILD)/claycord-engine
GEN      := $(BUILD)/gen
OBJ      := $(BUILD)/obj

SLINT_DIR ?=
SLINT_COMPILER ?= $(if $(SLINT_DIR),$(SLINT_DIR)/bin/slint-compiler,slint-compiler)

ifeq ($(SLINT_DIR),)
SLINT_INC :=
SLINT_LDFLAGS := -lslint_cpp
else
# The release archive keeps the headers in include/slint/ and the generated
# code says #include <slint.h>, so the include directory is the inner one; the
# outer one is kept for distributions that flatten the tree.
SLINT_INC := -I$(SLINT_DIR)/include/slint -I$(SLINT_DIR)/include
SLINT_LDFLAGS := -L$(SLINT_DIR)/lib -lslint_cpp \
                 -Wl,-rpath,$(SLINT_DIR)/lib -Wl,-rpath,'$$ORIGIN'
endif

# OpenSSL: the headers and the libraries do not have to come from the same
# place (a development package usually has both; a distribution that only ships
# the runtime has libssl.so.3 and no .so symlink), so both halves are
# overridable. `make OPENSSL_INC=... OPENSSL_LIBS="-l:libssl.so.3 ..."`.
OPENSSL_DIR ?=
ifeq ($(OPENSSL_DIR),)
OPENSSL_INC ?=
OPENSSL_LIBS ?= -lssl -lcrypto
else
OPENSSL_INC ?= -I$(OPENSSL_DIR)/include
OPENSSL_LIBS ?= -L$(OPENSSL_DIR)/lib -lssl -lcrypto -Wl,-rpath,$(OPENSSL_DIR)/lib
endif

INCLUDES := -Isrc -Isrc/net -Ivendor -Ivendor/cjson -Ivendor/stb $(OPENSSL_INC)
CPPFLAGS += $(INCLUDES) -D_DEFAULT_SOURCE
LDFLAGS  += $(OPENSSL_LIBS) -lpthread -lm -ldl

# Everything the client and the engine checks share.
ENGINE_SRCS := \
    src/state.cpp \
    src/util.cpp \
    src/text.cpp \
    src/prefs.cpp \
    src/profile.cpp \
    src/cache.cpp \
    src/imagecache.cpp \
    src/pngwrite.cpp \
    src/stb_impl.cpp \
    src/cli.cpp \
    src/net/http.cpp \
    src/net/websocket.cpp \
    src/net/json.cpp \
    src/net/discord.cpp \
    vendor/cjson/cJSON.c

APP_SRCS := src/main.cpp src/ui/bridge.cpp

ENGINE_OBJS := $(addprefix $(OBJ)/,$(addsuffix .o,$(ENGINE_SRCS)))
APP_OBJS    := $(addprefix $(OBJ)/,$(addsuffix .o,$(APP_SRCS)))

UI_FILES := $(wildcard ui/*.slint)

all: $(BIN)

# ---- the client ------------------------------------------------------------

$(BIN): $(APP_OBJS) $(ENGINE_OBJS) $(GEN)/app_ui.hpp
	$(CXX) $(CXXFLAGS) -o $@ $(APP_OBJS) $(ENGINE_OBJS) $(SLINT_LDFLAGS) $(LDFLAGS)

# The app objects need the generated header and the Slint headers; the engine
# ones need neither.
$(APP_OBJS): $(GEN)/app_ui.hpp
$(OBJ)/src/main.cpp.o $(OBJ)/src/ui/bridge.cpp.o: CPPFLAGS += -I$(GEN) $(SLINT_INC)

# ---- the engine checks -----------------------------------------------------

$(ENGINE): $(ENGINE_OBJS) $(OBJ)/src/selftest_main.cpp.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS)

self-test: $(ENGINE)
	./$(ENGINE) --self-test

e2e: $(ENGINE) $(BIN)
	BIN=./$(BIN) ENGINE=./$(ENGINE) sh tests/e2e.sh

# ---- markup ----------------------------------------------------------------

# The markup is compiled into a C++ header; every .slint file is an input, so
# editing any of them regenerates it.
$(GEN)/app_ui.hpp: $(UI_FILES)
	@mkdir -p $(GEN)
	$(SLINT_COMPILER) ui/app.slint -o $@

# Runs the Slint compiler and checks every property and callback the bridge
# touches against the C++ it generated: a renamed property fails here, in a
# second, instead of half-way through a build.
check-ui:
	python3 tools/check-ui-api.py

# ---- generic rules ---------------------------------------------------------

$(OBJ)/%.cpp.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -MMD -MP -c $< -o $@

# cJSON is C, and is compiled as C++ here so the whole tree shares one language
# and one set of link-time names.
$(OBJ)/vendor/cjson/cJSON.c.o: vendor/cjson/cJSON.c
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -Wno-unused-parameter -MMD -MP -c $< -o $@

clean:
	rm -rf $(BUILD)

-include $(shell find $(OBJ) -name '*.d' 2>/dev/null)

.PHONY: all self-test e2e check-ui clean
