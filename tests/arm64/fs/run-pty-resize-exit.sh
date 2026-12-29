#!/usr/bin/env bash
# Session leaders exiting while their pty is resized: the run must finish
# (natively first, then in the guest); the timeout is the deadlock watchdog.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/pty-resize-exit.c" -o "$TMP/pty-resize-exit"
timeout -k 3 60 setsid "$TMP/pty-resize-exit" 300 20 < /dev/null
tar -C "$TMP" -cf - pty-resize-exit | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/pty-resize-exit 300 60 < /dev/null > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx pty-resize-exit-ok "$TMP/guest.log"; then
    echo "pty-resize-exit: FAILED in the guest (exit $status; 124 is the timeout: a deadlock)"
    exit 1
fi
