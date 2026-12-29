#!/usr/bin/env bash
# Thread creation and exit while other threads spin in user code, built
# against glibc and, when musl-gcc is installed, musl. Each build runs natively
# first, then in the guest on a disposable realfs root; a guest run that does
# not finish within TIMEOUT_S seconds is the hang this test is for.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
TIMEOUT_S=${TIMEOUT_S:-90}
ROUNDS=${ROUNDS:-3}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
ROOT="$TMP/root"
mkdir -p "$ROOT/tmp" "$ROOT/proc"
lanes=(glibc)
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/thread-churn.c" -o "$ROOT/thread-churn-glibc"
if command -v musl-gcc > /dev/null; then
    musl-gcc -O2 -static -pthread -Wall -Wextra -Werror "$HERE/thread-churn.c" -o "$ROOT/thread-churn-musl"
    lanes+=(musl)
else
    echo "note: no musl-gcc; the musl build did not run"
fi
failed=0
for lane in "${lanes[@]}"; do
    bin="thread-churn-$lane"
    timeout -k 3 20 "$ROOT/$bin" > "$TMP/$lane-native.log" 2> "$TMP/$lane-native.err"
    for round in $(seq 1 "$ROUNDS"); do
        status=0
        start=$(date +%s%N)
        timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -r "$ROOT" "/$bin" > "$TMP/$lane-guest.log" 2> "$TMP/$lane-guest.err" || status=$?
        ms=$(( ($(date +%s%N) - start) / 1000000 ))
        if [ "$status" != 0 ] || ! cmp -s "$TMP/$lane-native.log" "$TMP/$lane-guest.log"; then
            echo "FAIL $lane round $round (exit $status, $ms ms; 124 is the timeout)"
            cat "$TMP/$lane-guest.log" "$TMP/$lane-guest.err"
            failed=1
        else
            echo "ok   $lane round $round ($ms ms; $(cat "$TMP/$lane-guest.err"))"
        fi
    done
done
# For comparison only: the same churn without spinners.
for lane in "${lanes[@]}"; do
    timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -r "$ROOT" "/thread-churn-$lane" 0 1000 > /dev/null 2> "$TMP/$lane-alone.err" || true
    echo "info $lane without spinners: $(cat "$TMP/$lane-alone.err")"
done
# Where the time of a glibc thread goes: the longest pauses between system
# calls in a traced run of a few threads.
ISH_SYSTRACE=1 timeout -k 3 60 "$ISH_BIN" -r "$ROOT" /thread-churn-glibc 0 5 > /dev/null 2> "$TMP/trace.err" || true
awk '/^\[sc\]/ { t = $2 + 0; if (prev != "" && t - pt > 0.005) printf "info pause %.1f ms\n  after  %s\n  before %s\n", (t - pt) * 1000, prev, $0; pt = t; prev = $0 }' \
    "$TMP/trace.err" | head -n 60
if [ "$failed" != 0 ]; then
    echo 'thread-churn: FAILED'
    exit 1
fi
echo thread-churn-ok
