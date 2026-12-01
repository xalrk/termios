#!/usr/bin/env bash
# Runs the open-unlink race test many times, natively and in the guest, and
# prints the pass count and the worst churn and lookup figures of each lane.
# Usage: ISH_BIN=... ROOTFS=... repeat-open-unlink.sh N [older-open-unlink.c]
# With a second argument that source is run the same way, for comparison.
# NATIVE_N sets the native run count (default N; native runs are cheap).
# SOLO passes the current test that many uncontended churn cycles to time first.
# Exits 1 when any run of the current test failed.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CC="${CC:-clang}"
TIMEOUT_S="${TIMEOUT_S:-120}"
N="${1:?usage: repeat-open-unlink.sh N [older-open-unlink.c]}"
BASELINE="${2:-}"
NATIVE_N="${NATIVE_N:-$N}"
SOLO="${SOLO:-0}"
test "$N" -gt 0; test "$NATIVE_N" -gt 0
test -x "$ISH_BIN"; test -d "$ROOTFS"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"$CC" -O2 -static "$HERE/open-unlink.c" -o "$TMP/open-unlink"
progs=(open-unlink)
if [ -n "$BASELINE" ]; then
    "$CC" -O2 -static "$BASELINE" -o "$TMP/open-unlink-baseline"
    progs+=(open-unlink-baseline)
fi
tar -C "$TMP" -cf - "${progs[@]}" |
    timeout "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -c \
        'mkdir -p /tmp/open-unlink-repeat && tar -xf - -C /tmp/open-unlink-repeat'

# lane label count, then the command; prints "<label>: P/N passed" and worst figures.
lane() {
    local label=$1 count=$2; shift 2
    local pass=0 shown=0 start=$SECONDS
    : > "$TMP/$label.stats"
    for i in $(seq "$count"); do
        if timeout -k 5 "$TIMEOUT_S" "$@" > "$TMP/run.log" 2>&1 &&
                grep -Fq '8/8 workers clean' "$TMP/run.log"; then
            pass=$((pass + 1))
        elif [ "$shown" -lt 3 ]; then
            shown=$((shown + 1))
            echo "--- $label run $i failed:"
            cat "$TMP/run.log"
        fi
        grep '^open-unlink-stats:' "$TMP/run.log" >> "$TMP/$label.stats" || true
    done
    echo "$label: $pass/$count passed in $((SECONDS - start)) s"
    passed_all=$((pass == count))
    # Worst value of each figure over all runs (lists: worst worker).
    tr ' ' '\n' < "$TMP/$label.stats" | awk -F= '
        NF == 2 { n = split($2, v, ","); for (i = 1; i <= n; i++) {
            x = v[i] + 0; if (!($1 in max) || x > max[$1]) max[$1] = x
            if (!($1 in min) || x < min[$1]) min[$1] = x } }
        END { for (k in max) printf "  %s: max %d, min %d\n", k, max[k], min[k] }' | sort
}
status=0
lane native "$NATIVE_N" "$TMP/open-unlink" "$SOLO"; [ "$passed_all" = 1 ] || status=1
lane guest "$N" "$ISH_BIN" -f "$ROOTFS" /tmp/open-unlink-repeat/open-unlink "$SOLO"; [ "$passed_all" = 1 ] || status=1
if [ -n "$BASELINE" ]; then
    lane native-baseline "$NATIVE_N" "$TMP/open-unlink-baseline"
    lane guest-baseline "$N" "$ISH_BIN" -f "$ROOTFS" /tmp/open-unlink-repeat/open-unlink-baseline
fi
exit "$status"
