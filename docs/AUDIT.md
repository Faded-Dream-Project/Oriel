# Audit — Phase 0/1 re-verification

Deep re-check of every ticked Roadmap item in Phase 0 and Phase 1, per the
rules: read the code, don't trust the tests. Each problem below was
reproduced with a failing test (or an OOM/error path argument where no test
can inject the fault), fixed, and the test added to the suite. Findings that
turned out to be FALSE ALARMS are recorded as such, with the reasoning.

This file is appended in batches as subsystems are re-verified. Batches so
far: loop, [ipc/config/seat, shm, wayland, x11 — pending].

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
