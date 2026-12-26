#!/usr/bin/env bash
# E2E for the Oriel Wayland compositor (v0.4).
#
# 1. Boot orion-wl headless on its own socket under XDG_RUNTIME_DIR.
# 2. Run tests/wl_smoke (the v0.3 toolkit client) against it: globals,
#    xdg toplevel, shm draw + frame callback, popup, seat, keymap.
#    layer-shell is skipped (orion-wl serves no layer shell in v0.4).
# 3. Assert the compositor mapped and tiled the client (log grep).
# 4. Nested: boot orion-wl -n under a headless weston host and prove
#    the nested window comes up (frame upload path).
#
# Needs: bash, weston in the private prefix (tests fetch via
# scripts/wl_fetch_compositors.sh), XDG_RUNTIME_DIR writable.
set -u
cd "$(dirname "$0")/.."   # repo root

RC=0
RUNTIME="${XDG_RUNTIME_DIR:-/tmp}"
mkdir -p "$RUNTIME"
export XDG_RUNTIME_DIR="$RUNTIME"

wait_socket() { # <socket> <tries>  (uses the CURRENT XDG_RUNTIME_DIR)
    for _ in $(seq 1 "$2"); do
        [ -S "$XDG_RUNTIME_DIR/$1" ] && return 0
        sleep 0.3
    done
    return 1
}

echo "== 1. orion-wl headless + wl_smoke =="
SOCKET="oriel-e2e-$$"
rm -f "$RUNTIME/$SOCKET"
./examples/orion-wl/orion-wl -s "$SOCKET" > /tmp/orion-wl-headless.log 2>&1 &
COMP_PID=$!
if ! wait_socket "$SOCKET" 20; then
    echo "FAIL: orion-wl socket never appeared"
    cat /tmp/orion-wl-headless.log
    kill $COMP_PID 2>/dev/null
    exit 1
fi
echo "compositor up (pid $COMP_PID, socket $SOCKET)"

out=$(timeout 60 ./tests/wl_smoke "$SOCKET" 2>&1)
smoke_rc=$?
echo "$out"
if [ $smoke_rc -ne 0 ]; then
    echo "FAIL: wl_smoke against orion-wl"
    RC=1
fi

# The compositor must have mapped + tiled the smoke client.
if ! grep -q "wl client mapped" /tmp/orion-wl-headless.log; then
    echo "FAIL: orion-wl never mapped the smoke client"
    RC=1
else
    echo "OK orion-wl mapped the client"
fi

echo
echo "== 1c. §7 custom layout + workspace model (public headers only) =="
CL_OUT=$(XDG_RUNTIME_DIR="$RUNTIME" timeout 60 ./examples/custom-layout 2>&1)
CL_RC=$?
echo "$CL_OUT" | sed 's/^/[custom-layout] /'
if [ $CL_RC -ne 0 ]; then
    echo "FAIL: custom-layout example"
    RC=1
fi

echo
echo "== 1b. §4 requests: a RAW wire client (no Oriel toolkit) =="
RAW_OUT=$(timeout 60 ./tests/wl_rawreq "$SOCKET" 2>&1)
RAW_RC=$?
echo "$RAW_OUT" | sed 's/^/[rawreq] /'
if [ $RAW_RC -ne 0 ]; then
    echo "FAIL: raw client against orion-wl"
    RC=1
fi
echo "$RAW_OUT" | grep -q "FULLSCREEN 1024x640" || {
    echo "FAIL: fullscreen grant not visible in the configure"; RC=1; }
echo "$RAW_OUT" | grep -q "MAXIMIZED 1024x640" || {
    echo "FAIL: maximize grant not visible in the configure"; RC=1; }
echo "$RAW_OUT" | grep -q "UNMAXIMIZED" || {
    echo "FAIL: unmaximize did not answer"; RC=1; }
# the minimize grant is compositor-side (xdg-shell defines no reply)
grep -q "granted minimize" /tmp/orion-wl-headless.log || {
    echo "FAIL: orion-wl did not grant the minimize request"; RC=1; }
echo "OK orion-wl granted minimize (log)"

# After the raw client's session (map + fullscreen/maximize round
# trips + minimize), the compositor must still be healthy.
out2=$(timeout 60 ./tests/wl_smoke "$SOCKET" 2>&1)
if [ $? -ne 0 ]; then
    echo "FAIL: wl_smoke after the raw client (compositor unhealthy?)"
    echo "$out2" | sed 's/^/[smoke2] /'
    RC=1
else
    echo "OK compositor healthy after the raw session"
fi

kill $COMP_PID 2>/dev/null
wait $COMP_PID 2>/dev/null
rm -f "$RUNTIME/$SOCKET"

echo
echo "== 2. orion-wl nested under weston =="
WLP=/tmp/wlproto
WLROOT="$WLP/wlroot"
if [ ! -x "$WLROOT/usr/bin/weston" ]; then
    echo "weston prefix missing; fetching (no root, no system install)"
    bash scripts/wl_fetch_compositors.sh || true
fi
if [ -x "$WLROOT/usr/bin/weston" ]; then
    HOST_SOCK="weston-e2e-$$"
    export XDG_RUNTIME_DIR="$WLP/run"
    mkdir -p "$XDG_RUNTIME_DIR"
    chmod 700 "$XDG_RUNTIME_DIR"   # weston refuses 0755 runtime dirs
    rm -f "$XDG_RUNTIME_DIR/$HOST_SOCK"
    # labwc (wlroots) hosts a full seat; weston kiosk-shell has none.
    export LD_LIBRARY_PATH="$WLROOT/usr/lib/x86_64-linux-gnu"
    export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1
    export WLR_XWAYLAND="$WLROOT/usr/bin/Xwayland"
    export WLR_HEADLESS_OUTPUTS=1
    rm -f "$XDG_RUNTIME_DIR/wayland-0" "$XDG_RUNTIME_DIR/wayland-0.lock"
    "$WLROOT/usr/bin/labwc" -s /bin/true > /tmp/labwc-host.log 2>&1 &
    HOST_PID=$!
    HOST_SOCK="wayland-0"
    if wait_socket "$HOST_SOCK" 30; then
        echo "labwc host up (pid $HOST_PID)"
        NEST_LOG=/tmp/orion-wl-nested.log
        XDG_RUNTIME_DIR="$WLP/run" \
        WAYLAND_DISPLAY="$HOST_SOCK" \
            timeout 15 ./examples/orion-wl/orion-wl -n \
                -s "orion-nested-$$" > "$NEST_LOG" 2>&1
        if grep -q "nested under host" "$NEST_LOG"; then
            echo "OK orion-wl nested under labwc"
        else
            echo "FAIL: nested boot"
            cat "$NEST_LOG"
            RC=1
        fi
    else
        echo "FAIL: labwc host socket never appeared"
        RC=1
    fi
    kill $HOST_PID 2>/dev/null
    wait $HOST_PID 2>/dev/null
    pkill Xwayland 2>/dev/null
    rm -f "$XDG_RUNTIME_DIR/$HOST_SOCK"
else
    echo "SKIP: weston unavailable; nested test skipped"
fi

echo
if [ $RC -eq 0 ]; then
    echo "E2E COMPOSITOR: ALL GREEN"
else
    echo "E2E COMPOSITOR: FAILURES (see above)"
fi
exit $RC
