#!/usr/bin/env bash
# tmpfs operations in the guest, compared line by line with native Linux.
# The native run needs password-less sudo (mount); without it only the
# guest's own checks apply.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    if [ -d "$TMP/native-base/tmpfs-ops-mnt" ] && sudo -n true 2> /dev/null; then
        sudo -n umount -l "$TMP/native-base/tmpfs-ops-mnt" 2> /dev/null || true
    fi
    if [ -z "${EVIDENCE_DIR:-}" ]; then sudo -n rm -rf "$TMP" 2> /dev/null || rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/tmpfs-ops.c" -o "$TMP/tmpfs-ops"
native=0
if sudo -n true 2> /dev/null; then
    mkdir -p "$TMP/native-base"
    if ! sudo -n timeout -k 3 60 "$TMP/tmpfs-ops" "$TMP/native-base" > "$TMP/native.log" 2>&1; then
        cat "$TMP/native.log"
        echo "tmpfs-ops: fails natively"
        exit 1
    fi
    native=1
else
    echo "note: no password-less sudo; the native run was skipped"
fi
tar -C "$TMP" -cf - tmpfs-ops | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/tmpfs-ops /tmp > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx tmpfs-ops-done "$TMP/guest.log"; then
    echo "tmpfs-ops: FAILED in the guest (exit $status; 124 is the timeout)"
    status=1
fi
if [ "$native" = 1 ]; then
    grep -v '^GUEST_SHUTDOWN: ' "$TMP/guest.log" > "$TMP/guest.cmp" || true
    if ! diff -u "$TMP/native.log" "$TMP/guest.cmp" > "$TMP/diff.txt"; then
        echo "tmpfs-ops: the guest differs from native Linux:"
        cat "$TMP/diff.txt"
        status=1
    else
        echo "tmpfs-ops: guest transcript matches native Linux ($(wc -l < "$TMP/native.log") lines)"
    fi
fi
exit "$status"
