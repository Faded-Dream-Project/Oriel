#!/usr/bin/env bash
# Wayland ABI gate (Roadmap Phase 0: "builds on Ubuntu 24.04 /
# libwayland 1.22").
#
# Every undefined wl_* symbol the compiled objects reference must be
# on the allowlist (tools/wayland-abi-allowlist.txt: the symbols that
# exist in libwayland 1.22).  Adding a post-1.22 API fails this check
# on purpose: extend the list only together with raising the enforced
# minimum version in the Makefile.
#
# Known post-1.22 API that must never come back:
#   wl_client_set_user_data, wl_client_get_user_data,
#   wl_client_add_destroy_late_listener (all 1.23).
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"

# Collect undefined wl_* symbols from every object file.
SYMS=$(find "$DIR" -name '*.o' -not -path "$DIR/3rd/*" \
        -exec nm -u {} + 2>/dev/null | awk '/U wl_/{print $NF}' | sort -u)

FAIL=0
while IFS= read -r sym; do
    [ -z "$sym" ] && continue
    if ! grep -qxF "$sym" "$DIR/tests/wayland-abi-allowlist.txt"; then
        echo "FAIL: wayland symbol not in the 1.22 allowlist: $sym"
        echo "      (post-1.22 API? raise the Makefile minimum first)"
        FAIL=1
    fi
done <<EOF2
$SYMS
EOF2

# And the denylist, belt and braces (cheap even if the list is stale):
for bad in wl_client_set_user_data wl_client_get_user_data \
           wl_client_add_destroy_late_listener; do
    if printf '%s\n' "$SYMS" | grep -qxF "$bad"; then
        echo "FAIL: post-1.22 symbol referenced: $bad"
        FAIL=1
    fi
done

[ "$FAIL" = 0 ] && echo "wayland-abi: all referenced symbols exist in libwayland 1.22"
exit $FAIL
