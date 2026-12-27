# Oriel — a fast, dependency-light C library for building X11-first
# (and Wayland) desktop environments, tiling and stacking managers.
#
# Build-time dependencies (keep this list SHORT — that is the product):
#   always:      libc, a C99 compiler
#   WITH_X11=1:  libX11, plus the *headers* of libXrandr/libXinerama/libXext
#                (types only — the libraries stay runtime-dlopen'd)
#   WITH_GL=1:   headers of libGL (mesa/glvnd); libGL itself is dlopen'd
#   WITH_WAYLAND=1: libwayland-client + libwayland-server (headers + link)
#   font path:   libXft headers (runtime-dlopen'd library)
#
# Everything probes automatically; override with =0/=1 if a dev package
# is missing on the build machine.
#
# Build options:
#   make                     -> static lib + shared lib + examples
#   make check               -> unit tests (no display needed)
#   make check-x11           -> + E2E: orion under Xvfb managing a client
#   make WITH_X11=0          -> no X11 backend (no libX11)
#   make WITH_WAYLAND=0      -> no Wayland support
#   make WITH_GL=0           -> software rendering only
#   make DEBUG=1             -> -O0 -g with ASAN/UBSAN
#   make PREFIX=/usr         -> install root (default: /usr/local)
#
# Dev-header fallback for this sandbox: 3rd/devshim provides the headers
# of libwayland/libGL/libXrandr/libXinerama when the system dev packages
# are absent.  It is NOT needed on a normal system.

CC      ?= cc
AR      ?= ar
LDFLAGS ?=
ifeq ($(DEBUG),1)
CFLAGS  ?= -O0 -g
CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
else
CFLAGS  ?= -O2
endif
CFLAGS  += -std=c99 -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
           -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc -MMD -MP
# Extra flags from CI (e.g. -Werror, coverage) append AFTER the
# defaults, so they cannot be lost and cannot drop the baseline.
# DEBUG=1 adds the sanitizers to this same pipeline (never overwrites it).
EXTRA_CFLAGS ?=
CFLAGS  += $(EXTRA_CFLAGS)
PREFIX  ?= /usr/local
LIBDIR  := $(PREFIX)/lib
INCDIR  := $(PREFIX)/include

VERSION := 0.6.0

# ---- devshim (sandbox header fallback; no-op when system dev pkgs exist) --
DEVSHIM := 3rd/devshim
PC_SYS  := $(shell pkg-config --exists wayland-client 2>/dev/null && echo sys || echo shim)

# Minimum libwayland (Roadmap Phase 0): 1.22 is the reference-tested
# floor (Ubuntu 24.04).  wl_shm_buffer_begin_access needs 1.16; the ABI
# gate (tests/check_wayland_abi.sh) keeps the referenced symbols inside
# the 1.22 set.  Older toolchains fail here with a clear error.
WAYLAND_MIN := 1.22
ifeq ($(WITH_WAYLAND),$(filter $(WITH_WAYLAND),1 auto))
WL_VER_OK := $(shell pkg-config --atleast-version=$(WAYLAND_MIN) wayland-client 2>/dev/null && echo 1)
ifeq ($(PC_SYS),sys)
ifneq ($(WL_VER_OK),1)
$(error system libwayland too old: need >= $(WAYLAND_MIN) ($(shell pkg-config --modversion wayland-client 2>/dev/null || echo none) found); install libwayland-dev >= $(WAYLAND_MIN))
endif
endif
endif

# ---- fresh-clone devshim bootstrap ------------------------------------------
# The shim's .so files are gitignored SYMLINKS into the system runtime
# libraries (hand-made in the original sandbox).  A fresh clone has the
# headers and .pc files but no .so, so links fail with
# "cannot find -lwayland-client".  Recreate them automatically -- only
# when the system dev packages are missing (PC_SYS=shim) and the
# runtime library actually exists on this machine.
$(DEVSHIM)/lib/%.so:
	@mkdir -p $(DEVSHIM)/lib
	@set -e; for d in /usr/lib/x86_64-linux-gnu /usr/lib64 /usr/lib /usr/local/lib; do \
		for t in $$d/$*.so.*; do \
			[ -e "$$t" ] || continue; \
			ln -sfn "$$t" "$@"; \
			echo "devshim: $@ -> $$t (fresh-clone bootstrap)"; \
			exit 0; \
		done; \
	done; \
	echo "devshim: no system $*.so.* found; install the dev package"; exit 1

