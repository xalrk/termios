#!/usr/bin/env bash
# mprotect/madvise/munmap over large, mostly untouched ranges: exact charges
# and a cost that follows the pages in use (CPU time, with a bound far from
# both outcomes). Runs tests/arm64/memory/range-cost.c natively (contents,
# errors and cost) and in the guest (with the counter checks), then times
# thread creation in the guest with glibc and with musl (musl-gcc, when
# installed). The guest's copy is removed afterwards.
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/debian-arm64-fakefs}"
THREADS="${THREADS:-50}"
GUEST_WORK="/tmp/arm64-range-cost"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
cleanup() {
    timeout -k 5 60 "$ISH_BIN" -f "$ROOTFS" /bin/rm -rf "$GUEST_WORK" > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT

set -e
# No stack probes: the checks pre-touch the stack themselves.
"$CC" -O2 -static -pthread -Wall -Wextra -Werror -fno-stack-clash-protection \
    "$SCRIPT_DIR/range-cost.c" -o "$TMP/range-cost"
files=(range-cost)
if command -v musl-gcc > /dev/null; then
    musl-gcc -O2 -static -pthread -Wall -Wextra -Werror "$SCRIPT_DIR/range-cost.c" -o "$TMP/range-cost-musl"
    files+=(range-cost-musl)
fi
tar -C "$TMP" -cf - "${files[@]}" | timeout -k 5 120 "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"
set +e

failed=0
timeout -k 5 300 env RANGE_COST_NATIVE=1 "$TMP/range-cost" check > "$TMP/native.log" 2>&1
status=$?
cat "$TMP/native.log"
if [ "$status" != 0 ] || ! grep -qx range-cost-ok "$TMP/native.log"; then
    echo "range-cost: FAILED natively (exit $status)"
    failed=1
fi
timeout -k 5 900 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/range-cost" check > "$TMP/guest.log" 2>&1
status=$?
sed 's/^/guest: /' "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx range-cost-ok "$TMP/guest.log"; then
    echo "range-cost: FAILED in the guest (exit $status; 124 is the timeout)"
    failed=1
fi
# Thread creation, for the record (not a pass/fail check).
for f in "${files[@]}"; do
    libc=glibc; [ "$f" = range-cost-musl ] && libc=musl
    native=$(timeout -k 5 120 "$TMP/$f" threads "$THREADS" 2>&1 | tail -1)
    guest=$(timeout -k 5 600 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/$f" threads "$THREADS" 2>&1 | grep '^threads:' | tail -1)
    echo "thread creation, $libc: native ${native#threads: }; guest ${guest#threads: }"
done
[ "$failed" = 0 ] && echo range-cost-gate-ok
exit "$failed"
