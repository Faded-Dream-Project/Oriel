# Audit — Phase 0/1 re-verification

Deep re-check of every ticked Roadmap item in Phase 0 and Phase 1, per the
rules: read the code, don't trust the tests. Each problem below was
reproduced with a failing test (or an OOM/error path argument where no test
can inject the fault), fixed, and the test added to the suite. Findings that
turned out to be FALSE ALARMS are recorded as such, with the reasoning.

This file is appended in batches as subsystems are re-verified. Batches so
far: loop, ipc/config/seat, shm/wayland-protocol, wayland-input+VT.
[x11 — findings recorded below, NOT yet reproduced/fixed: see batch 5].

## Batch 1 — core loop (`src/core/loop.c`)

| ID | Claim affected | Problem | Reproduction | Fix | Test |
| --- | --- | --- | --- | --- | --- |
| A1 | (none directly; library hygiene) | `oriel_loop_destroy` never unblocked the signals its watches blocked: the restore was guarded by `sigismember(&set, 0) == 0`, and signal 0 is invalid — the call returns −1 (EINVAL), never 0. Dead code; every signal blocked via `oriel_loop_watch_signal` stayed blocked after the loop was gone. | `test_destroy_unblocks_signals`: watch SIGUSR1, destroy the loop, read the process mask — SIGUSR1 still blocked (test failed pre-fix). | Drop the broken guard; `sigprocmask(SIG_UNBLOCK, &loop->blocked, NULL)` with exactly the set we blocked. | `tests/test_core.c::test_destroy_unblocks_signals` |
| A2 | "Idle callbacks run before the loop sleeps" | An idle that adds another idle from inside its callback starved: the idle pass snapshotted `nidles`, ran it, then `run()` blocked in `poll(-1)` with the newly added idle pending — the "blocked forever" hang the claim was about, one level removed. | `test_idle_chain_before_sleep`: idle A adds idle B; no other event sources except a 150 ms watchdog timer that fails the test if B has not run. Pre-fix: B never ran, watchdog fired and failed. | The idle pass repeats while pending idles remain (chained work finishes before sleeping; a self-rescheduling idle spins hot — glib semantics). | `tests/test_core.c::test_idle_chain_before_sleep` |
| A3 | (API hazard) | `oriel_loop_poll_once`/`oriel_loop_run` called from inside a loop callback re-entered `dispatch_ready`: the nested pass rebuilt the poll snapshot the outer dispatch was walking (revents zeroed, `sweep_dead` compacted the fd table under it), re-dispatching still-ready sources. | `test_nested_poll_once_refused`: a self-pipe watch whose callback calls `oriel_loop_poll_once`; pre-fix the nested pass re-dispatched the still-readable pipe and the callback ran twice. | Refuse re-entrant passes (`in_dispatch` guard) in both entry points; the outer pass completes first. | `tests/test_core.c::test_nested_poll_once_refused` |
| A4 | (edge paths, code-reviewed; fault-injectable paths) | `oriel_loop_watch_signal` edge cases: (a) `signo > SIGRTMAX` was accepted — `sigaddset` ignores it and the empty mask is a valid signalfd mask, so the "watch" installed and could never fire; (b) on `signalfd` failure the still-open fd was clobbered with −1 (leak; all signal watches dead); (c) on the following realloc failure the signal was already blocked with no watch entry — silently swallowed. Same clobber in `oriel_loop_unwatch_signal`. | (a) is testable: `test_watch_signal_validation` watched 999999 — pre-fix it returned success. (b)/(c) need fault injection (EFAULT/ENOMEM at signalfd/realloc); fixed by code review, no test. | Validate `signo <= SIGRTMAX`; assign signalfd results through a temp and keep the old fd on failure; unwind the sigprocmask (only what this call newly blocked) on late failure. | `tests/test_core.c::test_watch_signal_validation` |
| A5 | (OOM path) | `poll_set_rebuild` silently kept a stale (possibly empty) poll set on realloc failure — `run()` would then block in `poll(…, −1)` with registered sources. | OOM-only; cannot be injected without a fault-injection harness. | `oriel_xrealloc` (abort on OOM, consistent with the rest of the library). | none (documented) |

Also re-verified, no problem found (sample of the sweep):

