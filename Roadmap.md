# Oriel Roadmap

This document tracks Oriel's direction: what exists, what is being built, and where the project is going. It is updated as milestones land.

## Design principles (invariants, not goals)

1. **A small set of dependencies — only the known-good ones.** Hard link deps: `libc`, `libX11`, `libwayland-client`. Mature libraries with stable ABIs are *used*, not rewritten: Oriel hand-writes only what has no good library (event loop, rasterizer, tiling engine, IPC, config). Everything past that core set (RandR, Xinerama, SHM, GL/GLX, Xft) is runtime-`dlopen` with graceful fallback, and all types come from the real upstream headers — no hand-rolled ABI mirrors.
2. **X11 first.** Every feature lands on X11 first, Wayland second.
3. **A library, not a product.** Oriel never ships a DE, a WM, or config files of its own; it ships the machinery so *your* DE/WM is a few hundred lines.
4. **Backend-neutral core.** Session model, events, layouts and rendering must be written once and run under any backend, including headless (unit tests).
5. **Stability of the public API** is promised per major version; internal headers (`src/**`) are private and may change freely.

## Relationship to wlroots (functional reference only)

wlroots proved the "toolkit for building compositors" model is the right one; Oriel uses it as a *functional* reference — what problems a display library must solve — while sharing **no code and no design constraints** with it. The key differences:

- wlroots is **Wayland-only**; Oriel is **X11-first** with Wayland as the second citizen. The X11 world (ICCCM, EWMH, reparenting, RandR) is Oriel's primary theater.
- wlroots pulls in a large dependency graph (libwayland, libxkbcommon, EGL, pixman/libdrm, meson). Oriel's dependency policy is different in kind: a *small fixed core* of known-good libraries (libX11, libwayland-client) that it would be pointless to rewrite, runtime-dlopen for the rest, and hand-written code only where no good library exists (rasterizer, event loop, layouts, IPC).
- wlroots composes; Oriel also *abstracts*: WM-level machinery (workspaces, tiling geometry, focus policy hooks, keybinding tables, config parsing, IPC) is part of the library itself, so tiling managers get an even bigger head start.

Features wlroots demonstrated that Oriel plans to cover in its own way: multi-backend rendering (GPU + software), output management with hotplug, input device handling, cursor themes, screen capture protocols, session/seat management, and a surfaces/buffers API for building compositors. On X11, the equivalent surface is ICCCM/EWMH client management, RandR output control and XTest input synthesis — which no wlroots-equivalent covers.

## Why libX11, not xcb

xcb is the cleaner transport API and Oriel may migrate one day, but **X11 managing code needs more than a transport**: the WM path depends on Xlib-adjacent semantics — `XGrabKey`/`XGrabButton` with modifier masks, `XSetInputFocus` timing against `IsViewable`, ICCCM `WM_TAKE_FOCUS` protocols, XIM text, and the Xlib-side error-trap dance that makes root-redirect ownership testable. Doing this over raw xcb means either hand-writing the request/reply plumbing (exactly the kind of pointess rewrite Oriel exists to prevent) or depending on the xcb helper family (xcb-icccm, xcb-ewmh, xcb-randr, xcb-xkb), which grows the dependency surface past libX11 for no capability gain today. libX11 is one library, ABI-stable for decades, and Oriel's *only* hard X link. When the helper libraries are universally present, or Oriel needs xcb-specific extensions (XPresent, XGE), a migration will be evaluated — the backend boundary (`src/backend/x11/`) keeps that a local change.

## Version history

### v0.2.1 — "Interactive, completed" (current, shipped)

**Goal:** the three v0.2 promises that did not land in 0.2.0. *Status: complete, all tests green.*

- **Per-window GPU texture caching:** one cached texture per surface id (`oriel_gpu_tex_cache_put/get/drop`), refreshed with `TexSubImage2D` for just the pixbuf's dirty region when possible; freed automatically when a window is unmanaged (or at GPU finish). E2E asserts reuse: same id across puts, damage refresh keeps the texture object, drop frees it.
- **Per-window key rebinding:** `oriel_x11_grab_key_on()` / `oriel_x11_ungrab_keys_on()` — XGrabKey on a single managed window, so a binding is active only while that window exists (and is auto-released at unmanage); root-wide grabs remain the default path.
- **Output-relative focus:** `oriel_session_focus_at()` and `oriel_session_focus_cycle_at()` restrict focus to the output under the pointer (falling back to the primary output), honoring each output's visible workspace; orion's J/K now cycle per-monitor and clicks focus clients (click-to-focus).

