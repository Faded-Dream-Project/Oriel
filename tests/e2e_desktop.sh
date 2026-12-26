#!/usr/bin/env bash
# E2E for Eos, the v0.6 test DE (examples/desktop/eos.c).
#
# Boots the full desktop environment under Xvfb like a user session:
# WM + panel + tray + notification center + IPC + seat, then proves
# each piece works end to end:
#   1. boot: eos takes the WM selection, panel appears (EWMH dock)
#   2. IPC:  oriel-remote talks to it (both framings), info reports
#      the seat mode and zero windows
#   3. windows: launch xterm-ish clients (xeyes/xtestwin), the WM
#      maps + tiles them (windows count grows, geometry honors the
#      panel strut)
#   4. notifications: 'notify' pops a toast; count in info grows
#   5. tray: a real dock app (xtraywin) lands in the panel's tray
#   6. capture: eos shot path is the library's (same as orion's, but
#      through the DE that owns the session)
#
# Needs: Xvfb, the built tree.  Run from repo root: make check-desktop
set -u
cd "$(dirname "$0")/.."
ROOT="$PWD"
BUILD="$ROOT/tests"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp}"

fail() { echo "E2E-EOS FAIL: $1"; exit 1; }

command -v Xvfb >/dev/null || fail "Xvfb not found"
EOS_BIN="${EOS_BIN:-$ROOT/examples/desktop/eos}"
[ -x "$EOS_BIN" ] || fail "eos not built ($EOS_BIN)"

D=":95"
SOCK=""
EOS_PID=""
XVFB_PID=""
KID1=""
KID2=""
TRAY_PID=""

cleanup() {
    [ -n "$KID1" ] && kill "$KID1" 2>/dev/null
    [ -n "$KID2" ] && kill "$KID2" 2>/dev/null
    [ -n "$TRAY_PID" ] && kill "$TRAY_PID" 2>/dev/null
    [ -n "$EOS_PID" ] && kill "$EOS_PID" 2>/dev/null
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null
    [ -n "$SOCK" ] && rm -f "$SOCK"
    pkill -f "Xvfb $D" 2>/dev/null
}
trap cleanup EXIT

echo "== boot: Xvfb + eos =="
Xvfb $D -screen 0 1024x768x24 >/dev/null 2>&1 &
XVFB_PID=$!
sleep 2
DISPLAY=$D "$EOS_BIN" > /tmp/eos-e2e.log 2>&1 &
EOS_PID=$!
sleep 2
kill -0 $EOS_PID 2>/dev/null || fail "eos exited early: $(cat /tmp/eos-e2e.log)"

# The IPC socket: eos names it oriel-eos.sock under XDG_RUNTIME_DIR.
SOCK="$XDG_RUNTIME_DIR/oriel-eos.sock"
for _ in $(seq 1 20); do [ -S "$SOCK" ] && break; sleep 0.3; done
[ -S "$SOCK" ] || fail "eos IPC socket never appeared: $(cat /tmp/eos-e2e.log)"

echo "== IPC: oriel-remote, both framings =="
PING=$("$ROOT/tools/oriel-remote" -s "$SOCK" ping)
echo "oriel-remote ping -> $PING"
[ "$PING" = "pong eos" ] || fail "v2 ping failed ($PING)"
PINGL=$("$ROOT/tools/oriel-remote" -s "$SOCK" -l ping)
[ "$PINGL" = "pong eos" ] || fail "line ping failed ($PINGL)"
INFO=$("$ROOT/tools/oriel-remote" -s "$SOCK" info)
echo "info -> $INFO"
case "$INFO" in
    "eos 0."*"seat none, "*) ;;
    *) fail "info shape unexpected ($INFO)" ;;
esac

echo "== windows: clients appear and tile =="
# xtestwin is built by 'make all'/check-desktop; keep a standalone fallback.
[ -x "$BUILD/xtestwin" ] || \
    cc -O1 -o "$BUILD/xtestwin" "$BUILD/xtestwin.c" -lX11 2>/dev/null || \
    fail "xtestwin build"
G1="$BUILD/xtestwin-eos-1.geom"
G2="$BUILD/xtestwin-eos-2.geom"
rm -f "$G1" "$G2"
DISPLAY=$D "$BUILD/xtestwin" -m > "$G1" 2>&1 &
KID1=$!
for _ in $(seq 1 50); do [ -s "$G1" ] && break; sleep 0.1; done
WIN=$("$ROOT/tools/oriel-remote" -s "$SOCK" windows)
echo "windows after 1 client -> $WIN"
[ "$WIN" -ge 1 ] || fail "client window was not managed ($WIN)"

