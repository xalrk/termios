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

status=0
for mode in null-file file-file pipe-file null-null matrix; do
    native_rc=0; guest_rc=0
    run native "$mode" || native_rc=$?
    run guest "$mode" || guest_rc=$?
    if [ "$native_rc" -ne 0 ] || ! grep -qx "stdio-poll-ok $mode" "$TMP/native-$mode.out"; then
        echo "native oracle failed for $mode (exit $native_rc):"; cat "$TMP/native-$mode.out"; status=1; continue
    fi
    if [ "$guest_rc" -ne 0 ] || ! cmp -s "$TMP/native-$mode.out" "$TMP/guest-$mode.out"; then
        echo "guest differs for $mode (exit $guest_rc):"
        diff "$TMP/native-$mode.out" "$TMP/guest-$mode.out" || true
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
