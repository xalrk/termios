#!/usr/bin/env bash
# Truncating a mapped file while other threads run atomics, exclusive pairs,
# structure accesses and accesses across a page on it
# (tests/arm64/memory/truncate-race.c): natively once, then RACE_RUNS times
# in the guest with the host's atomics and RACE_RUNS times with exclusive
# pairs (ISH_HOST_ATOMICS=llsc). Every guest run must finish; the summary
# line counts the runs that ended the emulator.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
ROUNDS=${RACE_ROUNDS:-20000}
RUNS=${RACE_RUNS:-3}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/truncate-race /tmp/truncate-race-file > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -march=armv8.1-a -Wall -Wextra -Werror \
    "$HERE/truncate-race.c" -o "$TMP/truncate-race" || exit 1
status=0
mkdir -p "$TMP/native"
echo "== native"
timeout -k 3 120 "$TMP/truncate-race" "$TMP/native" "$ROUNDS" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -q '^truncate-race-ok' "$TMP/native.log" || { echo "truncate-race: fails natively"; status=1; }
tar -C "$TMP" -cf - truncate-race | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
runs=0 died=0
for atomics in host llsc; do
    for run in $(seq "$RUNS"); do
        echo "== guest, $atomics atomics, run $run"
        rc=0
        ISH_HOST_ATOMICS=${atomics#host} \
            timeout -k 3 600 "$ISH_BIN" -f "$ROOTFS" /tmp/truncate-race /tmp "$ROUNDS" > "$TMP/guest.log" 2>&1 < /dev/null || rc=$?
        tail -n 20 "$TMP/guest.log"
        runs=$((runs + 1))
        if [ "$rc" != 0 ] || ! grep -q '^truncate-race-ok' "$TMP/guest.log"; then
            echo "truncate-race: the emulator did not finish (exit $rc)"
            died=$((died + 1))
            status=1
        fi
    done
done
echo "truncate-race: $died of $runs guest runs ended the emulator"
[ "$status" = 0 ] && echo truncate-race-gate-ok
exit "$status"
