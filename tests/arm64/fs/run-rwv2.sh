#!/usr/bin/env bash
# preadv2/pwritev2 offset handling natively and under the emulator, compared
# byte for byte.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/rwv2.c" -o "$TMP/rwv2"
timeout -k 3 "$TIMEOUT_S" "$TMP/rwv2" > "$TMP/native.log"
grep -qx rwv2-done "$TMP/native.log"
tar -C "$TMP" -cf - rwv2 | timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/rwv2 > "$TMP/guest.log" 2> "$TMP/guest.err" || true
if ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    diff "$TMP/native.log" "$TMP/guest.log" || true
    exit 1
fi
echo rwv2-gate-ok
