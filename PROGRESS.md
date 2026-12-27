== SESSION 5, B6: the remaining ICCCM items ==
WM_HINTS initial_state Iconic: honored at MapNotify (grant the map,
then minimize -- group iconify included); restore verified via
WM_STATE from the server.  WM_CLASS: PropertyNotify now tracks live
changes (app-id follows).  WM_COLORMAP_WINDOWS: parsed (new interned
atom, Xlib has no predefined one) and installed on EVERY focus grant
-- list bottom-to-top, window's own on top; learned that the server
keeps one hardware slot per visual so the last install wins, which
is the ordering the test asserts via XListInstalledColormaps.
Text properties: non-UTF8 encodings convert through
Xutf8TextPropertyToTextList (real COMPOUND_TEXT round-trip test).
Save-set: XAddToSaveSet/XRemoveFromSaveSet; the e2e kills -9 a real
orion with a real xterm iconified and reads the map state back:
IsUnmapped before, IsViewable after (the server remapped it).
Also in the wake of B5's flush fix: the focus op now flushes too
(colormap installs were sitting in the buffer).
TWO more test-infrastructure lessons, both fixed: Xlib's default
error handler EXITS the process on BadWindow (tests/mapstate now
installs its own handler so a clear message prints instead of
empty output), and a "kill" of a long-dead WM pid can murder
whatever recycled the pid number -- the e2e's fullscreen section
lost its Xvfb to exactly this (blind kill removed).
Gates: xmapws PASS (4 new protocol sections); check-x11 ALL E2E
CHECKS PASSED (incl. the live crash test); tests/check_abi.sh OK
(oriel_x11_atoms grew by one appended Atom; baselines regenerated);
check-all from the clean tree ALL SUITES GREEN.
BUDGET NOTE: pushed to branch phase2-icccm-b6 (CI could not be
waited for within this session's budget) -- NEXT SESSION: check
the branch's CI run, then merge to main.

== SESSION 5, B5: WM_TRANSIENT_FOR, window groups, modal dialogs ==
ICCCM 4.1.2.6 (transient) + 4.1.2.4 (WM_HINTS window_group):
WM_TRANSIENT_FOR and window_group parse into oriel_surface_info
(transient_for, group_leader; 0 = none).  Semantics: a transient
stacks above its leader when it maps (MapNotify restacks with
CWSibling Above), a leader's raise carries its transients
(ConfigureRequest CWStackMode walk), and set_minimized cascades:
iconify the leader and its transients go Iconic together, restore
together (chains follow; the hidden-flag guard breaks cycles a
buggy client could set).  Tests: xmapws' transient section -- real
X windows M + D, XSetTransientForHint + WindowGroupHint, parsed
fields asserted, stacking read back via XQueryTree (bottom-to-top),
the raise-follow asserted, and WM_STATE of the dialog read from
the server across minimize/restore of the leader.

TWO REAL LIBRARY BUGS FOUND AND FIXED:
1. oriel_session_set_surface_id bumped next_surface_id with '>'
   not '>=': adopting an id EQUAL to the counter left the counter
   where it was, so the very next add_surface re-issued the adopted
   id as its temp key and its map_set_u64 OVERWROTE the adopted
   surface's by_id entry -- the surface stayed in the list but
   find_surface returned NULL for it forever (the test's leader M
   vanished the moment its dialog was added; bisected with id-churn
   traces: a re-key 4194574 -> 4194575 whose OLD key was already
   another surface's adopted id).
2. oriel_session_commit never flushed the backend: set_minimized's
   unmap + WM_STATE writes sat in the WM display's output buffer
   and NOTHING flushed them -- Xlib only flushes on XNextEvent/
   XPending, and with no pending X events the pumps never triggered
   one (the D2 test worked only because its flow STARTED from an
   incoming root ClientMessage).  New backend ops->flush (x11:
   XFlush) ends every commit: committed means on the wire, for
   every op, once.
Also learned: -Wpedantic forbids nested functions and -Wshadow
closures over main's locals -- the test helper moved to file scope.
Gates: xmapws PASS; check-x11 ALL E2E CHECKS PASSED; check-all from
the clean tree ALL SUITES GREEN (14 suites); tests/check_abi.sh OK
(oriel_surface_info grew by two appended fields; baselines
regenerated in the same commit).

== SESSION 5, PART A: fresh-clone test failures, all four fixed ==
A1 (Ubuntu 24.04 xmapws WM_S0 failure): XFlush after XSelectInput is
NOT sufficient -- the broadcast is sent on the WM's connection, so
the server may process the broadcast BEFORE our select request;
XSync(cd, False) round-trips so the mask is server-side first.
Fixed at both true cross-connection races in xmapws (the WM_S0
listener select and the redirect-restore select).  Audited the
other test clients: xtestwin/xtraywin/xclipclient/xdndsource all
select before a same-stream action of their own, so the server
ordering is already guaranteed -- left alone.
A2 (check-comp-asan on a fresh clone): TWO hardcodes, both the same
class.  e2e_compositor.sh ran ./examples/oriel-bar-wl bare (no env
override) -- check-comp-asan builds only -asan twins, so the plain
binary was missing; the script now takes BAR_WL_BIN (default the
plain path) and the target passes the -asan twin.  The proof then
exposed the SECOND one: e2e_wayland.sh hardcoded ./tests/wl_shot
while the Makefile already passed WL_SHOT_BIN -- the env was set but
ignored; the script now honors WL_SHOT_BIN.  Also structural: a new
check-compositor: all target (check-all used to call the script
directly and rely on an earlier sub-make having built the plain
bins), and tests/selowner is now a Makefile rule + dependency of
every X11 check (the e2e used to cc-build it inline).
A3: e2e_x11.sh reported every xmapws failure as the one stale
"map handler workspace overwritten" string; it now tees the run and
fails with xmapws's own last FAIL line (which section, which check,
expected vs actual).
A4: check-abi added to check-all -- the exact gap that let item
3's struct drift slip through locally last session.  Needs
pyelftools (pip install pyelftools); CI installs it for its
static-analysis job, no CI job runs check-all.
PROOF (every target on its own, right after make clean):
check-abi PASS, check-x11 PASS, check-comp-asan PASS (failed before
the wl_shot fix), check-all PASS.

== Part 4 (cont.): Phase 2 ICCCM item 5 -- WM_NORMAL_HINTS
== aspect (PAspect) + gravity (PWinGravity) ==
min/max/base/inc were already parsed (sync_hints) and enforced
(oriel_hint_apply).  New: PAspect -> oriel_surface_info +
oriel_hint (asp_min/max num/den) -> oriel_hint_apply enforces
w/h within [min,max] (keep the granted width, move the height;
floor for the shrink bound, ceil for the grow bound, so rounding
cannot re-violate the boundary it fixes -- my first draft had the
formula inverted, the unit tests caught it instantly); PWinGravity
-> the hint-shrunk window anchors inside its tile per the gravity
(all nine ICCCM numbers, default NW keeps the old behavior).
Tests: unit in test_layout.c (fixed ratio, range, all anchors);
real-X in xmapws (derive the tile with a probe window in the same
slot, then 2:1 + CenterGravity: session info AND XGetGeometry must
satisfy the aspect and be centered).
REAL LIBRARY BUG FOUND AND FIXED: oriel_session_commit applied
geometry only into the WM display's output buffer -- never
flushed.  A DE reading the server (or a client waiting for its
ConfigureNotify) right after commit saw stale state; orion masked
it by pumping its loop continuously.  x11_apply_geometry now
flushes (committed means on the wire).  Also: a DE must call
oriel_session_commit after arrange -- xmapws' test does what
orion_arrange does.
ABI: oriel_hint + oriel_surface_info grew by appended fields;
baselines regenerated in this commit (415 symbols, 57 layouts).
Gates: test_layout 63 checks 0 failures; xmapws PASS; check-all
from the clean tree ALL SUITES GREEN; tests/check_abi.sh OK.

== Part 4: Phase 2 ICCCM item 4 -- WM_S0 + --replace ==
Backend (ICCCM 4.3): oriel_x11_take_wm_selection acquires
WM_S<screen> on a dedicated internal window and broadcasts MANAGER
on the root; oriel_x11_wm_selection_held queries;
oriel_x11_replace_wm implements the --replace takeover (take the
selection from the running WM, wait bounded for the root redirect
to be released, then own it).  In the loop: SelectionClear releases
the root redirect and dispatches the new ORIEL_EV_WM_REPLACED
(orion exits cleanly); SelectionRequest is always answered
(ICCCM 2.2).  orion takes the selection at startup and parses
--replace.

TWO REAL BUGS found while testing, both fixed:
1. My own test forgot to flush cd's XSelectInput before the
   broadcast -- the mask was still in the local output buffer when
   the WM sent MANAGER, so the event went nowhere.  (The raw A/B
   experiment proved the mechanics right and pointed at the test.)
2. THE TAKE TIMESTAMP: XSetSelectionOwner ignores a request whose
   timestamp is EARLIER than the current owner's -- using the
   tracked last_event_time silently LOST re-takes after a usurper.
   CurrentTime is the correct choice for a forcible take.

Tests: xmapws' selection section (take + MANAGER heard, usurper
forces WM_REPLACED, redirect released + re-taken, selection
re-taken); the e2e's live two-orion takeover with a real xterm
(A exits, B adopts the SAME client, client survives, WM_S0 held).
ABI: 3 new public symbols + the oriel_x11 layout growth; baselines
regenerated in the same commit (after the item-3 lesson).
Also: -Werror=switch wanted ORIEL_EV_WM_REPLACED in the event-name
table.  Gates: check-x11 ALL E2E CHECKS PASSED; check-all from the
clean tree ALL SUITES GREEN; tests/check_abi.sh OK (415 symbols).

