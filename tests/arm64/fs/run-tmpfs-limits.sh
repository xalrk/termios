#!/usr/bin/env bash
# tmpfs memory accounting in the guest (tests/arm64/fs/tmpfs-limits.c). Guest
# only: the checks read /proc/meminfo's Shmem, which other programs change
# on a host.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-300}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/tmpfs-limits || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/tmpfs-limits.c" -o "$TMP/tmpfs-limits"
tar -C "$TMP" -cf - tmpfs-limits | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/tmpfs-limits /tmp > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx tmpfs-limits-ok "$TMP/guest.log"; then
    echo "tmpfs-limits: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