# ---- feature probes ---------------------------------------------------------
# pkg-config --exists on the system first; fall back to the shim's .pc files.
probe = $(shell PKG_CONFIG_PATH=$(DEVSHIM)/lib/pkgconfig pkg-config --exists $(1) 2>/dev/null && echo 1 || echo 0)

WITH_X11     ?= 1
WITH_WAYLAND ?= $(call probe,wayland-client)
WITH_GL      ?= $(call probe,gl)
WITH_XFT     ?= $(call probe,xft)

PC_PATH_USE  := $(shell pkg-config --exists wayland-client gl xft 2>/dev/null || echo "$(DEVSHIM)/lib/pkgconfig")
export PKG_CONFIG_PATH := $(PC_PATH_USE)$(if $(PKG_CONFIG_PATH),:$(PKG_CONFIG_PATH),)

SRC_CORE := src/core/list.c src/core/signal.c src/core/buffer.c src/core/map.c \
            src/core/log.c src/core/loop.c src/core/util.c src/core/event.c
SRC_RENDER := src/render/software.c src/render/font.c
SRC_WM := src/wm/layout.c src/wm/session.c src/wm/ipc.c src/wm/config.c \
           src/wm/drag.c src/wm/notify.c src/wm/seat.c src/wm/roles.c

SRC_X11 := src/backend/x11/x11.c src/backend/x11/outputs.c src/backend/x11/dyn.c \
           src/backend/x11/window.c src/backend/x11/input.c src/backend/x11/ewmh.c \
           src/backend/x11/font.c src/backend/x11/session_glue.c \
           src/backend/x11/interactive.c src/backend/x11/keys.c \
           src/backend/x11/xcursor.c src/backend/x11/decor.c src/backend/x11/tray.c \
           src/backend/x11/dnd.c src/backend/x11/clip.c src/backend/x11/capture.c
SRC_WAYLAND := src/backend/wayland/wire.c src/backend/wayland/client.c \
               src/backend/wayland/xdg_shell_protocol.c \
               src/backend/wayland/layer_shell_protocol.c \
               src/backend/wayland/server_layer.c \
               src/backend/wayland/shm.c \
               src/backend/wayland/seat.c \
               src/backend/wayland/window.c \
               src/backend/wayland/pointer_constraints_protocol.c \
               src/backend/wayland/relative_pointer_protocol.c \
               src/backend/wayland/screencopy.c \
               src/backend/wayland/screencopy_protocol.c \
               src/backend/wayland/server.c \
               src/backend/wayland/server_xdg.c \
               src/backend/wayland/server_input.c \
               src/backend/wayland/server_glue.c \
               src/backend/wayland/server_nested.c \
               src/backend/wayland/server_subsurface.c \
               src/backend/wayland/server_inputdev.c \
               src/backend/wayland/server_egl.c

CPPFLAGS_EXTRA :=
LDLIBS_EXTRA := -ldl -lm

ifeq ($(WITH_X11),1)
SRC += $(SRC_X11)
CPPFLAGS_EXTRA += $(shell pkg-config --cflags x11 xrandr xinerama xext 2>/dev/null)
CPPFLAGS_EXTRA += $(shell pkg-config --cflags xft 2>/dev/null)
# Header-only at link time; libraries load at runtime.
LDLIBS_EXTRA += $(shell pkg-config --libs x11 2>/dev/null || echo -lX11)
else
CPPFLAGS_EXTRA += -DORIEL_WITHOUT_X11
endif

