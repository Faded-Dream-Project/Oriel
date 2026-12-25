# Audit — Phase 0/1 re-verification

Deep re-check of every ticked Roadmap item in Phase 0 and Phase 1, per the
rules: read the code, don't trust the tests. Each problem below was
reproduced with a failing test (or an OOM/error path argument where no test
can inject the fault), fixed, and the test added to the suite. Findings that
turned out to be FALSE ALARMS are recorded as such, with the reasoning.

This file is appended in batches as subsystems are re-verified. Batches so
far: loop, ipc/config/seat. [shm, wayland, x11 — pending].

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
