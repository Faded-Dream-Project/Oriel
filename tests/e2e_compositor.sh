#!/usr/bin/env bash
# E2E for the Oriel Wayland compositor (v0.4).
#
# 1. Boot orion-wl headless on its own socket under XDG_RUNTIME_DIR.
# 2. Run tests/wl_smoke (the v0.3 toolkit client) against it: globals,
#    xdg toplevel, shm draw + frame callback, popup, layer shell,
#    seat, keymap.
# 3. Assert the compositor mapped and tiled the client (log grep).
# 4. Nested: boot orion-wl -n under a headless weston host and prove
#    the nested window comes up (frame upload path).
#
# Needs: bash, weston in the private prefix (tests fetch via
# scripts/wl_fetch_compositors.sh), XDG_RUNTIME_DIR writable.
set -u
cd "$(dirname "$0")/.."   # repo root

# The ASan run (make check-comp-asan) swaps every binary for its -asan
# twin through these; the plain run uses the defaults.
ORION_WL_BIN="${ORION_WL_BIN:-./examples/orion-wl/orion-wl}"
WL_SMOKE_BIN="${WL_SMOKE_BIN:-./tests/wl_smoke}"
CUSTOM_LAYOUT_BIN="${CUSTOM_LAYOUT_BIN:-./examples/custom-layout}"
WL_RAWREQ_BIN="${WL_RAWREQ_BIN:-./tests/wl_rawreq}"
WL_SHOT_BIN="${WL_SHOT_BIN:-./tests/wl_shot}"
BAR_WL_BIN="${BAR_WL_BIN:-./examples/oriel-bar-wl}"
export ORION_WL_BIN WL_SMOKE_BIN CUSTOM_LAYOUT_BIN WL_RAWREQ_BIN WL_SHOT_BIN
export BAR_WL_BIN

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
$ORION_WL_BIN -s "$SOCKET" > /tmp/orion-wl-headless.log 2>&1 &
COMP_PID=$!
if ! wait_socket "$SOCKET" 20; then
    echo "FAIL: orion-wl socket never appeared"
    cat /tmp/orion-wl-headless.log
    kill $COMP_PID 2>/dev/null
    exit 1
fi
echo "compositor up (pid $COMP_PID, socket $SOCKET)"

out=$(timeout 60 $WL_SMOKE_BIN "$SOCKET" 2>&1)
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
echo "== 1d. §6.1 layer chrome: a real bar reserves its zone =="
# A REAL layer-shell client (oriel-bar-wl) maps on orion-wl; its
# exclusive zone must shrink the arrange area: a RAW wire client's
# tiled configure comes back 24px shorter.  The bar dying must
# release the zone again.
SOCKET6="oriel-e2e-layer-$$"
rm -f "$RUNTIME/$SOCKET6"
$ORION_WL_BIN -s "$SOCKET6" > /tmp/orion-wl-layer.log 2>&1 &
LAYER_COMP=$!
wait_socket "$SOCKET6" 20 || { echo "FAIL: layer compositor up"; RC=1; }
XDG_RUNTIME_DIR="$RUNTIME" WAYLAND_DISPLAY="$SOCKET6" \
    timeout 30 "$BAR_WL_BIN" -H 24 < /dev/null \
    > /tmp/oriel-bar-wl.log 2>&1 &
BAR_PID=$!
# the bar maps when the comp logs it
for _ in $(seq 1 50); do
    grep -q "layer surface mapped" /tmp/orion-wl-layer.log 2>/dev/null && break
    sleep 0.2
done
grep -q "layer surface mapped" /tmp/orion-wl-layer.log || {
    echo "FAIL: the bar never mapped (layer-shell broken?)"; RC=1; }
BARZONE=$(XDG_RUNTIME_DIR="$RUNTIME" timeout 60 $WL_RAWREQ_BIN "$SOCKET6" 2>&1 | sed -n 's/^CFG1 1024x\([0-9]*\)$/\1/p')
echo "tiled height with the bar: ${BARZONE:-none}"
[ "$BARZONE" = "616" ] || { echo "FAIL: expected 616 (640 minus the 24px bar), got ${BARZONE:-none}"; RC=1; }
kill $BAR_PID 2>/dev/null; wait $BAR_PID 2>/dev/null
for _ in $(seq 1 50); do
    grep -q "layer surface gone\|layer surface unmapped" /tmp/orion-wl-layer.log 2>/dev/null && break
    sleep 0.2
