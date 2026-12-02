#!/usr/bin/env bash
# poll() readiness of each kind of descriptor, at once and while waiting,
# compared line by line with native Linux.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/poll-kinds.c" -o "$TMP/poll-kinds"
timeout -k 3 "$TIMEOUT_S" "$TMP/poll-kinds" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; echo "poll-kinds: fails natively"; exit 1; }
tar -C "$TMP" -cf - poll-kinds | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/poll-kinds > "$TMP/guest.log" 2>&1 || status=$?
grep -v '^GUEST_SHUTDOWN: ' "$TMP/guest.log" > "$TMP/guest.cmp" || true
if [ "$status" != 0 ] || ! diff -u "$TMP/native.log" "$TMP/guest.cmp"; then
    echo "poll-kinds: the guest differs from native Linux (exit $status; 124 is the timeout)"
    exit 1
fi
echo "poll-kinds: guest matches native Linux ($(wc -l < "$TMP/native.log") lines)"
