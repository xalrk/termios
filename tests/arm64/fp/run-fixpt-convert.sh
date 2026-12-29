#!/usr/bin/env bash
# Runs the fixed-point SIMD conversion fixture natively and under the
# interpreter and compares the two outputs byte for byte.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/alpine-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-300}"
GUEST_WORK="/tmp/arm64-fixpt-convert"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi

test "$(uname -m)" = aarch64 || { echo "native ARM64 host required" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

"$CC" -O2 -static -Wall -Wextra -Werror "$SCRIPT_DIR/fixpt-convert.c" -o "$TMP/fixpt-convert"
timeout -k 5 "$TIMEOUT_S" "$TMP/fixpt-convert" > "$TMP/native.log"
tail -n 1 "$TMP/native.log" | grep -q '^fixpt-convert-done '

tar -C "$TMP" -cf - fixpt-convert | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"
timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/fixpt-convert" > "$TMP/guest.log" 2> "$TMP/guest.err" || true

if ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    diff -u "$TMP/native.log" "$TMP/guest.log" | head -n 200
    echo "--- guest stderr" >&2
    head -n 40 "$TMP/guest.err" >&2
    echo "fixpt-convert: guest output differs from native" >&2
    exit 1
fi
echo "fixpt-convert-gate-ok: $(tail -n 1 "$TMP/native.log")"