== RED FIX: the ABI baseline after item 3's struct growth ==
CI caught what the local gates missed: check-all does NOT run the
ABI gate (the CI 'gcc-static-analysis' job does).  Item 3's
last_event_time field grew struct oriel_x11 784 -> 792 bytes, and
the DWARF struct-layout baseline was not regenerated in the same
commit -- the gate refused, correctly.  Regenerated
baseline-liboriel-0.8-structs.txt from the exact main tree (412
symbols, 393 signatures, 57 layouts; only the oriel_x11 line
differs).  Lesson applied: every push that touches public headers
or their layouts must run tests/check_abi.sh BEFORE pushing.

== Part 3: Phase 2 ICCCM item 3 FINISHED and merged-ready ==
Root cause of last session's failure: TWO focus paths existed.  The
WM-side entry (oriel_x11_focus_window) had the new ICCCM 4.1.7
models, but the session-API path (x11_focus_surface in
session_glue.c) still did a raw XSetInputFocus -- oriel_session_
focus_surface triggered it during the WM-side call's own
bookkeeping, force-focusing the WM_TAKE_FOCUS test client behind
the models' back.  Fix: ONE shared helper, oriel_x11_apply_focus
(window.c), implementing the three models (take-focus ClientMessage
with the tracked real timestamp; Input=false never; passive
SetInputFocus), used by BOTH paths; the WM-side entry applies it
directly only on a bare (session-less) backend to avoid double
sending.
Two bugs of my own new test were found on the way: the passive case
borrowed window b -- withdrawn by an earlier section, and earlier
still hidden on workspace 2 -- so the section now owns its three
windows (la, ga, pa); and XWMHints 'hints' shadowed a previous
local (-Wshadow in the strict gate).
Verified on this branch: make check-x11 ALL E2E CHECKS PASSED
(xmapws focus-models section green; real xev receives FocusIn
under the passive model), make check-all from the clean tree ALL
SUITES GREEN (14 suites).

== SESSION BOUNDARY: Phase 2 item 3 (focus models) on this branch ==
Item 3 (input hint, WM_TAKE_FOCUS, real timestamps) is INCOMPLETE --
all tests must pass before it lands on main.  Implemented here: the
three ICCCM 4.1.7 models in oriel_x11_focus_window (WM_TAKE_FOCUS ->
ClientMessage with the tracked real timestamp, never force-focused;
Input=false -> never focused; passive -> SetInputFocus), WM_TAKE_FOCUS
read in sync_hints, wants_input from WM_HINTS (kept fresh on property
changes), last_event_time tracked from key/button/crossing/property
events.
FAILING (why this is a branch, not main): xmapws' new section fails
at 'WM force-focused a WM_TAKE_FOCUS client' -- the la test window
still ends up with the server focus.  Likely suspects: (1) the
MapNotify auto-focus path races the protocol read somewhere, or (2)
an XGetInputFocus/RevertToPointerRoot interaction returns the window
indirectly -- not yet diagnosed; the earlier sub-checks (message
arrival, nonzero timestamp) PASS.  Also verify the second failure
('map handler workspace overwritten') is purely the cascade of
disturbed xmapws state from the first.  NEXT SESSION: checkout this
branch, debug oriel_x11_focus_window's takes_focus path, run make
check-x11, then land on main per the usual push-and-wait-for-CI
rule.  Real-client part already designed: xev prints FocusIn (the
passive model is observable on a real client); the WM_TAKE_FOCUS and
Input=false models need the protocol test (or a toolkit client from
the Phase 2 exit-gate app matrix later).
== SESSION 4: items 1-2, the desktop-ownership roadmap ==
Item 1: Roadmap.md's Phases 9-11 are replaced WORD FOR WORD from
the user's uploaded Roadmap (1).md.  The staged model is gone --
no shell-on-top stage exists anywhere now.  Phase 9 is research
(VM evidence: what breaks with DWM stopped, what apps need from
WindowServer, findings under docs/research/), and its exit gate
explicitly refuses to tick a shell in place of a takeover.  Phase
10 is 'Oriel as the Windows desktop' (composites the screen with
DWM not running, unmodified apps draw and take input, same public
API, one-command restore incl. after crash/failed boot).  Phase 11
is 'Oriel as the macOS desktop' (in place of WindowServer).  A
'Rules for Phases 9-11' block covers VMs-with-snapshots,
opt-in/separate builds, and per-version testing.  Everything
outside the Phase 9..appendix region is byte-identical to the
previous file (verified: head and appendix match, region diff
empty, 50 ticks intact).

