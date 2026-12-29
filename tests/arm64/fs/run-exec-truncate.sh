#!/usr/bin/env bash
# A running program truncated in place (tests/arm64/fs/exec-truncate.c),
# natively (where Linux refuses with ETXTBSY) and in the guest, where the
# program must end with SIGBUS and the emulator must survive.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/exec-truncate /tmp/exec-truncate-victim > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/exec-truncate.c" -o "$TMP/exec-truncate" || exit 1
status=0
mkdir -p "$TMP/native"
timeout -k 3 30 "$TMP/exec-truncate" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx exec-truncate-ok "$TMP/native.log" || { echo "exec-truncate: fails natively"; status=1; }
tar -C "$TMP" -cf - exec-truncate | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
rc=0
timeout -k 3 60 "$ISH_BIN" -f "$ROOTFS" /tmp/exec-truncate /tmp > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
cat "$TMP/guest.log"
if [ "$rc" != 0 ] || ! grep -qx exec-truncate-ok "$TMP/guest.log"; then
    echo "exec-truncate: FAILED in the guest (exit $rc)"
    status=1
fi
[ "$status" = 0 ] && echo exec-truncate-gate-ok
exit "$status"