# A real X client must observe the tiled geometry the WM applied, not
# just be counted by the session.  One window fills the usable area:
# Eos leaves a 4px margin around the screen and below its 26px panel,
# then the layout adds its own 4px gaps.
GEOM1=$(tail -n 1 "$G1" 2>/dev/null)
echo "client 1 reports geometry: ${GEOM1:-<none>}"
case "$GEOM1" in
    "GEOM "*) ;;
    *) fail "client did not receive tiled ConfigureNotify (got '$GEOM1')" ;;
esac
set -- $GEOM1
X1=$2; Y1=$3; W1=$4; H1=$5; SW1=$7; SH1=$8
[ -n "$SH1" ] || fail "no SCREEN suffix from client 1 ($GEOM1)"
EXPECT_W1=$((SW1 - 16))
EXPECT_H1=$((SH1 - 26 - 16))
[ "$X1" = 8 ] && [ "$Y1" = 34 ] \
    || fail "client 1 not placed inside panel strut (got $X1,$Y1)"
[ "$W1" = "$EXPECT_W1" ] && [ "$H1" = "$EXPECT_H1" ] \
    || fail "client 1 not tiled to ${EXPECT_W1}x${EXPECT_H1} (got ${W1}x${H1})"

# A second client must tile beside the first (master-stack), visibly
# halving the width rather than keeping its requested 300x200.  Both
# clients keep reading ConfigureNotify so the first reports its final
# re-tiled geometry too.
DISPLAY=$D "$BUILD/xtestwin" -m > "$G2" 2>&1 &
KID2=$!
for _ in $(seq 1 50); do [ -s "$G2" ] && break; sleep 0.1; done
for _ in $(seq 1 50); do
    [ "$(wc -l < "$G1" 2>/dev/null || echo 0)" -ge 2 ] && break
    sleep 0.1
done
GEOM1=$(tail -n 1 "$G1" 2>/dev/null)
echo "client 1 final geometry: ${GEOM1:-<none>}"
set -- $GEOM1
X1=$2; Y1=$3; W1=$4; H1=$5
GEOM2=$(tail -n 1 "$G2" 2>/dev/null)
echo "client 2 reports geometry: ${GEOM2:-<none>}"
case "$GEOM2" in
    "GEOM "*) ;;
    *) fail "second client did not receive tiled ConfigureNotify (got '$GEOM2')" ;;
esac
set -- $GEOM2
X2=$2; Y2=$3; W2=$4; H2=$5; SW2=$7; SH2=$8
[ "$Y1" = 34 ] && [ "$H1" = "$EXPECT_H1" ] \
    || fail "client 1 final geometry not inside usable area (got $Y1,$H1)"
[ "$Y2" = 34 ] && [ "$H2" = "$EXPECT_H1" ] \
    || fail "client 2 not aligned with usable area (got $Y2,$H2)"
[ "$W1" -lt "$EXPECT_W1" ] \
    || fail "first client was not re-tiled for the second (w1=$W1)"
[ "$X2" -ge $((X1 + W1)) ] \
    || fail "client 2 overlaps client 1 (x1=$X1 w1=$W1 x2=$X2 w2=$W2)"
[ "$W2" -lt "$W1" ] \
    || fail "second client did not take stack column (w1=$W1 w2=$W2)"
[ $((X2 + W2)) -le $((SW2 - 8)) ] \
    || fail "client 2 leaves the usable area (x2=$X2 w2=$W2 screen=$SW2)"

echo "== notifications: toast + count =="
N1=$("$ROOT/tools/oriel-remote" -s "$SOCK" notify "Eos E2E | hello from the harness")
echo "notify -> $N1"
case "$N1" in ok*) ;; *) fail "notify command failed ($N1)";; esac
sleep 0.5
INFO2=$("$ROOT/tools/oriel-remote" -s "$SOCK" info)
echo "info -> $INFO2"
case "$INFO2" in
    *"1 notification(s)"*) ;;
    *) fail "notification not counted ($INFO2)";;
esac

echo "== tray: a real dock app docks into the panel =="
if [ -x "$BUILD/xtraywin" ]; then
    DISPLAY=$D "$BUILD/xtraywin" > "$BUILD/xtraywin-eos.out" 2>&1 &
    TRAY_PID=$!
    sleep 1.5
    TRAY=$("$ROOT/tools/oriel-remote" -s "$SOCK" info)
    echo "info -> $TRAY"
    case "$TRAY" in
        *"1 tray icon(s)"*) ;;
        *) fail "tray icon not adopted ($TRAY)";;
    esac