Item 2: docs/PORTING.md reframed to match.  The intro now states
the ownership goal outright (Oriel composites the screen and
manages windows on Windows and macOS as on Linux; a shell on top
of DWM or WindowServer does not meet it).  Every DWM/WindowServer-
keeps-compositing plan is gone: the Win32/macOS citation entries
are re-stated as research entry points (what works while the native
compositor runs, and therefore what a takeover must document or
replace), and the closing paragraph explains why Phases 10/11
cannot stop at documented APIs -- owning the desktop means
replacing the undocumented Dwmp*/WindowServer surfaces, which is
why Phase 9 is evidence-first.  The port-order recap now runs:
freeze list -> Phase 9 research (VM snapshots, docs/research/,
takeover design proven by a prototype without the native
compositor) -> Phases 10/11 (Oriel composites, unmodified apps,
same API, opt-in, one-command restore).

== Part C item 2: Phase 2 ICCCM -- synthetic ConfigureNotify ==
ICCCM 4.2.3: when the WM maps a window it must tell the client its
FINAL geometry even when nothing moved (toolkits block on the first
configure before painting).  New oriel_x11_send_synthetic_configure
(window.c) sends it with the surface's final geometry; wired into
the MapRequest path after focus.
Tests: (a) xmapws maps a window that NO handler moves -- the ONLY
ConfigureNotify that can arrive is the WM's synthetic, and it must
carry the exact unmoved geometry 33,44 120x80; (b) real client: xev
(the event-printing client) receives 2 configures at map -- the
synthetic plus the tiling's real one (orion tiles, so the real
event exists too).
The extra event exposed a latent driver bug: xtestwin's
wait_configure returned the FIRST pending configure after sending
_NET_WM_STATE -- with the map-time synthetic queued it read
one-behind (fullscreen reported the tile, restore reported the
fullscreen).  Fixed to settle on the LAST configure (~400 ms
quiet), which is what a real toolkit does; expected values in the
e2e are unchanged.  Verified: make check-x11 ALL E2E CHECKS
PASSED.

== Part C item 1: Phase 2 ICCCM -- WM_STATE, withdraw, iconify,
== WM_CHANGE_STATE, tested against a real X client ==
The protocol machine was already covered (xmapws' audit-D2 section:
NormalState while mapped, §4 refuse-without-grant, IconicState after
a granted iconify).  New: the real-client half.  tests/e2e_x11.sh's
real-client section now SELF-FETCHES a hermetic trixie bundle
(scripts/x_fetch_clients.sh: xterm, xprop, xwininfo, xrandr +
their libs, ldd-verified -- the same private-apt pattern as the
compositor fetch), so it runs on every host instead of skipping.
The lifecycle against a real xterm, driven by the new
tests/xsendstate.c (a real client speaking WM_CHANGE_STATE /
_NET_ACTIVE_WINDOW / _NET_CLOSE_WINDOW):
  mapped -> WM_STATE Normal;
  WM_CHANGE_STATE(IconicState) -> Iconic, still managed, alive;
  _NET_ACTIVE_WINDOW -> back to Normal;
  graceful withdraw: _NET_CLOSE_WINDOW -> the WM's WM_DELETE_WINDOW
  -> xterm exits itself -> window unmanaged.
FINDING (fixed): orion's ACTIVATE grant only focused -- a minimized
window stayed iconified forever (a real xterm's minimize button was
a one-way trip).  orion.c now restores before focusing.  Verified
manually (live xterm, xprop) then through the full e2e:
make check-x11 ALL E2E CHECKS PASSED.

== Part A item 3: the five Phase 1 items, finished and ticked ==
Audit result: most of the work was already in the tree and only
unverified; three fixed caps of the named family remained and are
removed today.  Every item now names its test in Roadmap.md.

