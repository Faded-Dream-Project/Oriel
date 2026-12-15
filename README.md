# Oriel

**A fast C library for building X11-first (and Wayland) desktop environments, tiling managers and stacking managers.**

Oriel is part of the **Faded Dream Project**. It is a *library*, not a DE/WM: it removes the boilerplate every display-related project rewrites — display connections, monitor enumeration, window lifecycle, ICCCM/EWMH, event loops, tiling geometry, IPC — so a developer can go from `main()` to a working WM in one file. See `examples/orion/orion.c`: a complete, keyboard-driven tiling window manager in ~300 lines.

## Why Oriel

- **As few dependencies as possible.** The *only* hard link-time dependency of the X11 path is `libX11` (plus libc). Every other X extension — RandR, Xinerama, MIT-SHM, XRender, GLX/OpenGL, Xcursor, Xft — is `dlopen()`ed at runtime and degrades gracefully when absent. The Wayland support uses a **from-scratch wire protocol implementation**: zero `libwayland`, zero generated scanner code.
- **X11 first, Wayland second.** Oriel's primary target is the X world (see `include/oriel/x11.h`); Wayland arrives as a first-class protocol foundation now and a full compositor backend per the roadmap.
- **Fast by construction.** Single-threaded poll loop, intrusive lists (O(1) everywhere, zero per-op allocations), open-addressing maps with no pointer-chasing, a software rasterizer that is plain `memset`/`memcpy` loops, and a GPU (GL) path that only loads when present.
- **GPU *and* software rendering.** The same drawing API works against a CPU `oriel_pixel_buffer` or (per roadmap) a runtime-loaded GL context — a DE can run on a headless VM, a weak iGPU, or a full GPU with no code change.
- **Backend-neutral core.** WM logic is written once against `oriel_session` (outputs, surfaces, workspaces, focus) and normalized `oriel_event`s. The same tiling code runs in unit tests, on X11 and (per roadmap) on a Wayland compositor.

## What's inside

| Module | Header | What it does |
| --- | --- | --- |
| Core | `oriel/list.h`, `oriel/buffer.h`, `oriel/map.h`, `oriel/log.h`, `oriel/loop.h`, `oriel/util.h` | Intrusive lists, growable buffers, hash maps, leveled logging, poll(2) event loop with timers/idles/signalfd |
| Events | `oriel/event.h` | Backend-neutral key/pointer/window events (X11 and Wayland translated into the same structs) |
| Session | `oriel/session.h` | The WM world model: outputs, surfaces, workspaces, focus order, commit cycle |
| Layout | `oriel/layout.h` | Pure-geometry tiling: Master-Stack, BSP, Columns, Rows, Fibonacci, Floating — with gaps and ICCCM size-hint enforcement |
| Render | `oriel/render.h` | Software rasterizer (fills, blits, alpha, scale, gradients) + runtime GL loader |
| X11 backend | `oriel/x11.h` | Display, RandR/Xinerama outputs, window managing, EWMH/ICCCM, keysym grabs, Xft text, pixel upload |
| Wayland foundation | `oriel/wayland.h` | From-scratch wire protocol: connection, registry/globals, requests with FD passing, roundtrip |
| IPC | `oriel/ipc.h` | Unix-socket server with line framing + blocking client helper |
| Config | `oriel/config.h` | Tiny key=value parser with sections, arrays, colors, hotkey bindings |

## A WM in one screenful

```c
#include "oriel/oriel.h"

int main(void) {
    oriel_init();
    oriel_x11 *x = oriel_x11_open(NULL);          /* $DISPLAY          */
    oriel_x11_redirect_root(x);                    /* own the root      */
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(x, s);                        /* outputs, windows  */
    oriel_x11_grab_key(x, ORIEL_MOD_LOGO, XK_Return);
    oriel_session_add_handler(s, on_event, NULL);  /* your policy       */
    oriel_session_run(s);                          /* event loop        */
    oriel_session_destroy(s);
    oriel_x11_close(x);
}
```

`orion` (in `examples/orion/`) shows the full thing: workspaces, layouts, focus cycling, IPC commands, spawning programs.

## Building

```sh
make            # static lib + shared lib + examples
make check      # unit tests (no display needed)
make check-x11  # + end-to-end test: runs orion under Xvfb and manages a window
sudo make install PREFIX=/usr
```

Requirements: a C99 compiler, make, and libX11 headers. Nothing else. Details: [BUILDING.md](BUILDING.md). Progress and what's next: [Roadmap.md](Roadmap.md).

## Examples

- **orion** — minimal tiling WM (the flagship demo; also a template for your own).
- **oriel-bar** — status bar using the software renderer + Xft.
- **oriel-info** — introspection: capabilities, outputs, managed windows.

## Project

- **Repo:** https://github.com/Faded-Dream-Project/Oriel
- **License:** MIT (see [LICENSE](LICENSE))
- **Part of:** the Faded Dream Project

Oriel is a library for *developers building* DEs, tiling and stacking WMs — it is deliberately not a desktop environment or a window manager itself.
