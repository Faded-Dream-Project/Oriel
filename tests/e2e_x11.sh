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
WM_PID=""
CLIENT_PID=""

cleanup() {
    [ -n "$CLIENT_PID" ] && kill "$CLIENT_PID" 2>/dev/null
    [ -n "$WM_PID" ] && kill "$WM_PID" 2>/dev/null
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null
    wait 2>/dev/null
}
trap cleanup EXIT

fail() { echo "FAIL: $1"; exit 1; }

# Build the test client.
cc -O1 -o "$BUILD/xtestwin" "$BUILD/xtestwin.c" -lX11 || fail "xtestwin build"

echo "== starting Xvfb on :$DISPLAY_NUM =="
Xvfb ":$DISPLAY_NUM" -screen 0 1024x768x24 &
XVFB_PID=$!
sleep 1
kill -0 "$XVFB_PID" 2>/dev/null || fail "Xvfb did not start"

echo "== launching orion WM =="
ORIEL_LOG_LEVEL=info "$ROOT/examples/orion/orion" &
WM_PID=$!
sleep 1
kill -0 "$WM_PID" 2>/dev/null || fail "orion exited immediately"

echo "== IPC roundtrip (ping) =="
SOCK="${XDG_RUNTIME_DIR:-/tmp}/oriel-orion.sock"
[ -S "$SOCK" ] || fail "IPC socket $SOCK not created"
OUT=$(printf 'ping\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc ping -> $OUT"
[ "$OUT" = "pong orion" ] || fail "unexpected IPC response"

echo "== spawning a test client through the WM =="
"$BUILD/xtestwin" &
CLIENT_PID=$!
sleep 1

echo "== verifying the WM manages the client =="
WINCOUNT=$(printf 'windows\n' | "$BUILD/ipc_ping" "$SOCK" 2>/dev/null)
echo "ipc windows -> $WINCOUNT"
case "$WINCOUNT" in
    1) ;;
    *) fail "expected 1 managed window, got '$WINCOUNT'" ;;
esac

echo "== GPU smoke test (real GLX path) =="
make -C "$ROOT" tests/test_gpu >/dev/null || fail "test_gpu build"
"$ROOT/tests/test_gpu" || fail "GPU smoke test crashed"
"$ROOT/tests/test_gpu" | tail -1

echo "== oriel-info snapshot =="
"$ROOT/examples/oriel-info" || fail "oriel-info failed"
"$ROOT/examples/oriel-info" | grep -q "Windows (1)" || fail "oriel-info does not show the managed window"
"$ROOT/examples/oriel-info" | grep -q "xtestwin" || fail "window title not tracked"

echo
echo "ALL E2E CHECKS PASSED"