1. Object model -- test_object_base (test_interactive.c: every
   public object's type identity + destroy signals), test_signal +
   the session-listener removal cases (test_core.c).
2. No global singletons -- test_two_instances (test_comp.c: two
   full compositors in one process).
3. Fixed limits -- removed today: the focus-cycle cands[64] (the
   65th+ window was invisible to Alt-Tab; now one pass, no array;
   test_focus_cycle_no_cap, 70 windows), the _NET_CLIENT_LIST
   wins[256] (truncated the property for pagers; now counted +
   calloc'd; xmapws' new 257-window section), the clipboard
   TARGETS list[64] (hid offered formats from negotiation; now
   counted + calloc'd; xclipclient copy-many/targets modes + the
   e2e_x11 70-format section: NTARGETS 72, all formats present).
   The 65-tile layout cap was already gone (test_error_returns).
4. Error returns -- test_error_returns + 588k fuzz iterations
   with zero aborts; the two abort sites are documented contracts
   (xmalloc OOM, oriel_fatal).
5. Custom layouts/workspace models -- test_layout_registration +
   examples/custom_layout.c end-to-end in e2e_compositor (and its
   -asan twin in check-comp-asan).

Two harness bugs of my own new 70-format test were found and fixed
on the way (the save-time serve loop still served UTF8 only, so the
69 invented formats were refused; the 100ms poll could not beat the
manager's 3s save watchdog at 70 round trips).  Final gates:
make check-x11 ALL PASSED, make check-all from the clean tree ALL
SUITES GREEN (14 suites, both exit-gate targets, comp e2e).  The
Phase 1 section now reads 16 ticked, 0 unticked.

== Part A item 2: the fuzz soak, COMPLETED (30 minutes per target) ==
RNG fuzzer: 588,000 iterations across 97 seeds (300..496), ZERO
failures, zero crash files.  Coverage drivers (one per target, 30
minutes each, parallel, prebuilt harness): ipc 9,388 runs (best
line coverage 54%), wl 3,936 runs (0% line coverage -- a gcov
artifact: the wl harness serves from forked processes whose
.counters flush late; the target survived every run), config 9,470
runs (60%), x11 9,455 runs (48%).  No crash files anywhere.  The
two leftover 'crash' files from the session-boundary soak (both
replay-clean, teardown kills) were deleted before this run.

== Part B item 4: Windows/macOS planned as post-1.0 phases ==
Roadmap.md gains Phase 9 (Windows desktop: Stage 1 = shell + WM on
TOP of DWM via documented APIs -- CreateWindowExW, SetWinEventHook,
SetWindowPos, DwmRegisterThumbnail; tested on a Windows VM in CI),
Phase 10 (macOS desktop: Stage 1 = shell + WM on top of WindowServer
via NSWindow, the AXUIElement accessibility API and CGWindowList,
no private frameworks), and Phase 11 (RESEARCH: hooking/replacing
the native compositors -- written findings FIRST, then one prototype
at a time, VM-only, opt-in, one-command restore to stock; never
enabled by default).  'Windows or macOS' removed from 'Not planned'.
The staged order follows the user's goal: Oriel owns the desktop
only after it can run a shell and WM on the documented APIs first.

== Part B item 5: docs/PORTING.md ==
The dependency audit (grep-verified against the tree, re-audit at
freeze time): the public API is 23 headers, C99-only except
oriel/util.h's vestigial unistd.h+errno.h (no unistd symbol is used
by its inline code -- remove before the freeze).  Implementation
seams: POSIX poll/dlopen/AF_UNIX; Linux-only signalfd/timerfd/
memfd_create/libinput; the X11 and Wayland backends stay Linux/BSD
targets (the native ports are NEW backends, not Wayland ports).
Eight decisions named that must be settled at the 1.0 freeze so
the ports don't break the ABI (the loop's fd contract, seat_fd,
ipc paths, the wl fd leak, util.h, timer/signal backing, no GL in
public headers, the error convention).  Every platform claim cites
official documentation, all URLs verified 200 today (Microsoft Learn,
Apple Developer, man7, pubs.opengroup.org, x.org, wayland.app,
freedesktop.org).

