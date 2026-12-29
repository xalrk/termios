#!/usr/bin/env bash
# Runs the integer data-processing instructions of sweep.c natively and in the
# guest and compares the results.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT/alpine-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-300}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
test "$(uname -m)" = aarch64
test -x "$ISH_BIN"; test -d "$ROOTFS"

"$CC" -O2 -static -Wall -Wextra -Werror "$HERE/sweep.c" -o "$TMP/int-sweep"
timeout -k 5 "$TIMEOUT_S" "$TMP/int-sweep" > "$TMP/native.txt"
timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -c \
    'cat > /tmp/int-sweep && chmod +x /tmp/int-sweep' < "$TMP/int-sweep"
timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/int-sweep > "$TMP/guest.txt"
echo "int-sweep: $(wc -l < "$TMP/native.txt") encodings, $(wc -l < "$TMP/guest.txt") in the guest"
if ! cmp -s "$TMP/native.txt" "$TMP/guest.txt"; then
    echo "different results (native | guest): $(paste -d'|' "$TMP/native.txt" "$TMP/guest.txt" | awk -F'|' '$1 != $2' | wc -l)"
    paste -d'|' "$TMP/native.txt" "$TMP/guest.txt" | awk -F'|' '$1 != $2' | head -n 60
    exit 1
fi
echo 'int-sweep-gate-ok'
