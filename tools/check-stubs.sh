#!/usr/bin/env bash
# Roadmap rule 3: "No stubs in public headers.  If it isn't
# implemented, it isn't declared."  This gate enforces the link-level
# half: every function declared in include/oriel/*.h must have a
# definition in the built libraries.  (A declared symbol that resolves
# to nothing at link time is a stub by construction; semantic no-op
# stubs must additionally not survive code review -- see docs/AUDIT.md.)
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"

# Declared names: prototypes in the public headers.  Lines containing
# 'static' are inline definitions, not declarations; skip them.
# Declarations only: skip preprocessor lines, inline definitions,
# and call sites inside inline bodies (return/if/while/assignment/
# member-access lines).
declared=$(grep -hE '\boriel_[a-z0-9_]+\(' include/oriel/*.h \
             | grep -vE '#|static|return|while \(|if \(|=|->|sizeof' \
             | grep -oE '\boriel_[a-z0-9_]+\(' | tr -d '(' | sort -u)

# Defined names: every symbol the libraries actually provide.
defined=$( { nm -g --defined-only build/*.a lib*.a 2>/dev/null; } \
             | awk '$2 ~ /[TDBRW]/ {print $3}' | sort -u)

fails=0
for n in $declared; do
    if ! grep -qx "$n" <<< "$defined"; then
        echo "check-stubs: $n is declared in a public header but has no definition"
        fails=$((fails + 1))
    fi
done
if [ "$fails" -gt 0 ]; then
    echo "check-stubs: FAIL ($fails declared-but-undefined symbol(s))"
    exit 1
fi
echo "check-stubs: every public declaration is defined"
