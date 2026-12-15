# Oriel Roadmap

This document tracks Oriel's direction: what exists, what is being built, and where the project is going. It is updated as milestones land.

## Design principles (invariants, not goals)

1. **As few dependencies as possible.** Hard link deps stay at `libc + libX11` for the X11 path. Everything else is runtime-`dlopen` with graceful fallback. The Wayland side is written from scratch — no libwayland, ever.
2. **X11 first.** Every feature lands on X11 first, Wayland second.
3. **A library, not a product.** Oriel never ships a DE, a WM, or config files of its own; it ships the machinery so *your* DE/WM is a few hundred lines.
4. **Backend-neutral core.** Session model, events, layouts and rendering must be written once and run under any backend, including headless (unit tests).
5. **Stability of the public API** is promised per major version; internal headers (`src/**`) are private and may change freely.

## Relationship to wlroots (functional reference only)

wlroots proved the "toolkit for building compositors" model is the right one; Oriel uses it as a *functional* reference — what problems a display library must solve — while sharing **no code and no design constraints** with it. The key differences:

- wlroots is **Wayland-only**; Oriel is **X11-first** with Wayland as the second citizen. The X11 world (ICCCM, EWMH, reparenting, RandR) is Oriel's primary theater.
- wlroots pulls in a large dependency graph (libwayland, libxkbcommon, EGL, pixman/libdrm, meson). Oriel's dependency policy is the opposite: runtime loading, from-scratch wire protocol, from-scratch rasterizer.
- wlroots composes; Oriel also *abstracts*: WM-level machinery (workspaces, tiling geometry, focus policy hooks, keybinding tables, config parsing, IPC) is part of the library itself, so tiling managers get an even bigger head start.

Features wlroots demonstrated that Oriel plans to cover in its own way: multi-backend rendering (GPU + software), output management with hotplug, input device handling, cursor themes, screen capture protocols, session/seat management, and a surfaces/buffers API for building compositors. On X11, the equivalent surface is ICCCM/EWMH client management, RandR output control and XTest input synthesis — which no wlroots-equivalent covers.

## Version history

### v0.1.0 — "Foundation" (current, shipped)

**Goal:** the core machinery, an X11 backend good enough to run a real tiling WM, and a Wayland wire foundation. *Status: complete, all tests green.*

- Core: intrusive lists, growable buffers, open-addressing maps (u64 + string keys), leveled logging with pluggable sinks, poll(2) event loop (fds, one-shot/interval timers via timerfd, idle callbacks, signalfd signals).
- Unified event model (`oriel_event`): key, pointer, map/unmap/destroy, geometry, title, state, focus, output add/remove/mode.
- Session model: outputs, surfaces, workspaces, focus order, backend-private hooks, commit cycle.
- Tiling engine: Master-Stack (nmaster + mfact), BSP (largest-leaf splits), Columns, Rows, Fibonacci, Floating — with outer/inner gaps and ICCCM size-hint application (min/max/base/increment). Pure geometry, fully unit-tested.
- Software renderer: pixbufs, fills, h/v lines, gradients, alpha blit, scaled blit — clipped, allocation-free in steady state.
- GPU path: runtime GL loader (dlopen of libGL, ABI-stable subset declared by Oriel itself); inert until context creation lands (v0.2).
- X11 backend: connection, capability detection (RandR version, Xinerama, MIT-SHM, XRender, GLX), outputs via RandR 1.2+ CRTC walk with Xinerama and whole-screen fallbacks; window managing with MapRequest/scan split; ICCCM size hints, WM_NAME/WM_CLASS, WM_PROTOCOLS/`WM_DELETE_WINDOW`; EWMH (`_NET_SUPPORTED`, `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_SUPPORTING_WM_CHECK`, desktops); single-WM root ownership via real SubstructureRedirect error trap; key grabs with lock-mask combinations; button grabs (WM mode only); pointer warping; Xft text rendering (runtime-loaded); pixel upload via XPutImage.
- Wayland foundation: from-scratch wire protocol (header marshalling, string/array/new-id/fd args, SCM_RIGHTS fd passing), client connect (`$WAYLAND_DISPLAY`/`$XDG_RUNTIME_DIR`), wl_registry globals discovery, bind, sync roundtrip; session glue binding wl_output modes into oriel outputs.
- WM toolkit extras: line-based IPC (unix socket server, multiple clients, blocking client helper), key=value config parser with sections/colors/hotkey bindings, modifier-name → mask helper.
- Examples: **orion** (tiling WM: 9 workspaces, layouts, focus cycling, mfact/nmaster keys, spawn, IPC), **oriel-bar** (Xft clock bar, EWMH dock), **oriel-info** (introspection tool).
- Tests: 138 unit checks (core, layouts, wire protocol incl. a byte-level fake compositor) + an end-to-end suite that runs orion under Xvfb, spawns a real client, and verifies managing/tiling/IPC.

## Upcoming milestones

### v0.2 — "Interactive" (next)

