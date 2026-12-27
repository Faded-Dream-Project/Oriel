#!/usr/bin/env bash
# E2E smoke test: run orion (the example WM) under Xvfb, spawn a test client
# through it, verify the WM manages and tiles the window, and round-trip
# the IPC socket.  Everything a "library actually works" proof needs.
set -u

DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$DIR/.." && pwd)"
BUILD="$ROOT/tests"
DISPLAY_NUM=77
export DISPLAY=":$DISPLAY_NUM"
XVFB_PID=""
XVFB2_PID=""
WM_PID=""
CLIENT_PID=""
TRAYPID=""
TRAYPID2=""

cleanup() {
    [ -n "$CLIENT_PID" ] && kill "$CLIENT_PID" 2>/dev/null
    [ -n "$TRAYPID" ] && kill "$TRAYPID" 2>/dev/null
    [ -n "$TRAYPID2" ] && kill "$TRAYPID2" 2>/dev/null
    [ -n "$WM_PID" ] && kill "$WM_PID" 2>/dev/null
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null
    [ -n "$XVFB2_PID" ] && kill "$XVFB2_PID" 2>/dev/null
    wait 2>/dev/null
}
trap cleanup EXIT

WMLOG="$BUILD/orion.log"

fail() {
    echo "FAIL: $1"
    # The WM's log is the first thing you need when startup fails.
    if [ -s "$WMLOG" ]; then
        echo "--- orion log (last 50 lines) ---"
        tail -50 "$WMLOG"
        echo "--- end orion log ---"
    fi
    exit 1
}

# Build the test client if 'make all' did not already do it.
[ -x "$BUILD/xtestwin" ] || \
    cc -O1 -o "$BUILD/xtestwin" "$BUILD/xtestwin.c" -lX11 || fail "xtestwin build"

echo "== starting Xvfb on :$DISPLAY_NUM =="
Xvfb ":$DISPLAY_NUM" -screen 0 1024x768x24 &
XVFB_PID=$!
sleep 1
kill -0 "$XVFB_PID" 2>/dev/null || fail "Xvfb did not start"

echo "== launching orion WM =="
ORION_BIN="${ORION_BIN:-$ROOT/examples/orion/orion}"
ORIEL_LOG_LEVEL=info "$ORION_BIN" > "$WMLOG" 2>&1 &
WM_PID=$!
sleep 1
kill -0 "$WM_PID" 2>/dev/null || fail "orion exited immediately"

echo "== IPC roundtrip (ping) =="
SOCK="${XDG_RUNTIME_DIR:-/tmp}/oriel-orion.sock"
# The socket appears asynchronously once the WM's loop is up; a slow
# start (slow X11 startup, cold caches, CI machines) must not read as
# 'not created'.  Wait for it, with a timeout.
for i in $(seq 1 100); do
    [ -S "$SOCK" ] && break
    if ! kill -0 "$WM_PID" 2>/dev/null; then
        fail "orion exited before creating IPC socket $SOCK"
    fi
    sleep 0.1
done
[ -S "$SOCK" ] || fail "IPC socket $SOCK not created (waited 10s)"

# What does the compositor believe the screen is?  (On Xorg 26 Xvfb
# the RandR CRTC can disagree with the root window: trust the WM's
# own output line, not DisplayWidth.)
OW=""; OH=""
for i in $(seq 1 50); do
    WMOUT=$(grep -oE "x11: output '[^']*' [0-9]+x[0-9]+\+[0-9]+\+[0-9]+" \
                     "$WMLOG" 2>/dev/null | head -1)
    [ -n "$WMOUT" ] && break
    sleep 0.1
done
OW=$(printf '%s' "$WMOUT" | sed -nE 's/.* ([0-9]+)x([0-9]+)\+.*/\1/p')
OH=$(printf '%s' "$WMOUT" | sed -nE 's/.* ([0-9]+)x([0-9]+)\+.*/\2/p')
[ -n "$OW" ] || fail "no output line in the WM log (got: $(tail -3 "$WMLOG" 2>/dev/null))"
OUT=$(printf 'ping\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc ping -> $OUT"
[ "$OUT" = "pong orion" ] || fail "unexpected IPC response"

echo "== spawning a test client through the WM =="
"$BUILD/xtestwin" > "$BUILD/xtestwin.geom" &
CLIENT_PID=$!
GEOM=""
for i in $(seq 1 100); do
    [ -s "$BUILD/xtestwin.geom" ] && break
    sleep 0.1
done
GEOM=$(cat "$BUILD/xtestwin.geom" 2>/dev/null)
echo "client reports real geometry: $GEOM"
case "$GEOM" in
    "GEOM "*) ;;
    *) fail "client did not report geometry (WM never applied tiles)" ;;
esac
set -- $GEOM
GW=$4; GH=$5
SW=$7; SH=$8
# A single window with 4px outer+inner gaps tiles to (OW-8)x(OH-8) on
# the compositor's output OWxOH.  Anything tile-shaped proves the WM
# applied geometry server-side (the client asked for 300x200).
[ -n "$SW" ] || fail "no SCREEN suffix from xtestwin ($GEOM)"
case "$GW" in
    $((OW - 8))) ;;
    *) fail "expected tiled width $((OW - 8)), got '$GW' (WM output ${OW}x${OH}, root ${SW}x${SH})" ;;
esac
case "$GH" in
    $((OH - 8))) ;;
    *) fail "expected tiled height $((OH - 8)), got '$GH' (WM output ${OW}x${OH}, root ${SW}x${SH})" ;;
esac

echo "== verifying the WM manages the client =="
WINCOUNT=$(printf 'windows\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc windows -> $WINCOUNT"
case "$WINCOUNT" in
    1) ;;
    *) fail "expected 1 managed window, got '$WINCOUNT'" ;;
esac

