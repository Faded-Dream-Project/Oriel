# Oriel Roadmap

**Goal:** a fully stable library for building window managers, compositors and desktop environments, with everything wlroots offers on Wayland **plus** a first-class X11 window-management toolkit, which wlroots does not provide.

**Release rule:** Oriel 1.0 ships only when X11 **and** Wayland are both ready. X11 is built first, but it does not release 1.0 on its own.

**Parity reference:** wlroots `0.21.0-dev`, commit `3fc117bf` (2026-12-22). wlroots keeps moving, so re-check the parity table before every Oriel release.

---

## 1. Rules

1. An item is ticked only when a test that **fails without it** runs in CI and passes.
2. A phase is complete only when every item and its exit gate are complete. No "shipped, with exceptions".
3. No stubs in public headers. If it isn't implemented, it isn't declared.
4. No hand-declared external ABIs. Use the real headers, even for `dlopen`'d libraries.
5. Every bug fix adds a regression test.
6. Untested hardware paths are marked **experimental**, not complete.

### Working through this file (for coding models)

- Work top to bottom. Do not start a phase until the previous exit gate passes.
- Take one subsection at a time; commit and push after each.
- Tick a box only after its test has run and passed. Without CI yet, run it locally and name the test in the commit message.
- If something can't be tested in your environment (real GPU, TTY, hardware), leave it unticked and say why.
- Never weaken, skip or delete a test to make it pass.
- Split a large item into smaller checkboxes before starting it.

---

## 2. Design decisions

| Decision | Choice |
| --- | --- |
| Libraries | Split into `liboriel-core`, `liboriel-x11`, `liboriel-wayland` |
| Dependencies | Core and X11 stay small. Wayland uses the real stack (libdrm, GBM, EGL, libinput, xkbcommon, libseat, libudev, libdisplay-info, pixman) |
| X11 transport | Stay on Xlib for 1.0. Use libXi, libXrandr, libXcomposite, libXdamage, libXfixes, libXrender, libXext, libXtst |
| Language | C99, `-Werror` in CI |
| API stability | Core, X11 and Wayland all frozen together at 1.0. Everything before 1.0 may change |
| Policy | Oriel provides mechanism. The WM decides policy (focus, placement, workspaces, keys) |

The old "only libX11 and libwayland-client" rule cannot coexist with wlroots parity. It now applies to nothing but `liboriel-core`.

## 3. Current state (0.6.0)

Usable as a prototype. The earlier "complete, all tests green" labels for 0.1–0.6 are withdrawn: the code exists, but it has crashes, stubs and missing behaviour. All of it is re-verified under the rules above.

**Phase 0 is COMPLETE** (exit gate met): `make check` and `make check-x11` green on two distributions -- Ubuntu 24.04 and Fedora 41 via GitHub Actions (including the ASan+UBSan builds) -- plus the sandbox fresh-clone runs. See `.github/workflows/ci.yml`.

---

## Phase 0 — Stop the bleeding (0.7)

### Crashes and hangs
- [x] Hash map loops forever once tombstones fill the table (`core/map.c`)
- [x] Compositor segfaults when a client destroys a buffer, then its surface
- [x] Nested compositor recurses until stack overflow on input
- [x] IPC client disconnect kills the process with SIGPIPE
- [x] logind: `sd_bus_call_method` declared without `ret_error`
- [x] SHM pool truncation can raise SIGBUS (`wl_shm_buffer_begin_access`)

### Build and tests
- [x] Builds on Ubuntu 24.04 (libwayland 1.22), or the minimum version is enforced
- [x] All build headers documented (Xcursor, XScreenSaver, EGL)
- [x] System headers preferred over `3rd/devshim`; remove `/home/z` paths
- [x] `tests/ipc_ping` built automatically
- [x] Unit tests never take over a real VT and pass as root
- [x] Remove committed binaries, `.deb` and test output

