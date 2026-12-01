#!/usr/bin/env bash
# Runs the lazy reservation stress fixture natively once, then ROUNDS times in
# the guest with ISH_TRACE_FAULTS=1, and reports every round that did not end
# with the fixture's ok line. Then runs the anonymous page cap probe once
# natively and once in the guest and prints both outcomes (informational).
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

# musl, like the Alpine guest and the program in the original report. A
# static glibc build with threads faults at start-up in the guest, a separate
# defect.
STRESS_CC="${STRESS_CC:-musl-gcc}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/alpine-arm64-fakefs}"
ROUNDS="${ROUNDS:-20}"
ROUND_SECONDS="${ROUND_SECONDS:-15}"
GUEST_WORK="/tmp/arm64-lazy-stress"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi

test "$(uname -m)" = aarch64 || { echo "native ARM64 host required" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

set -e
"$STRESS_CC" -O2 -static -pthread -Wall -Wextra -Werror "$SCRIPT_DIR/lazy-reservation-stress.c" -o "$TMP/lazy-stress"
timeout -k 5 120 "$TMP/lazy-stress" 5 | tee "$TMP/native.log"
grep -q '^lazy-stress-ok ' "$TMP/native.log"
tar -C "$TMP" -cf - lazy-stress | timeout -k 5 120 "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"
set +e

# Largest number of host mappings of the emulator process seen in a round.
watch_maps() {
    local pid=$1 max=0 n
    while kill -0 "$pid" 2>/dev/null; do
        n=$(wc -l < "/proc/$pid/maps" 2>/dev/null) || n=0
        [ "${n:-0}" -gt "$max" ] && max=$n
        sleep 0.5
    done
    echo "$max"
}

failed=0
for round in $(seq 1 "$ROUNDS"); do
    log="$TMP/round-$round.log"
    env ISH_TRACE_FAULTS=1 timeout -k 5 $((ROUND_SECONDS * 20 + 60)) \
        "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/lazy-stress" "$ROUND_SECONDS" > "$log" 2>&1 &
    pid=$!
    maps=$(watch_maps "$pid")
    wait "$pid"
    status=$?
    if grep -q '^lazy-stress-ok ' "$log"; then
        echo "round $round: ok status=$status host_maps_max=$maps $(grep '^lazy-stress-ok ' "$log")"
    else
        failed=$((failed + 1))
        echo "round $round: FAILED status=$status host_maps_max=$maps"
        grep -E 'LAZYDIAG|page fault on|lazy-stress-fail|GUEST_FATAL|insn=' "$log" | head -n 40
        tail -n 20 "$log"
    fi
done

echo "--- anonymous page cap probe"
timeout -k 5 120 "$TMP/lazy-stress" cap > "$TMP/cap-native.log" 2>&1
echo "native: status=$? $(tail -n 1 "$TMP/cap-native.log")"
env ISH_TRACE_FAULTS=1 timeout -k 5 600 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/lazy-stress" cap > "$TMP/cap-guest.log" 2>&1
cap_status=$?
echo "guest: status=$cap_status"
grep -E 'ANONCAP|LAZYDIAG|page fault on|lazy-stress' "$TMP/cap-guest.log" | head -n 20
# Expected failure: the emulator charges untouched ordinary anonymous memory
# against ANON_MMAP_LIMIT_PAGES, so the lazy write faults where Linux succeeds.
if grep -q '^lazy-stress-cap-ok' "$TMP/cap-guest.log"; then
    echo "cap probe: UNEXPECTED PASS (the accounting defect looks fixed; make this probe a gate)"
else
    echo "cap probe: expected failure (untouched anonymous memory is charged at map time)"
fi

echo "lazy-reservation-stress: $failed of $ROUNDS rounds failed"
[ "$failed" -eq 0 ]
