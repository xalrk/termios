#!/usr/bin/env bash
# Unmounting a tmpfs in the guest. The checks run natively first under sudo,
# when it is available without a password, to show they hold on Linux.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
# A native run that fails midway can leave tmpfs mounts behind.
cleanup() {
    if [ -d "$TMP/native-base" ] && sudo -n true 2> /dev/null; then
        awk -v base="$TMP/native-base/" 'index($2, base) == 1 { print $2 }' /proc/self/mounts | sort -r |
            while read -r point; do sudo -n umount -l "$point" 2> /dev/null || true; done
    fi
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/umount-tmpfs.c" -o "$TMP/umount-tmpfs"
if sudo -n true 2> /dev/null; then
    mkdir -p "$TMP/native-base"
    if ! sudo -n timeout -k 3 60 "$TMP/umount-tmpfs" "$TMP/native-base" > "$TMP/native.log" 2>&1; then
        cat "$TMP/native.log"
        echo "umount-tmpfs: fails natively"
        exit 1
    fi
else
    echo "note: no password-less sudo; the native run was skipped"
fi
tar -C "$TMP" -cf - umount-tmpfs | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/umount-tmpfs /tmp > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
if [ "$status" != 0 ] || ! grep -qx umount-tmpfs-ok "$TMP/guest.log"; then
    echo "umount-tmpfs: FAILED in the guest (exit $status; 124 is the timeout)"
    exit 1
fi