ifeq ($(WITH_GL),1)
SRC += src/render/gl_dynapi.c
CPPFLAGS_EXTRA += $(shell pkg-config --cflags gl 2>/dev/null)
# libGL stays runtime-dlopen'd: no -lGL here.
endif

ifeq ($(WITH_WAYLAND),1)
SRC += $(SRC_WAYLAND)
CPPFLAGS_EXTRA += $(shell pkg-config --cflags wayland-client 2>/dev/null)
LDLIBS_EXTRA += $(shell pkg-config --libs wayland-client 2>/dev/null || echo -lwayland-client)
# v0.4 compositor: libwayland-server is the server-side half of the
# known-good wire library (same ABI discipline as the client half).
CPPFLAGS_EXTRA += $(shell pkg-config --cflags wayland-server 2>/dev/null || PKG_CONFIG_PATH=3rd/devshim/lib/pkgconfig pkg-config --cflags wayland-server 2>/dev/null)
LDLIBS_EXTRA += $(shell pkg-config --libs wayland-server 2>/dev/null || PKG_CONFIG_PATH=3rd/devshim/lib/pkgconfig pkg-config --libs wayland-server 2>/dev/null || echo -lwayland-server)
endif

SRC += $(SRC_CORE) $(SRC_RENDER) $(SRC_WM)

OBJ := $(SRC:.c=.o)
LIB := liboriel.a
SOLIB := liboriel.so

# Fresh-clone devshim bootstrap (see the pattern rule below): the
# gitignored .so symlinks must exist before anything links against
# the shim's .pc files.
ifeq ($(PC_SYS),shim)
SHIM_SOS := $(patsubst %,$(DEVSHIM)/lib/%.so,libwayland-client libwayland-server libGL libXrandr libXinerama)
$(LIB) $(SOLIB): $(SHIM_SOS)
endif
EXAMPLES := examples/oriel-info examples/oriel-bar examples/orion/orion \
            examples/oriel-shot/oriel-shot examples/oriel-bar-wl \
            examples/custom-layout \
            examples/orion-wl/orion-wl examples/desktop/eos
TOOLS := tools/oriel-remote tools/oriel-bench
ifneq ($(WITH_WAYLAND),0)
TOOLS += tools/oriel-fuzz
endif
TESTS := tests/test_core tests/test_layout tests/test_wire tests/test_interactive tests/test_comp
X11_TEST_BINS :=
ifeq ($(WITH_X11),1)
X11_TEST_BINS += tests/xmapws tests/x11reent tests/xfonttest tests/xdndlibtest \
                 tests/xtestwin tests/xtraywin tests/xdndsource tests/xclipclient \
                 tests/selowner tests/mapstate
ifeq ($(WITH_GL),1)
X11_TEST_BINS += tests/test_gpu
endif
endif

# ---- sanitizer build (Roadmap Phase 0: the buffer-destroy regression and
# the rest of test_comp run under ASan+UBSan as part of 'make check') ----
# Parallel object tree under build/asan/ so the normal objects stay
# unsanitized; -MMD dependency files make it incremental.
ASAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_SRC := $(SRC_CORE) $(SRC_RENDER) $(SRC_WM)
ifeq ($(WITH_X11),1)
ASAN_SRC += $(SRC_X11)
ifeq ($(WITH_GL),1)
ASAN_SRC += src/render/gl_dynapi.c
endif
endif
ifeq ($(WITH_WAYLAND),1)
ASAN_SRC += $(SRC_WAYLAND)
endif
ASAN_OBJ := $(patsubst %.c,build/asan/%.o,$(ASAN_SRC))
ASAN_DEP := $(ASAN_OBJ:.o=.d)

build/asan/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) $(CPPFLAGS_EXTRA) -o $@ -c $<

tests/test_core_asan: tests/test_core.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ tests/test_core.c $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/test_comp_asan: tests/test_comp.c $(ASAN_OBJ) tests/fakeli/libinput.so.10
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -Isrc/backend/wayland -o $@ 	      tests/test_comp.c $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

