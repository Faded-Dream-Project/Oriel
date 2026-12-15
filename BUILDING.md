# Building Oriel

## Requirements

**Hard requirements** (the whole point):

- A C99 compiler (gcc ≥ 4.9 or clang ≥ 3.4)
- GNU make
- POSIX libc with `poll(2)`, `timerfd`, `signalfd` (any Linux; BSD support is a roadmap item)
- **libX11 headers** (`<X11/Xlib.h>`) — the only library Oriel links against

On Debian/Ubuntu: `apt install build-essential libx11-dev`.
On Fedora: `dnf install gcc make libX11-devel`.
On Arch: `pacman -S base-devel libx11`.

**Optional at build time — none.** RandR, Xinerama, MIT-SHM, XRender, GL/GLX, Xcursor and Xft are resolved at **runtime** via `dlopen()`; if they are missing, Oriel logs it and degrades (e.g. single-screen fallback outputs, software rendering, no text). If you want those runtimes present for testing: `apt install libxrandr2 libxinerama1 libxcursor1 libxft2 libgl1`.

The Wayland code needs nothing: Oriel implements the wire protocol itself (no libwayland headers, no wayland-scanner).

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
| `WITH_X11` | `1` | Build the X11 backend. `WITH_X11=0` produces a display-independent library (layouts, core, IPC, config, wire) with **zero** link deps beyond libc. |
| `ORIEL_WITH_WAYLAND` | `1` | Include the from-scratch Wayland wire foundation. |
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

## Headless development

Everything except the X11 connection path runs without any display server: the layout engine, session model, config parser, IPC, and the whole Wayland wire layer are testable in a plain CI container (`make check`). The Xvfb end-to-end suite gives the X11 path CI coverage without a real GPU or display.

## Layout of the source

```
include/oriel/   public headers (this is the API)
src/core/        list, buffer, map, log, loop, util
src/render/      software rasterizer + GL runtime loader
src/wm/          session model, layouts, IPC, config
src/backend/x11/ X11 backend (+ runtime dlopen shims)
src/backend/wayland/  wire protocol + client session glue
examples/        oriel-info, oriel-bar, orion (tiling WM demo)
tests/           unit tests + Xvfb end-to-end suite
pkgconfig/       oriel.pc template
```

Internal headers (`src/**`) are private; only `include/oriel/` is API.
