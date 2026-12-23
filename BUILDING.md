# Building Oriel

## Requirements

**Hard requirements** (kept deliberately small — this is the product):

- A C99 compiler (gcc ≥ 4.9 or clang ≥ 3.4)
- GNU make
- POSIX libc with `poll(2)`, `timerfd`, `signalfd` (any Linux; BSD support is a roadmap item)
- **libX11** — the X11 backend's only link dependency
- **libwayland-client** — the known-good Wayland implementation (Oriel uses it, it does not rewrite it)
- The *headers* of libXrandr / libXinerama / libXext / libGL / libXft (types only — the libraries themselves are runtime-`dlopen`'d and optional on the target machine)

On Debian/Ubuntu: `apt install build-essential libx11-dev libwayland-dev libxrandr-dev libxinerama-dev libxext-dev libgl-dev libxft-dev`.
On Fedora: `dnf install gcc make libX11-devel wayland-devel libXrandr-devel libXinerama-devel libXext-devel mesa-libGL-devel libXft-devel`.
On Arch: `pacman -S base-devel libx11 wayland libxrandr libxinerama libxext libgl libxft`.

**Libraries that stay runtime-optional** (loaded via `dlopen()`, headers only at build time): RandR, Xinerama, MIT-SHM, XRender, GL/GLX, Xft. If they are missing at runtime, Oriel logs it and degrades (single-screen fallback outputs, software rendering, no text). For full runtime testing: `apt install libxrandr2 libxinerama1 libxft2 libgl1`.

(Wayland needs libwayland-client — the standard, known-good implementation; there is no scanner step for Oriel itself.)

## Build

```sh
make                # liboriel.a + liboriel.so + examples (oriel-info, oriel-bar, orion)
make check          # unit tests: core, layouts, wayland wire — no display needed
make check-x11      # everything + end-to-end: runs orion under Xvfb, spawns a
                    # real client, checks managing/tiling/IPC (needs Xvfb)
```

Build options (as make variables):

| Variable | Default | Meaning |
| --- | --- | --- |
| `WITH_X11` | `1` | Build the X11 backend. `WITH_X11=0` produces a display-independent library (layouts, core, IPC, config) without libX11. |
| `WITH_WAYLAND` | auto | Build the libwayland-client based Wayland layer. Auto-detected via pkg-config; force with `1`/`0`. |
| `WITH_GL` | auto | Build the real-GL GLX GPU path (headers at build time, libGL stays dlopen'd). Force off with `0` for software-only. |
| `DEBUG` | `0` | `-O0 -g` with AddressSanitizer + UndefinedBehaviorSanitizer. |
| `PREFIX` | `/usr/local` | Install root for `make install`. |

Examples:

```sh
make DEBUG=1                                   # sanitizer build
make WITH_X11=0 check                          # dependency-free core, run tests
make PREFIX=/usr install                       # system install
```

`make install` places:

- `liboriel.a`, `liboriel.so` in `$PREFIX/lib`
- headers in `$PREFIX/include/oriel/`
- `oriel.pc` in `$PREFIX/lib/pkgconfig` (pkg-config supported)
- the `oriel-info`, `oriel-bar`, `orion` binaries in `$PREFIX/bin`

## Using Oriel in your project

```sh
cc mywm.c -o mywm $(pkg-config --cflags oriel) $(pkg-config --libs oriel)
```

or with plain make:

```make
mywm: mywm.c
	$(CC) -I/usr/local/include -o $@ $< -loriel -ldl -lm -lX11
```

The `-lX11` is only needed when your WM actually uses the X11 backend; `-ldl`/`-lm` come from the runtime loader and rasterizer.

Runtime knobs (environment):

- `ORIEL_LOG_LEVEL` = `trace|debug|info|warn|error` — log threshold
- `NO_COLOR` / `ORIEL_NO_COLOR` — disable colored stderr logs
- `ORIEL_IPC_SOCK` — default IPC socket path override

## The `3rd/devshim` directory

This repository's CI sandbox had no root access to install dev packages, so `3rd/devshim/` carries the *headers* of libwayland / libGL / libXrandr / libXinerama (extracted from the matching Debian dev packages) plus pkg-config files pointing at the already-installed runtime libraries. **You do not need it on a normal system** — install the dev packages listed above and the Makefile's pkg-config probes pick them up automatically. It is kept in-tree so the exact build environment is reproducible; nothing in `src/` or `include/` references it.

## Headless development

Everything except the X11 connection path runs without any display server: the layout engine, session model, config parser, IPC and the Wayland wrapper contract are testable in a plain CI container (`make check`). The Xvfb end-to-end suite covers the X11 path and the GLX GPU smoke test without a real GPU — Xvfb's software GLX is enough.

## Layout of the source

```
include/oriel/   public headers (this is the API)
src/core/        list, buffer, map, log, loop, util
src/render/      software rasterizer + GL runtime loader
src/wm/          session model, layouts, IPC, config
src/backend/x11/ X11 backend (+ runtime dlopen shims)
src/backend/wayland/  libwayland-client wrapper + session glue
examples/        oriel-info, oriel-bar, orion (tiling WM demo)
tests/           unit tests + Xvfb end-to-end suite
pkgconfig/       oriel.pc template
```

Internal headers (`src/**`) are private; only `include/oriel/` is API.


## Minimum dependency versions (enforced at build time)

- **libwayland-client / libwayland-server >= 1.22** (reference-tested floor:
  Ubuntu 24.04). The build fails with a clear error on older system
  versions. `make check` additionally runs `tests/check_wayland_abi.sh`,
  which verifies that every `wl_*` symbol Oriel references exists in
  1.22 (allowlist: `tests/wayland-abi-allowlist.txt`). Notably, the
  1.23-only `wl_client_set_user_data` / `wl_client_get_user_data` /
  `wl_client_add_destroy_late_listener` are intentionally NOT used;
  the compositor's client bookkeeping works on plain 1.22 API.

## Build-time headers (Roadmap Phase 0: "all build headers documented")

Oriel needs the *headers* of every library it talks to — no hand-declared
ABIs — but only a small set is actually linked. Everything else is
`dlopen`'d at runtime with graceful fallback when missing.

| Header | Debian/Ubuntu package | Fedora | Used for | Linked or dlopen |
| --- | --- | --- | --- | --- |
| `X11/Xlib.h`, `X11/Xutil.h`, `X11/Xatom.h`, `X11/Xproto.h`, `X11/XKBlib.h`, `X11/keysym.h` | `libx11-dev` | `libX11-devel` | X11 transport, atoms, XKB | **linked** (`-lX11`) |
| `X11/extensions/Xrandr.h` | `libxrandr-dev` | `libXrandr-devel` | outputs, hotplug | headers only, dlopen `libXrandr.so.2` |
| `X11/extensions/Xinerama.h` | `libxinerama-dev` | `libXinerama-devel` | legacy multi-head probe | headers only, dlopen `libXinerama.so.1` |
| `X11/extensions/XShm.h` | `libxext-dev` | `libXext-devel` | SHM fast path | headers only, dlopen `libXext.so.6` |
| `X11/Xcursor/Xcursor.h` | `libxcursor-dev` | `libXcursor-devel` | cursor themes | headers only, dlopen `libXcursor.so.1` |
| `X11/extensions/scrnsaver.h` | `libxss-dev` | `libXScrnSaver-devel` | idle events | headers only, dlopen `libXss.so.1` |
| `X11/Xft/Xft.h` (+ freetype2) | `libxft-dev` | `libXft-devel` | text rendering | headers only, dlopen `libXft.so.2` |
| `GL/gl.h`, `GL/glx.h` | `libgl-dev` (mesa) | `mesa-libGL-devel` | GLX/GL fast paths | headers only, dlopen `libGL.so.1` |
| `EGL/egl.h`, `EGL/eglext.h` | `libegl-dev` (mesa) | `mesa-libEGL-devel` | nested compositor EGL present | headers only, dlopen `libEGL.so.1` |
| `wayland-client.h`, `wayland-client-core.h` | `libwayland-dev >= 1.22` | `wayland-devel` | client toolkit | **linked** (`-lwayland-client`) |
| `wayland-server.h`, `wayland-server-core.h` | `libwayland-dev >= 1.22` | `wayland-devel` | compositor | **linked** (`-lwayland-server`) |
| `libinput.h`, `libudev.h` | `libinput-dev`, `libudev-dev` (optional) | `libinput-devel`, `systemd-devel` | compositor input devices | headers only, dlopen `libinput.so.1` / `libudev.so.1` |

`3rd/devshim` provides fallback copies of the headers marked "headers
only" (plus wayland) for header-less sandboxes; system headers always
win when present. The X11/EGL header-only set is also why a GPU is not
a build requirement: the build never links GL/EGL.

## Test/CI environment guard: `ORIEL_SEAT_NO_VT=1`

`oriel_seat_open` normally falls back to direct VT ownership when
logind is unavailable — correct for a WM on a real console, but wrong
for unit tests: on a console (or as root, where `/dev/tty0` always
opens) a test process would install `VT_PROCESS` and steal VT
switching from the session around it. Set `ORIEL_SEAT_NO_VT=1` to
disable the direct-VT path entirely (test suites do this; verified by
`test_interactive`'s `test_seat_vt_guard`, which watches the seat's
`/dev/tty` open attempts through an `open()` interposer).