-include $(ASAN_DEP)
# test_gpu needs a live X server; built always, run under Xvfb in check-x11.
GPU_TEST := tests/test_gpu
# Wayland E2E helpers (need a live compositor; run in e2e_wayland.sh).
WL_TOOLS := tests/wl_ls_globals tests/wl_smoke tests/wl_shot tests/wl_rawreq

all: $(LIB) $(SOLIB) $(EXAMPLES) $(TOOLS) $(WL_TOOLS) $(X11_TEST_BINS) \
     tests/ipc_ping

$(LIB): $(OBJ)
	$(AR) rcs $@ $(OBJ)

ORIEL_SONAME := liboriel.so.0
ORIEL_SO_VERSION := 0.8.0

# The shared object: real file liboriel.so.0.8.0, soname link
# liboriel.so.0 (what embedders record), dev link liboriel.so.
# Exports are governed by liboriel.map (public ABI only).
liboriel.so: $(SRC) liboriel.map
	# -g: the DWARF feeds the ABI signature/layout gate
	# (tools/abi_dwarf_dump.py); stripping is a packaging step.
	$(CC) $(CFLAGS) -g -fPIC -shared \
	    -Wl,-soname,$(ORIEL_SONAME) \
	    -Wl,--version-script=liboriel.map \
	    -o liboriel.so.$(ORIEL_SO_VERSION) $(SRC) \
	    $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)
	ln -sf liboriel.so.$(ORIEL_SO_VERSION) $(ORIEL_SONAME)
	ln -sf liboriel.so.$(ORIEL_SO_VERSION) $@

$(ORIEL_SONAME): liboriel.so

%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS_EXTRA) -c -o $@ $<

# Header dependency files generated by -MMD -MP (incremental builds
# recompile everything affected by a header change).
-include $(OBJ:.o=.d)

examples/oriel-info: examples/oriel_info.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel_info.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/oriel-bar: examples/oriel_bar.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel_bar.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/custom-layout: examples/custom_layout.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/custom_layout.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/oriel-bar-wl: examples/oriel_bar_wl.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel_bar_wl.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/orion-wl/orion-wl: examples/orion-wl/orion_wl.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/orion-wl/orion_wl.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/test_comp: tests/test_comp.c $(LIB) tests/fakeli/libinput.so.10
	$(CC) $(CFLAGS) -Isrc/backend/wayland -o $@ tests/test_comp.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# Roadmap Phase 0: the E2E scripts drive the IPC through this helper;
# it must build with 'all' (it used to exist only as a source file).
tests/ipc_ping: tests/ipc_ping.c
	$(CC) $(CFLAGS) -o $@ tests/ipc_ping.c $(LDLIBS_EXTRA)

examples/orion/orion: examples/orion/orion.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/orion/orion.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/oriel-shot/oriel-shot: examples/oriel-shot/oriel_shot.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/oriel-shot/oriel_shot.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tools/oriel-remote: tools/oriel-remote.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tools/oriel-remote.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tools/oriel-fuzz: tools/oriel-fuzz.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tools/oriel-fuzz.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/test_core: tests/test_core.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_core.c $(LIB) $(LDLIBS_EXTRA)

tests/test_layout: tests/test_layout.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_layout.c $(LIB) $(LDLIBS_EXTRA)

tests/test_wire: tests/test_wire.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_wire.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/test_interactive: tests/test_interactive.c $(LIB) tests/fakesys/libsystemd.so.0 tests/fakevt/fake_vt.so
	$(CC) $(CFLAGS) -o $@ tests/test_interactive.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/xmapws: tests/xmapws.c $(LIB)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/xmapws.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/x11reent: tests/x11reent.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/x11reent.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# Fake libsystemd for the seat logind ABI test (real signatures; the
# seat dlopen's it by name through LD_LIBRARY_PATH).
tests/fakesys/libsystemd.so.0: tests/fake_systemd.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(DEVSHIM)/include -shared -fPIC -o $@ $<

