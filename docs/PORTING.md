# PORTING.md — what Oriel depends on, platform by platform

Status: planning document for the Windows (Phase 9) and macOS
(Phase 10/11) work in `Roadmap.md`.  Written **before** any port
code exists; every "current" claim below was verified against the
tree by grep (`include/oriel/*.h`, `src/`) on 2026-12-26 and must be
re-audited when the freeze work starts.

The long-term goal is for Oriel to own the desktop.  The stages are
fixed in the roadmap: first a shell and window manager ON TOP of the
native window system (DWM on Windows, WindowServer on macOS), then a
separate experimental research phase on hooking or replacing them.
This file says what the code needs to get there without breaking the
1.0 API freeze.

## 1. The public API today: almost pure C99

`include/oriel/*.h` (23 headers) is the ABI surface (`tests/check_abi.sh`
enforces it).  Its includes are, with ONE exception, C99 only:
`stdbool.h`, `stdint.h`, `stddef.h`, `stdarg.h`, `stdlib.h`, `string.h`.

The exception:

| Header | Non-C99 include | Why | Freeze action |
| --- | --- | --- | --- |
| `oriel/util.h` | `unistd.h`, `errno.h` | Vestigial — no `unistd.h` symbol is used by the header's inline code (verified: no `read`/`write`/`getpid`/`isatty`/`access` references) | Delete both includes before the freeze; nothing in the API needs them |

No X11, Wayland, POSIX-socket or filesystem type leaks into the
public headers.  The backends appear only as opaque pointers
(`oriel_x11 *`, `oriel_wl_conn *`) and C enums.  This is the single
most important porting property: **the ABI is portable today, with
one header to fix.**

## 2. Where the implementation really depends on what

### 2.1 POSIX (works on Linux, the BSDs, macOS)

- **`poll(2)` event loop core** — `src/core/loop.c`.  POSIX `poll`
  is the integration seam; timers and signals, however, are NOT
  portable (below).  POSIX defines poll:
  https://pubs.opengroup.org/onlinepubs/9699919799/functions/poll.html
- **`dlopen`/`dlsym` dynamic loading** — 26 call sites; the X11 and
  Wayland libraries are loaded at runtime, never linked.  POSIX:
  https://pubs.opengroup.org/onlinepubs/9699919799/functions/dlopen.html
  On Windows the seam is `LoadLibrary`/`GetProcAddress`; on macOS
  `dlopen` exists but every system library needs the `.tbd`/link
  dance — keep the dynamic-loading indirection per platform.
- **`AF_UNIX` sockets** — the IPC server (`src/wm/ipc.c`,
  `oriel_ipc_new`) listens on `$ORIEL_IPC_SOCK` or
  `/run/user/$UID/oriel-<name>.sock`.  Unix-domain sockets exist on
  the BSDs and macOS; recent Windows 10+ ships
  `AF_UNIX` support, but the fallback for older systems is named
  pipes.

### 2.2 Linux-only (must be abstracted before a port)

| Use | Where | Port replacement |
| --- | --- | --- |
| `signalfd(2)` | `src/core/loop.c`, `src/wm/seat.c` (signals as poll-able fds) | Windows: a message or event thread translating to the loop; macOS: kqueue `EVFILT_SIGNAL` (dispatch source) |
| `timerfd_create(2)` | `src/core/loop.c` (every timer is a poll-able fd) | Windows: waitable timers; macOS: `dispatch_source_timer` or kqueue `EVFILT_TIMER` |
| `memfd_create(2)` | `src/backend/wayland/shm.c`, `server_input.c` (zero-copy shared buffers) | POSIX `shm_open` + `ftruncate` works everywhere including macOS; Windows: named shared memory (`CreateFileMapping`) |
| `libinput`/`libudev` seat | `src/backend/wayland/server_input.c` | Linux-only stack; Windows gets raw WM input messages, macOS gets the AppKit event stream |

man pages (the Linux-only claims above):
https://man7.org/linux/man-pages/man2/signalfd.2.html
https://man7.org/linux/man-pages/man2/timerfd_create.2.html
https://man7.org/linux/man-pages/man2/memfd_create.2.html

### 2.3 X11 (portable protocol, Linux/BSD-typical deployment)

`src/backend/x11/` — Xlib plus Xft/Xcursor (font and cursor
loading), all dynamically loaded; ICCCM/EWMH implemented in-tree.
X11 itself runs on Windows and macOS as XWin/XQuartz, so an X11-only
build is the cheapest cross-compile target (the protocol), but it is
NOT the platform port: the Phase 9/10 backends talk to the native
window systems, not to an X server.

- Xlib programming reference: https://www.x.org/releases/current/doc/libX11/libX11/libX11.pdf
- ICCCM (the inter-client rules the WM must obey):
  https://www.x.org/releases/current/doc/xorg-docs/icccm/icccm.html