echo "== workspace switching (windows leave the screen) =="
# orion: Mod4+2 = switch to workspace 2.  Do it via IPC: send the
# focused window to ws 2, verify _NET_WM_DESKTOP changed, then verify
# the window unmaps from the visible workspace.
WSEND=$(printf 'send 2\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc send 2 -> $WSEND"
case "$WSEND" in
    sent*) ;;
    *) fail "IPC 'send' not implemented by orion" ;;
esac
sleep 0.5
# The window should now be hidden (its workspace is not visible).
WV=$(printf 'visible\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc visible -> $WV"
case "$WV" in
    0) ;;
    *) fail "sent window still visible on current workspace" ;;
esac
# Bring it back: switch workspace, then count again.
printf 'ws 2\n' | "$BUILD/ipc_ping" "$SOCK" >/dev/null
sleep 0.5
WV=$(printf 'visible\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc visible after ws switch -> $WV"
case "$WV" in
    1) ;;
    *) fail "window did not come back after workspace switch" ;;
esac

echo "== GPU smoke test (real GLX path) =="
make -C "$ROOT" tests/test_gpu >/dev/null || fail "test_gpu build"
"$ROOT/tests/test_gpu" || fail "GPU smoke test crashed"
"$ROOT/tests/test_gpu" | tail -1

echo "== oriel-shot screenshot =="
"$ROOT/examples/oriel-shot/oriel-shot" -o "$BUILD/shot.ppm" || fail "oriel-shot failed"
PPM_HDR=$(head -c 3 "$BUILD/shot.ppm")
[ "$PPM_HDR" = "P6" ] || fail "oriel-shot did not write a P6 PPM"
PPM_DIM=$(sed -n 2p "$BUILD/shot.ppm")
echo "oriel-shot: $PPM_DIM PPM written"

echo "== oriel-info snapshot =="
"$ROOT/examples/oriel-info" || fail "oriel-info failed"
"$ROOT/examples/oriel-info" | grep -q "Windows (1)" || fail "oriel-info does not show the managed window"
"$ROOT/examples/oriel-info" | grep -q "xtestwin" || fail "window title not tracked"

echo "== system tray (_NET_SYSTEM_TRAY + XEmbed) =="
# orion's IPC 'tray' command reports "<n> icons, host 0x<wid>" once the
# WM enabled the tray; the dock app below drives the full protocol.
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray -> $TRAY"
case "$TRAY" in
    "0 icons"*) ;;
    *) fail "orion did not create a system tray" ;;
esac
[ -x "$BUILD/xtraywin" ] || \
    cc -O1 -o "$BUILD/xtraywin" "$BUILD/xtraywin.c" -lX11 || fail "xtraywin build"
"$BUILD/xtraywin" -w 300 > "$BUILD/xtraywin.out" 2>&1 &
TRAYPID=$!
DOCKOUT=""
for i in $(seq 1 100); do
    [ -s "$BUILD/xtraywin.out" ] && grep -q DOCKED "$BUILD/xtraywin.out" && break
    sleep 0.1
done
DOCKOUT=$(cat "$BUILD/xtraywin.out" 2>/dev/null)
echo "tray client: $DOCKOUT"
grep -q DOCKED "$BUILD/xtraywin.out" || fail "dock app never embedded (no DOCKED)"
# The icon must be tracked WHILE the dock app still lives: 1 icon now.
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray after dock -> $TRAY"
case "$TRAY" in
    "1 icons"*) ;;
    *) fail "tray does not track the docked icon" ;;
esac
# Kill the dock app: its icon window dies -> the tray must drop it.
kill "$TRAYPID" 2>/dev/null
sleep 0.5
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray after dock app exit -> $TRAY"
case "$TRAY" in
    "0 icons"*) ;;
    *) fail "tray kept a dead icon" ;;
esac

echo "== notifications (oriel_notify center via IPC) =="
# Submit through the IPC helper; the center must track the live one and
# the expiry timer must retire it (default 5 s) — wait 6 s and re-check.
NTF=$(printf 'notify E2E hello | from the test harness\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc notify -> $NTF"
case "$NTF" in
    "ok "*) ;;
    *) fail "notify IPC helper did not accept the notification" ;;
esac
NTF2=$(printf 'notify-count\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc notify-count (active, seen) -> $NTF2"
case "$NTF2" in
    "1 active, 1 seen") ;;
    *) fail "notification center did not record the submit ($NTF2)" ;;
esac
sleep 6
NTF3=$(printf 'notify-count\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc notify-count after expiry -> $NTF3"
case "$NTF3" in
    "0 active,"*"seen") ;;
    *) fail "notification did not expire ($NTF3)" ;;
esac

echo "== drag-and-drop (XDND v5 into orion's drop zone) =="
# orion creates a DE-owned drop zone (bottom strip) via the dnd IPC
# command; the test client drags a text/uri-list into it.
[ -x "$BUILD/xdndsource" ] || \
    cc -O1 -o "$BUILD/xdndsource" "$BUILD/xdndsource.c" -lX11 || fail "xdndsource build"
DNDZONE=$(printf 'dnd\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc dnd -> $DNDZONE"
case "$DNDZONE" in
    "drop-zone 0x"*) ;;
    *) fail "orion did not create a dnd drop zone ($DNDZONE)" ;;
esac
sleep 0.3
# 1024x768 screen: the strip is the bottom 64 px -> drop at (512, 736).
"$BUILD/xdndsource" -t 512,736 -d "file:///tmp/oriel-dnd-e2e\r\n" \
    > "$BUILD/xdndsource.out" 2>&1
DNDOUT=$(cat "$BUILD/xdndsource.out")
echo "xdnd source says: $(echo "$DNDOUT" | tr '\n' ' ')"
grep -q "^DROPPED" "$BUILD/xdndsource.out" || fail "XDND drop did not complete ($DNDOUT)"

echo "== clipboard manager (SAVE_TARGETS adoption) =="
# Enable orion's clipboard manager, verify it is idle, then run the
# copy client: it owns CLIPBOARD, quits, and the manager must adopt.
CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc clip -> $CLIP"
case "$CLIP" in
    "idle, 0 target(s)") ;;
    *) fail "clipboard manager did not start idle ($CLIP)" ;;
