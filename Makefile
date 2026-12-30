# WakaWaka — pure C99 build. `make` builds ./waka; `make test` runs the test suite.
# Windows: use build.bat (MSVC) or `make CC=x86_64-w64-mingw32-gcc EXE=.exe` (MinGW).
# Android: make CC=$NDK/toolchains/llvm/prebuilt/<host>/bin/aarch64-linux-android24-clang   (or build in Termux with plain `make`)
CC      ?= cc
EXE     ?=
OPT     ?= -O2
CFLAGS  ?= $(OPT) -std=c99 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter
SRC     := $(filter-out src/libwaka.c,$(wildcard src/*.c))
OBJ     := $(SRC:src/%.c=build/%.o)
UNAME_S := $(shell uname -s 2>/dev/null)

ifeq ($(EXE),.exe)
  LIBS ?= -lws2_32 -lbcrypt -lshell32 -static
else ifeq ($(UNAME_S),Darwin)
  LIBS ?= -lm -lpthread
else ifneq (,$(findstring android,$(CC)))
  LIBS ?= -lm -ldl
else
  LIBS ?= -lm -lpthread -ldl
endif

all: waka$(EXE)

# ── embeddable library: build/libwaka.a + a shared library exporting only libwaka.h ──
LIBSRC  := $(filter-out src/main.c,$(wildcard src/*.c))
LIBOBJ  := $(LIBSRC:src/%.c=build/lib/%.o)
ifeq ($(UNAME_S),Darwin)
  SHLIB ?= libwaka.dylib
  SHFLAGS ?= -dynamiclib -install_name @rpath/libwaka.dylib
else ifeq ($(EXE),.exe)
  SHLIB ?= waka.dll
  SHFLAGS ?= -shared
else
  SHLIB ?= libwaka.so
  SHFLAGS ?= -shared -Wl,-soname,libwaka.so
endif
AR ?= ar

lib: build/libwaka.a build/$(SHLIB)

build/libwaka.a: $(LIBOBJ)
	rm -f $@
	$(AR) rcs $@ $(LIBOBJ)

build/$(SHLIB): $(LIBOBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) $(SHFLAGS) -o $@ $(LIBOBJ) $(LIBS)

build/lib/%.o: src/%.c src/waka.h src/plat.h src/libwaka.h | build/lib
	$(CC) $(CFLAGS) -DWAKA_LIBRARY -fPIC -fvisibility=hidden -Isrc -c $< -o $@

build/lib:
	mkdir -p build/lib

# C test of the embedding API (links the static library)
build/embed_test$(EXE): tests/embed_test.c build/libwaka.a
	$(CC) $(CFLAGS) -Isrc -o $@ tests/embed_test.c build/libwaka.a $(LIBS)

test-lib: build/embed_test$(EXE)
	./build/embed_test$(EXE)

waka$(EXE): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LIBS)

build/%.o: src/%.c src/waka.h src/plat.h | build
	$(CC) $(CFLAGS) -Isrc -c $< -o $@

build:
	mkdir -p build

test: waka$(EXE)
	bash tests/run_tests.sh ./waka$(EXE)

# GC/memory torture: sanitizers plus a collection every few allocations
test-asan:
	$(MAKE) clean
	$(MAKE) OPT="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" LDFLAGS="-fsanitize=address,undefined"
	WAKA_GC_STRESS=3 ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=0 bash tests/run_tests.sh ./waka$(EXE)

install: waka$(EXE)

	install -m 755 waka$(EXE) $(DESTDIR)$(PREFIX)/bin/waka$(EXE)

PREFIX ?= /usr/local

clean:
	rm -rf build waka waka.exe

.PHONY: all lib test test-lib test-asan install clean