- EWMH (taskbar/compositor conventions): https://specifications.freedesktop.org/wm-spec/latest/

### 2.4 Wayland (protocol portable; the stack is Linux-shaped)

`src/backend/wayland/` — libwayland (client+server), wl_shm buffers,
layer-shell chrome, libinput for input devices.  The protocol itself
is OS-neutral (https://wayland.app/protocols/wayland,
https://wayland.app/protocols/xdg-shell) and core Wayland compositors
exist outside Linux, but our seat/input path is tied to libinput and
VTs (Linux), which is why the Wayland backend is a **Phase 9/10
non-goal** — the Windows/macOS backends are new native backends, not
Wayland ports.

## 3. What must be settled BEFORE the 1.0 API freeze

These are the API decisions that, once frozen, a Windows or macOS
port cannot work around.  Each needs a decision (not necessarily an
implementation) at freeze time:

1. **`oriel_loop_watch_fd(int fd, uint32_t events)`** (`loop.h`) —
   the loop's public watch API is an fd plus poll-shaped bits.  On
   Windows a socket is representable as a handle-ish integer, but
   "any pollable thing" is not.  Decide: keep the fd contract and
   define the Windows mapping (sockets + named-pipe HANDLEs) in the
   header docs, or introduce `oriel_pollable` now.  Ports build
   their own loop backends either way; the freeze must pin WHICH.
2. **`oriel_seat_fd()`** (`seat.h`) — exposes the Linux VT-signalfd
   seam; the doc contract ("-1 = none") is right.  Freeze the
   "watch this or implement your own loop" split explicitly so a
   Windows seat can return -1 forever without being a second-class
   citizen.
3. **`oriel_ipc_new(sock_path, name)`** (`ipc.h`) — path semantics
   are Unix (`/run/user/$UID/...`).  Decide whether the freeze
   contract is "a filesystem path" (Windows named pipes live in a
   pseudo-filesystem and can satisfy it) or whether the port adds a
   second factory for native transports.
4. **`oriel_wl_conn fd`** (`wayland.h`) — a Wayland-specific
   poll-able fd leak in an otherwise opaque API; document it as
   Wayland-backend-only so the freeze doesn't cement "every backend
   exposes fds".
5. **`oriel/util.h`'s `unistd.h`/`errno.h`** — remove before the
   freeze (verified unused); C99-only headers from then on, checked
   by `make check-public-headers` extended with a "no POSIX headers
   in include/oriel" gate.
6. **Timers/signals in the loop** — `oriel_loop`'s ms-resolution
   timer wheel API is portable; the timerfd/signalfd backing is
   not.  Freeze the public timer/signal API as it stands (it does
   not leak fds), and keep the fd internals private per platform.
7. **Rendering** — `oriel_pixel_buffer`/render API is pure CPU
   pixels today.  Do NOT freeze any GL/EGL types into the public
   headers before the ports decide their compositing (DWM
   thumbnails, Core Animation layers); the current "software
   blitter + backend-owned swap" split keeps this possible.
8. **Error reporting** — the Phase 1 "error returns instead of
   abort" contract must be frozen, or a port cannot report
   platform-native failures (e.g. HRESULT) through one convention.

## 4. Platform claims, from official documentation

Only claims needed for the plan; the research phases re-verify
everything before any code.

- **Windows events for a third-party WM**: `SetWinEventHook`
  (documented, in-process/out-of-process event notifications — the
  observation API a Stage-1 shell uses):
  https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwineventhook
- **Windows low-level hooks** (research only — they inject into
  other processes' message flows):
  https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowshookexa
- **DWM thumbnails** (documented composition surface a bar/task
  preview can build on):
  https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/nf-dwmapi-dwmregisterthumbnail
- **macOS windows**: `NSWindow` (the AppKit surface our own chrome
  would use): https://developer.apple.com/documentation/appkit/nswindow
- **macOS third-party window observation**: the Accessibility API
  (`AXUIElement`) — the documented way to read other apps' windows:
  https://developer.apple.com/documentation/applicationservices/axuielement
- **macOS window services**: Quartz Window Services (CGWindowList
  family — window enumeration):
  https://developer.apple.com/documentation/coregraphics/quartz-window-services
- **macOS timers** (the loop's port target):
  https://developer.apple.com/documentation/dispatch/dispatchsourcetimer

WindowServer (macOS) and the Dwmp\* DWM surface are NOT documented
by Apple or Microsoft — that is exactly why Phases 9/10 stay on the
documented APIs and Phase 11 is a written-research-first phase with
VM-only, opt-in, restorable experiments.

## 5. Port order (recap)

1. Fix the freeze list in §3 (decisions, then code, on Linux).
2. Windows Stage 1 / macOS Stage 1 on the documented APIs above —
   new native backends behind the same `oriel_session` API.
3. Only after both Stage 1s: Phase 11 research, one experiment at a
   time, VM-only, opt-in, with a documented restore to stock.