- **Map tombstone loop (Phase 0 "hash map loops forever")** — the rehash
  trigger counts pressure (`n + dead + 1 > cap*2/3`) before every insert, so
  at least `cap/3` slots stay never-used and every linear probe terminates.
  The regression test's stated precondition ("16/16 slots used") is
  unreachable with the fixed code — the test passes for the right behavior,
  its comment overstates what it exercises.
- **Add/delete watches and timers during dispatch** — snapshot bounds,
  per-timer `poll_idx`, dead flags and `sweep_dead` hold for every in-tree
  mutator; residuals were A3 (now refused) and the `nready > 0` early exit
  which only defers level-triggered sources to the next pass (benign).
- **Nested-compositor input recursion guard** — all three bridge entry
  points are guarded; save/restore of `input_echo` is correct under nesting.
  Known limit (not fixed here, see Phase 4): a listener that pumps the host
  connection from inside an input callback can see a host-shaped event
  delivered raw (the guard drops it from the bridge). No in-tree listener
  pumps the host connection.

## Batch 2 — IPC, config, seat (`src/wm/ipc.c`, `src/wm/config.c`, `src/wm/seat.c`)

| ID | Claim affected | Problem | Reproduction | Fix | Test |
| --- | --- | --- | --- | --- | --- |
| B4 | (IPC client API correctness) | `oriel_ipc_call` and `oriel_ipc_call_v2` reported **success (0)** on a truncated or never-started reply: the read loops treated EOF and read errors as "done", and v2 returned 0 even with `got < rlen`. A server dying mid-reply left the caller with a silently short payload and exit code 0. | `test_ipc_truncated_replies`: a forked child plays a server that reads the request, then either closes with no reply (line mode) or sends an 8-byte v2 header claiming 100 bytes and dies after 10.  The parent waits until the socket really accepts (a dead socket would give a vacuous ECONNREFUSED), and the child accepts-in-a-loop so the liveness probe cannot consume the conversation.  Both calls returned 0 pre-fix. | Line mode: EOF or read error before any newline is `-1`; v2: read error or a short body is `-1`. | `tests/test_core.c::test_ipc_truncated_replies` |
| B5 | Phase 1 "No global singletons" (found now, fixed in passing) | `oriel_config_next_binding` returned a pointer to ONE shared file-scope `oriel_binding` static: interleaving two configs (or two threads) overwrote the earlier result — `a->combo` silently became `b->combo`. | `test_config_two_instances`: two configs with different bindings iterated interleaved; the first config's action was clobbered by the second's next call (2 failures pre-fix). | API change (pre-1.0): `bool oriel_config_next_binding(c, pos, out)` writes to a caller-owned struct; no shared state. | `tests/test_core.c::test_config_two_instances` |
| B7 | Phase 1 "No global singletons" (found now, fixed in passing) | `oriel_ipc_new` unconditionally `unlink`ed the socket path: a second instance silently stole the first one's live socket — the first server kept running but became unreachable, with no error anywhere. | `test_ipc_no_socket_steal`: a forked child runs a real serving server (handler + attach + loop); the parent calls it, then creates a second server on the same path — pre-fix it stole the socket (non-NULL), post-fix the probe refuses (NULL) and the first server still answers. | Live-server probe (i3-style) before unlink: a `connect()` that succeeds means a peer owns the path — refuse; only a dead socket (ECONNREFUSED/ENOENT) is unlinked. | `tests/test_core.c::test_ipc_no_socket_steal` |
| B8a | (OOM path, code-reviewed) | An accepted IPC client whose `oriel_loop_watch_fd` failed (fd-table realloc OOM) was parked in a slot marked busy with `watch == 0`: never polled, never EOF-detected, occupying a slot until server destroy — repeatable to exhaust all slots and stop accepting. | Fault-injection only; no test. | On watch failure the client is rejected (slot released, fd closed) instead of zombied. | none (documented) |
| B8b | (dead code) | `sd_session_get_type` was dlopen-resolved but never called: a libsystemd missing exactly that symbol would abort the whole `logind_load` and silently disable the logind path for no functional reason. | Dead-symbol argument; no test possible without a stub libsystemd. | Symbol removed (field and `LOAD_SYM`). | none (documented) |

False alarm, recorded so it is not re-reported:

- **"Line-mode IPC disconnects clients on an empty successful response"**
  — the handler path always appends `"\n"` (or `"err N\n"`) for a
  successful handler, so an empty success reply cannot reach the
  `!(resp.data && resp.len)` disconnect condition; only a buffer-allocation
  failure can, and dropping the client on OOM is the least-bad option there.