done
BARZONE2=$(XDG_RUNTIME_DIR="$RUNTIME" timeout 60 $WL_RAWREQ_BIN "$SOCKET6" 2>&1 | sed -n 's/^CFG1 1024x\([0-9]*\)$/\1/p')
echo "tiled height after the bar died: ${BARZONE2:-none}"
[ "$BARZONE2" = "640" ] || { echo "FAIL: the zone was not released (got ${BARZONE2:-none})"; RC=1; }
kill $LAYER_COMP 2>/dev/null; wait $LAYER_COMP 2>/dev/null
rm -f "$RUNTIME/$SOCKET6"

echo
echo "== 1c. §7 custom layout + workspace model (public headers only) =="
CL_OUT=$(XDG_RUNTIME_DIR="$RUNTIME" timeout 60 $CUSTOM_LAYOUT_BIN 2>&1)
CL_RC=$?
echo "$CL_OUT" | sed 's/^/[custom-layout] /'
if [ $CL_RC -ne 0 ]; then
    echo "FAIL: custom-layout example"
    RC=1
fi

echo
echo "== 1b. §4 requests: a RAW wire client (no Oriel toolkit) =="
RAW_OUT=$(timeout 60 $WL_RAWREQ_BIN "$SOCKET" 2>&1)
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
out2=$(timeout 60 $WL_SMOKE_BIN "$SOCKET" 2>&1)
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
echo "== 2. orion-wl nested under a host compositor (labwc) =="
WLP=/tmp/wlproto
WLROOT="$WLP/wlroot"
if [ ! -x "$WLROOT/usr/bin/labwc" ]; then
    echo "host compositor prefix missing; fetching (no root, no system install)"
    bash scripts/wl_fetch_compositors.sh || true
fi
if [ -x "$WLROOT/usr/bin/labwc" ]; then
    HOST_SOCK="weston-e2e-$$"
    export XDG_RUNTIME_DIR="$WLP/run"
    mkdir -p "$XDG_RUNTIME_DIR"
    chmod 700 "$XDG_RUNTIME_DIR"   # weston refuses 0755 runtime dirs
    rm -f "$XDG_RUNTIME_DIR/$HOST_SOCK"
    # labwc (wlroots) hosts a full seat; weston kiosk-shell has none.
    export LD_LIBRARY_PATH="$WLROOT/usr/lib/x86_64-linux-gnu"
    # CI runners have no DRM render node: wlroots must run its pixman
    # SOFTWARE renderer, not probe for a GPU and die at
    # wlr_renderer_autocreate ('Failed to find any DRM render node'
    # -> 'wl_global_create failed' -> labwc exits, no socket).
    export WLR_RENDERER=pixman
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
            timeout 15 $ORION_WL_BIN -n \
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
        echo "---- labwc host log ----"
        cat /tmp/labwc-host.log 2>/dev/null || echo "(no log)"
        echo "---- unresolved libs (empty = all resolve) ----"
        LD_LIBRARY_PATH="$WLROOT/usr/lib/x86_64-linux-gnu" \
            ldd "$WLROOT/usr/bin/labwc" 2>/dev/null | grep "not found" \
            || echo "(all resolve)"
        RC=1
    fi
    kill $HOST_PID 2>/dev/null
    wait $HOST_PID 2>/dev/null
    pkill Xwayland 2>/dev/null
    rm -f "$XDG_RUNTIME_DIR/$HOST_SOCK"
else
    echo "SKIP: no host compositor (labwc) -- only the nested test is skipped"
fi

echo
if [ $RC -eq 0 ]; then
    echo "E2E COMPOSITOR: ALL GREEN"
else
    echo "E2E COMPOSITOR: FAILURES (see above)"
fi
exit $RC