### v0.2.0 — "Interactive" (shipped)

**Goal:** make the X11 backend complete enough for daily-driver WMs. *Status: complete, all tests green.*

- **Workspaces end to end:** per-output visible workspace, real map/unmap on switch (WM-initiated unmaps are ICCCM-correctly distinguished from client withdraws), `_NET_WM_DESKTOP` adopted on manage and pushed on move, `_NET_CURRENT_DESKTOP` synced; `oriel_arrange_session()` (previously declared, unimplemented) now tiles per-output with the workspace's own layout state; `oriel_surface_workspace()` query added.
- **Commit actually reaches the server:** session commit now drives backend ops (`apply_geometry` → `XMoveResizeWindow`, `set_visible` → map/unmap) — v0.1.x computed tiles but never applied them. Found and fixed a latent v0.1.1 id-space split (session surface ids vs X window XIDs); X11 surface ids are now the XIDs, which also fixed focus cycling.
- **Interactive move/resize:** backend-neutral drag engine (`oriel/drag.h`: begin/update/end, corner inference, clamps, magnetic snap to output edges/centers), X11 pointer-grab plumbing with a live outline window and themed Xcursor cursors during drags; drags float the window and can land it on another output's workspace.
- **RandR hotplug:** `XRRSelectInput` armed at attach; RandR events re-detect outputs with diffing → `ORIEL_EV_OUTPUT_ADD/_REMOVE/_MODE`, visible-workspace memory per output, automatic re-tiling.
- **Keyboard completeness:** keysym↔string helpers (`XStringToKeysym`/`XKeysymToString` — core Xlib, no keymap library), XKB indicator state via core `XkbGetIndicatorState`, public root button grabs (`oriel_x11_grab_button`).
- **Urgent/attention:** `WM_HINTS` `XUrgencyHint` tracked on manage and property change → `ORIEL_EV_SURFACE_STATE`.
- **Cursors & idle:** Xcursor theme loading (`oriel_x11_load_cursor`) and XScreenSaver idle events (`oriel_x11_watch_idle`, `oriel_x11_idle_ms`, `ORIEL_EV_SCREENSAVER`) — both runtime-dlopen'd, both degrade gracefully.
- **Rendering:** MIT-SHM fast path in `oriel_x11_draw_buffer` (persistent shared segment, 1.5x growth, fallback to XPutImage); damage tracking API on every pixbuf (bounding-box accumulate, `oriel_pixbuf_damage_*`), drawing ops mark damage automatically.
- **Opt-in decorations:** reparenting frames (`oriel_x11_decorate_enable`) with server-side border/title — off by default, unobtrusive mode unchanged.
- **oriel-shot:** screenshot tool (XGetImage → binary PPM), region capture via `-g`.
- **orion:** real workspace switching with hidden windows, `Shift+N` sends across workspaces, floating toggle (`Mod4+F`), mouse move/resize (Mod4+click) through the drag engine, per-output tiling, new IPC commands (`send`, `ws`, `visible`).
- **Build:** header dependency tracking (`-MMD -MP`) — the stale-object class of bug that hid the id-space issue can no longer bite incremental builds.
- **Tests:** +30 unit checks (drag math, snapping, workspace semantics, arrange, damage) for 169 total; the Xvfb E2E now proves geometry *server-side* (the client reports its real ConfigureNotify), workspace hide/show over IPC, and oriel-shot output.

### v0.1.1 — "Known-good dependencies" (shipped)

**Goal:** replace the parts of v0.1.0 that hand-rolled mature, known-good libraries with the real ones. *Status: complete, all tests green.*