# Fake libinput for the inputdev test (LD_LIBRARY_PATH, re-exec).
# Named libinput.so.10 -- the FIRST soname the compositor probes -- so
# the tests can never load a real libinput from the system paths.
tests/fakeli/libinput.so.10: tests/fake_libinput.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(DEVSHIM)/include -shared -fPIC -o $@ $<

# open() interposer recording /dev/tty attempts (VT-guard test).
tests/fakevt/fake_vt.so: tests/fake_vt.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -shared -fPIC -ldl -o $@ $<

$(GPU_TEST): tests/test_gpu.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/test_gpu.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# Xvfb-only behaviour tests: Xft fonts (pixel readback) and the XDND
# source role against a second X client (2 MiB single-property serve).
tests/xfonttest: tests/xfonttest.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/xfonttest.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/xdndlibtest: tests/xdndlibtest.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/xdndlibtest.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# X11 E2E client helpers: built here (with the same CFLAGS/-Werror)
# instead of an unmonitored per-script cc invocation.
tests/xtestwin: tests/xtestwin.c
	$(CC) $(CFLAGS) -o $@ tests/xtestwin.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# queries a selection's owner (WM_S0 takeover check)
tests/selowner: tests/selowner.c
	$(CC) $(CFLAGS) -o $@ tests/selowner.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# reads a window's map state from the server (save-set crash check)
tests/mapstate: tests/mapstate.c
	$(CC) $(CFLAGS) -o $@ tests/mapstate.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/xtraywin: tests/xtraywin.c
	$(CC) $(CFLAGS) -o $@ tests/xtraywin.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/xdndsource: tests/xdndsource.c
	$(CC) $(CFLAGS) -o $@ tests/xdndsource.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/xclipclient: tests/xclipclient.c
	$(CC) $(CFLAGS) -o $@ tests/xclipclient.c $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/wl_ls_globals: tests/wl_ls_globals.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/wl_ls_globals.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/wl_smoke: tests/wl_smoke.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/wl_smoke.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# RAW wire client (no Oriel toolkit): libwayland-client + the
# generated xdg-shell binding only.
tests/wl_rawreq: tests/wl_rawreq.c src/backend/wayland/xdg_shell_protocol.o
	$(CC) $(CFLAGS) -Isrc/backend/wayland -I3rd/devshim/lib/pkgconfig/../../include -o $@ tests/wl_rawreq.c \
	    src/backend/wayland/xdg_shell_protocol.o \
	    -L3rd/devshim/lib/pkgconfig/../../lib -lwayland-client -lwayland-server

tests/wl_shot: tests/wl_shot.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tests/wl_shot.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

check-abi:
	sh tests/check_abi.sh

check: $(TESTS) tests/test_comp_asan tests/test_core_asan
	bash tools/check-stubs.sh
	bash tools/check-mutable-globals.sh
	bash tests/check_no_binaries.sh
	python3 tools/check_docs.py
	@./tests/test_core && ./tests/test_layout && ./tests/test_wire && ./tests/test_interactive
	@bash tests/check_no_abs_paths.sh
	@bash tests/check_build_docs.sh
	@bash tests/check_no_private_headers.sh
ifeq ($(WITH_WAYLAND),1)
	@./tests/test_comp
	@bash tests/check_wayland_abi.sh
	@ASAN_OPTIONS=detect_leaks=0 ./tests/test_core_asan
	@ASAN_OPTIONS=detect_leaks=0 ./tests/test_comp_asan
endif

check-x11: all check $(GPU_TEST) tests/xmapws tests/x11reent tests/xfonttest tests/xdndlibtest
	@bash tests/e2e_x11.sh

# Sanitizers over the X11 end-to-end suites too (roadmap Phase 1:
# ASan/UBSan on every change, ALL suites).  The WM is killed by the
# e2e cleanup, so exit-time leak reports never fire; hard memory
# errors do.
examples/orion/orion-asan: examples/orion/orion.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ examples/orion/orion.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/desktop/eos-asan: examples/desktop/eos.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ examples/desktop/eos.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/x11reent-asan: tests/x11reent.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ tests/x11reent.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

