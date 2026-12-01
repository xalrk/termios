#!/usr/bin/env bash
# Guest fixtures for kernel fixes ported from OpenMinis/ish-arm64 and
# ish-app/ish. Each static fixture runs natively first (the host kernel is the
# oracle), then under iSH on a disposable realfs root (or, for the guest-fakefs
# lane, on the fakefs at ROOTFS). A fixture passes when it exits 0 and prints
# its exact marker line on stdout.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$PROJECT/build-arm64-linux}"
ISH_BIN="${ISH_BIN:-$BUILD_DIR/ish}"
CC="${CC:-clang}"
# Guest fixtures are static musl binaries, like the Alpine userland iSH runs
# (and the toolchain these tests were first written against).
if [ -z "${GUEST_CC:-}" ]; then
    GUEST_CC=$(command -v musl-gcc || true)
fi
test -n "$GUEST_CC" || { echo 'missing musl-gcc (set GUEST_CC to a static-capable C compiler)' >&2; exit 1; }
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
    "$GUEST_CC" -O0 -static -Wall -pthread "$@" "$HERE/$name.c" -o "$TMP/root/$name"
}

# check <fixture> <marker line> [args...]
# With MAX_MS set, each lane must also finish within that many milliseconds.
# LANES may add guest-sigusr1-blocked (iSH started with SIGUSR1 blocked) and
# guest-fakefs (the fakefs at ROOTFS) to the default native and guest lanes,
# and guest-as-limit (iSH under a host address-space limit of AS_LIMIT_KB).
# With SAME_AS_NATIVE set, each guest lane's stdout must equal the native one.
check() {
    local name=$1 marker=$2; shift 2
    local lane status log start ms
    for lane in ${LANES:-native guest}; do
        log="$TMP/$name-$lane.log"
        local cmd=("$TMP/root/$name" "$@")
        case "$lane" in
            guest) cmd=("$ISH_BIN" -r "$TMP/root" "/$name" "$@") ;;
            guest-sigusr1-blocked) cmd=("$TMP/block-sigusr1" "$ISH_BIN" -r "$TMP/root" "/$name" "$@") ;;
            guest-as-limit) cmd=(bash -c 'ulimit -v "$1"; shift; exec "$@"' _ "$AS_LIMIT_KB" \
                "$ISH_BIN" -r "$TMP/root" "/$name" "$@") ;;
            guest-fakefs)
                test -d "${ROOTFS:-}" || { echo "FAIL $name ($lane): set ROOTFS to a fakefs"; failed=1; continue; }
                # Stage through the guest; never write into the fakefs directly.
                tar -C "$TMP/root" -cf - "$name" | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" \
                    /bin/sh -c 'mkdir -p /tmp/kernel-fixes && tar -xf - -C /tmp/kernel-fixes' > /dev/null 2>&1
                cmd=("$ISH_BIN" -f "$ROOTFS" "/tmp/kernel-fixes/$name" "$@") ;;
        esac
        status=0
        start=$(date +%s%N)
        timeout -k 5 "$TIMEOUT_S" "${cmd[@]}" > "$log" 2> "$log.err" || status=$?
        ms=$(( ($(date +%s%N) - start) / 1000000 ))
        local same=1
        if [ -n "${SAME_AS_NATIVE:-}" ] && [ "$lane" != native ] &&
                ! cmp -s "$TMP/$name-native.log" "$log"; then
            same=0
        fi
        if [ "$status" != 0 ] || [ "$same" = 0 ] ||
                { [ -n "$marker" ] && ! grep -Fxq -- "$marker" "$log"; } ||
                { [ -n "${MAX_MS:-}" ] && [ "$ms" -ge "$MAX_MS" ]; }; then
            echo "FAIL $name ($lane, exit $status, ${ms} ms)"
            if [ "$same" = 0 ]; then
                diff "$TMP/$name-native.log" "$log" || true
            else
                cat "$log"
            fi
            cat "$log.err"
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
# Socket files need a fakefs (realfs cannot create the guest's socket node).
LANES='native guest-fakefs' check regress_unix_connect 'unix-connect: 0 failure(s)'

build regress_writer_starve
check regress_writer_starve 'writer-starve: 0 failure(s)'

build regress_signal_thread
check regress_signal_thread 'signal-thread: 0 failure(s)'

# Signals against blocking calls: iSH must print what the host prints.
build regress_signal_eintr
if ! diff "$HERE/regress_signal_eintr.expected" - < <("$TMP/root/regress_signal_eintr" 2>/dev/null) > "$TMP/eintr-expected.diff"; then
    echo "note: this host differs from the recorded arm64 Alpine output:"
    cat "$TMP/eintr-expected.diff"
fi
LANES='native guest-fakefs' SAME_AS_NATIVE=1 TIMEOUT_S=900 check regress_signal_eintr ''

build regress_unlink_dir
LANES='native guest guest-fakefs' check regress_unlink_dir 'unlink-dir: 0 failure(s)'

# PROT_NONE reservations once the host cannot back them: give iSH 1 GiB of
# host address space beyond what it uses at rest, and reserve 3 GiB.
build regress_prot_none_reserve
check regress_prot_none_reserve 'prot-none-reserve: 0 failure(s)'
"$ISH_BIN" -r "$TMP/root" /regress_prot_none_reserve wait > /dev/null 2>&1 &
ish_pid=$!
sleep 1
rest_kb=$(awk '/^VmSize:/ { print $2 }' "/proc/$ish_pid/status" 2>/dev/null || echo 0)
wait "$ish_pid" || true
if [ "${rest_kb:-0}" -gt 0 ]; then
    echo "iSH at rest: ${rest_kb} KiB of host address space"
    AS_LIMIT_KB=$((rest_kb + 1048576)) LANES=guest-as-limit \
        check regress_prot_none_reserve 'prot-none-reserve: 0 failure(s)'
else
    echo 'FAIL regress_prot_none_reserve (guest-as-limit): could not read the resting size'
    failed=1
fi

build regress_itimer_exit
check regress_itimer_exit 'itimer-exit: 0 failure(s)' 10 4

# Informational, not a pass condition: whether a static glibc binary can
# start a thread under iSH (a Debian userland needs this).
if "$CC" -O0 -static -pthread "$HERE/regress_init_thread_exit.c" -o "$TMP/root/glibc_thread_probe" 2>/dev/null; then
    if timeout -k 5 20 "$ISH_BIN" -r "$TMP/root" /glibc_thread_probe 2>/dev/null | grep -qx init-thread-exit-ok; then
        echo 'note: a static glibc binary starts threads under iSH'
    else
        echo 'note: a static glibc binary cannot start a thread under iSH; its last system calls:'
        ISH_SYSTRACE=1 timeout -k 5 20 "$ISH_BIN" -r "$TMP/root" /glibc_thread_probe 2>&1 |
            grep '^\[sc\]' | tail -n 12 || true
    fi
fi

if [ "$failed" != 0 ]; then
    echo 'kernel-fixes: FAILED'
    exit 1
fi
echo 'kernel-fixes-ok'
