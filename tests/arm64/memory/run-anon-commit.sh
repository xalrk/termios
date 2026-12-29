#!/usr/bin/env bash
# Anonymous page charging: runs tests/arm64/memory/anon-commit.c natively
# (contents and signals only) and in the guest (with exact counter checks),
# then the deterministic reproduction of the start-up crash: the `cap` probe
# of lazy-reservation-stress.c maps 3.75 GiB of ordinary anonymous memory
# without touching it and writes 512 MiB into a MAP_NORESERVE reservation.
# Linux runs it; charging pages at map time made the lazy writes fault.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../../.." && pwd)"

CC="${CC:-clang}"
ISH_BIN="${ISH_BIN:-$PROJECT_DIR/build-arm64-linux/ish}"
ROOTFS="${ROOTFS:-$PROJECT_DIR/debian-arm64-fakefs}"
STRESS_SECONDS="${STRESS_SECONDS:-8}"
STRESS_ROUNDS="${STRESS_ROUNDS:-2}"
GUEST_WORK="/tmp/arm64-anon-commit"
TMP="${EVIDENCE_DIR:-$(mktemp -d)}"
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi

test "$(uname -m)" = aarch64 || { echo "native ARM64 host required" >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
test -d "$ROOTFS" || { echo "missing rootfs: $ROOTFS" >&2; exit 1; }

set -e
# No stack probes: the stack case reads new stack pages without writing them.
"$CC" -O2 -static -pthread -Wall -Wextra -Werror -fno-stack-clash-protection \
    "$SCRIPT_DIR/anon-commit.c" -o "$TMP/anon-commit"
"$CC" -O2 -static -pthread -Wall -Wextra -Werror \
    "$SCRIPT_DIR/lazy-reservation-stress.c" -o "$TMP/lazy-stress"
tar -C "$TMP" -cf - anon-commit lazy-stress | timeout -k 5 120 "$ISH_BIN" -f "$ROOTFS" /bin/sh -ec \
    "rm -rf '$GUEST_WORK' && mkdir -p '$GUEST_WORK' && tar -xf - -C '$GUEST_WORK'"
set +e

failed=0
# run NAME MARKER TIMEOUT COMMAND...
run() {
    local name=$1 marker=$2 limit=$3 start=$SECONDS status
    shift 3
    timeout -k 5 "$limit" "$@" > "$TMP/$name.log" 2>&1
    status=$?
    if [ "$status" = 0 ] && grep -q "^$marker ok" "$TMP/$name.log"; then
        echo "$name: ok in $((SECONDS - start))s: $(grep "^$marker ok" "$TMP/$name.log")"
    else
        failed=$((failed + 1))
        echo "$name: FAILED status=$status in $((SECONDS - start))s"
        grep -E 'anon-commit|lazy-stress|SIGNAL|GUEST_FATAL|page fault|ANONCAP|LAZYDIAG|refused' "$TMP/$name.log" | head -n 40
        tail -n 10 "$TMP/$name.log"
    fi
}

# Native oracle: the same checks of contents and signals on the runner's
# own kernel (its counters are system-wide, so they are not compared).
for mode in accounting reserve; do
    run "native-$mode" "anon-commit-$mode" 300 env ANON_COMMIT_NATIVE=1 "$TMP/anon-commit" "$mode"
done
run native-stress anon-commit-stress 120 env ANON_COMMIT_NATIVE=1 "$TMP/anon-commit" stress 3

for mode in accounting reserve beyond-cap; do
    run "guest-$mode" "anon-commit-$mode" 900 "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/anon-commit" "$mode"
done
for round in $(seq 1 "$STRESS_ROUNDS"); do
    run "guest-stress-$round" anon-commit-stress $((STRESS_SECONDS * 20 + 300)) \
        "$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/anon-commit" stress "$STRESS_SECONDS"
done

# The crash reproduction, natively and in the guest.
for side in native guest; do
    if [ "$side" = native ]; then cmd=("$TMP/lazy-stress" cap); else cmd=("$ISH_BIN" -f "$ROOTFS" "$GUEST_WORK/lazy-stress" cap); fi
    start=$SECONDS
    timeout -k 5 600 env ISH_TRACE_FAULTS=1 "${cmd[@]}" > "$TMP/cap-$side.log" 2>&1
    status=$?
    if [ "$status" = 0 ] && grep -q '^lazy-stress-cap-ok' "$TMP/cap-$side.log"; then
        echo "crash-reproduction-$side: ok in $((SECONDS - start))s"
    else
        failed=$((failed + 1))
        echo "crash-reproduction-$side: FAILED status=$status"
        grep -E 'ANONCAP|LAZYDIAG|page fault on|lazy-stress|GUEST_FATAL' "$TMP/cap-$side.log" | head -n 20
    fi
done

echo "anon-commit: $failed failed"
[ "$failed" -eq 0 ]