else
    echo "(xtraywin not built; skipping tray check)"
fi

echo "== §4: granted requests have a visible effect (real eos) =="
# A third client sends the REAL EWMH messages a desktop app sends.
# Fullscreen: the granted geometry read back from the server must be
# the whole output, and switching it off restores the pre-fill tile.
KFS="$BUILD/xtestwin-eos-fs.geom"
rm -f "$KFS"
DISPLAY=$D "$BUILD/xtestwin" -f > "$KFS" 2>&1 &
KFS_PID=$!
for _ in $(seq 1 100); do
    _n=$(grep -c . "$KFS" 2>/dev/null) || _n=0
    [ "$_n" -ge 3 ] && break
    sleep 0.1
done
FULL=$(sed -n 's/^FULL \([0-9]*\) \([0-9]*\).*/\1 \2/p' "$KFS")
REST=$(sed -n 's/^RESTORED \([0-9]*\) \([0-9]*\).*/\1 \2/p' "$KFS")
echo "eos fullscreen: '$FULL' restored: '$REST'"
[ -n "$FULL" ] || fail "no FULL report from eos client ($(tr '\n' ';' < "$KFS"))"
[ -n "$REST" ] || fail "no RESTORED report from eos client"
set -- $FULL
[ "$1" = 1024 ] && [ "$2" = 768 ] || \
    fail "granted fullscreen is $FULL, expected the whole output 1024x768"
FIRST=$(sed -n 's/^GEOM \([0-9]*\) \([0-9]*\) \([0-9]*\) \([0-9]*\).*/\3 \4/p' "$KFS" | head -1)
set -- $REST
[ "$1 $2" = "$FIRST" ] || \
    fail "restored geometry is $REST, expected the pre-fullscreen tile $FIRST"
kill $KFS_PID 2>/dev/null
wait $KFS_PID 2>/dev/null

echo "== §4: minimize from the app, restore from the panel =="
# The client sends the ICCCM WM_CHANGE_STATE(IconicState) minimize
# request; eos must grant it (the client SEES its own unmap).  Then a
# click on the client's taskbar slot in the panel must remap it: the
# client SEES its own MapNotify and the server-side viewability.
KTB="$BUILD/xtestwin-eos-tb.out"
rm -f "$KTB"
DISPLAY=$D "$BUILD/xtestwin" -k > "$KTB" 2>&1 &
KTB_PID=$!
for _ in $(seq 1 100); do
    _n=$(grep -c . "$KTB" 2>/dev/null) || _n=0
    [ "$_n" -ge 3 ] && break
    sleep 0.1
done
echo "panel round-trip: $(tr '\n' ' ' < "$KTB")"
grep -q "^MINIMIZED$" "$KTB" || \
    fail "client was not minimized (WM_CHANGE_STATE refused?)"
grep -q "^RESTORED$" "$KTB" || \
    fail "panel click did not restore the minimized window"
grep -q "^VIEWABLE$" "$KTB" || \
    fail "restored window is not viewable server-side"
kill $KTB_PID 2>/dev/null
wait $KTB_PID 2>/dev/null

echo "== §6.1: workspace switch -- windows leave, the panel stays =="
# A real pager request (_NET_CURRENT_DESKTOP): the client window must
# leave the screen while eos's DOCK panel stays viewable -- docks are
# chrome, visible on every workspace of their output.
KWS="$BUILD/xtestwin-eos-ws.out"
rm -f "$KWS"
DISPLAY=$D "$BUILD/xtestwin" -w 1 > "$KWS" 2>&1 &
KWS_PID=$!
for _ in $(seq 1 100); do
    grep -qE "SWITCH-(OK|BAD)" "$KWS" 2>/dev/null && break
    sleep 0.1
done
SW=$(grep -E "SWITCH-(OK|BAD)" "$KWS" 2>/dev/null | head -1)
echo "workspace switch: $SW"
case "$SW" in
    SWITCH-OK) ;;
    *) fail "workspace switch broke chrome or window visibility ($SW)";;
esac
kill $KWS_PID 2>/dev/null
wait $KWS_PID 2>/dev/null

echo "== quit: clean shutdown over IPC =="
"$ROOT/tools/oriel-remote" -s "$SOCK" quit > /dev/null
for _ in $(seq 1 20); do
    kill -0 $EOS_PID 2>/dev/null || break
    sleep 0.3
done
if kill -0 $EOS_PID 2>/dev/null; then
    kill $EOS_PID 2>/dev/null
    fail "eos did not exit on the quit command"
fi
echo "eos exited cleanly on 'quit'"

echo
echo "ALL EOS E2E CHECKS PASSED"
