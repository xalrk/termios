#!/usr/bin/env bash
# Guest fixtures for kernel fixes ported from OpenMinis/ish-arm64 and
# ish-app/ish. Each static fixture runs natively first (the host kernel is the
# oracle), then under iSH on a disposable realfs root. A fixture passes when it
# exits 0 and prints its exact marker line.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$PROJECT/build-arm64-linux}"
ISH_BIN="${ISH_BIN:-$BUILD_DIR/ish}"
CC="${CC:-clang}"
TIMEOUT_S="${TIMEOUT_S:-60}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
test "$(uname -m)" = aarch64 || { echo 'native AArch64 oracle required' >&2; exit 1; }
test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
mkdir -p "$TMP/root/tmp" "$TMP/root/proc"
# iSH started with SIGUSR1 blocked, as inside an app that starts guest
# processes from a GCD worker thread.
"$CC" -O2 -Wall "$HERE/host_block_sigusr1.c" -o "$TMP/block-sigusr1"
failed=0

build() {
    local name=$1; shift
    "$CC" -O0 -static -Wall -pthread "$@" "$HERE/$name.c" -o "$TMP/root/$name"
}

# check <fixture> <marker line> [args...]
# With MAX_MS set, each lane must also finish within that many milliseconds.
# LANES may add guest-sigusr1-blocked to the default native and guest lanes.
check() {
    local name=$1 marker=$2; shift 2
    local lane status log start ms
    for lane in ${LANES:-native guest}; do
        log="$TMP/$name-$lane.log"
        local cmd=("$TMP/root/$name" "$@")
        case "$lane" in
            guest) cmd=("$ISH_BIN" -r "$TMP/root" "/$name" "$@") ;;
            guest-sigusr1-blocked) cmd=("$TMP/block-sigusr1" "$ISH_BIN" -r "$TMP/root" "/$name" "$@") ;;
        esac
        status=0
        start=$(date +%s%N)
        timeout -k 5 "$TIMEOUT_S" "${cmd[@]}" > "$log" 2>&1 || status=$?
        ms=$(( ($(date +%s%N) - start) / 1000000 ))
        if [ "$status" != 0 ] || ! grep -Fxq -- "$marker" "$log" ||
                { [ -n "${MAX_MS:-}" ] && [ "$ms" -ge "$MAX_MS" ]; }; then
            echo "FAIL $name ($lane, exit $status, ${ms} ms)"
            cat "$log"
            failed=1
        else
            echo "ok   $name ($lane, ${ms} ms)"
        fi
    done
}

build regress_futex_abs_clock
check regress_futex_abs_clock '0 failed'

build regress_fcntl_lock_noinode
check regress_fcntl_lock_noinode 'fcntl-lock-noinode: 0 failure(s)'

build regress_pipe_pollhup
check regress_pipe_pollhup 'pipe-pollhup: 0 failure(s)'

build regress_init_thread_exit
MAX_MS=2000 check regress_init_thread_exit 'init-thread-exit-ok'

build regress_posix_timer
for c in normal fork signo ids thread_id stale exit; do
    check regress_posix_timer "$c: 0 failure(s)" "$c"
done

build regress_kill_blocked
LANES='native guest guest-sigusr1-blocked' check regress_kill_blocked 'kill-blocked: 0 failure(s)'

build regress_unix_connect
check regress_unix_connect 'unix-connect: 0 failure(s)'

build regress_writer_starve
check regress_writer_starve 'writer-starve: 0 failure(s)'

build regress_signal_thread
check regress_signal_thread 'signal-thread: 0 failure(s)'

build regress_itimer_exit
check regress_itimer_exit 'itimer-exit: 0 failure(s)' 10 4

if [ "$failed" != 0 ]; then
    echo 'kernel-fixes: FAILED'
    exit 1
fi
echo 'kernel-fixes-ok'
