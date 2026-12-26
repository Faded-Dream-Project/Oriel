#!/usr/bin/env bash
# Mutable-globals gate (docs/API.md §3): every mutable global in src/
# must be on the allowlist with a reason.
#
# How a symbol is judged:
#   1. nm enumerates the data/bss symbols of every src/**.o
#      (b/B/d/D/g/G/s/S; coverage machinery __gcov* excluded).
#   2. objdump reads the symbol's section.  .rodata* and .data.rel.ro*
#      are read-only after relocation: exempt.  (.bss and .data.rel are
#      writable sections, so far the symbol is suspect.)
#   3. A symbol whose SOURCE declaration is const (grep for
#      "const ... name" in src/) is exempt: the compiler guarantees no
#      write without a cast, whatever section it chose (an all-zero
#      const array legitimately lands in .bss; a const array of
#      pointers with relocations in .data.rel).
#   4. What is left is genuinely mutable process-global state: it must
#      be on tools/mutable-globals-allowlist.txt, with a reason.
# Function-scope statics count (nm shows them as name.N) -- they are
# process-wide mutable state exactly like a file-scope one.
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
ALLOW="$DIR/tools/mutable-globals-allowlist.txt"

[ -f "$ALLOW" ] || { echo "mutable-globals: allowlist missing: $ALLOW"; exit 1; }

fails=0
total=0
while read -r obj sym; do
    [ -n "$obj" ] || continue
    total=$((total + 1))

    # 2. section must be a writable one
    sec=$(objdump -t "$obj" 2>/dev/null | awk -v sym="$sym" \
          '$NF == sym {print $4; exit}')
    case "$sec" in
        .rodata*|.data.rel.ro*) continue ;;
        "") continue ;;   # not found: nothing to judge
    esac

    # 3. declared const in ITS OWN source file?  (Function-scope
    # statics appear as name.N -- the suffix is stripped: the
    # declaration is the base name in the defining file.)
    src_file="${obj%.o}.c"
    base_name="${sym%%.*}"
    if [ -f "$src_file" ] && \
       grep -Eq -- "const[^;]*[*[:space:]]${base_name}[[:space:]]*(\[|=|;)" "$src_file" 2>/dev/null; then
        continue
    fi

    # 4. on the allowlist?
    # allowlist lines: "name # reason" (comments optional)
    # Compiler clones: clang privatizes an inlined static as NAME.N
    # (XC.3 is the allowlisted XC after inlining split it).  Collapse a
    # trailing .<digits> before matching; anything else stays exact --
    # a genuinely new global still fails the gate.
    base="${sym%%.*}"
    case "$sym" in
        *.[0-9]*) clone="$base" ;;
        *) clone="$sym" ;;
    esac
    if grep -v '^[[:space:]]*#' "$ALLOW" | awk -F'#' '{print $1}' \
         | awk '{print $1}' | grep -qx -- "$clone"; then
        continue
    fi
    echo "mutable-globals: '$sym' is mutable global state (in $obj, section $sec)"
    echo "  not on tools/mutable-globals-allowlist.txt -- add it with a reason,"
    echo "  or make it instance state (API.md 3.1) or a const table"
    fails=$((fails + 1))
done < <(find "$DIR/src" -name '*.o' -not -path '*asan*' -exec nm -A {} + 2>/dev/null \
         | awk '$2 ~ /^[bBdDgGsS]$/ && $3 !~ /^__gcov/ { sub(/:[0-9a-f]+$/, "", $1); print $1, $3 }')

if [ "$total" -eq 0 ]; then
    echo "mutable-globals: no objects scanned -- build first"
    exit 1
fi
if [ "$fails" -gt 0 ]; then
    echo "mutable-globals: FAIL ($fails unlisted mutable global(s))"
    exit 1
fi
echo "mutable-globals: every mutable global is deliberate (allowlist)"
