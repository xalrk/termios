#!/usr/bin/env bash
# Inherited stdio that is a regular file or /dev/null must poll ready, as on
# Linux, and every descriptor kind must give Linux results through poll,
# ppoll, select, pselect and epoll (the "matrix" mode). Runs stdio-poll
# natively and under the emulator with the same redirections and compares the
# reports byte for byte.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-60}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/stdio-poll.c" -o "$TMP/stdio-poll"
tar -C "$TMP" -cf - stdio-poll | timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
printf 'input\n' > "$TMP/input.txt"

# run SIDE MODE: stdio for MODE is set up identically for both sides.
run() {
    local side=$1 mode=$2 out="$TMP/$1-$2.out" err="$TMP/$1-$2.err"
    local cmd=("$TMP/stdio-poll" "$mode")
    [ "$side" = guest ] && cmd=("$ISH_BIN" -f "$ROOTFS" /tmp/stdio-poll "$mode")
    case "$mode" in
        null-file) timeout -k 3 "$TIMEOUT_S" "${cmd[@]}" </dev/null >"$out" 2>"$err" ;;
        file-file) timeout -k 3 "$TIMEOUT_S" "${cmd[@]}" <"$TMP/input.txt" >"$out" 2>"$err" ;;
        pipe-file) printf 'x\n' | timeout -k 3 "$TIMEOUT_S" "${cmd[@]}" >"$out" 2>"$err" ;;
        null-null) timeout -k 3 "$TIMEOUT_S" "${cmd[@]}" </dev/null >"$out" 2>/dev/null ;;
        matrix) timeout -k 3 "$TIMEOUT_S" "${cmd[@]}" </dev/null >"$out" 2>"$err" ;;
    esac
}

# Expected differences in the matrix: Linux reports these ready, the emulator
# does not model their readiness yet and must report them never ready (not
# always ready, which made programs spin): a signalfd with a signal pending,
# a message queue (Linux: an empty queue is writable) and an epoll
# descriptor with a ready member. Their rows are left out of the byte
# comparison; the guest's rows must show no readiness at all.
EXPECTED_DIFF='^(signalfd-1|mqueue|epoll-1) '
NEVER_READY=' (ret=0( 0)*|ret=0 waited=yes|ret=0 r=0 w=0|ret=0 r=0|add=0 n=0 events=0)$'

# check_expected_diff: split the matrix reports and check the guest rows.
check_expected_diff() {
    local side
    for side in native guest; do
        grep -Ev "$EXPECTED_DIFF" "$TMP/$side-matrix.out" > "$TMP/$side-matrix.cmp" || true
        grep -E "$EXPECTED_DIFF" "$TMP/$side-matrix.out" > "$TMP/$side-matrix.diff" || true
    done
    local kinds native_rows guest_rows bad
    kinds=$(cut -d' ' -f1 "$TMP/native-matrix.diff" | sort -u | tr '\n' ' ')
    native_rows=$(wc -l < "$TMP/native-matrix.diff")
    guest_rows=$(wc -l < "$TMP/guest-matrix.diff")
    bad=$(grep -Ev "$NEVER_READY" "$TMP/guest-matrix.diff" || true)
    if [ "$native_rows" -eq 0 ] || [ "$native_rows" -ne "$guest_rows" ] || [ -n "$bad" ]; then
        echo "expected differences: guest rows not as documented:"
        diff "$TMP/native-matrix.diff" "$TMP/guest-matrix.diff" || true
        return 1
    fi
    echo "matrix: expected differences, never ready in the emulator: $kinds"
}

status=0
for mode in null-file file-file pipe-file null-null matrix; do
    native_rc=0; guest_rc=0
    run native "$mode" || native_rc=$?
    run guest "$mode" || guest_rc=$?
    if [ "$native_rc" -ne 0 ] || ! grep -qx "stdio-poll-ok $mode" "$TMP/native-$mode.out"; then
        echo "native oracle failed for $mode (exit $native_rc):"; cat "$TMP/native-$mode.out"; status=1; continue
    fi
    native_cmp="$TMP/native-$mode.out" guest_cmp="$TMP/guest-$mode.out"
    if [ "$mode" = matrix ]; then
        check_expected_diff || status=1
        native_cmp="$TMP/native-matrix.cmp" guest_cmp="$TMP/guest-matrix.cmp"
    fi
    if [ "$guest_rc" -ne 0 ] || ! cmp -s "$native_cmp" "$guest_cmp"; then
        echo "guest differs for $mode (exit $guest_rc):"
        diff "$native_cmp" "$guest_cmp" || true
        grep -v '^GUEST_SHUTDOWN: ' "$TMP/guest-$mode.err" || true
        status=1
        continue
    fi
    echo "$mode: $(tail -1 "$TMP/guest-$mode.out")"
done
# A shell `read` from procfs polls the file first (BusyBox ash).
start=$(date +%s%N)
timeout -k 3 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" /bin/sh -c \
    'i=0; while [ $i -lt 50 ]; do read u x </proc/uptime; i=$((i+1)); done; echo "$i reads"' \
    >"$TMP/proc-read.log" 2>&1 || true
echo "ash read </proc/uptime x50: $(( ($(date +%s%N) - start) / 1000000 )) ms, $(grep -o '[0-9]* reads' "$TMP/proc-read.log")"
grep -qx '50 reads' "$TMP/proc-read.log" || { echo "procfs read loop did not finish"; status=1; }
[ "$status" -eq 0 ] && echo stdio-poll-gate-ok
exit "$status"
