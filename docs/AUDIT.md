# Audit — Phase 0/1 re-verification

Deep re-check of every ticked Roadmap item in Phase 0 and Phase 1, per the
rules: read the code, don't trust the tests. Each problem below was
reproduced with a failing test (or an OOM/error path argument where no test
can inject the fault), fixed, and the test added to the suite. Findings that
turned out to be FALSE ALARMS are recorded as such, with the reasoning.

This file is appended in batches as subsystems are re-verified. Batches so
far: loop, ipc/config/seat, shm/wayland-protocol. [wayland-input, vt, x11 — pending].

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

| ID | Claim affected | Problem | Reproduction | Fix | Test |
| --- | --- | --- | --- | --- | --- |
| B1 | "SHM segment mode 0600" | The 0600 fix (fchmod after memfd_create) was only ever applied to the screencopy path (`oriel_wl__memfd`). `oriel_wl_shm_buffer_new` (the window-buffer path used by every nested WM and the bar) and the served keymap memfd both kept memfd's default 0777. | `test_shm_buffer_mode_0600`: create a toolkit buffer, scan `/proc/self/fd` — every memfd//dev/shm fd must be 0600. Pre-fix: three 0777 fds found (both window-buffer and keymap sites), verified by temporarily disabling the two fchmod calls: the test fails and lists them. | fchmod(0600) on the keymap memfd; `oriel_wl_shm_buffer_new` now reuses `oriel_wl__memfd` (the correct creation path). | `tests/test_comp.c::test_shm_buffer_mode_0600` |
| B2 | (same) | `oriel_wl_shm_buffer_new`'s fallback opened a LITERAL filename `/dev/shm/oriel-wl-shmXXXXXX` with O_EXCL (works exactly once per machine) and `unlink`ed that exact name unconditionally — even when memfd had succeeded, deleting a concurrent instance's fallback file. | Non-Linux / memfd-failure path; no test possible without breaking memfd_create. Fixed by code review. | Reuse `oriel_wl__memfd` (memfd → mkstemp with a unique template, unlinked immediately, only on that path). | none (documented) |
| C1 | "One evdev keycode convention everywhere (off-by-8, modifier codes)" | The wire convention was inverted: `wl_keyboard_send_key` sent the RAW evdev code with a comment claiming clients "add 8 first" — no real client does; against the served evdev keymap, wire 30 resolves to `<AE06>`, not `a`. The client toolkit treated the wire code as raw evdev, so it too broke under any real host (which sends evdev+8). Every real client, and Oriel nested under labwc/weston, mis-resolved every key. | `test_comp`'s raw wl_keyboard listener asserted the wire value; corrected to 38 (evdev+8) — failed pre-fix (wire carried 30). The toolkit's session event must still carry raw 30; a hand-written libwayland server (no Oriel code) sending 38 — what a real host sends — failed pre-fix (toolkit looked up 38 raw → wrong keysym). | Server: `wl_keyboard_send_key(..., evdev + 8)` at the boundary. Client: wire-8 → raw at the boundary. Session model stays raw evdev everywhere (X11 already converts). | `tests/test_comp.c` (evdev-convention + raw-server tests, corrected to the protocol) |
| C3 | (wl keyboard focus correctness) | A client binding `wl_keyboard` after another client's window took focus received `enter` for THAT client's surface: the enter marshalled a foreign wl_surface id into the new client's object namespace — its connection then died with a protocol error (or it received a bogus proxy it could never leave). | `test_kb_late_bind_no_cross_client`: raw client A maps and holds focus; second connection B binds wl_keyboard late. Pre-fix: B's `wl_display_get_error() != 0` (protocol error kills the connection). Verified with the gate temporarily removed. | The late-binder enter is gated on `kb_focus->client->wl == client`; keys still go to the focused surface's owner. | `tests/test_comp.c::test_kb_late_bind_no_cross_client` |
| C7 | "NULL buffer attach unmaps the surface" (sync subsurface case) | On a SYNC subsurface, `attach(NULL)` + child commit unmapped the child immediately — the spec says the state applies when the PARENT commits. Real clients (Firefox sync subsurfaces) flicker a frame early. | `test_subsurface` extension: child attach(NULL)+commit → frame shows the child still composited (pre-fix: gone); parent commit → frame shows it gone (pre-fix: already gone). | The pending detach is held in the sync cache like a held buffer (`cached_detach`), applied at parent commit; a new attach supersedes it. | `tests/test_comp.c::test_subsurface` |
| C9 | (subsurface protocol) | `place_above/below(sub, sub)`: the guard only checked parent equality, so `sub == sib` passed — unlink + relink through the node's own self-linked prev/next silently dropped the subsurface from the parent's list (never rendered again). ALSO: the sibling resource was dereferenced as `comp_subsurface*` directly, but the protocol passes a `wl_surface` — place_above/below never worked at all. | `test_subsurface` extension: `place_above(sub, child)` (the sub's own wl_surface) + parent commit + frame: pre-fix the child vanished from the render. | Resolve the sibling through `comp_surface->sub`; reject `sub == sib`. | `tests/test_comp.c::test_subsurface` |
| C10 | (leak) | `comp_input_finish` (seat/pointer-constraint/relative-pointer globals + keymap memfd) was never called by `oriel_comp_destroy` — one memfd leaked per compositor instance. | Same `/proc/self/fd` scan counts `oriel-keymap` memfds: destroyed comps must not leave any (the scan found 3 with 1 live comp pre-fix; 2 were leaks — one server-side, the rest in the test harness's own received-fd handling, both fixed). | `oriel_comp_destroy` calls `comp_input_finish`. | `tests/test_comp.c::test_shm_buffer_mode_0600` (keymaps ≤ 1) |