esac
[ -x "$BUILD/xclipclient" ] || \
    cc -O1 -o "$BUILD/xclipclient" "$BUILD/xclipclient.c" -lX11 || fail "xclipclient build"
"$BUILD/xclipclient" -m copy -d "oriel-clipboard-e2e" -q 1500 \
    > "$BUILD/xclipclient.out" 2>&1
CLIPOUT=$(cat "$BUILD/xclipclient.out")
echo "clip client says: $(echo "$CLIPOUT" | tr '\n' ' ')"
grep -q "^SAVED" "$BUILD/xclipclient.out" || fail "clipboard client was not adopted ($CLIPOUT)"
# The manager must now own CLIPBOARD with the adopted target.
CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc clip after adoption -> $CLIP"
case "$CLIP" in
    "owning, 1 target(s)") ;;
    *) fail "clipboard manager did not adopt the data ($CLIP)" ;;
esac
# A fresh paste must get the SAME bytes back from the manager.
"$BUILD/xclipclient" -m paste > "$BUILD/xpastetest.out" 2>&1
PASTEOUT=$(cat "$BUILD/xpastetest.out")
echo "paste after owner exit -> $PASTEOUT"
[ "$PASTEOUT" = "PASTE oriel-clipboard-e2e" ] || fail "paste did not return the adopted data ($PASTEOUT)"

# Fixed-limit regression: a SEVENTY-format clipboard.  The manager's
# TARGETS reply used to cap its list at 64 entries and hide the rest
# from format negotiation; every adopted format must be listed.
"$BUILD/xclipclient" -m copy-many -d "oriel-many-e2e" -q 1500     > "$BUILD/xclipmany.out" 2>&1
MANYOUT=$(cat "$BUILD/xclipmany.out")
echo "70-format client says: $(echo "$MANYOUT" | tr '\n' ' ')"
grep -q "^SAVED" "$BUILD/xclipmany.out" || fail "70-format clipboard was not adopted ($MANYOUT)"
CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
case "$CLIP" in
    "owning, 70 target(s)") ;;
    *) fail "clipboard manager did not adopt all 70 formats ($CLIP)" ;;
esac
"$BUILD/xclipclient" -m targets > "$BUILD/xcliptargets.out" 2>&1
TGTOUT=$(cat "$BUILD/xcliptargets.out")
echo "targets after 70-format adoption -> $TGTOUT"
grep -q "NTARGETS 7[0-9]" "$BUILD/xcliptargets.out" || fail "TARGETS reply too small ($TGTOUT)"
grep -q "^TARGETS-OK" "$BUILD/xcliptargets.out" || fail "TARGETS reply lost formats ($TGTOUT)"
# restore the simple one-target state for the sections that follow
"$BUILD/xclipclient" -m copy -d "oriel-clipboard-e2e" -q 1500     > "$BUILD/xclipclient.out" 2>&1
grep -q "^SAVED" "$BUILD/xclipclient.out" || fail "clipboard restore after many-targets"

echo "== fonts (Xft: open, measure, draw, pixel readback) =="
make -C "$ROOT" tests/xfonttest >/dev/null || fail "xfonttest build"
"$ROOT/tests/xfonttest" > "$BUILD/xfonttest.out" 2>&1 || fail "font behaviour test"
grep -q "FONT-OK" "$BUILD/xfonttest.out" || fail "font test did not print FONT-OK"

echo "== tray: two icons, resize tracking, voluntary undock =="
# Two dock apps at once: both must embed, then A resizes (tracked) and
# voluntarily undocks (reparents away) — the count must follow each step.
"$BUILD/xtraywin" -w 300 -x > "$BUILD/xtraywin-a.out" 2>&1 &
TRAYPID=$!
for i in $(seq 1 100); do
    [ -s "$BUILD/xtraywin-a.out" ] && grep -q DOCKED "$BUILD/xtraywin-a.out" && break
    sleep 0.1
done
grep -q DOCKED "$BUILD/xtraywin-a.out" || fail "first dock app never embedded"
"$BUILD/xtraywin" -w 300 > "$BUILD/xtraywin-b.out" 2>&1 &
TRAYPID2=$!
for i in $(seq 1 100); do
    [ -s "$BUILD/xtraywin-b.out" ] && grep -q DOCKED "$BUILD/xtraywin-b.out" && break
    sleep 0.1
done
grep -q DOCKED "$BUILD/xtraywin-b.out" || fail "second dock app never embedded"
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray (two icons) -> $TRAY"
case "$TRAY" in
    "2 icons"*) ;;
    *) fail "expected 2 icons with two dock apps, got '$TRAY'" ;;
esac
# A resizes then undocks; B stays.
for i in $(seq 1 100); do
    grep -q UNDOCKED "$BUILD/xtraywin-a.out" && break
    sleep 0.1
done
grep -q UNDOCKED "$BUILD/xtraywin-a.out" || fail "dock app never undocked"
sleep 0.5
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray after undock -> $TRAY"
case "$TRAY" in
    "1 icons"*) ;;
    *) fail "voluntary undock not tracked (expected 1 icon, got '$TRAY')" ;;
esac
kill "$TRAYPID" "$TRAYPID2" 2>/dev/null
sleep 0.5
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray after both exit -> $TRAY"
case "$TRAY" in
    "0 icons"*) ;;
    *) fail "tray kept icons after dock apps exited (got '$TRAY')" ;;
esac

echo "== tray: junk dock + legacy messages ignored =="
# DOCK for a nonexistent window and a BEGIN/CANCEL message pair: the
# tray must ignore all of it and keep serving.
"$BUILD/xtraywin" -j > "$BUILD/xtraywin-j.out" 2>&1 &
TRAYPID=$!
for i in $(seq 1 100); do
    [ -s "$BUILD/xtraywin-j.out" ] && grep -q JUNK-SENT "$BUILD/xtraywin-j.out" && break
    sleep 0.1
