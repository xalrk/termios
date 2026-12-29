#!/usr/bin/env bash
# uname -r, /proc/version and /proc/sys/kernel agree, and the release names
# Termios. The checks run natively first (without the suffix) to show the
# agreement holds on Linux.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/uname-release.c" -o "$TMP/uname-release"
timeout -k 3 "$TIMEOUT_S" "$TMP/uname-release" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; echo "uname-release: fails natively"; exit 1; }
tar -C "$TMP" -cf - uname-release | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/uname-release -termios > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
guest_r=$(timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/uname -r 2>&1 || true)
echo "guest uname -r: $guest_r"
if [ "$status" != 0 ] || ! grep -qx uname-release-ok "$TMP/guest.log"; then
    echo "uname-release: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
