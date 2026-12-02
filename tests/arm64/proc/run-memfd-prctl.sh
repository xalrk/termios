#!/usr/bin/env bash
# memfd_create, prctl options and PTRACE_O_EXITKILL
# (tests/arm64/proc/memfd-prctl.c), natively and in the guest.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/memfd-prctl > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/memfd-prctl.c" -o "$TMP/memfd-prctl" || exit 1
status=0
MEMFD_PRCTL_NATIVE=1 timeout -k 3 150 "$TMP/memfd-prctl" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx memfd-prctl-ok "$TMP/native.log" || { echo "memfd-prctl: fails natively"; status=1; }
tar -C "$TMP" -cf - memfd-prctl | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
rc=0
timeout -k 3 150 "$ISH_BIN" -f "$ROOTFS" /tmp/memfd-prctl > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
cat "$TMP/guest.log"
if [ "$rc" != 0 ] || ! grep -qx memfd-prctl-ok "$TMP/guest.log"; then
    echo "memfd-prctl: FAILED in the guest (exit $rc)"
    status=1
fi
[ "$status" = 0 ] && echo memfd-prctl-gate-ok
exit "$status"
