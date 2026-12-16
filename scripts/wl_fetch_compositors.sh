#!/usr/bin/env bash
# Fetch the E2E compositors into /tmp/wlproto (no system install, no root).
# Used by tests/e2e_wayland.sh.  Safe to re-run.
set -eu
WLP=/tmp/wlproto; mkdir -p "$WLP" "$WLP/run"; cd "$WLP"
for p in weston libweston-14-0 labwc libwlroots-0.18 xwayland libseat1 \
         libinput10 libxkbcommon0 libdisplay-info2 libliftoff0 libudev1 \
         libpng16-16t64 libtiff6 libwebp7 libjxl0 libgdk-pixbuf-2.0-0 \
         libxml2 librsvg2-2 libpango-1.0-0 libpangocairo-1.0-0 libcairo2 \
         libharfbuzz0b libpixman-1-0 libglib2.0-0t64 libegl1 libgles2 libgl1 libglvnd0 libglx0 libegl-mesa0 libevdev2 \
         libmtdev1t64 libwacom9 libxcvt0 seatd libsfdo0 libpipewire-0.3-0t64 \
         libneatvnc0 libaml0t64 libturbojpeg0 libjpeg62-turbo \
         xserver-common x11-common libxcb1 libxcb-icccm4 libxcb-ewmh2 \
         libxcb-errors0 libxcb-render-util0 libxcb-res0 libxcb-xinput0 libxcb-composite0 libxcb-xfixes0 libxcb-shm0 libxcb-render0 libxcb-sync1 libxcb-present0 libxkbcommon-x11-0 libxcb-xkb1 libgudev-1.0-0 libdisplay-info1; do
    apt-get download "$p" >/dev/null 2>&1 || true
done
for f in *.deb; do dpkg-deb -x "$f" wlroot/ 2>/dev/null || true; done
echo "compositors ready under $WLP/wlroot"
