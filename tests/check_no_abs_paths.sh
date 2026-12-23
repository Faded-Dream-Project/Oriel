#!/usr/bin/env bash
# Roadmap Phase 0: "System headers preferred over 3rd/devshim; remove
# /home/z paths".  No tracked file may embed a machine-specific absolute
# prefix: the devshim .pc files compute theirs from ${pcfiledir} now.
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"
FAIL=0
while IFS= read -r f; do
    if grep -qE '/home/[A-Za-z0-9._-]+/' "$f"; then
        echo "FAIL: absolute home path in $f:"
        grep -nE '/home/[A-Za-z0-9._-]+/' "$f" | head -3
        FAIL=1
    fi
done < <(git ls-files | grep -vE '\.(png|ppm|deb)$')

[ "$FAIL" = 0 ] && echo "no-abs-paths: no machine-specific absolute paths tracked"
exit $FAIL
