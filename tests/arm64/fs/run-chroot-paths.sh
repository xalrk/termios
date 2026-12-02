#!/usr/bin/env bash
# Paths seen inside a chroot (tests/arm64/fs/chroot-paths.c): natively when
# sudo works without a password, then in the guest, which runs as root.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -rf /tmp/chroot-paths /tmp/chroot-paths.root > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then sudo -n rm -rf "$TMP" 2> /dev/null || rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/chroot-paths.c" -o "$TMP/chroot-paths" || exit 1
status=0
if sudo -n true 2> /dev/null; then
    sudo -n timeout -k 3 30 "$TMP/chroot-paths" "$TMP/native-root" > "$TMP/native.log" 2>&1 || true
    cat "$TMP/native.log"
    grep -qx chroot-paths-ok "$TMP/native.log" || { echo "chroot-paths: fails natively"; status=1; }
else
    echo "chroot-paths: no password-less sudo, native run skipped"
fi
tar -C "$TMP" -cf - chroot-paths | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
rc=0
timeout -k 3 60 "$ISH_BIN" -f "$ROOTFS" /tmp/chroot-paths /tmp/chroot-paths.root > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
cat "$TMP/guest.log"
if [ "$rc" != 0 ] || ! grep -qx chroot-paths-ok "$TMP/guest.log"; then
    echo "chroot-paths: FAILED in the guest (exit $rc)"
    status=1
fi
[ "$status" = 0 ] && echo chroot-paths-gate-ok
exit "$status"