done
grep -q JUNK-SENT "$BUILD/xtraywin-j.out" || fail "junk dock app never ran"
sleep 0.5
TRAY=$(printf 'tray\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc tray after junk -> $TRAY"
case "$TRAY" in
    "0 icons"*) ;;
    *) fail "junk dock created an icon (got '$TRAY')" ;;
esac
kill -0 "$WM_PID" 2>/dev/null || fail "orion died on a junk dock request"
kill "$TRAYPID" 2>/dev/null

echo "== drag-and-drop: big single-property drop (paged fetch) =="
# 2 MiB of uri-list in ONE property: orion must page it in completely
# (its log records the byte count) and answer Finished(success).
"$BUILD/xdndsource" -m big -t 512,736 -s 2097152 \
    > "$BUILD/xdndsource-big.out" 2>&1
BIGOUT=$(cat "$BUILD/xdndsource-big.out")
echo "xdnd big source says: $(echo "$BIGOUT" | tr '\n' ' ')"
grep -q "^DROPPED 2097152" "$BUILD/xdndsource-big.out" \
    || fail "big drop did not complete with all bytes ($BIGOUT)"
grep -q "dnd: got 2097152 bytes" "$WMLOG" \
    || fail "orion did not log the full 2 MiB fetch"

echo "== drag-and-drop: INCR-served drop is refused (no hang) =="
"$BUILD/xdndsource" -m incr -t 512,736 \
    > "$BUILD/xdndsource-incr.out" 2>&1
INCROUT=$(cat "$BUILD/xdndsource-incr.out")
echo "xdnd incr source says: $(echo "$INCROUT" | tr '\n' ' ')"
grep -q "^FAILED finished-refused" "$BUILD/xdndsource-incr.out" \
    || fail "INCR drop was not refused cleanly ($INCROUT)"
kill -0 "$WM_PID" 2>/dev/null || fail "orion died on an INCR drop"

echo "== drag-and-drop: source dies mid-transfer =="
# The source accepts the drop, then exits when orion converts the
# selection: orion must see the aborted transfer, answer (into the
# void) and stay alive.
"$BUILD/xdndsource" -m die -t 512,736 \
    > "$BUILD/xdndsource-die.out" 2>&1
DIEOUT=$(cat "$BUILD/xdndsource-die.out")
echo "xdnd die source says: $(echo "$DIEOUT" | tr '\n' ' ')"
grep -q "^DYING" "$BUILD/xdndsource-die.out" \
    || fail "die-mode source never got to the transfer ($DIEOUT)"
sleep 1
kill -0 "$WM_PID" 2>/dev/null || fail "orion died when the drag source exited"
PING=$(printf 'ping\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
[ "$PING" = "pong orion" ] || fail "orion unresponsive after mid-transfer death"

echo "== drag-and-drop: source role via the library API =="
# A 2 MiB drag driven by oriel_x11_dnd_begin_multi()/source_motion()/
# source_release(), with a second X client as the drop target.
make -C "$ROOT" tests/xdndlibtest >/dev/null || fail "xdndlibtest build"
"$ROOT/tests/xdndlibtest" > "$BUILD/xdndlibtest.out" 2>&1 || fail "dnd source-role test"
grep -q "LIBDND-OK" "$BUILD/xdndlibtest.out" || fail "dnd libtest incomplete"

echo "== clipboard: INCR-served target is skipped, the rest adopted =="
# The owner serves one target normally and one via INCR: the manager
# must keep the small one, skip the INCR one, answer SAVED and keep
# serving pastes after the owner exits.
"$BUILD/xclipclient" -m copy-incr -d "oriel-incr-e2e" -q 600 \
    > "$BUILD/xclipclient-incr.out" 2>&1
INCRCLIP=$(cat "$BUILD/xclipclient-incr.out")
echo "clip incr client says: $(echo "$INCRCLIP" | tr '\n' ' ')"
grep -q "^SAVED" "$BUILD/xclipclient-incr.out" || fail "INCR owner was not answered SAVED ($INCRCLIP)"
CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc clip after INCR save -> $CLIP"
case "$CLIP" in
    "owning, 1 target(s)") ;;
    *) fail "manager adopted the wrong targets ($CLIP)" ;;
esac
"$BUILD/xclipclient" -m paste > "$BUILD/xpaste-incr.out" 2>&1
[ "$(cat "$BUILD/xpaste-incr.out")" = "PASTE oriel-incr-e2e" ] \
    || fail "paste after INCR save returned '$(cat "$BUILD/xpaste-incr.out")'"

echo "== clipboard: owner dies mid-save =="
# The owner serves the first target of a two-target save, then exits
# hard: the manager must adopt the target it already has, survive the
# reply to a dead requestor, and serve it afterwards.
"$BUILD/xclipclient" -m copy-die-mid-save -d "oriel-diemid-e2e" -q 600 \
    > "$BUILD/xclipclient-die.out" 2>&1
DIECLIP=$(cat "$BUILD/xclipclient-die.out")
echo "clip die client says: $(echo "$DIECLIP" | tr '\n' ' ')"
grep -q "^SERVED-FIRST" "$BUILD/xclipclient-die.out" || fail "die-mode owner never served ($DIECLIP)"
# The owner died with a conversion pending: the server never answers
# it, so the manager's save watchdog (3 s) must finish the adoption.
for i in $(seq 1 60); do
    CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
    case "$CLIP" in "owning, 1 target(s)") break ;; esac
    sleep 0.2
done
kill -0 "$WM_PID" 2>/dev/null || fail "orion died when the owner exited mid-save"
echo "ipc clip after mid-save death -> $CLIP"
case "$CLIP" in
    "owning, 1 target(s)") ;;
    *) fail "manager did not adopt the partial save ($CLIP)" ;;
