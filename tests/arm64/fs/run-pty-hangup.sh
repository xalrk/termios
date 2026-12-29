#!/usr/bin/env bash
# Hang-up of either side of a pseudo-terminal. The checks run natively first,
# to show they hold on Linux, then in the guest.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-90}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/pty-hangup.c" -o "$TMP/pty-hangup"
# setsid: the program's own session leader must not be the runner's.
if ! timeout -k 3 60 setsid "$TMP/pty-hangup" < /dev/null > "$TMP/native.log" 2>&1; then
    cat "$TMP/native.log"
    echo "pty-hangup: fails natively"
    exit 1
fi
tar -C "$TMP" -cf - pty-hangup | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/pty-hangup < /dev/null > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx pty-hangup-ok "$TMP/guest.log"; then
    echo "pty-hangup: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
