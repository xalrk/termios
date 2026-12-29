#!/usr/bin/env bash
# O_PATH descriptors in the guest's fakefs against the runner's own kernel.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/opath.c" -o "$TMP/opath"
mkdir -p "$TMP/native-base"
timeout -k 3 20 "$TMP/opath" "$TMP/native-base" > "$TMP/native.log" 2>&1
grep -qx opath-done "$TMP/native.log"
tar -C "$TMP" -cf - opath | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 30 "$ISH_BIN" -f "$ROOTFS" /tmp/opath /tmp > "$TMP/guest.log" 2>&1 || status=$?
timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/opath || true
if [ "$status" != 0 ] || ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    echo "opath: guest differs from native (exit $status)"
    diff -u "$TMP/native.log" "$TMP/guest.log" || true
    exit 1
fi
cat "$TMP/guest.log"
echo opath-ok
