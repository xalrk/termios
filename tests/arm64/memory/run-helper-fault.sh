#!/usr/bin/env bash
# Guest accesses made in the interpreter's C helpers on a mapped page past a
# file's end (tests/arm64/memory/helper-fault.c), natively and in the guest:
# SIGBUS at the faulting address each time, and the emulator survives.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/helper-fault /tmp/helper-fault-file > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/helper-fault.c" -o "$TMP/helper-fault" || exit 1
status=0
mkdir -p "$TMP/native"
timeout -k 3 60 "$TMP/helper-fault" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx helper-fault-ok "$TMP/native.log" || { echo "helper-fault: fails natively"; status=1; }
tar -C "$TMP" -cf - helper-fault | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
# With the host's atomics (LSE on these runners), then with the exclusive-
# pair accessors that hosts without LSE use (ISH_HOST_ATOMICS=llsc).
for atomics in host llsc; do
    echo "== guest, $atomics atomics"
    rc=0
    ISH_HOST_ATOMICS=${atomics#host} \
        timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/helper-fault /tmp > "$TMP/guest-$atomics.log" 2>&1 < /dev/null || rc=$?
    cat "$TMP/guest-$atomics.log"
    if [ "$rc" != 0 ] || ! grep -qx helper-fault-ok "$TMP/guest-$atomics.log"; then
        echo "helper-fault: FAILED in the guest with $atomics atomics (exit $rc)"
        status=1
    fi
done
[ "$status" = 0 ] && echo helper-fault-gate-ok
exit "$status"