### Wrong behaviour
- [x] Subscribe to events on managed X11 windows (title, urgency, state, enter, focus)
- [x] Answer `ConfigureRequest` for managed windows
- [x] Unmanage withdrawn windows
- [x] Don't overwrite the workspace a map handler chose
- [x] Assign surfaces to outputs; fix multi-monitor tiling
- [x] Allow sending a window to workspace index 0
- [x] New Wayland windows can receive keyboard focus
- [x] One evdev keycode convention everywhere (off-by-8, modifier codes)
- [x] Destroy frame callbacks after `done`
- [x] NULL buffer attach unmaps the surface
- [x] libinput opens devices (currently none)
- [x] Touch events use surface-local coordinates, not screen coordinates
- [x] evdev fallback handles absolute pointer input (verify first)
- [x] Focusing a surface through the session API moves real input focus
- [x] VT switching cannot hang when the app ignores it
- [x] Deleting or adding watches and timers during dispatch is safe
- [x] Idle callbacks run before the loop sleeps
- [x] Gradients correct; every drawing operation records damage
- [x] SHM segment mode 0600
- [x] Remove or implement every declared stub

**Exit gate (MET):** clean build and all suites green on two distributions, under ASan and UBSan -- Ubuntu 24.04 + Fedora 41 CI runs green (Actions, `ci` workflow), sandbox fresh-clone green.

---

## Phase 1 — Foundations for stability (0.8)

Do this before adding features. It changes the API.

- [x] CI: GCC and Clang; Debian, Fedora, Arch; x86_64 and aarch64
- [x] ASan, UBSan, static analysis on every change; Valgrind nightly
- [x] Coverage reported, with a minimum that only goes up
- [x] Object model with signals/listeners that can be removed
  - [x] `oriel_signal`/`oriel_listener` core with emit-mutable semantics (removal of self/next/any listener, add-during-emission, nested emission) — `test_signal` in tests/test_core.c, plain + ASan builds
  - [x] `oriel_object` base on every public object; session listener add/remove
        (session, surface, output, workspace, the role objects, x11,
        notify center/seat/ipc all embed it — `test_object_base` in
        tests/test_interactive.c checks the type identity of each and
        the destroy signals; listener removal incl. self-removal and
        removal mid-emit: tests/test_core.c's oriel_session_remove_
        listener cases)
- [x] Destroy signals on every object; documented ownership and lifetimes
      (§2.1 complete: surface/output/workspace/session/oriel_x11/tray/clip/
      DND landed earlier; toplevel/popup/layer-surface role objects,
      notification and tray-icon objects now carry the oriel_object base
      with destroy signals -- child roles signal BEFORE their owning
      surface; tested by test_comp 209 checks, test_interactive 288 checks,
      xmapws role tests, and the ASan gate which caught and verified the
      fix of two real teardown bugs in this work)
- [x] Re-entrancy safe dispatch (objects may be destroyed inside callbacks)
- [x] No global singletons (`SEAT`, `SHM`, `g_dev`): multiple instances
      work (grep: no `SEAT`/`SHM`/`g_dev` survives; `test_two_instances`
      in tests/test_comp.c runs TWO full compositors, each with its own
      seat/shm/buffers, in one process)