# Wayland e2e under ASan (the Phase 1 exit gate's second half): the
# same scripts, every binary swapped for its -asan twin.
examples/orion-wl/orion-wl-asan: examples/orion-wl/orion_wl.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ examples/orion-wl/orion_wl.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/custom-layout-asan: examples/custom_layout.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ examples/custom_layout.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

examples/oriel-bar-wl-asan: examples/oriel_bar_wl.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ examples/oriel_bar_wl.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/wl_smoke-asan: tests/wl_smoke.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ tests/wl_smoke.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/wl_shot-asan: tests/wl_shot.c $(ASAN_OBJ)
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -o $@ tests/wl_shot.c \
	    $(ASAN_OBJ) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

tests/wl_rawreq-asan: tests/wl_rawreq.c \
        build/asan/src/backend/wayland/xdg_shell_protocol.o
	$(CC) $(CFLAGS) $(ASAN_FLAGS) -Isrc/backend/wayland \
	    -I3rd/devshim/lib/pkgconfig/../../include -o $@ tests/wl_rawreq.c \
	    build/asan/src/backend/wayland/xdg_shell_protocol.o \
	    -L3rd/devshim/lib/pkgconfig/../../lib -lwayland-client -lwayland-server

# 'all' covers every plain helper the scripts invoke directly (oriel-info,
# oriel-shot, oriel-remote, the bars); the scripts build their own test
# clients (xtestwin) and make their own guarded test binaries
# (test_gpu, xfonttest, xdndlibtest).  From a fresh clone this target
# alone is self-sufficient.
check-x11-asan: all tests/xmapws examples/orion/orion-asan \
                examples/desktop/eos-asan tests/x11reent-asan
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	    ORION_BIN=examples/orion/orion-asan \
	    X11REENT_BIN=tests/x11reent-asan bash tests/e2e_x11.sh
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	    EOS_BIN=examples/desktop/eos-asan bash tests/e2e_desktop.sh

check-wayland: all $(WL_TOOLS)
	@bash tests/e2e_wayland.sh

# Phase 1 exit gate, part 1: orion, orion-wl and Eos build from the
# PUBLIC headers alone.  CFLAGS carries '-Isrc' for in-tree tests;
# filter that word out and compile the three -- any private include
# (a "../src" or an internal header) breaks the build, and the grep
# up front names the offender.
check-public-headers: $(LIB)
	@bad=0; for f in $$(grep -rl '#include' examples/ --include='*.c'); do \
	    grep -nE '#include[[:space:]]+["<]([^">]*/)?(src/|\.\./)' "$$f" \
	        && { echo "public-headers: $$f includes a non-public header"; bad=1; }; \
	done; [ $$bad = 0 ] || exit 1
	@echo "public-headers: compiling orion, orion-wl and Eos with -Iinclude only"
	@mkdir -p build/gate
	$(CC) $(filter-out -Isrc,$(CFLAGS)) -o build/gate/orion \
	    examples/orion/orion.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)
	$(CC) $(filter-out -Isrc,$(CFLAGS)) -o build/gate/orion-wl \
	    examples/orion-wl/orion_wl.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)
	$(CC) $(filter-out -Isrc,$(CFLAGS)) -o build/gate/eos \
	    examples/desktop/eos.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)
	@echo "public-headers: OK (no -Isrc needed)"

# Phase 1 exit gate, part 2: the Wayland end-to-end suites under
# ASan/UBSan, same scripts, -asan twins through the env overrides.
WL_ASAN_BINS := examples/orion-wl/orion-wl-asan examples/custom-layout-asan \
                examples/oriel-bar-wl-asan tests/wl_smoke-asan \
                tests/wl_shot-asan tests/wl_rawreq-asan
