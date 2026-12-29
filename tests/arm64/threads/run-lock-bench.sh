#!/usr/bin/env bash
# Lock-heavy microbenchmark (tests/arm64/threads/lock-bench.c) natively and
# in the guest, three rounds each, built twice: with LSE atomics and with
# exclusive pairs (LDXR/STXR). Prints times; fails only on wrong counts.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/lock-bench-lse /tmp/lock-bench-llsc > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -march=armv8.1-a -Wall -Wextra -Werror "$HERE/lock-bench.c" -o "$TMP/lock-bench-lse" || exit 1
"${CC:-clang}" -O2 -static -pthread -march=armv8-a -mno-outline-atomics -Wall -Wextra -Werror "$HERE/lock-bench.c" -o "$TMP/lock-bench-llsc" || exit 1
tar -C "$TMP" -cf - lock-bench-lse lock-bench-llsc | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
for kind in lse llsc; do
    for round in 1 2 3; do
        echo "== native $kind round $round"
        "$TMP/lock-bench-$kind" 200000 || status=1
        echo "== guest $kind round $round"
        timeout -k 3 300 "$ISH_BIN" -f "$ROOTFS" /tmp/lock-bench-$kind 50000 < /dev/null || status=1
    done
done
[ "$status" = 0 ] && echo lock-bench-gate-ok
exit "$status"