**Goal:** make the X11 backend complete enough for daily-driver WMs.

- **Reparenting & decorations (optional mode):** frame windows, server-side border/title drawing via the software renderer, unobtrusive (current) mode stays the default.
- **Interactive move/resize:** XGrabPointer-driven move/resize with live outlines; floating-window support end to end.
- **GPU context on X11:** GLX context creation through the runtime loader; `oriel_gpu_begin/end/draw_tex` going live; automatic GLX→software fallback; MIT-SHM fast path for pixel upload when available.
- **Keyboard completeness:** XKB indicator/group state via core protocol; per-window key rebinding; a keysym→string helper for config files.
- **RandR hotplug:** `RRScreenChangeNotify` + `XRRSelectInput` handling, output add/remove events with automatic re-tiling.
- **Workspaces wired end to end:** per-output visible workspace, window tags/moves (`_NET_WM_DESKTOP` sync both ways), urgent/attention tracking (`WM_HINTS.flags & XUrgencyHint`).
- **Multi-head tiling:** layouts computed per-output independently; output-relative focus.
- **Cursor:** Xcursor themes (runtime-loaded) for the WM's own cursors.
- **Screen locking hooks:** XScreenSaver extension events for idle detection.
- **Demos:** orion gains move/resize, floating toggle, mouse focus; a screenshot tool (`oriel-shot`) using XGetImage/XShm.

### v0.3 — "Wayland client toolkit"

**Goal:** everything a *client* needs on a Wayland desktop — panels, trays, lock screens, nested compositors.

- xdg-shell (client side): toplevels, states, ping/pong; xdg-popup for menus.
- wl_seat input on the client side: keyboard (with a from-scratch keymap table, still no libxkbcommon), pointer, touch.
- wl_shm client buffers + `oriel_pixel_buffer` interop — the software renderer outputs straight into wl_shm pools.
- layer-shell client support (wlr-layer-shell) for bars/panels/overlays: oriel-bar gets a Wayland mode.
- Frame callbacks, damage tracking, opaque-region hints.
- wl_output full events (geometry/scale/transform).

### v0.4 — "Wayland compositor"

**Goal:** Oriel as a compositor library — the same session model, running as a Wayland server.

- Server side of the wire protocol (client connection accept, object dispatch, event demarshal) on the existing `oriel_wl_conn` foundation.
- Core server globals: wl_compositor, wl_seat, wl_shm, wl_output; wl_surface + subsurfaces, wl_region.
- xdg-shell server side: the same oriel surfaces/workspaces/layouts used by X11 manage Wayland clients unchanged.
- Input: evdev/libinput via dlopen (staying dependency-free), pointer constraints, keyboard keymaps served to clients.
- GPU rendering via EGL (runtime-loaded) with the software rasterizer as fallback; wl_shm server pools for client buffers.
- Nested mode: the compositor renders into a Wayland window (uses v0.3 client toolkit) — useful for development and X11→Wayland migration stories.

### v0.5 — "Desktop plumbing"

**Goal:** the pieces a full DE needs beyond windows.

- X11: system tray (`_NET_SYSTEM_TRAY`), notifications via `oriel_ipc` helpers, drag-and-drop (XDND) hooks, clipboard managers (both `TARGETS` selection and Wayland data-control).
- Session: logind/seatd integration via D-Bus (optional module, dlopen'd — the dependency policy applies), `oriel_session` lifecycle tied to VT switching.
- Screen capture: X11 (XShm/XGetImage + XComposite when present) and Wayland (wlr-screencopy as a client).
- Color: per-output gamma (RandR) and basic ICC hooks.
- Text: pixbuf-rendered embedded font so Wayland components don't depend on Xft.
- IPC v2: length-prefixed binary framing alongside the line protocol; a stable `oriel-remote` CLI.

### v1.0 — "Stability"

- API freeze for the 1.x series; documented ABI policy (soname `liboriel.so.1`).
- Fuzzing the wire protocol and IPC (the two network-adjacent surfaces).
- Performance budget documented and enforced in CI: event latency, layout pass ≤ 1 ms for 64 windows, blit throughput.
- Portability sweep: FreeBSD (no timerfd/signalfd equivalents — kqueue backend), big-endian pixbuf paths.
- A test DE ("Eos", examples/desktop/) built only from public API, proving the "most of the job done" claim end to end.

## Non-goals (permanent)

- Shipping a window manager, DE, bar, or any end-user product inside this repo — those live in other Faded Dream Project repos, built *on* Oriel.
- Animation frameworks, theming engines, or widget toolkits: Oriel draws rectangles and pixels;Qt/GTK integration belongs to DEs built on it.
- Windows/macOS support: the target is the Linux/BSD desktop, X11 and Wayland.

## Contributing

Small, dependency-free, tested C99. PRs that add a build-time dependency will be redirected to runtime loading or rejection — the dependency policy is the product. Every feature lands with tests; WM-facing features additionally extend the Xvfb end-to-end suite when possible.