# The plain e2e run of the compositor script: `all` builds EVERY
# binary the script runs (orion-wl, wl_smoke, custom-layout,
# wl_rawreq, wl_shot, oriel-bar-wl).  check-all used to invoke the
# script directly and rely on an earlier sub-make having built the
# plain binaries -- structural now.
check-compositor: all
	@bash tests/e2e_compositor.sh

check-comp-asan: $(WL_ASAN_BINS)
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	    ORION_WL_BIN=examples/orion-wl/orion-wl-asan \
	    WL_SMOKE_BIN=tests/wl_smoke-asan \
	    CUSTOM_LAYOUT_BIN=examples/custom-layout-asan \
	    WL_RAWREQ_BIN=tests/wl_rawreq-asan \
	    WL_SHOT_BIN=tests/wl_shot-asan \
	    BAR_WL_BIN=examples/oriel-bar-wl-asan \
	    bash tests/e2e_compositor.sh
	@if [ -x /tmp/wlproto/wlroot/usr/bin/labwc ] && [ -x /tmp/wlproto/wlroot/usr/bin/weston ]; then \
	    ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	        WL_SMOKE_BIN=tests/wl_smoke-asan \
	        BAR_WL_BIN=examples/oriel-bar-wl-asan \
	        WL_SHOT_BIN=tests/wl_shot-asan \
	        bash tests/e2e_wayland.sh; \
	 else \
	    echo "check-comp-asan: SKIPPED e2e_wayland-under-ASan (labwc/weston missing; fetch with scripts/wl_fetch_compositors.sh)"; \
	 fi

# The pre-push gate: EVERY suite from a clean tree, -Werror, including
# the compositor e2e (e2e_compositor.sh, which is not part of any
# other target).  A result only counts from this clean run -- never
# from binaries built earlier.
#
# WERROR matches CI exactly (tests/ci/coverage.sh WERROR_FLAGS, the
# nightly valgrind build): Ubuntu 24.04's gcc 13 raises a known
# false-positive -Wstringop-overflow against noble's glibc read()
# alias, so it is downgraded from error there and everywhere -- a
# local gate must not be stricter than what CI enforces, or CI goes
# red on commits that passed at home.
WERROR := -Werror -Wno-error=stringop-overflow
check-all: clean
	$(MAKE) check EXTRA_CFLAGS="$(WERROR)"
	$(MAKE) check-x11 EXTRA_CFLAGS="$(WERROR)"
	$(MAKE) check-desktop EXTRA_CFLAGS="$(WERROR)"
	$(MAKE) check-x11-asan EXTRA_CFLAGS="$(WERROR)"
	$(MAKE) check-public-headers
	$(MAKE) check-comp-asan
	$(MAKE) check-abi
	@if [ -x /tmp/wlproto/wlroot/usr/bin/labwc ] && [ -x /tmp/wlproto/wlroot/usr/bin/weston ]; then $(MAKE) check-wayland; else echo "check-all: SKIPPED e2e_wayland (labwc/weston missing; fetch with scripts/wl_fetch_compositors.sh)"; fi
	$(MAKE) check-compositor
	@echo "check-all: ALL SUITES GREEN"

# v0.6: fuzz the two network-adjacent surfaces (IPC framing, Wayland
# wire).  Deterministic mutation fuzzer — same seed reproduces.
# Coverage build of the whole library + the fuzz harness: what
# tests/fuzz_cov.sh drives (its guidance needs gcov data from the
# targets' own sources).
FUZZCOV_CFLAGS := -std=c99 -O1 -g -fprofile-arcs -ftest-coverage \
                  -D_POSIX_C_SOURCE=200809L -Iinclude -Isrc
FUZZCOV_OBJS := $(patsubst %.c,build/fuzzcov/%.o,$(SRC))

build/fuzzcov/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(FUZZCOV_CFLAGS) $(CPPFLAGS_EXTRA) -c -o $@ $<

tools/oriel-fuzz-cov: tools/oriel-fuzz.c $(FUZZCOV_OBJS)
	$(CC) $(FUZZCOV_CFLAGS) $(CPPFLAGS_EXTRA) -o $@ $< $(FUZZCOV_OBJS) \
	      $(LDLIBS_EXTRA)

