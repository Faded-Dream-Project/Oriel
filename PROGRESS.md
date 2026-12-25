# PROGRESS — current work order

Rules followed: sync gate at `41a1594` (clean, level). One commit per
completed unit, pushed. All suites green on every pushed head
(`make check` with the stub gate, `make check-x11 -Werror`,
`make check-x11-asan`).

## Item 1 — C1 revert: DONE (`9840586`)

The spec line is real and vendored: `wayland.xml:2453` /
`wayland-client-protocol.h:5147`, `keymap_format xkb_v1`: "libxkbcommon
compatible, null-terminated string; to determine the xkb keycode,
clients must add 8 to the key event keycode". The wire carries RAW
evdev; the +8 belongs to the client's xkb lookups. Reverted both
boundaries with the quote in the comments, restored the two test
expectations to 30 (reversing be5af32's "corrections" — the original
expectations were right; my earlier change was the both-sides-Oriel
trap), corrected docs/AUDIT.md (C1 now recorded as a REVERTED false
fix) and the old PROGRESS batch-3 bullet.

## Item 2 — audit batch 5 (X11, D1–D10): DONE

Each verified lead was reproduced with a failing test first, then
fixed; false alarms recorded with the spec quote.

- `ea275d7` batch 5a: D1 drag UAF (drag state holds the XID, unmanage
  cancels), D7 post-dispatch title UAF (+ the teardown hygiene:
  detach NULLs every `win->surf`, guarded event paths) — tests in
  tests/x11reent.c, pre-fix ASan aborts demonstrated.
- `0ef0c26` batch 5b: D6 close leaked every `oriel_xwin` — new
  `--leak-gate` mode under LSan in e2e (pre-fix: exactly 3 leaked
  xwins); D4 manage race (SelectInput + re-verify before adoption,
  code-reviewed).
- `62ea53f` D2: **partly a false alarm** per ICCCM 4.1.4 ("window
  managers should trigger the transition to the Withdrawn state on the
  REAL UnmapNotify rather than waiting for the synthetic one") — the
  real-unmap handling was already correct. Real gaps fixed:
  WM_CHANGE_STATE ClientMessages were dropped (a client's minimize
  button did nothing) and WM_STATE was never written (4.1.3.1).
  Two extra bugs found while reproducing, both fixed: X11 delivers
  each unmap TWICE to a WM selecting StructureNotify on the client AND
  SubstructureNotify on the root (the root copy read the WM's own hide
  as a withdraw — now only event==window is processed); and the WM
  reacted to its own WM_STATE writes (removed; WM_STATE is WM-owned).
- `51dd061` D3+D9: ConfigureRequest now ICCCM 4.1.5-correct (masked
  fields only, WM_NORMAL_HINTS min/max clamped, CWStackMode forwarded,
  a GEOM handler's re-tiling is the answer instead of being clobbered
  — and the request is always answered); the session focus op verifies
  viewability and keeps `_NET_ACTIVE_WINDOW` in step.
- D10 + D5/C8: recorded as untestable in this sandbox (no runtime RandR
  topology changes, no real X clients — `which xterm xclock xmessage
  xwininfo xrandr` is empty) with their destinations named in
  docs/AUDIT.md batch 5.

Roadmap tick state: no Phase 0/1 item ended up needing unticking —
every affected claim held at its tested core once the spec quotes were
checked (D2's lead and C1 earlier were both wrong; the real gaps were
untested behaviors adjacent to the ticked claims, all now fixed with
tests).

## Item 3 — workspace membership + stub gate: DONE (`627258b`)

`oriel_workspace_first_surface` / `next_surface` / `surface_count`
implemented (ws_idx filter over the session list, focus order);
`tools/check-stubs.sh` wired into `make check` enforces "no stubs in
public headers" at the link level (declared ⇒ defined; a bogus
declaration fails the gate — demonstrated); 9 new checks in
test_interactive (173 total).

## Item 4 — Phase 1 continuation: NOT STARTED

Nothing from this list has been started. Work in this order, one
commit per item, following "Working through this file" in Roadmap.md
(each with a test that fails without it, run standalone on a fresh
clone with CI's -Werror flags):

1. `oriel_object` base on every public object + destroy signals with
   documented ownership and lifetimes (docs/API.md). Groundwork
   exists: oriel_signal/oriel_listener (session.h), the tombstone
   machinery (§2.4), workspace destroy signals already fire intact.
   Objects to convert: session, surface, output, workspace, x11, ipc,
   loop, comp, wl_conn.
2. No global singletons (API.md §3) with a test running two
   instances. Groundwork already landed as audit batch 2 (B5: the
   config binding static; B7: the IPC socket steal — both fixed with
   two-instance tests). Remaining known singletons: the wl toolkit's
   process-wide SEAT (see tests/test_comp.c's --rawsrv-child
   workaround), g_dev in server_inputdev.c, the g_next_id counters.
3. No fixed limits. Known sites: ipc.c's 16-client table ("too many
   clients; rejecting"), outputs.c's 16-output old[]/keep_ws[] caps
   (audit D10), plus any others found by grepping structs for fixed
   array sizes.
4. Error returns instead of abort or silent ignore (API.md §5-adjacent).
   Note oriel_abort is currently used for OOM; document or replace per
   API.md's contract.
5. Explicit surface, output and workspace membership (API.md §6, §6.1).
   oriel_workspace_*_surface just landed (commit 627258b); §6.1
   (per-output workspace views) is next.
6. Request events (API.md §4) with the X11 and Wayland mappings the
   current backends can support.
7. Custom layouts and workspace models from the public API (API.md §7).
8. Symbol visibility, soname and the ABI check in CI.
9. Reference docs for every public function.
10. Coverage-guided fuzzers: IPC, config, X11 property parsing,
    Wayland requests (a deterministic IPC/Wayland fuzzer exists:
    `make fuzz`; coverage-guided is the upgrade).
11. Phase 1 exit gate: orion and Eos ported to the new API with no
    private headers.

Do not start Phase 2. D10's pointer-invalidation redesign and the
real-client e2e matrix belong to Phase 1's destroy-signal work and
Phase 2 respectively (see docs/AUDIT.md batch 5).
