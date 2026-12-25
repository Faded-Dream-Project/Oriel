#!/bin/sh
# Coverage gate (Roadmap Phase 1: "Coverage reported, with a minimum
# that only goes up").
#
# 1. Clean, instrumented build (gcc --coverage == -fprofile-arcs
#    -ftest-coverage; the Makefile puts EXTRA_CFLAGS on the compile
#    AND link lines).
# 2. All suites, including the X11 end-to-end run under Xvfb: the
#    library objects underneath orion, the tools and the test
#    binaries all feed the same .gcda counters.
# 3. Line coverage of src/ (the shipped library) is aggregated with
#    gcov and compared against tests/coverage_floor.
#
# The floor is never raised automatically: coverage above it does not
# rewrite the file.  Raising the minimum is a normal, reviewed commit
# that changes tests/coverage_floor.  The value only goes up.
#
# Usage: tests/ci/coverage.sh          (builds and runs everything)
#        tests/ci/coverage.sh --report (only aggregate what is there)
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
WERROR_FLAGS="${WERROR_FLAGS:--Werror}"

if [ "$1" != "--report" ]; then
    make clean >/dev/null 2>&1 || true
    make -j"$(nproc)" CC=gcc check EXTRA_CFLAGS="--coverage $WERROR_FLAGS"
    # check-x11 needs no xvfb-run wrapper: its e2e scripts start
    # their own Xvfb and point DISPLAY at it.
    make -j"$(nproc)" CC=gcc check-x11 EXTRA_CFLAGS="--coverage $WERROR_FLAGS"
fi

# Aggregate line coverage over the library sources.  gcov -r keeps
# only files under the current directory (no system headers, no
# vendored devshim).  gcov reads its object directory per .gcda.
TMP=$(mktemp -d)
for d in $(find src -name '*.gcda' -printf '%h\n' | sort -u); do
    gcov -n -r -b -o "$d" "$d"/*.gcda 2>/dev/null || true
done > "$TMP/gcov.out"

ACTUAL=$(awk '
/File ./ { in_file = 1; next }              # start of a per-file block
/Lines executed:/ {
    # "Lines executed:84.50% of 213" inside a File block.  gcov also
    # prints a bare per-run TOTAL line after the blocks; it has no
    # preceding File line and must not be summed.
    if (!in_file) next
    split($2, a, ":")                        # executed:84.50%
    sub(/%/, "", a[2])
    pct = a[2]
    n = $4
    total += n
    hit += n * pct / 100.0
    files++
    in_file = 0
}
END {
    if (total == 0) { print "coverage: no gcov data"; exit 2 }
    printf "coverage: %.2f%% of %d lines across %d files\n", 100.0 * hit / total, total, files
    printf "%.2f\n", 100.0 * hit / total
}' "$TMP/gcov.out")
echo "$ACTUAL" | head -1
PCT=$(echo "$ACTUAL" | tail -1)

FLOOR=$(cat tests/coverage_floor)
echo "floor:  ${FLOOR}% (tests/coverage_floor; raise it with a normal commit)"

ok=$(awk -v a="$PCT" -v f="$FLOOR" 'BEGIN { print (a >= f) ? "yes" : "no" }')
if [ "$ok" != "yes" ]; then
    echo "FAIL: coverage $PCT% is below the floor $FLOOR%" >&2
    echo "Either add tests, or (if you accept the state) raise" >&2
    echo "tests/coverage_floor in a commit.  It never goes down." >&2
    exit 1
fi
echo "OK: coverage $PCT% >= floor $FLOOR%"
