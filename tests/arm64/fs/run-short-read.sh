#!/usr/bin/env bash
# Short reads write only the bytes read: natively first, to show the checks
# hold on Linux, then in the guest.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/short-read > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/short-read.c" -o "$TMP/short-read" -lutil
timeout -k 3 "$TIMEOUT_S" "$TMP/short-read" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; echo "short-read: fails natively"; exit 1; }
tar -C "$TMP" -cf - short-read | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/short-read > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx short-read-ok "$TMP/guest.log"; then
    echo "short-read: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