esac
"$BUILD/xclipclient" -m paste > "$BUILD/xpaste-die.out" 2>&1
[ "$(cat "$BUILD/xpaste-die.out")" = "PASTE oriel-diemid-e2e" ] \
    || fail "paste after mid-save death returned '$(cat "$BUILD/xpaste-die.out")'"

echo "== clipboard: >8 MiB single property is refused, not truncated =="
# One 9 MiB target in a single property (no INCR): the manager must
# skip it (it caps at 8 MiB) rather than adopt a truncated copy.
"$BUILD/xclipclient" -m copy-big -q 600 \
    > "$BUILD/xclipclient-big.out" 2>&1
BIGCLIP=$(cat "$BUILD/xclipclient-big.out")
echo "clip big client says: $(echo "$BIGCLIP" | tr '\n' ' ')"
grep -q "^SAVED" "$BUILD/xclipclient-big.out" || fail "oversize owner was not answered SAVED ($BIGCLIP)"
grep -q "over 8 MiB cap" "$WMLOG" || fail "manager did not warn about the oversize target"
CLIP=$(printf 'clip\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc clip after oversize save -> $CLIP"
case "$CLIP" in
    "idle, 0 target(s)") ;;
    *) fail "manager adopted the oversize target anyway ($CLIP)" ;;
esac
"$BUILD/xclipclient" -m paste > "$BUILD/xpaste-big.out" 2>&1
[ "$(cat "$BUILD/xpaste-big.out")" = "PASTE-EMPTY" ] \
    || fail "clipboard should be gone after refusing the only target ($(cat "$BUILD/xpaste-big.out"))"

echo "== screen capture (library API via orion IPC) =="
SHOT=$(printf 'shot\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc shot -> $SHOT"
case "$SHOT" in
    "shot "*) ;;
    *) fail "capture failed ($SHOT)" ;;
esac
SHOTFILE=$(echo "$SHOT" | cut -d' ' -f2)
[ -s "$SHOTFILE" ] || fail "shot PPM missing or empty ($SHOTFILE)"
[ "$(head -c 2 "$SHOTFILE")" = "P6" ] || fail "shot is not a P6 PPM"
SHOTSZ=$(sed -n 2p "$SHOTFILE")
echo "orion wrote a $SHOTSZ PPM via oriel_x11_capture_screen"
case "$SHOTSZ" in
    "1024 768") ;;
    *) fail "unexpected shot dimensions ($SHOTSZ)" ;;
esac

echo "== color temperature (gamma ramps on every output) =="
TEMP=$(printf 'temp 3000\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc temp -> $TEMP"
case "$TEMP" in
    "temp 3000 on "*output\(s\))
        NOUT=$(echo "$TEMP" | awk '{print $4}')
        [ "$NOUT" -ge 1 ] 2>/dev/null || fail "gamma applied to no outputs ($TEMP)"
        ;;
    *) fail "gamma set failed ($TEMP)" ;;
esac
ICC=$(printf 'icc\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc icc -> $ICC"
case "$ICC" in
    "icc 16 bytes ok") ;;
    *) fail "ICC property roundtrip failed ($ICC)" ;;
esac

echo "== oriel-remote (stable CLI, binary v2 framing) =="
RMT=$("$ROOT/tools/oriel-remote" -s "$SOCK" ping)
echo "oriel-remote ping -> $RMT"
[ "$RMT" = "pong orion" ] || fail "oriel-remote v2 ping failed ($RMT)"
RMT2=$("$ROOT/tools/oriel-remote" -s "$SOCK" -l ping)
echo "oriel-remote -l ping -> $RMT2"
[ "$RMT2" = "pong orion" ] || fail "oriel-remote line-mode ping failed ($RMT2)"
RMT3=$("$ROOT/tools/oriel-remote" -s "$SOCK" -e windows 2>/dev/null)
echo "oriel-remote windows -> $RMT3"
case "$RMT3" in
    [0-9]*) ;;
    *) fail "oriel-remote windows query failed ($RMT3)" ;;
esac

echo "== §4 grant round-trip: fullscreen request, real geometry =="
# A real client sends the EWMH _NET_WM_STATE fullscreen message; orion
# grants it; the geometry read back from the server must be the FULL
# output (a granted request must have a visible effect), and switching
# it off must restore the pre-fullscreen tile (EWMH 5.7).
"$BUILD/xtestwin" -f > "$BUILD/xfs.geom" &
FS_PID=$!
for i in $(seq 1 100); do
    _n=$(grep -c . "$BUILD/xfs.geom" 2>/dev/null) || _n=0
    [ "$_n" -ge 3 ] && break
    sleep 0.1
done
FULL=$(sed -n 's/^FULL \([0-9]*\) \([0-9]*\).*/\1 \2/p' "$BUILD/xfs.geom")
REST=$(sed -n 's/^RESTORED \([0-9]*\) \([0-9]*\).*/\1 \2/p' "$BUILD/xfs.geom")
echo "fullscreen geometry: $FULL; restored: $REST"
[ -n "$FULL" ] || fail "no FULL report from xtestwin -f ($(cat "$BUILD/xfs.geom" 2>/dev/null | tr '\n' ';'))"
[ -n "$REST" ] || fail "no RESTORED report from xtestwin -f"
set -- $FULL
[ "$1" = "$OW" ] && [ "$2" = "$OH" ] || \
    fail "granted fullscreen is $FULL, expected the whole output ${OW}x${OH}"
# the restored geometry must be the tile it had before (not the fill)
FIRST=$(sed -n 's/^GEOM \([0-9]*\) \([0-9]*\) \([0-9]*\) \([0-9]*\).*/\3 \4/p' "$BUILD/xfs.geom" | head -1)
set -- $REST
[ "$1 $2" = "$FIRST" ] || \
    fail "restored geometry is $REST, expected the pre-fullscreen tile $FIRST"
kill $FS_PID 2>/dev/null
wait $FS_PID 2>/dev/null

