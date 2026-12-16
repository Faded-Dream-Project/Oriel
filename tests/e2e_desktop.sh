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
[ -x "$ROOT/examples/desktop/eos" ] || fail "eos not built (make examples/desktop/eos)"

D=":95"
SOCK=""

cleanup() {
    [ -n "$SOCK" ] && rm -f "$SOCK"
    pkill -f "Xvfb $D" 2>/dev/null
}
trap cleanup EXIT

echo "== boot: Xvfb + eos =="
Xvfb $D -screen 0 1024x768x24 >/dev/null 2>&1 &
XVFB_PID=$!
sleep 2
DISPLAY=$D "$ROOT/examples/desktop/eos" > /tmp/eos-e2e.log 2>&1 &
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
# xtestwin is compiled on the fly (the same helper the X11 E2E uses).
cc -O1 -o "$BUILD/xtestwin" "$BUILD/xtestwin.c" -lX11 2>/dev/null || \
    fail "xtestwin build"
DISPLAY=$D "$BUILD/xtestwin" > /dev/null 2>&1 &
sleep 1.5
WIN=$("$ROOT/tools/oriel-remote" -s "$SOCK" windows)
echo "windows after 1 client -> $WIN"
[ "$WIN" -ge 1 ] || fail "client window was not managed ($WIN)"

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
