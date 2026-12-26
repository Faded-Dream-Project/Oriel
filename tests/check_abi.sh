#!/usr/bin/env bash
# ABI check: the exported symbol set of liboriel.so must match the
# checked-in baseline EXACTLY.  A new public symbol is a deliberate
# act: regenerate the baseline in the same commit with a note.  A
# REMOVED or RENAMED symbol is an ABI break: this script fails.
set -u
cd "$(dirname "$0")/.."

BASE=tests/abi/baseline-liboriel-0.8.txt
[ -f "$BASE" ] || { echo "abi: missing baseline $BASE"; exit 1; }

make liboriel.so >/dev/null 2>&1 || { echo "abi: liboriel.so build failed"; exit 1; }
SO=$(ls liboriel.so.*.*.* 2>/dev/null | head -1)
[ -n "$SO" ] || { echo "abi: no versioned liboriel.so found"; exit 1; }

nm -D --defined-only "$SO" 2>/dev/null | awk '$2 ~ /^[TDBRW]$/ {print $3}' | sort -u > /tmp/oriel-abi-now.txt

# the soname is part of the contract
SONAME=$(objdump -p "$SO" | sed -n 's/^ *SONAME *//p')
[ "$SONAME" = "liboriel.so.0" ] || { echo "abi: SONAME is '$SONAME', expected liboriel.so.0"; exit 1; }

if diff -u "$BASE" /tmp/oriel-abi-now.txt > /tmp/oriel-abi-diff.txt; then
    echo "abi: OK ($(wc -l < "$BASE") symbols, soname liboriel.so.0)"
    exit 0
fi
echo "abi: exported symbols drifted:"
sed -n 's/^+/-NEW: /p;/^-/s/^-/-GONE: /p' /tmp/oriel-abi-diff.txt | head -20
echo "abi: adding a symbol is deliberate -- regenerate with:"
echo "  nm -D --defined-only $SO | awk '\$2 ~ /^[TDBRW]\$/ {print \$3}' | sort -u > $BASE"
echo "abi: removing one is an ABI BREAK -- fix it."
exit 1
