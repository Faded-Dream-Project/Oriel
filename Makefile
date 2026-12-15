# Oriel — a fast, dependency-light C library for building X11-first
# (and Wayland) desktop environments, tiling and stacking managers.
#
# Hard dependencies: libc, libX11 (X11 backend core path only).
# Everything else (RandR, Xinerama, Xext SHM, GL/GLX, Xcursor) is
# optional and loaded at runtime via dlopen().
#
# Build options:
#   make                     -> static lib + shared lib + examples + tests
#   make WITH_X11=0          -> build without the X11 backend (no libX11)
#   make DEBUG=1             -> -O0 -g with ASAN/UBSAN
#   make PREFIX=/usr         -> install root (default: /usr/local)
#   make ORIEL_WITH_WAYLAND=0-> drop the from-scratch wayland wire code

CC      ?= cc
AR      ?= ar
CFLAGS  ?= -O2
CFLAGS  += -std=c99 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
           -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc
LDFLAGS ?=
PREFIX  ?= /usr/local
LIBDIR  := $(PREFIX)/lib
INCDIR  := $(PREFIX)/include

VERSION := 0.1.0

# ---- feature toggles -------------------------------------------------------
WITH_X11    ?= 1
WITH_WAYLAND ?= 1

SRC_CORE := src/core/list.c src/core/buffer.c src/core/map.c src/core/log.c \
            src/core/loop.c src/core/util.c src/core/event.c
SRC_RENDER := src/render/software.c src/render/gl_dynapi.c
SRC_WM := src/wm/layout.c src/wm/session.c src/wm/ipc.c src/wm/config.c

SRC_X11 := src/backend/x11/x11.c src/backend/x11/outputs.c src/backend/x11/dyn.c \
           src/backend/x11/window.c src/backend/x11/input.c src/backend/x11/ewmh.c \
           src/backend/x11/font.c
SRC_WAYLAND := src/backend/wayland/wire.c src/backend/wayland/client.c

ifeq ($(WITH_X11),1)
SRC += $(SRC_X11)
CPPFLAGS_X11 := $(shell pkg-config --cflags x11 2>/dev/null)
LDLIBS_X11 := $(shell pkg-config --libs x11 2>/dev/null || echo -lX11)
else
CPPFLAGS_X11 := -DORIEL_WITHOUT_X11
endif

ifeq ($(WITH_WAYLAND),1)
SRC += $(SRC_WAYLAND)
endif

SRC += $(SRC_CORE) $(SRC_RENDER) $(SRC_WM)

ifeq ($(DEBUG),1)
CFLAGS := -O0 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
          -std=c99 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
          -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc
LDFLAGS += -fsanitize=address,undefined
endif

OBJ := $(SRC:.c=.o)
LIB := liboriel.a
SOLIB := liboriel.so
EXAMPLES := examples/oriel-info examples/oriel-bar examples/orion/orion
TESTS := tests/test_core tests/test_layout tests/test_wire

all: $(LIB) $(SOLIB) $(EXAMPLES)

$(LIB): $(OBJ)
	$(AR) rcs $@ $(OBJ)

$(SOLIB): $(SRC)
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(SRC) $(CPPFLAGS_X11) $(LDLIBS_X11) -ldl -lm

%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS_X11) -c -o $@ $<

examples/oriel-info: examples/oriel_info.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel_info.c $(LIB) $(CPPFLAGS_X11) $(LDLIBS_X11) -ldl -lm

examples/oriel-bar: examples/oriel_bar.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel_bar.c $(LIB) $(CPPFLAGS_X11) $(LDLIBS_X11) -ldl -lm

examples/orion/orion: examples/orion/orion.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/orion/orion.c $(LIB) $(CPPFLAGS_X11) $(LDLIBS_X11) -ldl -lm

tests/test_core: tests/test_core.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_core.c $(LIB) -ldl -lm

tests/test_layout: tests/test_layout.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_layout.c $(LIB) -ldl -lm

tests/test_wire: tests/test_wire.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_wire.c $(LIB) -ldl -lm

check: $(TESTS)
	@./tests/test_core && ./tests/test_layout && ./tests/test_wire

check-x11: all check
	@bash tests/e2e_x11.sh

clean:
	rm -f $(OBJ) $(LIB) $(SOLIB) $(EXAMPLES) $(TESTS)
	rm -rf build

install: all
	install -d $(DESTDIR)$(LIBDIR) $(DESTDIR)$(INCDIR)/oriel \
	           $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(PREFIX)/bin
	install -m644 $(LIB) $(SOLIB) $(DESTDIR)$(LIBDIR)/
	cp -r include/oriel $(DESTDIR)$(INCDIR)/
	sed -e "s|@PREFIX@|$(PREFIX)|" -e "s|@VERSION@|$(VERSION)|" \
	    pkgconfig/oriel.pc.in > $(DESTDIR)$(LIBDIR)/pkgconfig/oriel.pc
	install -m755 examples/oriel-info examples/oriel-bar examples/orion/orion \
	        $(DESTDIR)$(PREFIX)/bin/

uninstall:
	rm -rf $(DESTDIR)$(INCDIR)/oriel
	rm -f $(DESTDIR)$(LIBDIR)/liboriel.a $(DESTDIR)$(LIBDIR)/liboriel.so \
	      $(DESTDIR)$(LIBDIR)/pkgconfig/oriel.pc \
	      $(DESTDIR)$(PREFIX)/bin/oriel-info \
	      $(DESTDIR)$(PREFIX)/bin/oriel-bar \
	      $(DESTDIR)$(PREFIX)/bin/orion

.PHONY: all clean install uninstall check check-x11
