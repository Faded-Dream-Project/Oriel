#!/usr/bin/env bash
# Roadmap Phase 1 exit gate: "orion and Eos ported to the new API with
# no private headers".  Examples (the DEs) and tools build against the
# installed, public headers only; including an internal header here
# fails the suite.
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR"

FAIL=0

# Internal headers of the session graph (and any header included by
# path out of src/).
HITS=$(grep -rnE '#include "[^"]*(session_priv|session_int)\.h"' \
        examples/ tools/ --include='*.c' --include='*.h')
if [ -n "$HITS" ]; then
    echo "FAIL: private session header included by an example/tool:"
    echo "$HITS"
    FAIL=1
fi
HITS=$(grep -rnE '#include "(\.\./)*src/' \
        examples/ tools/ --include='*.c' --include='*.h')
if [ -n "$HITS" ]; then
    echo "FAIL: src/ header included by an example/tool:"
    echo "$HITS"
    FAIL=1
fi

exit $FAIL