- [x] Remove fixed limits (64 tiles, 16 handlers, 256 clients) -- and
      every other cap of the same family found by a tree-wide sweep:
      the layout scratch arrays (65th window: `test_error_returns` in
      tests/test_interactive.c), the focus-cycle candidates (70th
      window: `test_focus_cycle_no_cap`, same file -- the old cands[64]
      hid the 65th+ from Alt-Tab), `_NET_CLIENT_LIST`'s 256-window cap
      (xmapws' 257-window section), and the clipboard TARGETS reply's
      64-entry cap (xclipclient's copy-many/targets modes + the e2e_x11
      70-format section; NTARGETS 72 with every format present).  Event
      handlers/listeners were already linked lists (no 16-cap ever
      existed).  Fixed-size string buffers that mirror public ABI
      fields (title[128], appid[64]) are sizes, not caps.
- [x] Error returns instead of abort or silent ignore
      (`test_error_returns` in tests/test_interactive.c: bad handles,
      junk workspaces, invalid geometry all return errors; the config
      and IPC fuzz targets have never aborted on hostile input --
      588k iterations, zero crashes.  Two deliberate, documented
      exceptions: the oriel_x* allocation family aborts on OOM by
      contract, and oriel_fatal() is the explicit unrecoverable log
      path)
- [x] Surface, output and workspace membership are explicit (§6/§6.1:
      objects + set_output/set_workspace, sticky -> workspace NULL and
      visible on every workspace of its output, docks/panels visible
      across all workspaces, override-redirect chrome reported as
      map/unmap with no workspace, layer surfaces bound to one output
      with exclusive zones; tested by test_interactive 277 checks,
      xmapws OR lifecycle, e2e_compositor layer section; break attempt:
      with the layer global disabled the e2e fails at 'the bar never
      mapped')
- [x] Custom layouts and custom workspace models possible from the
      public API (`oriel_session_register_layout` +
      `oriel_workspace_impl.tiled`, include/oriel/layout.h:
      `test_layout_registration` in tests/test_interactive.c; the
      whole path runs end-to-end in e2e_compositor.sh via
      examples/custom_layout.c -- including its -asan twin in
      check-comp-asan)
- [x] Symbol visibility, soname, ABI check in CI (liboriel.so.0 +
      version script; tests/check_abi.sh compares THREE baselines
      against the -g-built DWARF: exported symbols, function
      signatures, public struct layouts + soname; runs in the
      gcc-static-analysis CI job; a scratch signature change and a
      scratch struct-layout change were both caught with exact diffs
      before reverting -- see the 43ee4ee commit)
- [x] Reference docs for every public function (tools/check_docs.py
      in 'make check' fails on any undocumented public declaration
      and on any exported function declared in no public header; 288
      declarations documented; the cross-check also found 69 internal
      helpers leaking into the exported ABI via the oriel_* wildcard,
      now hidden -- 479 -> 412 exported symbols)
- [x] Fuzzers with coverage guidance: IPC, config, X11 property
      parsing, Wayland requests (tools/oriel-fuzz runs all four
      targets; tests/fuzz_cov.sh drives the --coverage-built harness
      per input and keeps corpus files that reach NEW gcov line
      coverage; 'make fuzz' replays the whole corpus as a regression
      gate; both gates run in check-all.  30-minute soak runs of
      every target: see PROGRESS.md)

**Exit gate:** `orion` and Eos ported to the new API with no private headers. **MET** —
`make check-public-headers` compiles orion, orion-wl and Eos with the
`-Isrc` word removed from CFLAGS (any private include breaks the
build) and greps the examples for non-public includes; the Wayland
end-to-end suites run under ASan/UBSan through `make check-comp-asan`
(e2e_compositor.sh AND e2e_wayland.sh with -asan twins).  Both run in
`make check-all` and the CI compositor-e2e job; green on run
51936831420.  The ASan run caught a real type-confusion
(role_data held a layer_role* read as xdg_role*) on its first run --
fixed, and the run is its regression test.

---

## Phase 2 — X11 window management (0.9) — PRIORITY

### ICCCM
- [x] `WM_STATE`, withdraw, iconify and `WM_CHANGE_STATE` (protocol
      machine: xmapws' WM_CHANGE_STATE/WM_STATE section -- NormalState
      while mapped, the §4 refuse-without-grant default, IconicState
      after a granted iconify, stays managed; against a REAL xterm:
      the e2e_x11 real-client section, self-fetching a hermetic
      xterm/xprop/xrandr bundle -- Normal while managed, iconified by
      WM_CHANGE_STATE from a real client, restored to Normal by
      _NET_ACTIVE_WINDOW, and the graceful-withdraw path
      (_NET_CLOSE_WINDOW -> WM_DELETE_WINDOW -> the client exits ->
      unmanaged).  That real-client run caught a real bug: orion's
      ACTIVATE grant focused without restoring the minimized window,
      so a real xterm stayed iconified forever -- fixed in orion.c)
- [x] Synthetic `ConfigureNotify` (ICCCM 4.2.3: the WM tells the
      client its FINAL geometry at map, even when nothing moved and
      no real XConfigureWindow event can exist -- oriel_x11_send_
      synthetic_configure in window.c, wired into the MapRequest
      path.  Protocol test: xmapws maps a window NOTHING moves and
      asserts a ConfigureNotify still arrives with the exact
      unmoved geometry; real-client test: xev -- a client that
      PRINTS its events -- receives 2 configures at map (the
      synthetic plus the tiling's real one).  The extra map-time
      event exposed a naive first-event read in the e2e's fullscreen
      driver (xtestwin's wait_configure was one-behind); it now
      settles on the LAST configure, like a real toolkit -- expected
      values unchanged)
- [x] Focus models: input hint, `WM_TAKE_FOCUS`, real event
      timestamps (ICCCM 4.1.7, all three models in ONE shared helper
      -- oriel_x11_apply_focus: WM_TAKE_FOCUS clients get the
      ClientMessage with a real tracked server timestamp and are
      never force-focused; Input=false clients are never focused;
      passive clients get SetInputFocus with the timestamp.
      Protocol test: xmapws' focus-models section asserts each model
      -- the take-focus message arrives with a NONZERO timestamp,
      the server focus is not forced on that client, Input=false is
      refused, and a plain client is granted.  Real client: xev
      receives FocusIn under the passive model.  FOUND AND FIXED a
      real bug: the session-API focus path did a raw XSetInputFocus
      that bypassed the models entirely -- force-focusing
      WM_TAKE_FOCUS and Input=false clients behind the WM's back;
      both paths now share the helper)
- [x] `WM_S0` manager selection, `--replace` handover (ICCCM 4.3:
      oriel_x11_take_wm_selection acquires WM_S<screen> on an internal
      window with CurrentTime -- never a stale tracked timestamp; the
      server rejects earlier-than-owner takes, found re-taking after
      a usurper -- and broadcasts MANAGER on the root.  SelectionClear
      releases the root redirect and dispatches the new
      ORIEL_EV_WM_REPLACED (orion exits cleanly on it); every
      SelectionRequest is answered per ICCCM 2.2.
      oriel_x11_replace_wm implements --replace: take the selection
      from the running WM, wait bounded (~5s) for it to let go, then
      own the root.  Protocol test: xmapws' selection section (take +
      MANAGER heard on the root, a usurper forces WM_REPLACED, the
      redirect is released and re-taken).  Real-client test: the e2e
      runs TWO orions on one Xvfb with a live xterm -- orion-B
      --replace takes over, orion-A exits, B adopts the SAME client,
      the client survives, and WM_S0 is held afterwards.  ABI: three
      new public symbols; baselines regenerated in this commit)
- [x] `WM_NORMAL_HINTS` including aspect and gravity (min/max/base/inc
      were already parsed and applied; now the full set: PAspect is
      read into oriel_surface_info + oriel_hint and enforced in
      oriel_hint_apply -- the granted width stays, the height moves
      into [min,max] with rounding that can never re-violate the
      boundary it fixes -- and PWinGravity anchors a hint-shrunk
      window inside its tile (all nine gravities, NW the default).
      Unit tests: test_layout.c's aspect/gravity cases (2:1 fixed,
      3:2..16:9 range, all gravity anchors).  Real-X test: xmapws
      derives the slot's tile with a plain probe window, then the
      same slot with 2:1 + CenterGravity: the session info AND the
      server-side geometry (XGetGeometry) must satisfy the aspect and
      be centered in the tile.  That test exposed a REAL library
      bug, fixed: oriel_session_commit pushed geometry into the
      WM's Xlib buffer but never flushed it -- a DE reading the
      server right after commit saw stale state; apply now flushes
      (committed means on the wire))
- [x] `WM_TRANSIENT_FOR`, window groups, modal dialogs (ICCCM
      4.1.2.6 + 4.1.2.4: WM_TRANSIENT_FOR and WM_HINTS window_group
      parse into oriel_surface_info; a transient stacks above its
      leader when it maps, a leader's raise carries its transients,
      and iconify/restore moves the group together -- the
      dialog-answers-its-leader semantics a non-reparenting WM owes.
      Real-X test: xmapws maps M + dialog D (XSetTransientForHint +
      WindowGroupHint), asserts the parsed fields, the stacking order
      (XQueryTree readback), that D stays above M across M's raise,
      and that minimizing M iconifies D and restoring M restores D
      (WM_STATE read back from the server).  TWO REAL LIBRARY BUGS
      FOUND AND FIXED by that test: (1) oriel_session_set_surface_id
      bumped its id counter with '>' not '>=', so a re-keyed surface
      could leave the counter equal to its own adopted id and the
      NEXT add_surface re-issued that id as a temp key -- silently
      overwriting the adopted surface's by_id entry (the test's
      leader vanished from lookups the moment its dialog was
      added); (2) oriel_session_commit's pushes could sit in the
      backend's output buffer forever -- no X event might ever
      arrive to trigger Xlib's implicit flush (exactly the
      direct-call DE path); a backend flush op now ends every
      commit: committed means on the wire)
