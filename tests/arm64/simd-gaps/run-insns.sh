#!/usr/bin/env bash
# Runs the AdvSIMD instruction fixture (insns.S) natively and in the guest
# and compares Vd and FPSR for every entry and input set.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT/alpine-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-300}"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
test "$(uname -m)" = aarch64
test -x "$ISH_BIN"; test -d "$ROOTFS"
"$CC" -O2 -static -Wall -Wextra -Werror "$HERE/insns.c" "$HERE/insns.S" -o "$TMP/insns"
timeout -k 5 "$TIMEOUT_S" "$TMP/insns" > "$TMP/native.log"
tail -n 1 "$TMP/native.log" | grep -q '^simd-gaps-insns-done '
tar -C "$TMP" -cf - insns | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    'mkdir -p /tmp/simd-gaps && tar -xf - -C /tmp/simd-gaps'
timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/simd-gaps/insns > "$TMP/guest.log" 2> "$TMP/guest.err" || true
if ! cmp -s "$TMP/native.log" "$TMP/guest.log"; then
    diff -u "$TMP/native.log" "$TMP/guest.log" | head -n 60
    head -n 20 "$TMP/guest.err" >&2
    echo "simd-gaps: guest output differs from native" >&2
    exit 1
fi
echo "simd-gaps-insns-gate-ok: $(tail -n 1 "$TMP/native.log")"