fuzz-cov: tools/oriel-fuzz-cov

fuzz: tools/oriel-fuzz
	@./tools/oriel-fuzz 300 42
	@echo "fuzz: replaying the coverage corpus (regression inputs)"
	@rc=0; for t in ipc wl config x11; do \
	    for f in tests/fuzz-corpus/$$t/*; do \
	        [ -e "$$f" ] || continue; \
	        ./tools/oriel-fuzz --input $$t "$$f" >/dev/null 2>&1 || { \
	            echo "fuzz: CORPUS REGRESSION: $$t $$f"; rc=1; }; \
	    done; done; exit $$rc

fuzz-long: tools/oriel-fuzz
	@./tools/oriel-fuzz 3000 42

clean:
	rm -f $(OBJ) $(OBJ:.o=.d) $(LIB) $(SOLIB) $(ORIEL_SONAME) \
	      liboriel.so.$(ORIEL_SO_VERSION) \
	      $(EXAMPLES) $(TOOLS) $(TESTS) \
	      $(GPU_TEST) $(WL_TOOLS) $(X11_TEST_BINS)
	rm -rf build tests/fakesys tests/fakevt tests/fakeli tests/test_comp_asan tests/test_core_asan
	rm -f examples/orion/orion-asan examples/desktop/eos-asan tests/x11reent-asan

install: all
	install -d $(DESTDIR)$(LIBDIR) $(DESTDIR)$(INCDIR)/oriel \
	           $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(PREFIX)/bin
	install -m644 $(LIB) $(DESTDIR)$(LIBDIR)/
	install -m755 liboriel.so.$(ORIEL_SO_VERSION) $(DESTDIR)$(LIBDIR)/
	ln -sf liboriel.so.$(ORIEL_SO_VERSION) $(DESTDIR)$(LIBDIR)/$(ORIEL_SONAME)
	ln -sf liboriel.so.$(ORIEL_SO_VERSION) $(DESTDIR)$(LIBDIR)/liboriel.so
	cp -r include/oriel $(DESTDIR)$(INCDIR)/
	sed -e "s|@PREFIX@|$(PREFIX)|" -e "s|@VERSION@|$(VERSION)|" \
	    pkgconfig/oriel.pc.in > $(DESTDIR)$(LIBDIR)/pkgconfig/oriel.pc
	install -m755 examples/oriel-info examples/oriel-bar examples/orion/orion \
	        $(DESTDIR)$(PREFIX)/bin/

uninstall:
	rm -rf $(DESTDIR)$(INCDIR)/oriel
	rm -f $(DESTDIR)$(LIBDIR)/liboriel.a $(DESTDIR)$(LIBDIR)/liboriel.so \
	       $(DESTDIR)$(LIBDIR)/liboriel.so.0 \
	       $(DESTDIR)$(LIBDIR)/liboriel.so.0.8.0 \
	      $(DESTDIR)$(LIBDIR)/pkgconfig/oriel.pc \
	      $(DESTDIR)$(PREFIX)/bin/oriel-info \
	      $(DESTDIR)$(PREFIX)/bin/oriel-bar \
	      $(DESTDIR)$(PREFIX)/bin/orion

.PHONY: all clean install uninstall check check-x11

tools/oriel-bench: tools/oriel-bench.c $(LIB)
	$(CC) $(CFLAGS) -o $@ tools/oriel-bench.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

bench: tools/oriel-bench
	@./tools/oriel-bench

examples/desktop/eos: examples/desktop/eos.c $(LIB)
	$(CC) $(CFLAGS) -o $@ examples/desktop/eos.c $(LIB) $(CPPFLAGS_EXTRA) $(LDLIBS_EXTRA)

check-desktop: examples/desktop/eos tools/oriel-remote tests/xtestwin tests/xtraywin
	@bash tests/e2e_desktop.sh
