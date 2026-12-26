#!/usr/bin/env bash
# Tracked-binary gate: NOTHING compiled is ever committed.  The
# abs-path check greps tracked files and a tracked binary makes it
# fail with "binary file matches" (that is how tools/oriel-fuzz-cov
# once slipped in); this gate names the sin directly and catches any
# ELF or ar archive, tracked or not by any other check's pattern.
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"
FAIL=0
while IFS= read -r f; do
    [ -f "$f" ] || continue
    magic=$(head -c 8 "$f" | od -An -tx1 -N8 | tr -d ' \n')
    case "$magic" in
        7f454c46*) echo "FAIL: tracked ELF binary: $f"; FAIL=1 ;;
        213c617263683e0a*|213c7468696e3e0a*)
            echo "FAIL: tracked ar archive (.a): $f"; FAIL=1 ;;
    esac
done < <(git ls-files 2>/dev/null)

[ "$FAIL" = 0 ] && echo "no-binaries: no tracked ELF or archive files"
exit $FAIL
