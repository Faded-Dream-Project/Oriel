#!/usr/bin/env bash
# Fetch real X clients for the e2e suites into /tmp/xpkg (no system
# install, no root): xterm (the ICCCM client), xprop/xwininfo/xrandr
# (x11 protocol tools to READ and DRIVE the real windows).  Used by
# tests/e2e_x11.sh's real-client section, which self-fetches like
# e2e_compositor.sh does for compositors.
#
# HERMETIC, like scripts/wl_fetch_compositors.sh: pinned to the
# Debian trixie mirror with a private apt state so the bundle is the
# same on every host (the CI runners are ubuntu-24.04).
set -eu
XPK=/tmp/xpkg; mkdir -p "$XPK" "$XPK/apt-state/lists/partial" \
                     "$XPK/apt-cache/archives/partial"; cd "$XPK"

LIST="$XPK/trixie.list"
cat > "$LIST" <<EOF
deb [trusted=yes] http://deb.debian.org/debian trixie main
EOF
APT_OPTS="-o Dir::Etc::SourceList=$LIST -o Dir::Etc::SourceParts=/dev/null \
         -o Dir::State=$XPK/apt-state -o Dir::Cache=$XPK/apt-cache \
         -o Dir::Cache::archives=$XPK/apt-cache/archives \
         -o Acquire::Languages=none"
apt-get $APT_OPTS update -qq

# A download that fails is a note, not an error (names shift between
# suites); the ldd verification below is the hard gate.
for p in xterm libxaw7 libxmu6 libxt6 libxft2 libxrender1 \
         libxinerama1 libxkbfile1 xbitmaps x11-utils \
         x11-xserver-utils libxfixes3 libxcomposite1 \
         libutempter0; do
    apt-get $APT_OPTS download "$p" >/dev/null 2>&1 \
        || echo "xclients: note: $p not found in trixie (skipping)" >&2
done
for f in *.deb; do dpkg-deb -x "$f" root/ 2>/dev/null || true; done

for bin in xterm xprop xwininfo xrandr; do
    [ -x "root/usr/bin/$bin" ] || {
        echo "xclients: $bin missing from the bundle" >&2
        exit 1
    }
done
# Loud verification: every fetched binary must resolve all libs
# against the bundle + the host.
MISSING=""
for bin in xterm xprop xwininfo xrandr; do
    m=$(LD_LIBRARY_PATH="$XPK/root/usr/lib/x86_64-linux-gnu" \
        ldd "root/usr/bin/$bin" 2>/dev/null | grep "not found" \
        | sort -u || true)
    [ -n "$m" ] && MISSING="$MISSING
$bin: $m"
done
if [ -n "$MISSING" ]; then
    echo "xclients: bundle incomplete; unresolved libraries:$MISSING" >&2
    exit 1
fi
echo "xclients ready under $XPK/root (verified: ldd resolves)"
