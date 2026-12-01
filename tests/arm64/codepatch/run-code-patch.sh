#!/usr/bin/env bash
# Build tests/arm64/codepatch/code-patch.c as a static AArch64 binary, run it
# natively as the oracle, then several times in the guest.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/debian-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-180}"
RUNS="${RUNS:-4}"
HOST_TMP="$(mktemp -d)"
trap 'rm -rf "$HOST_TMP"' EXIT
test "$(uname -m)" = aarch64
"$CC" -O2 -static -pthread -Wall -Wextra -Werror "$SCRIPT_DIR/code-patch.c" -o "$HOST_TMP/code-patch"
timeout -k 5 "$TIMEOUT_S" "$HOST_TMP/code-patch" | tee "$HOST_TMP/native.out" | grep -qx code-patch-ok ||
    { cat "$HOST_TMP/native.out"; echo "code-patch fails natively" >&2; exit 1; }
tar -C "$HOST_TMP" -cf - code-patch |
    timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
for run in $(seq "$RUNS"); do
    executors=$(( run % 2 == 1 ? 2 : 4 ))
    if ! timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /tmp/code-patch "${ITERATIONS:-20000}" "$executors" \
            >"$HOST_TMP/guest.out" 2>&1 ||
            ! grep -qx code-patch-ok "$HOST_TMP/guest.out"; then
        cat "$HOST_TMP/guest.out"
        echo "code-patch failed in the guest, run $run" >&2
        exit 1
    fi
    cat "$HOST_TMP/guest.out"
done
echo code-patch-gate-ok
