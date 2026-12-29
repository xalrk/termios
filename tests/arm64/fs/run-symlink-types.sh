#!/usr/bin/env bash
# Symbolic links and special files as getdents64, stat and open report them,
# in the guest's fakefs and on a realfs root, against the runner's own kernel.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/symlink-types.c" -o "$TMP/symlink-types"
mkdir -p "$TMP/native-base"
timeout -k 3 20 "$TMP/symlink-types" "$TMP/native-base" > "$TMP/native.log" 2>&1
grep -qx symlink-types-done "$TMP/native.log"
tar -C "$TMP" -cf - symlink-types | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
# The same on a realfs root: the runner's own directories, links and FIFOs.
# Its O_PATH rows match only because realfs_open passes O_PATH on to a Linux
# host, which opens a link itself; Darwin has no O_PATH, so they say nothing
# about a realfs mount on the device. The fakefs lane does not depend on it.
mkdir -p "$TMP/realfs-root/tmp" "$TMP/realfs-root/proc"
cp "$TMP/symlink-types" "$TMP/realfs-root/symlink-types"
failed=0
for lane in fakefs realfs; do
    status=0
    if [ "$lane" = fakefs ]; then
        timeout -k 3 30 "$ISH_BIN" -f "$ROOTFS" /tmp/symlink-types /tmp > "$TMP/guest.log" 2>&1 || status=$?
    else
        timeout -k 3 30 "$ISH_BIN" -r "$TMP/realfs-root" /symlink-types /tmp > "$TMP/guest.log" 2>&1 || status=$?
    fi
    if [ "$status" != 0 ] || ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
        echo "symlink-types: $lane guest differs from native (exit $status)"
        diff -u "$TMP/native.log" "$TMP/guest.log" || true
        failed=1
    else
        echo "symlink-types: $lane guest matches native"
    fi
done
# A shared folder: its mount point is a host link that the guest sees as a
# directory. Walkers that trust d_type must descend into it.
mkdir -p "$TMP/share/sub"
echo inner > "$TMP/share/sub/inner.txt"
echo top > "$TMP/share/top.txt"
walk=$(ISH_BIND_MOUNTS="/root/core-fixes-share=$TMP/share" timeout -k 3 30 "$ISH_BIN" -f "$ROOTFS" /bin/sh -c \
    'find /root -name inner.txt; find /root -maxdepth 1 -name core-fixes-share -type d; ls -l /root | grep core-fixes-share | cut -c1' 2>&1) || true
expected='/root/core-fixes-share/sub/inner.txt
/root/core-fixes-share
d'
if [ "$walk" != "$expected" ]; then
    echo "symlink-types: walking a shared folder differs"
    printf 'expected:\n%s\ngot:\n%s\n' "$expected" "$walk"
    failed=1
else
    echo "symlink-types: shared folder walked as a directory"
fi
[ "$failed" = 0 ] || exit 1
cat "$TMP/guest.log"
echo symlink-types-ok
