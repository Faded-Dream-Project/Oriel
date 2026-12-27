#!/usr/bin/env bash
# E2E: Oriel's v0.3 Wayland client toolkit against two real compositors,
# downloaded into /tmp at runtime (nothing is installed system-wide):
#   1. labwc 0.8.3 (wlroots): layer-shell v4, seat v9, xdg, shm
#   2. weston 14 kiosk-shell: xdg, shm, no layer-shell/seat (skip paths)
# Proves: registry bind, xdg toplevel configure/ack, wl_shm render +
# commit + frame callback, popup, layer-shell panel, seat bind, keymap.
set -u
cd "$(dirname "$0")/.."
ORIEL_ROOT="$PWD"
WLP=/tmp/wlproto
WLROOT="$WLP/wlroot"
RUN="$WLP/run"
mkdir -p "$RUN"
fail() { echo "E2E-WL FAIL: $1"; exit 1; }

if [ ! -x "$WLROOT/usr/bin/weston" ] || [ ! -x "$WLROOT/usr/bin/labwc" ]; then
    echo "E2E-WL: compositor prefix missing — run scripts/wl_fetch_compositors.sh first"
    exit 1
fi

# The ASan run (make check-comp-asan) swaps these for -asan twins.
WL_SMOKE_BIN="${WL_SMOKE_BIN:-./tests/wl_smoke}"
BAR_WL_BIN="${BAR_WL_BIN:-./examples/oriel-bar-wl}"
WL_SHOT_BIN="${WL_SHOT_BIN:-./tests/wl_shot}"
export WL_SMOKE_BIN BAR_WL_BIN WL_SHOT_BIN
export XDG_RUNTIME_DIR="$RUN"
RC_ALL=0

run_smoke() {  # name socket
    local out
    out=$(timeout 60 $WL_SMOKE_BIN "$2" 2>&1) || RC_ALL=1
    echo "$out" | sed "s/^/[$1] /"
    echo "$out" | grep -q "WL_SMOKE PASSED" || { echo "[$1] SMOKE FAILED"; RC_ALL=1; }
}

echo "== labwc (wlroots: layer-shell + seat) =="
export LD_LIBRARY_PATH="$WLROOT/usr/lib/x86_64-linux-gnu"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1
export WLR_RENDERER=pixman   # GPU-less runners: wlroots must not
                            # die at wlr_renderer_autocreate
export WLR_XWAYLAND="$WLROOT/usr/bin/Xwayland"
export WLR_HEADLESS_OUTPUTS=1
rm -f "$RUN"/wayland-0 "$RUN"/wayland-0.lock
"$WLROOT/usr/bin/labwc" -s /bin/true >"$WLP/labwc-e2e.log" 2>&1 &
LABWC_PID=$!
sleep 8
run_smoke labwc wayland-0
echo "== bar under labwc (8 s soak) =="
BARWL_OUT=$(timeout 8 $BAR_WL_BIN -H 24 2>&1); BARWL=$?
echo "$BARWL_OUT" | sed "s/^/[bar-wl] /"
# 124 = ran until the timeout cut it: success for an infinite-loop bar.
if [ "$BARWL" -ne 124 ] && [ "$BARWL" -ne 0 ]; then
    echo "[bar-wl] failed rc=$BARWL"; RC_ALL=1
else
    echo "[bar-wl] soaked OK (rc=$BARWL)"
fi

echo "== screencopy capture under labwc (wlr-screencopy) =="
# labwc (wlroots) exports zwlr_screencopy_manager_v1; the bar above
# left content on the headless output, so the frame must be non-blank.
WL_SHOT_OUT=$(timeout 20 "$WL_SHOT_BIN" wayland-0 2>&1); WL_SHOT_RC=$?
echo "$WL_SHOT_OUT" | sed "s/^/[wl-shot] /"
case "$WL_SHOT_OUT" in
    *"CAPTURE-OK"*) ;;
    *"UNSUPPORTED"*)
        echo "[wl-shot] unexpected: labwc should have screencopy"; RC_ALL=1 ;;
    *)
        echo "[wl-shot] capture failed (rc=$WL_SHOT_RC)"; RC_ALL=1 ;;
esac
kill $LABWC_PID 2>/dev/null; pkill Xwayland 2>/dev/null

echo "== weston kiosk-shell (xdg only; layer/seat skip paths) =="
export LD_LIBRARY_PATH="$WLROOT/usr/lib/x86_64-linux-gnu:$WLROOT/usr/lib/x86_64-linux-gnu/weston:$WLROOT/usr/lib/x86_64-linux-gnu/libweston-14"
export WESTON_MODULE_MAP="headless-backend.so=$WLROOT/usr/lib/x86_64-linux-gnu/libweston-14/headless-backend.so;kiosk-shell.so=$WLROOT/usr/lib/x86_64-linux-gnu/weston/kiosk-shell.so"
rm -f "$RUN"/oriel-e2e "$RUN"/oriel-e2e.lock
"$WLROOT/usr/bin/weston" --backend=headless-backend.so --shell=kiosk-shell.so --socket=oriel-e2e --idle-time=0 >"$WLP/weston-e2e.log" 2>&1 &
WESTON_PID=$!
sleep 6
run_smoke weston oriel-e2e
kill $WESTON_PID 2>/dev/null

[ "$RC_ALL" -eq 0 ] && echo "ALL WAYLAND E2E CHECKS PASSED" || echo "WAYLAND E2E FAILURES PRESENT"
exit "$RC_ALL"