- Wayland: the from-scratch wire protocol (v0.1.0) was replaced with **libwayland-client** (connect, registry, roundtrip, wl_output events). Same public API shape (`oriel/wayland.h`), far less code to maintain, the standard implementation everyone already trusts.
- GPU: the hand-declared GL ABI subset was replaced with the **real `<GL/gl.h>` / `<GL/glx.h>`** headers (still dlopen'd at runtime, so no hard link on libGL). GLX context creation went live (`oriel_x11_gpu_init`) — verified end to end under Xvfb with a GPU smoke test (texture upload + draw + swap).
- X11: the hand-mirrored RandR/Xinerama struct definitions were replaced with the **real extension headers**; the dlopen layer stays (libraries remain runtime-optional). RandR primary-output detection now uses `XRRGetOutputPrimary` with a first-connected fallback.
- Xft: text rendering now uses the real `<X11/Xft/Xft.h>` types (library still dlopen'd).
- Build: features (GL / Wayland / Xft / X11) auto-probe via pkg-config with `WITH_*=0/1` overrides; `3rd/devshim` documents how the sandbox built against dev headers without root.
- Tests: test_wire rewritten against libwayland (headless connect + a real wire-protocol fake compositor through `wl_display_connect_to_fd`); GPU smoke test added to the Xvfb E2E suite. 139 unit checks + E2E, all green.

### v0.1.0 — "Foundation" (shipped, superseded by 0.1.1)

**Goal:** the core machinery, an X11 backend good enough to run a real tiling WM, and a Wayland wire foundation. *Status: complete, all tests green.*

- Core: intrusive lists, growable buffers, open-addressing maps (u64 + string keys), leveled logging with pluggable sinks, poll(2) event loop (fds, one-shot/interval timers via timerfd, idle callbacks, signalfd signals).
- Unified event model (`oriel_event`): key, pointer, map/unmap/destroy, geometry, title, state, focus, output add/remove/mode.
- Session model: outputs, surfaces, workspaces, focus order, backend-private hooks, commit cycle.
- Tiling engine: Master-Stack (nmaster + mfact), BSP (largest-leaf splits), Columns, Rows, Fibonacci, Floating — with outer/inner gaps and ICCCM size-hint application (min/max/base/increment). Pure geometry, fully unit-tested.
- Software renderer: pixbufs, fills, h/v lines, gradients, alpha blit, scaled blit — clipped, allocation-free in steady state.
- GPU path: runtime GL loader, initially with hand-declared ABI types and inert; made real (upstream headers + working GLX contexts) in v0.1.1.
- X11 backend: connection, capability detection (RandR version, Xinerama, MIT-SHM, XRender, GLX), outputs via RandR 1.2+ CRTC walk with Xinerama and whole-screen fallbacks; window managing with MapRequest/scan split; ICCCM size hints, WM_NAME/WM_CLASS, WM_PROTOCOLS/`WM_DELETE_WINDOW`; EWMH (`_NET_SUPPORTED`, `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`, `_NET_SUPPORTING_WM_CHECK`, desktops); single-WM root ownership via real SubstructureRedirect error trap; key grabs with lock-mask combinations; button grabs (WM mode only); pointer warping; Xft text rendering (runtime-loaded); pixel upload via XPutImage.
- Wayland foundation: from-scratch wire protocol (header marshalling, string/array/new-id/fd args, SCM_RIGHTS fd passing), client connect, registry discovery, roundtrip; session glue binding wl_output modes into oriel outputs. (Replaced by libwayland-client in v0.1.1.)
- WM toolkit extras: line-based IPC (unix socket server, multiple clients, blocking client helper), key=value config parser with sections/colors/hotkey bindings, modifier-name → mask helper.
- Examples: **orion** (tiling WM: 9 workspaces, layouts, focus cycling, mfact/nmaster keys, spawn, IPC), **oriel-bar** (Xft clock bar, EWMH dock), **oriel-info** (introspection tool).
- Tests: 138 unit checks (core, layouts, wire protocol incl. a byte-level fake compositor) + an end-to-end suite that runs orion under Xvfb, spawns a real client, and verifies managing/tiling/IPC.

## Upcoming milestones

### v0.3.0 — "Wayland client toolkit" (current, shipped)

**Goal:** everything a *client* needs on a Wayland desktop — panels, trays, lock screens, nested compositors. *Status: complete; 192 unit checks + Xvfb E2E + Wayland E2E against two real compositors (labwc 0.8.3/wlroots and weston 14 kiosk-shell) all green.*

- **Scanner-less protocol bindings:** `tools/wlscan.py` turns the official protocol XML (vendored in `3rd/protocol/`) into libwayland-compatible client bindings — xdg-shell v7 XML, wlr-layer-shell v4. Generated code is checked in (like the devshim headers), so the build needs no wayland-scanner; regenerating is `python3 tools/wlscan.py <xml> <out> <guard>`.
- **xdg-shell client side:** toplevels (title/app-id/min-size, configure→ack chain, close), popups via positioner, automatic ping→pong (`oriel_wl_window`).
- **wlr-layer-shell client side:** layer/anchor/exclusive-zone/keyboard-interactivity panels and overlays, with per-compositor fallback to xdg toplevel.
- **wl_shm interop:** `oriel_wl_shm_buffer` — memfd + pool + buffer per window; the software renderer draws straight into the mapping (zero copies), commit sends the pixbuf's damage box as `wl_surface.damage`; `wl_buffer.release` tracked.
- **wl_seat client input:** pointer (enter/leave/motion/button/axis-as-scroll), keyboard (enter/leave/key/modifiers/repeat), touch (down/up/motion/frame/cancel) — all normalized to the X11-shaped `ORIEL_EV_*`; the evdev→keysym table is written from scratch (US layout, shift pairs, F1..F20, keypad, editing keys) — still no libxkbcommon.
- **Frame callbacks + opaque hints:** `oriel_wl_request_frame()` and `oriel_wl_surface_set_opaque()` for scanout-friendly regions.
- **wl_output full events:** geometry (position, physical size, make/model), scale and transform collected per bound output (state kept per `wl_out_state`, conn-owned list).
- **Connection upgrades:** version-capped registry binding (`oriel_wl_bind_versioned`) with a bound-proxy registry; `oriel_wl_dispatch` now reads the socket (the old pending-only loop never consumed compositor replies — the bug that hid all configures); non-blocking `oriel_wl_dispatch_pending`; protocol-error reporting with the offending interface name.
- **oriel-bar-wl:** layer-shell bar with 5x7 bitmap clock (v0.5 replaces it with the embedded pixbuf font), xdg fallback, 250 ms tick loop — soaks clean under labwc.
- **E2E:** `tests/e2e_wayland.sh` boots the two compositors headless from a private prefix (`scripts/wl_fetch_compositors.sh`, apt-download + dpkg-extract, no root), runs `tests/wl_smoke` against each, soaks the bar, and checks the keymap. Known quirk recorded in the output: labwc 0.8.3 headless maps layer surfaces but never sends the layer configure (wire verified byte-correct via WAYLAND_DEBUG) — weston covers that path wherever layer-shell exists.
- **Tests:** +17 unit checks (keymap table, damage→commit model) for 192 total.

### v0.4.0 — "Wayland compositor"

**Goal:** Oriel as a compositor library — the same session model, running as a Wayland server. *Status: complete, subsumed by v0.4.1.*

- **Wire:** libwayland-server is the server-side half of the known-good wire library (same project, same ABI discipline as the already-linked client half — one new hard link, zero new upstream dependencies). Its event-loop fd is bridged into the `oriel_loop`, so a compositor built on Oriel keeps its single poll(2) loop.
- **Scanner server role:** `tools/wlscan.py --server` emits handler structs + `wl_resource_post_event` inlines sharing the client role's metadata symbols, so a binary can link both roles — what nested compositing needs. Bindings checked in for xdg-shell, pointer-constraints, relative-pointer (XMLs vendored in `3rd/protocol/`, including the core `wayland.xml`).
- **Core globals:** wl_compositor (create_surface/create_region, v1 cap), wl_region (bounding-box add/subtract), wl_surface (attach/damage/frame/commit/release, damage-buffer, offset), wl_output (geometry/mode/scale/done), and the built-in wl_shm (`wl_display_init_shm`: libwayland maps client buffers; the compositor reads them zero-copy through `oriel_pixbuf_wrap`).
- **xdg-shell server:** wm_base (ping→pong watchdog hooks, positioner with size/anchor validation), xdg_surface (get_toplevel/get_popup, set_window_geometry, ack_configure serial tracking), toplevel (title/app-id → `ORIEL_EV_SURFACE_TITLE/APPID`, min/max → size hints, fullscreen/maximized/minimized state, close), popup (positioner deep-copied at get_popup — the positioner resource may die first; configure at anchor+offset). First commit with a buffer maps the client into the session exactly like an X11 MapRequest: `ORIEL_EV_SURFACE_MAP`, layout applied, configure pushed back.
- **wl_seat server:** pointer (enter/leave/motion/button/axis + frame events), keyboard (keymap served over memfd — built-in US xkb keymap string, or `cfg.keymap_path`; modifiers as XKB masks, repeat info), touch (down/up/frame). Input feeds (`oriel_comp_pointer_motion/button/axis/key/touch`) route to the focused client *and* into the session as `ORIEL_EV_*` — WM policy sees keys first. Pointer-constraints (lock/confine, acknowledged immediately — headless logical pointer) and relative-pointer (motion deltas fan-out to subscribers) both served.
- **Session glue:** the compositor is a real `oriel_session` backend — `apply_geometry` → xdg configure, `set_visible` → activation + keyboard focus, `close_surface` (new backend op; X11 maps it to WM_DELETE_WINDOW, the compositor to `xdg_toplevel.close`, so `oriel_surface_close` finally works backend-neutrally — the v0.2 X11-only implementations moved into the ops table). Composition walks the session's focus order, blitting visible wl_shm buffers (scaled when the client hasn't resized yet) into the output framebuffer; frame callbacks fire per composited frame.
- **Client lifecycle:** accept via the client-created listener, per-client bookkeeping with destroy + destroy-late hooks (the late hook frees the client struct *after* libwayland destroyed its resources — resource teardown is by object id, so surfaces, roles and positioners each own their destructor and clear back-pointers before freeing).
- **Nested mode:** `oriel_comp_new(MODE_NESTED)` renders composed frames into a host compositor window through Oriel's own v0.3 client toolkit (xdg toplevel + wl_shm upload + host frame callback driving the frame loop); host input events feed the compositor's seat through the session handler chain. Verified nested under labwc headless.
- **orion-wl:** example tiling compositor (alt+enter focus cycle, alt+q close, 60 Hz presentation tick headless) — `examples/orion-wl/`.
- **Tests:** `tests/test_comp` — a real libwayland-client connects in-process (socket under XDG_RUNTIME_DIR), does the registry dance, xdg toplevel + shm buffer map, and asserts session tiling, client introspection, keymap fd contents, composition pixels and the close round-trip; both ends pumped without blocking. +32 checks → 224 total. `tests/e2e_compositor.sh`: orion-wl headless + wl_smoke as the client (globals/toplevel/draw+frame/popup/seat/keymap PASS), then orion-wl nested under a real compositor (labwc, wlroots headless — weston kiosk-shell has no wl_seat, recorded in the script). The full v0.3 suites still pass unchanged (Wayland E2E re-run green; Xvfb E2E green).

### v0.4.1 — "Wayland compositor, completed" (current, shipped)

**Goal:** the three v0.4 roadmap lines the 0.4.0 commit did not fully cover. *Status: complete; 230 unit checks + all four E2E suites green.*

- **wl_subcompositor + wl_subsurface** (`server_subsurface.c`): children rendered relative to a parent, in list order (place_above/below reorder it); set_position is pending until the parent commits (spec), and sync mode — the default — caches the child's attached buffer at commit time so it becomes visible only when the parent commits (desync applies immediately and promotes any held state). The interception hooks into the commit path before promotion, composition renders the tree recursively on top of each toplevel, and teardown is id-ordered (each wl_subsurface destructor frees its own entry; orphaned entries are swept when the wl_surface dies first). Verified by `test_subsurface`: sync holds a child commit (framebuffer shows parent pixels), parent commit applies position + held buffer, child renders at (20,30), parent visible outside.
- **Input device backend** (`server_inputdev.c`, public `oriel_comp_inputdev_open/close`): libinput first — runtime-dlopen'd (`libinput.so.10`/`.so`, symbol-checked; never a hard link, per the dependency policy) — then the raw evdev fallback: `/dev/input/event*` opened non-blocking and watched on the oriel loop, decoded with Oriel's own `struct input_event` parser (REL/ABS accumulate to pointer motion on SYN_REPORT, wheels → axis, BTN_* → buttons/touch, KEY_* → seat keys through the served keymap). Both paths feed the public `oriel_comp_*` seat functions, so seat logic is written once; 0 devices is a valid result (nested mode feeds input from the host instead).
- **EGL output, runtime-optional** (`server_egl.c`, public `oriel_comp_egl_available`): libEGL dlopen'd with symbol verification (`eglGetDisplay`…`eglSwapBuffers`); the nested present path probes it first and falls back to the wl_shm upload when the library or the host's EGL platform is missing — Oriel never requires libEGL installed (this sandbox has none, which is exactly why the fallback is the tested path). Full GL composition of client buffers arrives with the v0.5 linux-dmabuf milestone.
- **Test/E2E fixes along the way:** `wl_smoke`/`wl_ls_globals` are built by the default target again (the E2E scripts need them); `scripts/wl_fetch_compositors.sh` now pulls the complete labwc runtime closure (GLES/glvnd, xcb extras, libgudev, libdisplay-info) so a fresh sandbox reproduces the headless compositor prefix first try.

### v0.5 — "Desktop plumbing" (current, shipped)

**Goal:** the pieces a full DE needs beyond windows. *Status: complete, all suites green (312 unit checks; X11, Wayland and compositor E2E).*

- **X11 system tray — DONE (first v0.5 item):** `src/backend/x11/tray.c` implements the XEmbed `_NET_SYSTEM_TRAY` protocol: takes the `_NET_SYSTEM_TRAY_S<screen>` manager selection, broadcasts MANAGER, reparents requesting dock-app icons into a tray host window, serves `_NET_SYSTEM_TRAY_OPCODE` (REQUEST_DOCK; BEGIN/CANCEL_MESSAGE acknowledged), tracks icon resize/undock/destroy, and surfaces icons as `ORIEL_EV_TRAY_ADD/_UPDATE/_REMOVE` session events. Public API: `oriel_x11_tray_new/destroy/attach_tray/count/first/next/host/place/handle_event` (`include/oriel/x11.h`). Plain core Xlib, zero new dependencies. E2E: `tests/xtraywin.c` (a real dock app) proves dock/reparent/track/drop through orion's `tray` IPC command.
- **Notifications — DONE (backend-neutral):** `src/wm/notify.c` + `include/oriel/notify.h`: a session-level notification center (freedesktop-shaped vocabulary: replaces_id, expire_ms, urgency; 5 s default expiry, 0 = sticky), expiry timers on the session loop, `ORIEL_EV_NOTIFY_ADD/_UPDATE/_REMOVE` events with the close reason (closed vs expired), and the `oriel_notify_ipc()` line-protocol helper (`notify <summary> | <body>`, `!` prefix = critical) a DE's IPC gets for free. Deliberately no DBus — that bridge is DE policy on top; the center is the machinery underneath. Unit-tested in `test_interactive`, E2E via orion's `notify`/`notify-count` IPC commands (submit → track → timer expiry).
- **X11 drag-and-drop (XDND v5) — DONE, both roles:** `src/backend/x11/dnd.c`. *Target side:* `oriel_x11_dnd_target_enable()` sets XdndAware on a DE-created window; XdndEnter/Position/Leave/Drop become `ORIEL_EV_DND_*` events (offered type list decoded, including the >3-types XdndTypeList path), the DE answers POSITION with `oriel_x11_dnd_reply()`, and `oriel_x11_dnd_request()` fetches the dropped bytes asynchronously (`ORIEL_EV_DND_DATA`; XdndFinished is sent automatically). *Source side:* `oriel_x11_dnd_begin(_multi)()` starts a drag from a proxy window owning XdndSelection; the WM loop feeds `oriel_x11_dnd_source_motion()` (XdndAware-window discovery by descent), release delivers the drop, and the selection-serving plumbing answers TARGETS/data conversions; the target's Status/Finished replies surface as `ORIEL_EV_DND_STATUS/_FINISHED`. Verified in the Xvfb E2E by `tests/xdndsource.c` — a real source client driving Enter→Position→Status→Drop→(data transfer)→Finished against orion's DE-owned drop zone. (The correct XDND pattern for a WM: XSendEvent delivers to the *creator* of a window, so a WM can only receive drags on windows it created — arming client windows would misroute; DEs use desktop-icon/panel drop zones exactly like orion's.)
- **X11 clipboard manager — DONE:** `src/backend/x11/clip.c` (ICCCM 2.6.3 + the freedesktop clipboard-manager spec): owns CLIPBOARD_MANAGER (MANAGER broadcast), answers the SAVE_TARGETS conversion (target list from the request property, TARGETS-of-CLIPBOARD fallback), converts CLIPBOARD per target (INCR politely skipped, 8 MiB cap), takes CLIPBOARD ownership, and only then replies to the requestor — the spec's timing rule (the owner exits once it sees the reply). Re-serves the adopted data to pasters (TARGETS + SAVE_TARGETS/MULTIPLE markers, plain targets, MULTIPLE pairs) until a new owner's SelectionClear stands it down. Public API: `oriel_x11_clip_new/destroy/attach_clip/is_owning/count/handle_event`. E2E: `tests/xclipclient.c` (a real owner: copy → serve pastes → SAVE_TARGETS exit dance) proves adoption and that a fresh paste after the owner died returns the exact bytes.
- **Screen capture — DONE, both backends:** `src/backend/x11/capture.c` — `oriel_x11_capture(_screen/_window)`: banded XGetImage with mask-driven pixel conversion (any 24/32-bit TrueColor server: Xorg, Xvfb, Xephyr; 128-row bands keep requests small), returning an `oriel_pixel_buffer`. E2E: orion's `shot` IPC command writes a verified 1024x768 P6 PPM through it. Wayland side (`src/backend/wayland/screencopy.c`): the wlr-screencopy client — `oriel_wl_capture_begin/size/stride/finish/destroy` negotiates the format (v3 buffer-event list incl. buffer_done), pools a memfd, copies, corrects Y-invert, and returns an independent pixbuf. Protocol bindings generated by wlscan from the vendored XML (`3rd/protocol/wlr-screencopy-unstable-v1.xml`), still no wayland-scanner. E2E: `tests/wl_shot.c` captures a live 1280x720 frame under labwc (non-blank verified).
- **Color — DONE:** per-output gamma through runtime-resolved RandR symbols (XRRGetCrtcGammaSize/Get/Set/Alloc/Free in the dyn layer): `oriel_x11_output_gamma_size/get/set_gamma` with automatic ramp resampling (a DE uses any n; the server's length is an implementation detail) + `oriel_gamma_temperature()` (the sct-shaped 1000-10000 K curve with brightness) and the ICC-in-X property convention (`oriel_x11_icc_get/set` on `_ICC_PROFILE`, bumping the version marker; parsing stays DE business — no lcms2). E2E: orion's `temp 3000` applies ramps to the RandR output under Xvfb; `icc` round-trips a 16-byte blob through the root property. Unit tests cover the ramp curve (linearity at 6500 K, warmth at 3000 K, monotonicity, brightness scaling).
- **Text — DONE:** the classic public-domain 5x7 ASCII table compiled in (`src/render/font.c` + generated `font5x7.h`; `tools/mkfont.py` regenerates from the upstream glcdfont table). `oriel_text_width/height`, `oriel_draw_text(_scaled)` with pen-advance returns; integer nearest-neighbor scaling keeps the pixel look. Any backend draws text now — headless pixbufs, wl_shm, X — with zero Xft/fontconfig/font files. oriel-bar-wl's private digit table was deleted; it draws the clock through the shared font. Unit-tested (metrics, gap column, block structure at scale 2).
- **IPC v2 — DONE:** length-prefixed binary framing (`ORI1` magic + u32 LE payload length) multiplexed on the same socket as the v0.1 line protocol, auto-detected per message (`oriel_ipc_call_v2`; the server frames v2 replies identically, so payloads may contain newlines/binary). The stable CLI `tools/oriel-remote.c` ships: one command for every Oriel WM/DE (`oriel-remote [-s sock] [-l] <cmd>`), v2 by default, `-l` for line mode, socket autodiscovery ($ORIEL_IPC_SOCK, then /run/user/$UID/oriel-*.sock). Unit-tested with a forked server (both framings, multi-line payloads, error replies, dead-server detection); E2E runs oriel-remote against orion in both framings.
- **Seat/session — DONE:** `src/wm/seat.c` + `include/oriel/seat.h`: three modes tried in order — logind (dlopen'd libsystemd.so.0, TakeControl(false) over the session bus, opaque-pointer signatures only — no headers, no struct mirrors; falls back silently when absent), direct VT (VT_PROCESS mode, SIGUSR1/2 via signalfd on the session loop, VT_RELDISP handshake, auto-ack so a DE can never wedge VT switching), and NONE (nested/headless — every call a safe no-op). `ORIEL_EV_SESSION` events now carry `u.session` (what/active/vt). Unit-tested in NONE mode; the logind and VT paths need a real console, which CI/sandboxes do not have — they degrade to NONE here, exactly as designed.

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

Small, tested C99. PRs that add a build-time dependency will be redirected to runtime loading or rejection unless the library is genuinely known-good and irreplaceable (the libwayland-client bar) — the dependency policy is the product. Every feature lands with tests; WM-facing features additionally extend the Xvfb end-to-end suite when possible.
