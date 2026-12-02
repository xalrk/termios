#!/usr/bin/env bash
# Build tests/arm64/codepatch/code-patch.c and code-patch-mt.c as static
# AArch64 binaries, run them natively as the oracle, then several times in the
# guest. TESTS selects the programs (default: both). REQUIRE_NATIVE=1 (for a
# -Djit=true build) also requires each guest run to report emitted native
# blocks and tells the programs that unflushed writes are not tracked there.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"
CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/debian-arm64-fakefs}"
TIMEOUT_S="${TIMEOUT_S:-180}"
RUNS="${RUNS:-4}"
TESTS="${TESTS:-code-patch code-patch-mt}"
HOST_TMP="$(mktemp -d)"
trap 'rm -rf "$HOST_TMP"' EXIT
test "$(uname -m)" = aarch64
for t in $TESTS; do
    "$CC" -O2 -static -pthread -Wall -Wextra -Werror "$SCRIPT_DIR/$t.c" -o "$HOST_TMP/$t"
    timeout -k 5 "$TIMEOUT_S" "$HOST_TMP/$t" --host | tee "$HOST_TMP/native.out" | grep -qx "$t-ok" ||
        { cat "$HOST_TMP/native.out"; echo "$t fails natively" >&2; exit 1; }
done
# shellcheck disable=SC2086
tar -C "$HOST_TMP" -cf - $TESTS |
    timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
native_args=()
if [ "${REQUIRE_NATIVE:-0}" = 1 ]; then
    export ISH_JIT_STATS=1
    native_args=(--native)
fi
# Cases that need pages placed at chosen filter slots skip when they cannot
# place them; a case that skipped in every run has not been tested.
declare -A slot_skips=()
for run in $(seq "$RUNS"); do
    for t in $TESTS; do
        if [ "$t" = code-patch ]; then
            args=("${ITERATIONS:-20000}" $(( run % 2 == 1 ? 2 : 4 )))
        else
            # More executing threads than the runner has CPUs on odd runs.
            args=("${MT_ITERATIONS:-3000}" $(( run % 2 == 1 ? 6 : 3 )))
        fi
        if ! timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" "/tmp/$t" "${args[@]}" "${native_args[@]}" \
                >"$HOST_TMP/guest.out" 2>&1 ||
                ! grep -qx "$t-ok" "$HOST_TMP/guest.out"; then
            cat "$HOST_TMP/guest.out"
            echo "$t failed in the guest, run $run" >&2
            exit 1
        fi
        cat "$HOST_TMP/guest.out"
        if [ "${REQUIRE_NATIVE:-0}" = 1 ] &&
                ! grep -Eq 'JIT\([^)]*\): blocks [1-9]' "$HOST_TMP/guest.out"; then
            echo "$t: no native blocks were emitted in run $run" >&2
            exit 1
        fi
        if grep -q 'SKIP .*filter slots' "$HOST_TMP/guest.out"; then
            slot_skips[$t]=$(( ${slot_skips[$t]:-0} + 1 ))
        fi
    done
done
for t in $TESTS; do
    if [ "${slot_skips[$t]:-0}" -eq "$RUNS" ]; then
        echo "$t: the filter-slot cases skipped in every run" >&2
        exit 1
    fi
done
echo code-patch-gate-ok
