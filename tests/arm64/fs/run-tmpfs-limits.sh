#!/usr/bin/env bash
# tmpfs memory accounting in the guest (tests/arm64/fs/tmpfs-limits.c). Guest
# only: the checks read /proc/meminfo's Shmem, which other programs change
# on a host. With password-less sudo the mapping cases run again with the
# host's /tmp read-only and TMPDIR naming another directory, as an iOS app
# sees them: a mapped tmpfs file's host file must go to TMPDIR, and nothing
# may be left there.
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
if sudo -n true 2> /dev/null && command -v unshare > /dev/null && command -v setpriv > /dev/null; then
    hosttmp=$(mktemp -d "$(dirname "$ROOTFS")/tmpfs-limits-tmpdir.XXXXXX")
    status=0
    sudo -n unshare --mount sh -c 'mount -t tmpfs -o ro,size=1m none /tmp &&
        exec setpriv --reuid="$1" --regid="$2" --clear-groups env TMPDIR="$3" timeout -k 3 120 "$4" -f "$5" /tmp/tmpfs-limits map /tmp' \
        sh "$(id -u)" "$(id -g)" "$hosttmp" "$ISH_BIN" "$ROOTFS" > "$TMP/map.log" 2>&1 || status=$?
    cat "$TMP/map.log"
    left=$(ls -A "$hosttmp")
    rmdir "$hosttmp" 2> /dev/null || rm -rf "$hosttmp"
    if [ "$status" != 0 ] || ! grep -qx tmpfs-limits-ok "$TMP/map.log"; then
        echo "tmpfs-limits: mapping with a read-only /tmp FAILED (exit $status)"
        exit 1
    fi
    if [ -n "$left" ]; then
        echo "tmpfs-limits: files left in TMPDIR: $left"
        exit 1
    fi
else
    echo "note: no password-less sudo; the read-only /tmp run was skipped"
fi