== SESSION 3 START: Part A item 1 ==
check-public-headers did not depend on $(LIB): after 'make clean' it
tried to link the three gate binaries against liboriel.a before
building it.  Now it depends on $(LIB) like every other consumer.
Verified: make clean && make check-public-headers -- builds the
library first, then orion/orion-wl/Eos with -Iinclude only, OK.
(Also triaged at session start: the two leftover 'crash' files from
the boundary soak replay CLEAN (exit 0) -- sandbox-teardown kills
mid-run, not target crashes; they belong to item 2's cleanup.)

== SESSION BOUNDARY (soaks at ~17 of 30 min at cutoff) ==
CI GREEN throughout: run 51936831420 (6911298, all 9 jobs --
PART A COMPLETE) and every push since: 7118b68, aac4abf both
completed success (aac4abf's CI green was verified).  The nightly
valgrind re-verified green: run 51937974841.
Part B6 state at cutoff (the ONLY unfinished item): RNG re-soak
reached 102,000+ iterations past seed 200 with ZERO failures (the
seed-102 bug was found by run 1, fixed in aac4abf, proven by the
regression corpus file + seed replay); the 4 coverage drivers
were at ~17 of their 30 minutes (run 2, prebuilt harness, the
126/127 guard in place).  NEXT SESSION: re-run any target that did
not get its full 30 minutes (bash tests/fuzz_cov.sh 1815 <tgt>
per target; FUZZCOV_SKIP_BUILD=1 after one build), collect
iteration counts (wc the corpus; the driver prints runs + best
coverage), fix anything found (crash files land in
tests/fuzz-crashes/), and only then tick Part C.  Then Part C:
Roadmap.md Phase 2, the ICCCM items, one at a time, in order,
tested against real X clients (xterm/xeyes already used by
e2e_x11's real-client section).

== Part B6: the >=30-minute fuzzer runs ==
RUN 1 (invalid for the coverage drivers, see below) still delivered
a REAL finding through the RNG fuzzer: seed 102 broke the X11
name<->keysym round trip -- "0xf..." parsed as the HEX keysym 0xf,
which oriel_x11_keysym_to_string printed as "?" (its old fallback
for unnamed keysyms), and "?" parses back to 0x3f.  Fixed properly
in keys.c: unnamed keysyms now print as 0xNN, which
oriel_x11_string_to_keysym already parses -- the round trip closes
for EVERY keysym (a strictly better API; the header doc updated;
no consumer relied on "?").  Regression: tests/fuzz-corpus/x11/
regress-0xf-hex-roundtrip, replayed by 'make fuzz' (fails without
the fix); seed 102 itself now passes.
The 4 parallel coverage drivers were INVALID: they raced the
harness build and most runs died at exit 126 (binary missing) --
the old driver saved those as "crashes" (26 files).  Every one of
them replays CLEAN (exit 0): launch-race artifacts, not target
crashes; deleted.  The driver now aborts on 126/127 (launch error,
nothing saved) and supports FUZZCOV_SKIP_BUILD=1 -- build once,
then run the four per-target drivers in parallel safely.
RUN 2 (after the fixes): RNG re-soak + 4 coverage drivers, 30
minutes each, in flight; results appended below.

== Part B5: every ticked Phase 1 item re-verified, with its test ==
Nothing had to be unticked.  Evidence, item by item (each re-run
this session: 'make check-all' from a clean tree twice, ALL SUITES
GREEN; CI run 51936831420 all 9 jobs green):

- CI: GCC and Clang; Debian, Fedora, Arch; x86_64 and aarch64
  -> the distro matrix jobs (ubuntu-24.04-gcc, debian-trixie-gcc,
  debian-trixie-clang, fedora-41-gcc, arch-gcc) + cross-aarch64
  build, all green on 51936831420.
- ASan, UBSan, static analysis; Valgrind nightly
  -> check-x11-asan AND check-comp-asan inside check-all (green);
  the gcc-static-analysis job (-fanalyzer -Werror, green); nightly
  valgrind dispatched on 6911298 to re-verify (it last failed on
  the tracked binary, fixed in e22c3a2).
- Coverage reported with a minimum that only goes up
  -> the coverage job (gcov vs tests/coverage_floor), green.
- oriel_signal/oriel_listener core (sub-item of the object model)
  -> test_signal in tests/test_core.c, plain + ASan builds.
- Destroy signals on every object
  -> test_comp (209 checks), test_interactive (288 checks), the
  xmapws role-lifecycle tests, e2e_compositor's layer section.
- Re-entrancy safe dispatch
  -> test_signal's destroy-listener-inside-emit cases.
- Surface, output and workspace membership explicit (SS6/SS6.1)
  -> test_interactive (277 checks), xmapws OR lifecycle, and the
  e2e_compositor 616/640 exclusive-zone proof.
- Symbol visibility, soname, ABI check in CI (ticked today)
  -> tests/check_abi.sh: symbols + signatures + struct layouts +
  soname, in the static-analysis job (green); proven by scratch
  changes caught with exact diffs.
- Reference docs for every public function (ticked today)
  -> tools/check_docs.py in 'make check' (green in CI + locally).
- Fuzzers with coverage guidance (ticked today)
  -> 'make fuzz' (4 RNG targets + corpus replay) green; the
  30-minute soak results follow in the B6 section.
- Exit gate: orion, orion-wl and Eos with public headers only (MET)
  -> make check-public-headers + make check-comp-asan, both in
  check-all and in the CI compositor-e2e job (green).

Still OPEN in Phase 1 (unticked, not part of today's item list, no
test failed): the oriel_object base on EVERY public object (the
parent checkbox), no global singletons, remove fixed limits, error
returns instead of abort, custom layouts from the public API.

== Part A fix 5: the bundle must carry its own libwayland ==
790eed8's run: pixman fixed the renderer death, but labwc still died
at 'wl_global_create failed' (wl_shm).  Root cause: the bundle had NO
libwayland packages, so the fetched (trixie) labwc ran against the
RUNNER's libwayland-server (noble, 1.22) -- built against trixie's
newer one.  The sandbox never sees this: its system libwayland IS
trixie's.  libwayland-server0/client0/cursor0 are now bundled; fresh
fetch (ldd verified) + e2e_compositor.sh ALL GREEN.

== Part A fix 4: labwc on GPU-less CI runners ==
6b36db2's run: the bundle now loads (libmount/dav1d fixed), labwc
STARTS -- and dies differently, all three errors in the new log dump:
'Failed to find any DRM render node' -> wl_global_create failed ->
labwc exits before creating its socket.  CI VMs have no /dev/dri; the
sandbox HAS a GPU so the wlroots renderer autocreate never took that
path at home.  Fix: WLR_RENDERER=pixman forces wlroots' software
renderer (the standard headless-CI recipe) in both e2e scripts'
labwc sections.  Verified locally with pixman FORCED (the sandbox
still runs green on the software path; the point is the env is now
set the way a GPU-less runner needs it).
Also: f845907's ci.yml was syntactically broken -- the two new step
NAMES contained ': ' (illegal in a YAML plain scalar) so the whole
workflow parsed to zero jobs (the run showed the file path as its
name).  Fixed in 6b36db2 (names quoted, reworded with a dash).

== Part A fix 3: CI's second compositor failure, from the new diagnostics ==
7e53baf's run: the hermetic fetch worked (trixie packages came down)
but the ldd verification caught two REAL gaps the sandbox could not
see (its system libs are trixie's): labwc needs libdav1d.so.7
(gdk-pixbuf chain; trixie package libdav1d7) and the bundled libgio
needs MOUNT_2_40 from libmount, which Ubuntu 24.04's system libmount
(2.39) lacks -- the bundle must carry trixie's own libmount1
(+ libblkid1).  Also fixed the stale name libjxl0 -> libjxl0.11.
Validated from scratch: rm -rf /tmp/wlproto, hermetic fetch (ldd
verified), e2e_compositor.sh ALL GREEN including the nested labwc
part.

== Part B4: the Phase 1 exit gate ==
Two make targets now enforce it, both wired into 'make check-all' and
the CI compositor-e2e job:
- check-public-headers: a grep guard (no example includes a non-public
  header) + orion, orion-wl and Eos compiled with the '-Isrc' word
  FILTERED OUT of CFLAGS -- any private include breaks the build.
  PASSES: all three build from -Iinclude alone.
- check-comp-asan: the Wayland end-to-end suites under ASan/UBSan,
  same scripts, every binary swapped for a -asan twin through env
  overrides (ORION_WL_BIN etc., the pattern e2e_x11.sh already used).
  e2e_compositor.sh + e2e_wayland.sh accept the overrides.
FIRST RUN CAUGHT A REAL BUG (what the gate is for):
heap-buffer-overflow in comp_xdg_configure_session_surface.  Type
confusion via the shared comp_surface.role_data void*: the layer path
stores a layer_role* (160 bytes) there, the xdg path cast it to
xdg_role* and read session_sf past the end.  Fixed by making
comp_xdg_role_of() role-checked (the same contract comp_xdg_of() in
server_input.c already documents) and routing the configure loop and
comp_xdg_on_commit through it.  The ASan e2e run is the regression
test: it fails deterministically without the fix (the 616/640
exclusive-zone test crashed the compositor), passes with it.
With the fix: check-comp-asan ALL GREEN (e2e_compositor under ASan
AND e2e_wayland under ASan against labwc + weston: WL_SMOKE PASSED
on both hosts).

== Part A follow-up: the compositor-e2e labwc failure ==
e22c3a2's CI run: compositor e2e failed at 'labwc host socket never
appeared' -- the fetch script downloaded from the HOST's apt, and the
runner is ubuntu-24.04/noble whose labwc (0.7) links wlroots 0.17
while libwlroots-0.18 fails to download there silently (|| true on
every line) -- the bundled labwc could not even load.  The sandbox is
Debian trixie, which is why it always worked locally.
Fix: scripts/wl_fetch_compositors.sh is now HERMETIC -- a private apt
state pinned to the Debian trixie mirror (trusted=yes, own SourceList/
State/Cache under /tmp/wlproto), so the bundle is identical on every
host; download failures are notes, and a NEW ldd verification fails
loudly (with the names) if labwc/weston cannot resolve every lib --
that verify itself caught libexec_weston (weston's module dirs belong
in LD_LIBRARY_PATH, matching what e2e_wayland.sh exports).  The e2e's
'host socket never appeared' branch now dumps the labwc log and the
unresolved-libs list.  Verified: rm -rf /tmp/wlproto, fresh hermetic
fetch, e2e_compositor.sh -- ALL GREEN including the nested labwc
part.  e22c3a2's CI (expected red, this fixes it): coverage,
valgrind, ubuntu/clang/fedora/arch/static-analysis all green; only
compositor e2e failed on the labwc socket.

== SESSION START: Part A (CI red on main) ==
Root causes confirmed from the failing jobs of 3c2ddce/d3d3f66:
(1) tools/oriel-fuzz-cov was TRACKED by a 'git add -A' in 3c2ddce --
the abs-path check then failed with "binary file matches" in BOTH the
coverage and valgrind jobs; (2) the compositor-e2e job's apt set
lacked libinput-dev (server_inputdev.c includes libinput.h) and also
libudev-dev/libsystemd-dev/fonts-dejavu-core vs the coverage job;
(3) make check-all passed plain -Werror while CI uses
"-Werror -Wno-error=stringop-overflow" (gcc 13 false-positive on
noble glibc read() alias) -- so check-all could pass at home and
fail in CI.  Fixed: binary untracked + .gitignore'd; NEW gate
tests/check_no_binaries.sh in 'make check' fails on ANY tracked ELF
or ar archive (proven with scratch fake-ELF/.a/.thin adds, all
caught, then unstaged); compositor-e2e deps now match the coverage
job; check-all's WERROR var equals CI's flags.  make check-all from
a clean tree: ALL SUITES GREEN.  From now on: git add BY NAME only
(the 'git add -A' was the original sin).

== SESSION BOUNDARY (next: item 7) ==
Done and pushed this session, each after a full clean-tree
'make check-all' ALL SUITES GREEN: 922e5a1 (xmapws sf shadow),
697ac11 (make check-all), 9490e81 (e2e_compositor in CI, nested
guards labwc), d4bd2c1 + 2a61d8a (TWO rounds of CI fixes -- tracked
binaries, clang mutable-global clones, arch fullscreen assertion now
against the WM's own output, fanalyzer guards in outputs.c/loop.c/
bench/eos, sudo deps + libxss-dev in the compositor job), 43ee4ee
(ABI gate: DWARF signatures + struct layouts, proven by scratch
changes), 0fdd756 (reference docs for every public function + the
make-check docs gate; the gate's cross-check found 69 internal
helpers leaking into the exported ABI -- now hidden, 479 -> 412
symbols, baselines regenerated), 3c2ddce (coverage-guided fuzzers:
4 targets, gcov-driven corpus, zero crashes in 3000 RNG iters +
~4000 coverage runs; corpus replay is part of 'make fuzz').
REMAINING, in order: item 7 = the Phase 1 exit gate (orion/orion-wl/
Eos build with PUBLIC HEADERS ONLY + all e2e under ASan INCLUDING
the Wayland suites) and item 8 = before ticking the exit gate,
re-verify EVERY ticked Phase 1 item and list the test for each.
Notes for the next session: CI was checked after every push (rule)
-- at the time of 3c2ddce the PREVIOUS runs' two red jobs (fanalyzer
callocs, compositor apt) were fixed in 3c2ddce itself; verify
3c2ddce's run went green before pushing anything else.  For item 7:
the check-x11-asan target exists (orion + Eos under ASan); the
Wayland-side ASan e2e (e2e_compositor under ASan builds) does not
exist yet, and the public-headers-only build check (examples must
not include src/ headers) needs a gate.  All four ABI baselines
live in tests/abi/ and regenerate with the documented commands.

B10/item 6 DONE -- coverage-guided fuzzers.  tools/oriel-fuzz
   grew targets 3 (config: file-backed oriel_config_load_file +
   typed getters) and 4 (X11 name<->keysym parsing, round-trip
   checked); targets 1-2 (IPC framing, Wayland wire) stay RNG-based.
   tests/fuzz_cov.sh (make fuzz-cov builds the instrumented harness):
   per-input gcov measurement drives a keep-if-new-coverage corpus
   (best: ipc 54%, config 61%, x11 48% line coverage); every crash
   would be saved under tests/fuzz-crashes/ and replayed by
   'make fuzz' (the corpus replay is now part of the fuzz gate).
   RUN RESULTS: RNG 3000 iterations x4 targets (seed 42) SURVIVED;
   coverage runs ~4000 processes across ipc/wl/config/x11 -- ZERO
   crashes found, so there is no crash to fix or add as a
   regression test (the corpus itself is the regression input set).
   wl coverage measurement is not possible (forked child exits via
   _exit, gcda never flushes -- noted in the driver header).

== SESSION BOUNDARY (next: B9) ==
Done and pushed: Part A (A1-A5), B6 (373fe0a), B7 (0ecd5ed),
B8 (86ba985 + the Makefile repair 1570f49).  All four gates green
at 1570f49, each on its own, -Werror: make check, check-x11,
check-desktop, check-x11-asan (+ e2e_compositor ALL GREEN).
REMAINING, in order: B9 (reference docs for every public function
+ a make check gate that fails on an undocumented one), B10
(coverage-guided fuzzers for IPC/config/X11 props/Wayland requests;
run each, fix what they find, add each crash as a regression test),
B11 (exit gate: orion/orion-wl/Eos build with public headers only +
all e2e suites under ASan + fresh-clone -Werror run of every
target).  Next-session notes: the ABI baseline is tests/abi/
baseline-liboriel-0.8.txt (regenerate DELIBERATELY when adding
public API); the .so is liboriel.so.0.8.0/SONAME liboriel.so.0 via
liboriel.map; a version-script comment must never contain '*/'
inside globs; write Makefile edits with python reps, never unquoted
heredocs (that broke the check rule once; the gates caught it).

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

## Item 4 — Phase 1 continuation: parts 1-4 of the work order DONE

- `9a04cbb` part 1 — oriel_object base: include/oriel/object.h, the
  §2.4 destroy core shared by every typed destructor; embedded in
  session, surface, output, workspace, oriel_x11 (+tray/clip/dnd),
  oriel_comp, oriel_wl_conn, oriel_seat, oriel_notify_center,
  oriel_ipc_server, oriel_gpu; destroy signals + public accessors
  (oriel_object_type_name + per-type destroy_signal); x11_close keeps
  the captured graph owner across detach so a backend destroyed inside
  a session callback defers; docs/API.md 2.1/2.5/9 updated (ownership
  table rows for wl_conn + ipc).  The §2.1 objects toplevel/popup/
  layer-surface/notification/tray-icon land with §11.5 per the design.
- `38caa76` part 2 — singletons -> instance state (API.md 3.1/3.2):
  drag state (x->d), decorations (x->decorations, now public API),
  SEAT (c->seat, per connection), g_dev (comp->inputdev, heap),
  OPAQUE_WINS (surface user data, no global at all), TEX (the new
  oriel_gpu object with the §9 signatures), g_next_id (per-loop),
  g_redirect_failed (depth-counted trap stack).  Tests: two compositors
  + two connections in one process (key isolation both directions),
  two loops (independent ids), per-backend drag/decoration checks.
- `7ee11bc` part 3 — fixed limits out: ipc 16-client table AND its
  hidden listen backlog of 8 (both gone), outputs old[16]/keep_ws[16]
  (count-then-allocate), key-grab table 64 (dynamic), inputdev [32]
  arrays (dynamic; code-reviewed — the sandbox has no /dev/input).
  Tests past every old limit: 20 IPC clients + reply round-trip, 20
  outputs, 70 key grabs.
- `c572fbd` part 4 — real clients: root install impossible (dpkg
  lock; sudo needs a password) but apt-get download + dpkg-deb -x
  worked; the e2e gained an env-gated real-client section: a real
  xterm under a real orion WM, asserted managed via IPC
  (CI-skips when no binary exists).  Validated locally, ALL E2E
  CHECKS PASSED.  xrandr runs against the WM too, but Xvfb refuses
  every mode change (no runtime topology), so D10's rebuild-diff
  keeps its code-review status; the 16-caps themselves were fixed in
  part 3.

## Item 4 — remaining Phase 1 parts (NOT STARTED)

Work in this order, one commit per item, following "Working through
this file" in Roadmap.md (each with a test that fails without it, run
standalone on a fresh clone with CI's -Werror flags):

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
4. DONE (45c3660) -- Error returns instead of abort or silent
   ignore: oriel_session_arrange (renamed, bool) + set_geometry (bool)
   + checked caller-sized allocations (pixbuf, arrange/layout tables
   -- the [64] tile caps and the BSP leaves overflow fixed with it)
   + the OOM contract documented in API.md 1.5.
5. DONE (bac6e5a) -- Explicit membership (API.md 6): object-typed
   set/get, the at-most-one-output invariant, member surfaces
   following their workspace's screen, three membership events.
   §6.1 (docks/layer/override-redirect chrome rules) stays with the
   compositor-object work.
6. DONE (this commit) -- Request events (API.md 4): kinds/actions/
   edges + SURFACE_REQUEST/SESSION_REQUEST + grant setters + the X11
   EWMH/ICCCM mappings + the Wayland xdg mappings + refuse-by-default
   + the synthetic ConfigureNotify refusal reply; orion grants,
   xmapws tests refuse-then-grant.

## Item 5 -- work order for this batch (Part A first)

A1. DONE -- orion_arrange skipped fullscreen/maximized surfaces so a
   granted request had no visible effect (the re-tile clobbered the
   fill and the saved pre-fill geometry).  Fixed; e2e gains a §4
   round-trip: the real orion binary, a real client sending the EWMH
   _NET_WM_STATE fullscreen message, geometry read back from the
   server (FULL = the whole output; RESTORED = the pre-fullscreen
   tile).  Break attempt: with the skip disabled the suite FAILs
   ('restored geometry is 556 760, expected ... 454 760').

Part A (the 597f5c8 regressions, confirmed causes): ALL FIXED.
   A1: OR destroy = oriel_session_remove_surface (244e17a) -- the
       bare object_destroy left the freed surface in the session
       list; orion_arrange walked it.  ASan regression: xmapws
       arranges after the OR destroy.
   A2: eos skips ROLE_OR on map (no focus/slot/arrange) and
       eos_tb_remove shifts (memmove) instead of swapping with the
       last entry (adf17fa) -- slot indices must follow
       _NET_CLIENT_LIST order.
   A3: orion skips ROLE_OR in arrange + no focus on OR map
       (141d6fc); orion-wl verified clean (popups never become
       session surfaces).
   A4: xtestwin shadowed loop var renamed (k) -- -Werror clean.
   A5: e2e grep -c '|| echo 0' doubled the count line -> assign
       then default.
   Gates all green on this tree, each on its own, -Werror: make
   check, check-x11, check-desktop (panel round-trip: MINIMIZED
   RESTORED VIEWABLE; workspace switch: SWITCH-OK), check-x11-asan.

B7. DONE -- §2.1/§5 remaining objects: include/oriel/roles.h (public
   role objects: oriel_toplevel/oriel_popup/oriel_layer_surface with
   oriel_object bases + destroy signals, concrete shapes embedded by
   the backends; accessors oriel_surface_toplevel/layer/first_popup +
   role kind), src/wm/roles.c (getters read the public shapes only).
   Comp: xdg_role embeds the toplevel/popup objects (child-first
   destroy: role signal before the session surface's), layer_role
   embeds its public object; X11: every managed window reports a
   toplevel role (created at manage, signalled + freed at unmanage
   AND backend teardown).  oriel_notification + oriel_tray_icon carry
   the object base with destroy signals (close, expire, center/tray
   teardown -- exactly once, tombstone-guarded).
   ASan caught TWO real bugs in this work, both fixed here: a
   use-after-free (the X11 role teardown wrote win->surf->role_kind
   after the session surface was freed -- clear the link while the
   surface lives) and a leak (backend teardown freed win without its
   toplevel).  A double-free in my first comp_xdg_surface_destroyed
   restructure was also caught by test_comp's child process and fixed
   (emit-only; the role resource destructor owns the free).
   Tests: test_comp 209 (toplevel + layer getters + destroy signals),
   test_interactive 288 (notification destroy: close/expiry/double-
   close/center-teardown), xmapws (X11 toplevel role + destroy on
   client destroy).  Popup objects are reachable via first_popup +
   carried through the same role_free path as toplevels (asserted by
   the child-process teardowns; no dedicated popup-getter test yet --
   noted, not blocking).  All four gates + the comp e2e green on this
   tree, each on its own, -Werror.

B6. DONE -- §6.1 finished, including layer surfaces on the
   compositor side.  server_layer.c: the comp serves
   zwlr_layer_shell_v1 (wlscan --server for the bindings); layer
   surfaces bind one output at creation, map as DOCK-role chrome
   with NO workspace membership, are placed by anchor, and their
   exclusive zones become the output's reserved edges (an edge
   reserves only when the surface does not span the opposite edge
   -- the sway rule; a TOP|LEFT|RIGHT bar reserves top only).
   oriel-bar-wl now runs against orion-wl; the comp e2e proves a
   RAW wire client's tiled configure shrinks 640->616 with the bar
   live and returns to 640 after the bar dies.  wl_smoke's layer
   step passes against orion-wl too.  ASan caught a REAL type
   confusion (comp_surface_for_sf + the glue read layer_role* as
   xdg_role* -- heap-buffer-overflow; fixed with comp_xdg_of guards
   everywhere, chrome never takes keyboard focus).  Break attempt:
   with comp_layer_init disabled the e2e fails at 'the bar never
   mapped'.  All four gates green on this tree (-Werror each):
   make check (7 suites, 0 ASan), check-x11, check-desktop,
   check-x11-asan.

B6(part1). See above; the earlier B6 work (reserved edges, sticky,
   docks, OR windows) landed in 597f5c8 + the Part A fixes.  LANDED AND GREEN: reserved edges
   (oriel_output_set_reserved/get_reserved; arrange tiles the
   remaining area; dock struts (_NET_WM_STRUT_PARTIAL) auto-populate
   them via x11_update_reserved), sticky semantics (ON -> workspace
   NULL + visible on every workspace of the output + never tiled as a
   member; OFF -> back to workspace 0; the _NET_WM_STATE_STICKY
   property read also drops membership), docks visible across all
   workspaces (surface_is_visible), override-redirect windows (X11:
   OR Map/Unmap/DestroyNotify -> a role-OR surface: map/unmap
   reported, workspace NULL, never tiled/focused, alive for remap;
   the ROOT copy of the events is the WM's only view -- handled
   before the audit-D2 own-copy filter), and eos handles the §4
   SESSION_REQUEST (SWITCH_WORKSPACE from _NET_CURRENT_DESKTOP).
   Tests: test_interactive 277 checks (reserved+sticky), xmapws PASS
   (full OR lifecycle: map reported / workspace NULL / role OR /
   unmap reported / destroy cleans up), eos e2e SWITCH-OK (windows
   leave, the DOCK panel stays viewable).
   OPEN REGRESSIONS (both introduced by this work, both caught by
   the e2e, NOT weakened; debug from here):
   1) e2e_x11.sh §4 block: 'no FULL report from xtestwin -f ()' --
      the LATER xtestwin client gets no tile at all (empty output,
      not even GEOM).  First client tiles fine.  Suspects: the
      MapNotify/UnmapNotify reordering (OR-first) or the reserved/
      sticky arrange changes interacting with a second window.
   2) e2e_desktop.sh panel restore: 'panel click did not restore the
      minimized window' (MINIMIZED prints, RESTORED never comes).
   Both passed at B5 (25a58ec).  Bisection within the B6 diff
   (backend x11.c MapNotify/UnmapNotify reordering, window.c
   x11_update_reserved, session.c visibility/sticky/area) is the
   next step.  make check -Werror and check-x11-asan NOT yet run
   clean on this commit (check-x11 fails at the regression above).

B5. DONE -- §7 custom layouts + workspace models, public API:
   oriel_layout_impl (name + two-phase arrange), per-session
   register/lookup (no global registry; built-ins resolve by name),
   params.impl pinned per workspace state, oriel_workspace_impl
   (tiled() predicate).  Proven by examples/custom_layout.c -- a
   "deck" layout + a "show-minimized" model driving the REAL headless
   compositor with REAL toolkit windows, public headers only,
   verifying its own tiles (exit 0/1); wired into e2e_compositor.sh.
   Break attempts: without the impl wiring the deck checks fail;
   without the model wiring the minimized-window check fails.
   Unit test: registration semantics (dup rejected, per-session
   isolation, built-in names).  The "shown on an output" half of the
   workspace model belongs to the §6.1 chrome work (noted in API.md).
   Clean-build make check -Werror (262 checks), check-x11 -Werror,
   check-x11-asan all green.

A4. DONE -- swept every example for calls changed by bac6e5a
   (membership: set_output/output/set_workspace/workspace/
   output_show_workspace/output_visible_workspace/workspace_visible_on/
   workspace_index; removed session_show_workspace/send_to_workspace)
   and 6a45741 (oriel_session_arrange rename, set_geometry -> bool,
   the request setters, the appended events).  No stale uses: the only
   callers were orion/eos/orion-wl (re-verified in A1-A3);
   oriel-bar/oriel-info/oriel-bar-wl/oriel-shot use none of the changed
   functions; the remaining doc mentions are the normative
   renamed/removed notes in API.md §1.5/§9.  All seven example
   programs build clean with CI's -Werror.

A3. DONE -- orion-wl handles ORIEL_EV_SURFACE_REQUEST (grants
   state/activate/close/geometry/workspace kinds; REFUSES move/resize
   with a log line -- it has no drag engine, and a refusal is a valid
   §4 answer the client reads from the next configure).  Tested with
   tests/wl_rawreq.c: a RAW wire client (libwayland-client + the
   generated xdg-shell binding, NO Oriel toolkit) doing what a real
   app does: set_fullscreen/unset (FULLSCREEN state + the whole
   1024x640 in the configure, then the tiled size back), set_maximized/
   unset, set_minimized (no reply by protocol design; the grant is
   asserted from orion-wl's log) and a follow-up wl_smoke proving the
   compositor stayed healthy.  Break attempt: with the request
   handling disabled the raw client stalls at the fullscreen step
   (no configure arrives).  ALSO FIXED, pre-existing on HEAD (found
   because this was the first comp-e2e run in a while): wl_smoke's
   keymap check expected 0x3a -> F1, but evdev has KEY_CAPSLOCK=58
   (0x3a) and KEY_F1=59 (0x3b) -- the expectation was off by one; and
   the kmap genuinely lacked the CapsLock row its own comment claimed
   existed.  EXPECTED-VALUE CHANGE: 0x3a->0xffbe became 0x3b->0xffbe
   plus a new 0x3a->0xffe5 check; the kmap gained the CapsLock row.

A2. DONE -- Eos handles ORIEL_EV_SURFACE_REQUEST (fullscreen,
   maximize, minimize, activate+restore, close, move/resize via the
   begin_drag grants, geometry, sticky/above/below/attention, both
   workspace kinds) and eos_arrange skips fullscreen/maximized tiles
   like orion's.  The panel became a real taskbar: one FIXED slot per
   window in map order (_NET_CLIENT_LIST order; a grid so a client
   can find its own button), minimized windows keep their dimmed
   slot, clicking a slot restores + focuses.  e2e (real eos, real
   client): the _NET_WM_STATE fullscreen round-trip (FULL = the whole
   1024x768, RESTORED = the tile) AND the ICCCM WM_CHANGE_STATE
   minimize + panel-click restore round-trip: the client SEES its
   own UnmapNotify (MINIMIZED), the panel click lands on its slot
   (slot found via _NET_CLIENT_LIST), and it SEES its MapNotify
   (RESTORED, VIEWABLE server-side).  Break attempt: with eos's
   request handling disabled the suite FAILs ('no FULL report from
   eos client').  Debug notes from the manual runs: the backend
   reports pointer events in ROOT coordinates (a synthetic click
   must set x_root), and xtestwin's mode dispatch bug (parking
   before -k ran) was fixed in tests/xtestwin.c.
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
