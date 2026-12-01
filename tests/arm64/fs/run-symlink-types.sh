#!/usr/bin/env bash
# Symbolic links and special files as getdents64, stat and open report them,
# in the guest's fakefs against the runner's own kernel.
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
status=0
timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /tmp/symlink-types /tmp > "$TMP/guest.log" 2>&1 || status=$?
if [ "$status" != 0 ] || ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    echo "symlink-types: guest differs from native (exit $status)"
    diff -u "$TMP/native.log" "$TMP/guest.log" || true
    exit 1
fi
cat "$TMP/guest.log"
echo symlink-types-ok
