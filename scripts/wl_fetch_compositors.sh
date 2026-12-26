#!/usr/bin/env bash
# Fetch the E2E compositors into /tmp/wlproto (no system install, no root).
# Used by tests/e2e_wayland.sh and tests/e2e_compositor.sh.  Safe to re-run.
#
# HERMETIC: the set is pinned to DEBIAN TRIXIE.  It must not depend on
# whatever distro runs this script -- the CI compositor job runs on
# ubuntu-24.04, whose noble pockets carry labwc 0.7 against wlroots
# 0.17, while the download of libwlroots-0.18 fails silently there and
# the bundled labwc could not even load (that was the 'host socket
# never appeared' CI failure).  A private apt state pointed at trixie
# keeps the bundle identical everywhere; 'trusted=yes' avoids keyring
# setup on non-Debian hosts.
set -eu
WLP=/tmp/wlproto; mkdir -p "$WLP" "$WLP/run" "$WLP/apt-state/lists/partial" \
                        "$WLP/apt-cache/archives/partial"; cd "$WLP"

PACKAGES="weston libweston-14-0 labwc libwlroots-0.18 xwayland libseat1 \
         libwayland-server0 libwayland-client0 libwayland-cursor0 \
         libinput10 libxkbcommon0 libdisplay-info2 libliftoff0 libudev1 \
         libdav1d7 libmount1 libblkid1 \
         libpng16-16t64 libtiff6 libwebp7 libjxl0.11 libgdk-pixbuf-2.0-0 \
         libxml2 librsvg2-2 libpango-1.0-0 libpangocairo-1.0-0 libcairo2 \
         libharfbuzz0b libpixman-1-0 libglib2.0-0t64 libegl1 libgles2 libgl1 libglvnd0 libglx0 libegl-mesa0 libevdev2 \
         libmtdev1t64 libwacom9 libxcvt0 seatd libsfdo0 libpipewire-0.3-0t64 \
         libneatvnc0 libaml0t64 libturbojpeg0 libjpeg62-turbo \
         xserver-common x11-common libxcb1 libxcb-icccm4 libxcb-ewmh2 \
         libxcb-errors0 libxcb-render-util0 libxcb-res0 libxcb-xinput0 libxcb-composite0 libxcb-xfixes0 libxcb-shm0 libxcb-render0 libxcb-sync1 libxcb-present0 libxkbcommon-x11-0 libxcb-xkb1 libgudev-1.0-0 libdisplay-info1"

LIST="$WLP/trixie.list"
cat > "$LIST" <<EOF
deb [trusted=yes] http://deb.debian.org/debian trixie main
deb [trusted=yes] http://deb.debian.org/debian trixie-updates main
EOF
APT_OPTS="-o Dir::Etc::SourceList=$LIST -o Dir::Etc::SourceParts=/dev/null \
         -o Dir::State=$WLP/apt-state -o Dir::Cache=$WLP/apt-cache \
         -o Dir::Cache::archives=$WLP/apt-cache/archives \
         -o Acquire::Languages=none"
apt-get $APT_OPTS update -qq

# A download that fails is a WARNING, not an error: names shift between
# suites (trixie carries libdisplay-info2, not libdisplay-info1) and
# not every package is needed on every host.  The hard gate is the
# ldd verification below -- the bundle is judged by whether the
# compositors actually run.
for p in $PACKAGES; do
    apt-get $APT_OPTS download "$p" >/dev/null 2>&1 \
        || echo "fetch: note: $p not found in trixie (skipping)" >&2
done

for f in *.deb; do dpkg-deb -x "$f" wlroot/ 2>/dev/null || true; done

# Loud verification: every lib the compositors need must resolve, or
# the bundle is broken -- fail HERE with names, not later with
# 'host socket never appeared'.
# the same library paths the e2e scripts export (e2e_wayland.sh):
# weston's libexec and the backend modules live in their own subdirs.
VERIFY_LIBS="$WLP/wlroot/usr/lib/x86_64-linux-gnu:$WLP/wlroot/usr/lib/x86_64-linux-gnu/weston:$WLP/wlroot/usr/lib/x86_64-linux-gnu/libweston-14"
MISSING=$(LD_LIBRARY_PATH="$VERIFY_LIBS" \
         ldd "$WLP/wlroot/usr/bin/labwc" "$WLP/wlroot/usr/bin/weston" \
         2>/dev/null | grep "not found" | sort -u || true)
if [ -n "$MISSING" ]; then
    echo "fetch: bundle incomplete; unresolved libraries:" >&2
    echo "$MISSING" >&2
    exit 1
fi
echo "compositors ready under $WLP/wlroot (verified: ldd resolves)"
