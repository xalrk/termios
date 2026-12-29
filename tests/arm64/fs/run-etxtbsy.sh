#!/usr/bin/env bash
# A running program's file opened for writing or truncated
# (tests/arm64/fs/etxtbsy.c): ETXTBSY natively and in the guest.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/etxtbsy /tmp/etxtbsy-victim /tmp/etxtbsy-other > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/etxtbsy.c" -o "$TMP/etxtbsy" || exit 1
status=0
mkdir -p "$TMP/native"
timeout -k 3 30 "$TMP/etxtbsy" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx etxtbsy-ok "$TMP/native.log" || { echo "etxtbsy: fails natively"; status=1; }
tar -C "$TMP" -cf - etxtbsy | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
rc=0
timeout -k 3 60 "$ISH_BIN" -f "$ROOTFS" /tmp/etxtbsy /tmp > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
cat "$TMP/guest.log"
if [ "$rc" != 0 ] || ! grep -qx etxtbsy-ok "$TMP/guest.log"; then
    echo "etxtbsy: FAILED in the guest (exit $rc)"
    status=1
fi
[ "$status" = 0 ] && echo etxtbsy-gate-ok
exit "$status"