- [x] `WM_HINTS`, `WM_CLASS`, `WM_COLORMAP_WINDOWS` (WM_HINTS:
      Input + urgency were done, window_group with B5; now
      initial_state == IconicState starts the client ICONIFIED --
      the map is granted then the WM iconifies at once (WM_STATE
      Iconic from the server), and restore works.  WM_CLASS: live
      changes tracked (PropertyNotify -> app-id).  WM_COLORMAP_
      WINDOWS: parsed into the new wm_colormap_windows atom, and
      on every focus grant the WM installs the list bottom-to-top
      then the window's own colormap on top (the spec order;
      verified via XListInstalledColormaps -- the server keeps one
      hardware slot, so the LAST install wins, which is exactly the
      ordering that is asserted))
- [x] Text properties converted correctly (UTF-8, compound text)
      (non-UTF8/STRING encodings go through
      Xutf8TextPropertyToTextList instead of a raw byte copy --
      COMPOUND_TEXT round-trips: the test converts real UTF-8 to
      COMPOUND_TEXT client-side (Xutf8TextListToTextProperty), sets
      WM_NAME, and the WM's parsed title must equal the original
      UTF-8)
- [x] Save-set: clients survive a WM crash or restart (XAddToSaveSet
      at manage, XRemoveFromSaveSet at unmanage so a normal exit does
      not remap withdrawn windows; e2e: a REAL xterm under orion is
      iconified (server state IsUnmapped, read by the new tests/
      mapstate client), then orion is KILLED -9 -- the X server
      remaps the save-set window and mapstate reads IsViewable, and
      the xterm process itself survived.  The e2e also found and
      fixed a pid-reuse hazard: a "kill" of a WM pid that exited
      long before can murder whatever recycled it -- a later
      section's Xvfb died to exactly this)

### EWMH (every hint, advertised only if implemented)
- [ ] Root properties: supported, client lists (mapping and stacking order), desktop count, names, geometry, viewport, current, active, workarea, supporting check, showing desktop
- [ ] Root messages: close, move/resize, restack, request frame extents, state, active window, desktop changes
- [ ] All `_NET_WM_STATE` values
- [ ] All window types, mapped to sensible roles
- [ ] Struts and partial struts applied to the usable area
- [ ] Allowed actions, frame extents, PID, ping, sync request, user time, focus-stealing prevention, icons, fullscreen monitors, compositor bypass

### Stacking and management
- [ ] Real stacking layers with raise, lower and restack
- [ ] Tiling, floating and stacking managers all supported
- [ ] Reparenting and non-reparenting modes
- [ ] Borders, server-side title bars, buttons, client-side decoration hints
- [ ] Interactive move/resize with all eight edges and sync counter
- [ ] Focus-follows-mouse optional, not forced
- [ ] Restart the WM in place without losing layout state

**Exit gate:** a conformance suite covers every item above, and the app matrix passes: GTK 3/4, Qt 5/6, SDL, Java/Swing, Firefox, Chromium, Electron, Wine, Steam, mpv, a full-screen game, xterm, Emacs.

---

## Phase 3 — X11 platform (0.10, X11 preview)

- [ ] RandR: modes, rotation, scaling, primary, DPI, VRR property, hotplug without rebuilding objects
- [ ] XInput2: hotplug, smooth scroll, touch, tablets, gestures, pointer barriers, device settings
- [ ] XKB: layouts, switching, compose, repeat, layout-independent bindings
- [ ] Key and button bindings: chords, release bindings, regrab on `MappingNotify`
- [ ] XIM text input for WM prompts
- [ ] Compositing manager: Composite, Damage, XRender and GL paths, opacity, unredirect, Present/vsync
- [ ] Clipboard, primary selection, INCR transfers, XDND (all roles)
- [ ] System tray (XEmbed) complete, XSETTINGS, startup notification
- [ ] Cursors, idle, DPMS, screen saver, gamma, ICC
- [ ] Capture of screen, window and region; XTest input helpers
- [ ] Session: autostart, lock support, logind suspend and resume
- [ ] Every X error handled: windows dying mid-request never crash

### X11 exit gate (not a 1.0 release)
- [ ] No open crash, hang, data-loss or security bugs
- [ ] 72-hour stress run (window churn, hotplug, restarts): no leaks or growth
- [ ] At least one tiling and one stacking WM, built on public API only, used daily for 30 days

---

## Phase 4 — Wayland backends and seat (0.11)

- [ ] Backend interface and multi-backend
- [ ] DRM/KMS: atomic and legacy, hotplug, modes, hardware cursor and planes, VRR, tearing, multi-GPU, DRM leasing, gamma, HDR metadata
- [ ] libinput: keyboard, pointer, touch, tablet tool and pad, switches, gestures
- [ ] Session through libseat: device open, pause and resume, VT switch (replaces the hand-written logind code)
- [ ] Headless, nested Wayland and nested X11 backends
- [ ] Suspend/resume, GPU reset and unplug recovery
- [ ] Output, output layout, cursor, keyboard groups, xkbcommon keymaps

**Exit gate:** a compositor runs from a bare TTY on Intel, AMD and NVIDIA.

## Phase 5 — Rendering and scene (0.12)

- [ ] Renderer and texture interfaces
- [ ] pixman, GLES2 and Vulkan renderers
- [ ] Allocators (GBM, DRM dumb, shm, udmabuf) and swapchains
- [ ] dmabuf import/export, format modifiers, explicit sync
- [ ] Scene graph: damage tracking, occlusion, direct scan-out, output transforms, fractional scaling
- [ ] Colour management and colour representation, HDR
- [ ] Image tests for every renderer

## Phase 6 — Protocols (0.13)

Versions are those wlroots implements at the reference commit, or newer.

- [ ] **Core:** compositor 6, subcompositor, shm 2, seat 9, output 4, data device 3
- [ ] **Shell:** xdg-shell 7 (complete: popups, grabs, positioners, ping), layer-shell 5, xdg-decoration, KDE server decoration, xdg-output, xdg-dialog, xdg-activation, xdg-foreign v1/v2, toplevel icon, toplevel tag, system bell
- [ ] **Buffers and timing:** linux-dmabuf 5 with feedback, wl_drm, syncobj, presentation-time 2, viewporter, fractional-scale, single-pixel-buffer, alpha-modifier, content-type, tearing-control, colour management 2, colour representation, background effect, wl_fixes
- [ ] **Input:** relative pointer, pointer constraints, pointer gestures, pointer warp, cursor shape, tablet v2, text-input v3, input-method v2, virtual keyboard, virtual pointer, keyboard shortcuts inhibit, transient seat
- [ ] **Desktop:** primary selection, data control (wlr and ext), foreign toplevel list and management, workspace (ext), idle notify, idle inhibit, session lock, output management, output power, gamma control
- [ ] **Capture and security:** screencopy, export-dmabuf, ext image capture source and copy capture, security context, DRM lease

Each protocol needs: full request handling, correct protocol errors, survival of destroy-in-any-order, and a client test.

## Phase 7 — XWayland (0.14)

- [ ] Server lifecycle, lazy start, restart after crash
- [ ] XWayland shell
- [ ] X window manager reusing the Phase 2 ICCCM/EWMH code
- [ ] Clipboard, primary selection and drag-and-drop bridging both ways
- [ ] Scaling, cursors, focus, override-redirect windows

## Phase 8 — Oriel 1.0 release gate (X11 and Wayland)

- [ ] Every parity row below is complete
- [ ] WLCS conformance suite integrated and passing
- [ ] Protocol fuzzing runs continuously with no open findings
- [ ] Real-hardware test matrix recorded for each release
- [ ] One external compositor built on public API only, used daily for 30 days
- [ ] X11 exit gate re-run and still passing
- [ ] Core, X11 and Wayland APIs frozen
- [ ] No open crash, hang, data-loss or security bugs on either backend
- [ ] 72-hour stress run on both backends: no leaks or growth
- [ ] Release candidates, changelog, migration notes, security policy

---

## wlroots parity table

| wlroots area | Phase | Oriel 0.6.0 |
| --- | --- | --- |
| DRM backend | 4 | Missing |
| libinput backend | 4 | Keys, relative + absolute pointer, buttons, scroll, touch down/motion/up (fake-tested); tablet, gestures, switches pending |
| Session (libseat) | 4 | Partial, unsafe |
| Headless / nested Wayland | 4 | Partial, broken |
| Nested X11 | 4 | Missing |
| pixman / GLES2 / Vulkan | 5 | Missing (own software blitter; EGL nested output only) |
| Allocators, dmabuf, sync | 5 | Missing |
| Scene graph | 5 | Missing |
| Core protocols | 6 | Partial, old versions |
| xdg-shell | 6 | Partial |
| Layer shell, server side | 6 | Missing |
| Other protocols | 6 | Mostly missing (relative pointer and constraints partial) |
| XWayland | 7 | Missing |

## Phase 9 — Windows and macOS research (post-1.0)

**Goal:** Oriel is a library for building window managers, window systems and desktop environments. On Windows and macOS it must **own the desktop**, as it does on Linux: Oriel composites the screen and manages windows. A shell or tiling tool running on top of DWM or WindowServer does **not** meet this goal.

**What is not known yet:** neither system offers a supported way to replace its compositor. Apps and the graphics stack depend on private interfaces. So the first phase finds out what has to be replaced, before any design.

- [ ] Windows VM: stop DWM and record what each app type still draws and why it fails (Win32, browser, WinUI, game)
- [ ] Windows: document every interface apps, win32k and the graphics stack need from DWM
- [ ] macOS VM on Apple hardware: document what apps need from WindowServer, and which protections block replacing it
- [ ] docs/research/: findings with evidence, per OS version, including what failed

**Exit gate:** a written design per OS for Oriel taking over, proven by a prototype that puts one unmodified app's window on screen **without** DWM or WindowServer compositing it. If that cannot be done yet, record why and keep the item open. Do not substitute a shell and tick it.

## Phase 10 — Oriel as the Windows desktop

- [ ] Oriel composites the screen with DWM not running
- [ ] The interfaces from Phase 9 implemented, so unmodified apps draw and take input
- [ ] Public session, surface, output and workspace API drives real app windows
- [ ] A WM and a desktop environment built on it with public headers only
- [ ] One-command restore to the stock desktop, including after a crash or failed boot

**Exit gate:** daily use in a VM with the Phase 9 app set, then restore to stock.

## Phase 11 — Oriel as the macOS desktop

- [ ] Oriel composites the screen in place of WindowServer
- [ ] The interfaces from Phase 9 implemented, so unmodified apps draw and take input
- [ ] Same public API, WM and desktop environment as Windows
- [ ] One-command restore to the stock system

**Exit gate:** as Phase 10.

### Rules for Phases 9–11

- VMs with snapshots only, never a main machine. Turning off system protections happens only inside them.
- Separate and opt-in: nothing here is built or installed by default.
- Each OS update can break it. State the exact versions tested.

## Not planned

- A widget toolkit, theming engine or animation framework
- Shipping a WM or DE as a product (examples only)
- FreeBSD and big-endian: after 1.0, unless a maintainer takes them on

---

## Appendix: version history 0.1–0.6 (labels withdrawn)

The milestones below were shipped before this roadmap's rules existed. Their "complete, all tests green" labels are withdrawn (see §3); the record is kept as a description of what the code in tree actually does.

- **0.1.0 Foundation** — core (lists, buffers, maps, log, poll(2) loop with timerfd/signalfd, idle callbacks), unified event model, session model, tiling engine (Master-Stack, BSP, Columns, Rows, Fibonacci, Floating; size hints), software renderer, X11 backend (RandR outputs, managing, ICCCM size hints/protocols, EWMH basics, key/button grabs, Xft text, SHM fast path), Wayland wire foundation, IPC + config, examples (orion, oriel-bar, oriel-info).
- **0.1.1 Known-good dependencies** — libwayland-client replaces the hand-written wire; real `GL/gl.h`/`glx.h` headers with runtime dlopen; real RandR/Xinerama/Xft headers; pkg-config feature probes; `3rd/devshim` header fallback for header-less sandboxes.
- **0.2.0–0.2.1 Interactive** — workspaces (map/unmap, `_NET_WM_DESKTOP`), commit drives backend ops (XMoveResizeWindow/map/unmap), X11 surface ids = XIDs, drag engine with snapping, RandR hotplug, XKB indicators, urgency tracking, Xcursor/XScreenSaver (dlopen), damage tracking, opt-in reparenting decorations, oriel-shot, per-window key grabs, output-relative focus.
- **0.3.0 Wayland client toolkit** — scanner-less protocol bindings (`tools/wlscan.py` from vendored XML), xdg-shell + wlr-layer-shell clients, wl_shm zero-copy buffers, wl_seat input normalization with a from-scratch evdev→keysym table, frame callbacks, wl_output events, version-capped binding, oriel-bar-wl, E2E against labwc/weston.
- **0.4.0–0.4.1 Wayland compositor** — libwayland-server bridged into the oriel loop; wl_compositor/region/surface/output + built-in wl_shm; xdg-shell server (toplevel/popup/positioner); wl_seat server (pointer/keyboard/touch, keymap over memfd); session glue as a real backend (configure/activation/close); client lifecycle with destroy-late hooks; subsurfaces (sync mode); libinput + raw evdev input devices; optional EGL present path (dlopen, SHM fallback); nested mode via the client toolkit; orion-wl example.
- **0.5 Desktop plumbing** — XEmbed system tray, backend-neutral notification center, XDND both roles, X11 clipboard manager (SAVE_TARGETS adoption), screen capture both backends (XGetImage bands; wlr-screencopy client), gamma/ICC properties, embedded 5x7 font, IPC v2 binary framing + oriel-remote, seat/session (logind dlopen → direct VT → NONE).
- **0.6.0 Proving it** — Eos test DE (public API only: workspaces, tiling, dock panel with strut, toasts, launcher, tray host, IPC), deterministic mutation fuzzer (IPC framing + Wayland wire), performance budgets enforced by `make bench`.
