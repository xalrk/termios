#!/usr/bin/env bash
# /proc/PID/status, /proc/PID/mountinfo and /proc/mounts: the checks run
# natively first, to show they hold on Linux, then in the guest.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/proc-status.c" -o "$TMP/proc-status"
timeout -k 3 "$TIMEOUT_S" "$TMP/proc-status" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; echo "proc-status: fails natively"; exit 1; }
tar -C "$TMP" -cf - proc-status | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/proc-status > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx proc-status-ok "$TMP/guest.log"; then
    echo "proc-status: FAILED in the guest (exit $status; 124 is the timeout)"
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/cat /proc/self/status /proc/self/mountinfo /proc/mounts || true
    exit 1
fi