echo "== map handler workspace choice survives (xmapws) =="
# orion owns the WM selection on :77; xmapws is its own mini-WM and
# needs a display of its own.
# -noreset: between test binaries the previous client exits and the
# server resets; the next connection then races the reset window and
# fails at random with "cannot open display".
Xvfb ":78" -screen 0 800x600x24 -noreset &
XVFB2_PID=$!
sleep 1
# xmapws prints its own precise FAIL line (which section, which
# check, expected vs actual); relay it instead of one stale
# hardcoded message.  Capture, echo, and fail with the run's exit.
XMAPWS_LOG="$BUILD/xmapws.log"
DISPLAY=":78" "$ROOT/tests/xmapws" 2>&1 | tee "$XMAPWS_LOG"
XMAPWS_RC=${PIPESTATUS[0]}
[ "$XMAPWS_RC" = 0 ] \
    || fail "xmapws failed (rc=$XMAPWS_RC): $(grep -a 'xmapws: FAIL' "$XMAPWS_LOG" | tail -1)"

echo "== destroy from x11 callbacks survives (x11reent, §2.4) =="
X11REENT_BIN="${X11REENT_BIN:-$ROOT/tests/x11reent}"
[ -x "$X11REENT_BIN" ] || fail "x11reent not built ($X11REENT_BIN)"
DISPLAY=":78" "$X11REENT_BIN" > "$BUILD/x11reent.out" 2>&1 \
    || fail "x11reent: $(tail -3 "$BUILD/x11reent.out")"

# audit D6 leak gate: oriel_x11_close must free every managed window
# (one oriel_xwin used to leak per still-alive client at close).  The
# dedicated mode tears down only live connections, so LSan can run.
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
    DISPLAY=":78" "$X11REENT_BIN" --leak-gate \
    > "$BUILD/x11reent-leak.out" 2>&1 \
    || fail "x11reent leak-gate: $(tail -3 "$BUILD/x11reent-leak.out")"
grep -q "x11reent: PASS" "$BUILD/x11reent.out" \
    || fail "x11reent: no PASS ($(cat "$BUILD/x11reent.out"))"

kill "$XVFB2_PID" 2>/dev/null
XVFB2_PID=""

# ==== real clients + real RandR events ================================
# Audit D5/C8 (real-client coverage), D10 (RandR rebuild), and the
# Phase 2 ICCCM items, tested against REAL X clients: xterm driven by
# the real protocol tools (xprop reads WM_STATE, the sender helper
# speaks WM_CHANGE_STATE/_NET_ACTIVE_WINDOW).  A missing xterm or
# xrandr SELF-FETCHES a hermetic trixie bundle (like the compositor
# fetch in e2e_compositor.sh), so the section runs everywhere; if the
# fetch fails it is SKIPPED green with a message.  Set REAL_X_CLIENT /
# REAL_XRANDR to force a binary.
REAL_X_CLIENT="${REAL_X_CLIENT:-$(command -v xterm 2>/dev/null || true)}"
REAL_XRANDR="${REAL_XRANDR:-$(command -v xrandr 2>/dev/null || true)}"
REAL_XPROP="$(command -v xprop 2>/dev/null || true)"
REAL_LD_PATH=""
if [ -z "$REAL_X_CLIENT" ] || [ -z "$REAL_XRANDR" ] || [ -z "$REAL_XPROP" ]; then
    if [ ! -x /tmp/xpkg/root/usr/bin/xterm ]; then
        bash scripts/x_fetch_clients.sh             || echo "xclients fetch failed; real-client section will skip"
    fi
fi
if [ -z "$REAL_X_CLIENT" ] && [ -x /tmp/xpkg/root/usr/bin/xterm ]; then
    REAL_X_CLIENT=/tmp/xpkg/root/usr/bin/xterm
    REAL_LD_PATH=/tmp/xpkg/root/usr/lib/x86_64-linux-gnu
fi
if [ -z "$REAL_XRANDR" ] && [ -x /tmp/xpkg/root/usr/bin/xrandr ]; then
    REAL_XRANDR=/tmp/xpkg/root/usr/bin/xrandr
fi
if [ -z "$REAL_XPROP" ] && [ -x /tmp/xpkg/root/usr/bin/xprop ]; then
    REAL_XPROP=/tmp/xpkg/root/usr/bin/xprop
fi

