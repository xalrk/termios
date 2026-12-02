#!/usr/bin/env bash
# A zombie in /proc: natively first, to show the checks hold on Linux, then
# in the guest; the two reports must match.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/proc-zombie.c" -o "$TMP/proc-zombie"
timeout -k 3 "$TIMEOUT_S" "$TMP/proc-zombie" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; echo "proc-zombie: fails natively"; exit 1; }
tar -C "$TMP" -cf - proc-zombie | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/proc-zombie > "$TMP/guest.log" 2>&1 || status=$?
grep -v '^GUEST_SHUTDOWN: ' "$TMP/guest.log" > "$TMP/guest.cmp" || true
if [ "$status" != 0 ] || ! diff -u "$TMP/native.log" "$TMP/guest.cmp"; then
    echo "proc-zombie: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
echo "proc-zombie: guest matches native Linux"
