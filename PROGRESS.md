# PROGRESS — 13-item work order

Rules followed: sync gate at `fc57006` (clean, level). One commit per
completed unit, pushed. CI green on every pushed head so far.

## Done (pushed)

**Item 1 (deep audit of ticked Phase 0/1 items) — 4 of 5 batches complete.**
docs/AUDIT.md holds every finding: problem, reproduction, fix, test.
Each fix was reproduced by a failing test FIRST (or marked code-reviewed
when not injectable). False alarms are recorded too, with reasoning.

- `3e9bae7` batch 1 (loop): dead signal-restore guard (signals stayed
  blocked after loop destroy), idle-chain starvation before sleep,
  re-entrant poll_once/run, watch_signal edge paths, poll-set OOM.
- `804ab65` batch 2 (ipc/config/seat): truncated IPC replies reported as
  success, silent socket steal between instances, shared binding static,
  zombie client slots, dead logind symbol. B6 recorded as false alarm.
- `be5af32` batch 3 (shm + wl protocol): memfd modes 0777 on two paths
  (SHM 0600 claim broken), literal-XXXXXX fallback, the wire keycode
  convention (REVERTED later: the finding was wrong — the spec puts the
  +8 in the CLIENT's xkb lookups, not on the wire; see AUDIT.md C1), late keyboard binder received another
  client's surface enter (protocol error kills the connection), sync
  subsurface NULL-attach a frame early, place_above/below never worked
  AND sub==sib corrupted the child list, keymap memfd leaked per comp.
- `9a12a91` batch 4 (input devices + VT): the VT auto-ack lived in
  oriel_seat_poll which no production code calls (loop-driven DEs wedged
  the console — proven with a loop-driven child), evdev POLLHUP
  busy-loop + double close, raw ABS units used as pixels (tablet
  pointer permanently off-screen), BTN_TOUCH emitted pre-SYN with
  hardcoded id 0.

Verification per batch: `make check` + `make check-x11` with CI's
`-Werror` flags; test_core 328→357 checks, test_comp 120→147,
test_interactive 164, plain and ASan/UBSan builds.

## Not finished (why)

**Item 1, batch 5 (X11 audit)** — the adversarial sweep produced ten
leads (D1–D10, plus the real-client coverage gap D5/C8), recorded in
docs/AUDIT.md as FINDINGS ONLY with file:line and fix directions. They
have NOT been reproduced with failing tests yet; D1/D7/D9 sites were
read and confirmed by eye. This batch needs: reproduce each, untick the
affected Roadmap items (D2 → "Unmanage withdrawn windows", D3 → "Answer
ConfigureRequest"), fix, test, re-tick. See docs/AUDIT.md batch 5.

**Items 2–13 — untouched.** The turn ran out of budget mid-item-1; the
audit batches above are complete units, everything else has not been
started. When resuming: verify batch 5 leads first (each is a lead, not
a fact), then work items 2–13 in order per "Working through this file".

## Notes for resuming

- The token-authorized push is configured per-push (origin URL reset to
  the token form only during the push command).
- `make check-x11-asan` is self-sufficient from a fresh clone (item
  from the previous work order, kept green).
- The sub-agent sweep reports behind batches 2–5 are gone with this
  turn; AUDIT.md carries everything that mattered.