- The 16-slot client table and the "too many clients" rejection are the
  Phase 1 fixed-limits work (not yet done when audited); see item 5.

## Batch 3 — SHM + Wayland protocol (shm.c, server_input.c, seat.c, server.c, server_subsurface.c)

(Note: C1 below was REVERTED — the finding was wrong, the pre-existing
code was spec-correct. See the row.)

| ID | Claim affected | Problem | Reproduction | Fix | Test |
| --- | --- | --- | --- | --- | --- |
| B1 | "SHM segment mode 0600" | The 0600 fix (fchmod after memfd_create) was only ever applied to the screencopy path (`oriel_wl__memfd`). `oriel_wl_shm_buffer_new` (the window-buffer path used by every nested WM and the bar) and the served keymap memfd both kept memfd's default 0777. | `test_shm_buffer_mode_0600`: create a toolkit buffer, scan `/proc/self/fd` — every memfd//dev/shm fd must be 0600. Pre-fix: three 0777 fds found (both window-buffer and keymap sites), verified by temporarily disabling the two fchmod calls: the test fails and lists them. | fchmod(0600) on the keymap memfd; `oriel_wl_shm_buffer_new` now reuses `oriel_wl__memfd` (the correct creation path). | `tests/test_comp.c::test_shm_buffer_mode_0600` |
| B2 | (same) | `oriel_wl_shm_buffer_new`'s fallback opened a LITERAL filename `/dev/shm/oriel-wl-shmXXXXXX` with O_EXCL (works exactly once per machine) and `unlink`ed that exact name unconditionally — even when memfd had succeeded, deleting a concurrent instance's fallback file. | Non-Linux / memfd-failure path; no test possible without breaking memfd_create. Fixed by code review. | Reuse `oriel_wl__memfd` (memfd → mkstemp with a unique template, unlinked immediately, only on that path). | none (documented) |
| C1 | ~~"One evdev keycode convention everywhere"~~ **REVERTED — the finding was wrong** | The batch-3 "fix" (be5af32) moved the wire to evdev+8 and made the client subtract 8. That is against the spec: `wayland.xml` / `wayland-client-protocol.h`, `wl_keyboard.keymap_format xkb_v1`: *"libxkbcommon compatible, null-terminated string; to determine the xkb keycode, clients must add 8 to the key event keycode"*. The wire carries the RAW evdev code; the +8 lives in the CLIENT's xkb lookups (GDK, Qt and weston clients all do `xkb_state_key_get_one_sym(state, key + 8)`). The pre-C1 code was correct all along; the be5af32 change broke every real client and Oriel nested under a real host. | **The trap, recorded as a lesson:** the original hand-written raw-server test (sends 30, expects 30 + 'a') was RIGHT; batch 3 "corrected" it to 38 — a test change that passed only because both sides were Oriel, the exact failure mode this audit was hunting. Revert commit restores raw on the wire both directions, quotes the spec line at both sites, and restores the two test expectations (38 → 30). | Reverted; spec quote at `server_input.c` (send) and `seat.c` (receive). | `tests/test_comp.c` (wire listener == 30; raw-server test sends 30, toolkit reports 30 + 'a') |
| C3 | (wl keyboard focus correctness) | A client binding `wl_keyboard` after another client's window took focus received `enter` for THAT client's surface: the enter marshalled a foreign wl_surface id into the new client's object namespace — its connection then died with a protocol error (or it received a bogus proxy it could never leave). | `test_kb_late_bind_no_cross_client`: raw client A maps and holds focus; second connection B binds wl_keyboard late. Pre-fix: B's `wl_display_get_error() != 0` (protocol error kills the connection). Verified with the gate temporarily removed. | The late-binder enter is gated on `kb_focus->client->wl == client`; keys still go to the focused surface's owner. | `tests/test_comp.c::test_kb_late_bind_no_cross_client` |
| C7 | "NULL buffer attach unmaps the surface" (sync subsurface case) | On a SYNC subsurface, `attach(NULL)` + child commit unmapped the child immediately — the spec says the state applies when the PARENT commits. Real clients (Firefox sync subsurfaces) flicker a frame early. | `test_subsurface` extension: child attach(NULL)+commit → frame shows the child still composited (pre-fix: gone); parent commit → frame shows it gone (pre-fix: already gone). | The pending detach is held in the sync cache like a held buffer (`cached_detach`), applied at parent commit; a new attach supersedes it. | `tests/test_comp.c::test_subsurface` |
| C9 | (subsurface protocol) | `place_above/below(sub, sub)`: the guard only checked parent equality, so `sub == sib` passed — unlink + relink through the node's own self-linked prev/next silently dropped the subsurface from the parent's list (never rendered again). ALSO: the sibling resource was dereferenced as `comp_subsurface*` directly, but the protocol passes a `wl_surface` — place_above/below never worked at all. | `test_subsurface` extension: `place_above(sub, child)` (the sub's own wl_surface) + parent commit + frame: pre-fix the child vanished from the render. | Resolve the sibling through `comp_surface->sub`; reject `sub == sib`. | `tests/test_comp.c::test_subsurface` |
| C10 | (leak) | `comp_input_finish` (seat/pointer-constraint/relative-pointer globals + keymap memfd) was never called by `oriel_comp_destroy` — one memfd leaked per compositor instance. | Same `/proc/self/fd` scan counts `oriel-keymap` memfds: destroyed comps must not leave any (the scan found 3 with 1 live comp pre-fix; 2 were leaks — one server-side, the rest in the test harness's own received-fd handling, both fixed). | `oriel_comp_destroy` calls `comp_input_finish`. | `tests/test_comp.c::test_shm_buffer_mode_0600` (keymaps ≤ 1) |

## Batch 4 — Wayland input devices + VT (`server_inputdev.c`, `wm/seat.c`)

| ID | Claim affected | Problem | Reproduction | Fix | Test |
| --- | --- | --- | --- | --- | --- |
| C2 | "VT switching cannot hang when the app ignores it" | The auto-ack lived in `oriel_seat_poll` — which NO production code calls (only two tests). Loop-driven DEs (every example, every real WM) got the signalfd handler from the loop, set `release_pending`, and never issued `VT_RELDISP`: the kernel waits forever and the console switch wedges. The existing test passed only because it explicitly called `oriel_seat_poll`. | `test_vt_loop_no_hang`: a forked child under the fake VT console never calls `oriel_seat_poll` and never answers the release; it drives only `oriel_loop_poll_once(session_loop)`. Pre-fix (auto-ack paths disabled): the child wedges, exit code 5, parent CHECK fails. | The signalfd handler schedules a 200 ms one-shot auto-ack timer on the session's loop; `oriel_seat_ack_vt_switch` cancels it when the DE answers; no loop → answer immediately. | `tests/test_interactive.c::test_vt_loop_no_hang` |
| C4 | (device teardown) | An evdev device hitting POLLHUP/POLLERR was `close`d but never unwatched: the loop then polled a dead fd (POLLNVAL busy-loop at 100% CPU, events dispatched to the callback with read() returning EBADF forever) and `oriel_comp_inputdev_close` later closed the recycled fd number again. | Read-error path; no injectable unit test without a device that errors on read. Fixed by code review (unwatch + slot removal). | On HUP/ERR/NVAL: unwatch, close, compact the slot. | none (documented) |
| C5 | "evdev fallback handles absolute pointer input (verify first)" | ABS values were stored raw and set as screen coordinates: a tablet (0..32767) or touchpanel (0..4095) put the pointer permanently off-screen — no EVIOCGABS, no scaling, no clamping. The existing unit test passed only because it fed screen-sized values. | `test_inputdev_abs_scaling`: a 0..32767 tablet batch on a 400x300 output must land at (199, 299); a past-the-edge report must clamp to (399, 0). Pre-fix (scaling disabled): 5 failures — raw units used as pixels and the touch never landed on the window. | `EVIOCGABS(ABS_X/Y)` ranges per device at open; the batch's SYN scales `(v - min) * (size-1) / (max - min)` and clamps; unknown range → identity (unit tests, odd devices). | `tests/test_comp.c::test_inputdev_abs_scaling` |
| C6 | "Touch events use surface-local coordinates" (the evdev feed side) | `BTN_TOUCH` emitted the touch AT THE EV_KEY EVENT with the still-raw pre-SYN coordinates (the kernel reports ABS_* then BTN_TOUCH then SYN_REPORT) and a hardcoded id 0. The server-side translation was already correct; the feed undid it. | Same test: the touch must arrive at the SYN position with the reported `ABS_MT_TRACKING_ID` (7). Pre-fix: stale/pre-batch coordinates. | Touch contacts are held (`touch_pend`) and applied at `SYN_REPORT` with the scaled batch position and the tracking id. | `tests/test_comp.c::test_inputdev_abs_scaling` |

## Batch 5 — X11 backend (FINDINGS ONLY: not yet reproduced, not yet fixed)

Status: recorded from the adversarial sweep so the next session can verify
and fix them one by one. None of these has been reproduced with a failing
test yet; treat them as leads, not facts. Code-reading confirmed the shape
of D1, D7, D9 (the sites were read directly); the rest is sweep output.

| ID | Lead (needs reproduction) | Site |
| --- | --- | --- |
| D1 | Drag UAF: `interactive.c`'s `D.win` holds an `oriel_xwin*` for the drag; a client dying mid-drag (DestroyNotify → `free(win)`) leaves `drag_release` dereferencing freed memory (`D.win->surf`). Fix direction: hold the XID, re-lookup at each use, cancel the drag on unmanage. | `src/backend/x11/interactive.c:21,84-88,168-171` |
| D2 | Iconify is mistaken for withdraw: the UnmapNotify handler never reads `WM_STATE` (ICCCM 4.1.4), `WM_STATE` is never written, `WM_CHANGE_STATE` ClientMessages are dropped — self-iconifying clients vanish from the session instead of iconifying. Ticked item "Unmanage withdrawn windows" is WRONG as implemented for real clients. `xmapws.c` codifies the bug (plain XUnmapWindow asserted as withdraw). | `src/backend/x11/x11.c:638-654` |
| D3 | ConfigureRequest: size hints ignored (raw client values applied verbatim, clients can blow past their own WM_NORMAL_HINTS), CWStackMode silently dropped for managed windows, and the unconditional set_geometry AFTER the GEOM handler clobbers WM tiling policy. Ticked item "Answer ConfigureRequest" is wrong as implemented. | `src/backend/x11/x11.c:655-687` |
| D4 | Manage race: window destroyed between `XGetWindowAttributes` and `XSelectInput` → phantom managed entry (no DestroyNotify ever comes since the mask wasn't set); XID reuse then hits `find_win` and treats the new window as the dead one. Fix: SelectInput + re-verify before adopting. | `src/backend/x11/window.c:36-82` |
| D6 | `oriel_x11_close` leaks every `oriel_xwin` (managed list never walked); after session destroy the teardown hook leaves `win->surf` dangling for later `process_events`. | `src/backend/x11/x11.c:106-134,157-175` |
| D7 | UAF read after the MAP dispatch: `oriel_debug("... '%s'", win->surf->info.title)` is evaluated after the dispatch — a handler that destroys the session frees the surfaces at the dispatch-leave flush (the debug macro always evaluates arguments). Fix: copy the title before the dispatch. | `src/backend/x11/window.c:102-110` |
| D8 | `focus_pending` holds a stale XID forever (cleared only by an exact MapNotify match); XID reuse later focuses an unrelated window. Fix: clear on unmanage. | `src/backend/x11/x11.c:333-343,632-636` |
| D9 | Session focus op trusts the `win->mapped` flag (no viewable check — BadMatch swallowed, real focus unchanged while the session thinks otherwise) and never updates `_NET_ACTIVE_WINDOW` (pagers desync on session-API focus moves). Sites read and confirmed. | `src/backend/x11/session_glue.c:103-110` |
| D10 | RandR: every event tears down and recreates ALL outputs (pointer invalidation for DEs; no topology diff), `old[]`/`keep_ws[]` capped at 16 outputs with silent truncation. Diff-based rebuild + dynamic arrays; the fixed 16 also belongs to the Phase 1 fixed-limits item. | `src/backend/x11/outputs.c:61-66,193-207` |
| D5/C8 | Real-client coverage: the X11 suite only ever spawns in-tree clients (xtestwin, xmapws, x11reent, xtraywin, xdndsource, xclipclient); the compositor is only ever driven by Oriel's own toolkit (wl_smoke) — the raw-server test added in batch 3 is the only non-Oriel-driven piece. No xterm/GTK/Qt is available in the sandbox to test against; record and revisit in the e2e matrix of Phase 2. | tests/ |

Also documented (not bugs, accepted limits): the nested input echo guard
drops host events pumped from inside a session callback (A3, Phase 4
nested-mode work), the host pointer-leave teleport (A5, same area), and
`oriel_map_next` mutation-during-iteration (A8, no in-tree caller).
