#!/usr/bin/env bash
# Roadmap Phase 0: "all build headers documented".  Every external
# header the sources include must appear in BUILDING.md's build-time
# header table -- a new dependency without documentation fails here.
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"

HEADERS=$(grep -rhoE '#include <(X11|Xcursor|GL|EGL|libinput|libudev|wayland)[^>]*>' \
    src/ --include='*.c' --include='*.h' | sed 's/#include <//;s/>//' | sort -u)

FAIL=0
while IFS= read -r h; do
    [ -z "$h" ] && continue
    if ! grep -qF "$h" BUILDING.md; then
        echo "FAIL: header used in src/ but not documented in BUILDING.md: $h"
        FAIL=1
    fi
done <<EOF2
$HEADERS
EOF2

[ "$FAIL" = 0 ] && echo "build-docs: every used header is documented in BUILDING.md"
exit $FAIL
