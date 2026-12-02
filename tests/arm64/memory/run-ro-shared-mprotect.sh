#!/usr/bin/env bash
# mprotect(PROT_WRITE) on a shared mapping of a file opened read-only fails
# with EACCES (tests/arm64/memory/ro-shared-mprotect.c), natively and in the
# guest.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/ro-shared-mprotect /tmp/ro-shared-mprotect-file > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/ro-shared-mprotect.c" -o "$TMP/ro-shared-mprotect" || exit 1
status=0
mkdir -p "$TMP/native"
echo "== native"
timeout -k 3 60 "$TMP/ro-shared-mprotect" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx ro-shared-mprotect-ok "$TMP/native.log" || { echo "ro-shared-mprotect: fails natively"; status=1; }
tar -C "$TMP" -cf - ro-shared-mprotect | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
echo "== guest"
rc=0
timeout -k 3 60 "$ISH_BIN" -f "$ROOTFS" /tmp/ro-shared-mprotect /tmp > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
cat "$TMP/guest.log"
if [ "$rc" != 0 ] || ! grep -qx ro-shared-mprotect-ok "$TMP/guest.log"; then
    echo "ro-shared-mprotect: FAILED in the guest (exit $rc)"
    status=1
fi
[ "$status" = 0 ] && echo ro-shared-mprotect-gate-ok
exit "$status"