if [ -n "$REAL_X_CLIENT" ] && [ -x "$REAL_X_CLIENT" ]; then
    echo "== real client (xterm) under a real WM (audit D5/C8) =="
    Xvfb ":79" -screen 0 800x600x24 &
    XVFB3_PID=$!
    sleep 1
    REALSOCK="/tmp/oriel-realclient.sock"
    rm -f "$REALSOCK"
    ORIEL_IPC_SOCK="$REALSOCK" ORIEL_LOG_LEVEL=info \
        DISPLAY=":79" "$ROOT/examples/orion/orion" \
        > "$BUILD/orion-real.log" 2>&1 &
    REALWM_PID=$!
    sleep 2
    kill -0 "$REALWM_PID" 2>/dev/null \
        || fail "orion died with a real client display up"
    LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" TERM=xterm \
        "$REAL_X_CLIENT" -geometry 80x24 > "$BUILD/xterm.log" 2>&1 &
    XTERM_PID=$!
    # xterm needs a moment to map; the WM needs one to manage it
    REALWIN=""
    for i in $(seq 1 30); do
        REALWIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        [ "$REALWIN" = "1" ] && break
        sleep 1
    done
    echo "ipc windows (xterm) -> $REALWIN"
    [ "$REALWIN" = "1" ] \
        || fail "real client xterm not managed by the WM"
    kill -0 "$REALWM_PID" 2>/dev/null \
        || fail "orion died with a real client managed"

    # ---- Phase 2 ICCCM item 1, against the REAL xterm -----------------
    # WM_STATE lifecycle (ICCCM 4.1.3.1/4.1.4): Normal while managed,
    # WM_CHANGE_STATE(IconicState) from a real client iconifies it
    # (staying managed), _NET_ACTIVE_WINDOW (EWMH) restores it.
    if [ -n "$REAL_XPROP" ] && [ -x "$REAL_XPROP" ]; then
        cc -O1 -o "$BUILD/xsendstate" tests/xsendstate.c -lX11 \
            || fail "xsendstate build"
        XTERM_XID=$(LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$REAL_XPROP" -root -notype _NET_CLIENT_LIST \
            | grep -oE "0x[0-9a-f]+" | head -1)
        [ -n "$XTERM_XID" ] || fail "real xterm not in _NET_CLIENT_LIST"
        wm_state_of() {
            LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
                "$REAL_XPROP" -id "$XTERM_XID" -notype WM_STATE \
                | grep -aoE "window state: [A-Za-z]+" | head -1
        }
        W=$(wm_state_of)
        echo "real client WM_STATE (mapped) -> $W"
        [ "$W" = "window state: Normal" ] \
            || fail "real client WM_STATE not Normal while mapped ($W)"
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$BUILD/xsendstate" "$XTERM_XID" iconic \
            || fail "xsendstate iconic"
        sleep 2
        W=$(wm_state_of)
        echo "real client WM_STATE (iconified) -> $W"
        [ "$W" = "window state: Iconic" ] \
            || fail "real client WM_STATE not Iconic after WM_CHANGE_STATE ($W)"
        WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        [ "$WIN" = "1" ] \
            || fail "real client unmanaged by iconify ($WIN)"
        kill -0 "$XTERM_PID" 2>/dev/null \
            || fail "real client died on iconify"
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$BUILD/xsendstate" "$XTERM_XID" activate \
            || fail "xsendstate activate"
        sleep 2
        W=$(wm_state_of)
        echo "real client WM_STATE (restored) -> $W"
        [ "$W" = "window state: Normal" ] \
            || fail "real client not restored by _NET_ACTIVE_WINDOW ($W)"
        WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        [ "$WIN" = "1" ] || fail "real client unmanaged by restore ($WIN)"
    else
        echo "WM_STATE lifecycle: no xprop, skipped"
    fi

    # ---- Phase 2 ICCCM item 2, against the REAL xev ---------------------
    # xev is a real client that PRINTS every event it receives: the
    # map-time ConfigureNotify (ICCCM 4.2.3 -- the synthetic with the
    # final geometry even when nothing moved) and the real one from
    # the WM's tiling are both in its stdout.
    if [ -x /tmp/xpkg/root/usr/bin/xev ]; then
        echo "== real client (xev): configure events at map =="
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            /tmp/xpkg/root/usr/bin/xev -geometry 120x80 \
            > "$BUILD/xev.log" 2>&1 &
        XEV_PID=$!
        sleep 2
        WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        echo "ipc windows with xev -> $WIN"
        [ "$WIN" = "2" ] || fail "xev not managed ($WIN)"
        # let the WM settle, then stop xev and read its event log
        sleep 1
        kill "$XEV_PID" 2>/dev/null
        kill -9 "$XEV_PID" 2>/dev/null || true
        wait "$XEV_PID" 2>/dev/null || true
        CONF=$(grep -ac "ConfigureNotify" "$BUILD/xev.log" || true)
        echo "xev received $CONF ConfigureNotify event(s)"
        [ "$CONF" -ge 1 ] \
            || fail "real client xev received no ConfigureNotify at map"
        grep -aA6 "ConfigureNotify" "$BUILD/xev.log" | grep -aq "width" \
            || fail "xev's ConfigureNotify has no geometry"
        # Phase 2 ICCCM item 3, real client: the passive focus model.
        # xev (Input default true, no WM_TAKE_FOCUS) must RECEIVE the
        # focus the WM grants -- it prints FocusIn.
        FOCUSIN=$(grep -ac "FocusIn" "$BUILD/xev.log" || true)
        echo "xev received $FOCUSIN FocusIn event(s)"
        [ "$FOCUSIN -ge 1 ]" 2>/dev/null || [ "$FOCUSIN" -ge 1 ] \
            || fail "real client xev never got the keyboard focus"
        WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        [ "$WIN" = "1" ] \
            || fail "xev window not unmanaged after exit ($WIN)"
    else
        echo "xev probe: no xev binary, skipped"
    fi

    if [ -n "$REAL_XRANDR" ] && [ -x "$REAL_XRANDR" ]; then
        echo "== real RandR event (xrandr, audit D10) =="
        # A mode change generates RRScreenChangeNotify: the WM rebuilds
        # its output list.  It must survive with exactly one output.
        # Xvfb refuses fb resizes but may accept rotation; either way
        # a successful change generates RRScreenChangeNotify.
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$REAL_XRANDR" -o left > "$BUILD/xrandr.log" 2>&1 \
            || LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
               "$REAL_XRANDR" --fb 640x480 >> "$BUILD/xrandr.log" 2>&1 \
            || echo "xrandr change refused by the server (continuing)"
        sleep 2
        kill -0 "$REALWM_PID" 2>/dev/null \
            || fail "orion died on a real RandR screen change"
        REALOUT=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
        echo "ipc windows after randr -> $REALOUT"
        [ "$REALOUT" = "1" ] \
            || fail "real client lost after the Randr screen change"
    else
        echo "real RandR section: no xrandr binary, skipped"
    fi

    # Graceful withdraw (ICCCM): AFTER the RandR section (it needs the
    # client alive).  _NET_CLOSE_WINDOW -> the WM sends WM_DELETE_WINDOW
    # -> xterm exits itself -> the window is no longer managed.
    if [ -n "$REAL_XPROP" ] && [ -x "$REAL_XPROP" ]; then

        # Graceful withdraw (ICCCM): _NET_CLOSE_WINDOW -> the WM sends
        # WM_DELETE_WINDOW -> xterm exits itself -> no longer managed.
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$BUILD/xsendstate" "$XTERM_XID" close \
            || fail "xsendstate close"
        for i in $(seq 1 20); do
            WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
            [ "$WIN" = "0" ] && break
            sleep 1
        done
        echo "real client managed after graceful close -> $WIN"
        [ "$WIN" = "0" ] \
            || fail "real client still managed after graceful withdraw ($WIN)"

        # ---- Phase 2 ICCCM item 4: WM_S0 + --replace, live takeover ----
        # A real xterm under orion-A; orion-B --replace takes WM_S0:
        # A must see SelectionClear, release the root redirect, and
        # exit; B adopts the SAME client.  The real client must
        # survive the WM swap (ICCCM: replacing a WM must not lose
        # windows).
        echo "== real WM takeover (--replace) with a live client =="
        sleep 1   # let the graceful close fully settle
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" TERM=xterm \
            "$REAL_X_CLIENT" -geometry 80x24 > "$BUILD/xterm2.log" 2>&1 &
        XTERM2_PID=$!
        for i in $(seq 1 30); do
            WIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REALSOCK" 2>/dev/null)
            [ "$WIN" = "1" ] && break
            sleep 1
        done
        echo "orion-A manages the takeover client -> $WIN"
        [ "$WIN" = "1" ] || fail "takeover client not managed by orion-A"
        REPSOCK="/tmp/oriel-replace.sock"
        rm -f "$REPSOCK"
        ORIEL_IPC_SOCK="$REPSOCK" DISPLAY=":79" \
            "$ROOT/examples/orion/orion" --replace \
            > "$BUILD/orion-replace.log" 2>&1 &
        ORIONB_PID=$!
        # orion-B: redirect initially fails (A holds it) -> replace_wm
        # takes WM_S0 from A -> A sees SelectionClear, releases, exits.
        sleep 3
        kill -0 "$REALWM_PID" 2>/dev/null \
            && fail "orion-A did not exit after being replaced"
        kill -0 "$ORIONB_PID" 2>/dev/null \
            || fail "orion-B --replace died"
        BWIN=$(printf 'windows\n' | "$BUILD/ipc_ping" "$REPSOCK" 2>/dev/null)
        echo "orion-B (after takeover) manages -> $BWIN"
        [ "$BWIN" = "1" ] \
            || fail "orion-B does not manage the surviving client ($BWIN)"
        kill -0 "$XTERM2_PID" 2>/dev/null \
            || fail "real client died in the WM takeover"
        grep -aq "let go of the root" "$BUILD/orion-replace.log" \
            || fail "orion-B never acquired the root redirect"
        # B is now the WM: it must own WM_S0.  selowner comes from
        # the Makefile (tests/selowner) -- every binary this script
        # runs is a target dependency, not a script-side cc.
        [ -x "$BUILD/selowner" ] \
            || fail "selowner missing (make tests/selowner)"
        OWN=$(LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
              "$BUILD/selowner" WM_S0)
        echo "WM_S0 after takeover -> $OWN"
        case "$OWN" in
            "WM_S0 owner: 0x"*) ;;
            *) fail "nobody owns WM_S0 after the takeover ($OWN)" ;;
        esac
        # ---- Phase 2 ICCCM: save-set -- a client survives the WM's
        # death.  orion-B manages the live xterm; iconify it (WM
        # hides it server-side), then kill -9 orion-B: the X server
        # must REMAP the save-set window -- the crash leaves nothing
        # unmapped behind (ICCCM 4.1.9 save-set).
        [ -x "$BUILD/mapstate" ] \
            || fail "mapstate missing (make tests/mapstate)"
        XID2=$(LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
               "$REAL_XPROP" -root -notype _NET_CLIENT_LIST 2>/dev/null | \
               grep -aoE "0x[0-9a-f]+" | head -1)
        [ -n "$XID2" ] || fail "no _NET_CLIENT_LIST window to iconify"
        LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
            "$BUILD/xsendstate" "$XID2" iconic \
            || fail "xsendstate iconic"
        for i in $(seq 1 20); do
            MS=$(LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
                 "$BUILD/mapstate" "$XID2" 2>/dev/null)
            [ "$MS" = "mapstate: IsUnmapped" ] && break
            sleep 1
        done
        echo "xterm iconified before the crash -> $MS"
        [ "$MS" = "mapstate: IsUnmapped" ] \
            || fail "client not hidden before the crash ($MS)"
        kill -9 "$ORIONB_PID" 2>/dev/null
        sleep 2   # the server processes the WM's connection death
        MS2=$(LD_LIBRARY_PATH="$REAL_LD_PATH" DISPLAY=":79" \
              "$BUILD/mapstate" "$XID2" 2>/dev/null)
        echo "xterm map state after the WM crash -> $MS2"
        [ "$MS2" = "mapstate: IsViewable" ] \
            || fail "save-set did not remap the client after the crash ($MS2)"
        kill -0 "$XTERM2_PID" 2>/dev/null \
            || fail "the real client itself died with the WM"
        kill "$XTERM2_PID" 2>/dev/null
        # NOTE: no "kill $REALWM_PID" here -- orion-A exited at the
        # takeover and this section waits ~20s more; by then the PID
        # number can be REUSED by a later section's Xvfb, and a
        # blind kill murdered it mid-suite (the fullscreen section's
        # xtestwin then saw "X connection to :77 broken").
        sleep 1
    fi

    # xterm traps SIGTERM: force it, then reap only this section's
    # children (the trap's global wait would hang on it)
    kill -9 "$XTERM_PID" 2>/dev/null
    kill "$REALWM_PID" 2>/dev/null
    kill "$XVFB3_PID" 2>/dev/null
    wait "$XTERM_PID" "$REALWM_PID" "$XVFB3_PID" 2>/dev/null
else
    echo "== real client section: no xterm/xrandr binary, SKIPPED (audit D5/C8/D10) =="
fi

echo
echo "ALL E2E CHECKS PASSED"
