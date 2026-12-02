#!/usr/bin/env bash
# Private file mappings charged on first write (tests/arm64/memory/
# private-file-charge.c): natively for contents only, then in the guest with
# exact counter checks, and past the cap, where a sparse file mapped private
# and written page by page must fault with SIGBUS instead of filling host
# memory.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/debian-arm64-fakefs}"
GUEST_WORK="/var/tmp/arm64-private-file"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
cleanup() {
    timeout -k 5 60 "$ISH_BIN" -f "$ROOTFS" /bin/rm -rf "$GUEST_WORK" > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT

test "$(uname -m)" = aarch64 || { echo "native ARM64 host required" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

"$CC" -O2 -static -Wall -Wextra -Werror "$SCRIPT_DIR/private-file-charge.c" -o "$TMP/private-file-charge" || exit 1
tar -C "$TMP" -cf - private-file-charge | timeout -k 5 120 "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'" || exit 1

failed=0
run() {
    local name=$1 marker=$2 limit=$3 start=$SECONDS status
    shift 3
    timeout -k 5 "$limit" "$@" > "$TMP/$name.log" 2>&1
    status=$?
    if [ "$status" = 0 ] && grep -q "^$marker ok" "$TMP/$name.log"; then
        echo "$name: ok"
    else
        failed=$((failed + 1))
        echo "$name: FAILED status=$status"
        grep -E 'private-file|SIGNAL|GUEST_FATAL|LAZYDIAG' "$TMP/$name.log" | head -n 40
        tail -n 10 "$TMP/$name.log"
    fi
}

mkdir -p "$TMP/native"
run native-accounting private-file-accounting 120 env PRIVATE_FILE_NATIVE=1 "$TMP/private-file-charge" accounting "$TMP/native"
run guest-accounting private-file-accounting 300 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/private-file-charge" accounting "$GUEST_WORK"
run guest-beyond-cap private-file-beyond-cap 900 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/private-file-charge" beyond-cap "$GUEST_WORK"

echo "private-file-charge: $failed failed"
[ "$failed" -eq 0 ] && echo private-file-charge-gate-ok
[ "$failed" -eq 0 ]
