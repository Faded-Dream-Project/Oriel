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

nm -D --defined-only "$SO" 2>/dev/null | awk '$2 ~ /^[TDBRW]$/ {print $3}' | sed 's/@.*//' | sort -u > /tmp/oriel-abi-now.txt

# the soname is part of the contract
SONAME=$(objdump -p "$SO" | sed -n 's/^ *SONAME *//p')
[ "$SONAME" = "liboriel.so.0" ] || { echo "abi: SONAME is '$SONAME', expected liboriel.so.0"; exit 1; }

FAIL=0
if ! diff -u "$BASE" /tmp/oriel-abi-now.txt > /tmp/oriel-abi-diff.txt; then
    echo "abi: exported symbols drifted:"
    sed -n 's/^+/-NEW: /p;/^-/s/^-/-GONE: /p' /tmp/oriel-abi-diff.txt | head -20
    FAIL=1
fi

# ---- signatures + struct layouts (the DWARF gate) -------------------
# What abidiff reads, without requiring libabigail: pyelftools walks
# the DWARF; the dump encodes every exported function's exact
# signature and every public struct's size + member offsets.
python3 -c "import elftools" 2>/dev/null || {
    echo "abi: pyelftools is required for the signature/layout gate (pip install pyelftools)"
    exit 1
}
SIG_BASE=tests/abi/baseline-liboriel-0.8-signatures.txt
ST_BASE=tests/abi/baseline-liboriel-0.8-structs.txt
python3 tools/abi_dwarf_dump.py "$SO" include signatures > /tmp/oriel-abi-sigs.txt || {
    echo "abi: signature dump failed"; exit 1; }
python3 tools/abi_dwarf_dump.py "$SO" include structs > /tmp/oriel-abi-structs.txt || {
    echo "abi: struct dump failed"; exit 1; }
if ! diff -u "$SIG_BASE" /tmp/oriel-abi-sigs.txt > /tmp/oriel-abi-sigdiff.txt; then
    echo "abi: FUNCTION SIGNATURE drift (params or return type):"
    head -25 /tmp/oriel-abi-sigdiff.txt | sed 's/^/    /'
    FAIL=1
fi
if ! diff -u "$ST_BASE" /tmp/oriel-abi-structs.txt > /tmp/oriel-abi-stdiff.txt; then
    echo "abi: PUBLIC STRUCT LAYOUT drift (size or member offsets):"
    head -25 /tmp/oriel-abi-stdiff.txt | sed 's/^/    /'
    FAIL=1
fi

[ "$FAIL" = 0 ] || {
    echo "abi: baselines regenerate DELIBERATELY, in the same commit as the API change:"
    echo "  python3 tools/abi_dwarf_dump.py $SO include signatures > $SIG_BASE"
    echo "  python3 tools/abi_dwarf_dump.py $SO include structs     > $ST_BASE"
    echo "abi: a REMOVAL or an unexplained change is an ABI break -- fix it."
    exit 1
}
echo "abi: OK ($(wc -l < "$BASE") symbols, $(wc -l < "$SIG_BASE") signatures,"
echo "     $(wc -l < "$ST_BASE") struct layouts; soname liboriel.so.0)"
exit 0
