#!/usr/bin/env bash
# Guest fixtures for kernel fixes ported from OpenMinis/ish-arm64 and
# ish-app/ish. Each static fixture runs natively first (the host kernel is the
# oracle), then under iSH on a disposable realfs root (or, for the guest-fakefs
# lane, on the fakefs at ROOTFS). A fixture passes when it exits 0 and prints
# its exact marker line on stdout. Host-linked fixtures link the build's
# libraries (headers from HOST_SRC, default this tree). With RESULTS set, one
# "label|lane|ok-or-FAIL" line per run is appended there. ONLY, a regular
# expression, picks fixtures by name.
#
# A Mac can neither build the guest fixtures nor run them natively. With
# PREPARE=1 on Linux this script only builds them, runs their native lane, and
# leaves both the programs and what they printed in FIXTURES; with FIXTURES
# alone it takes them from there and runs the other lanes (run_darwin.sh).
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$PROJECT/build-arm64-linux}"
ISH_BIN="${ISH_BIN:-$BUILD_DIR/ish}"
CC="${CC:-clang}"
HOST_SRC="${HOST_SRC:-$PROJECT}"
# Guest fixtures are static musl binaries, like the Alpine userland iSH runs
# (and the toolchain these tests were first written against).
if [ -z "${GUEST_CC:-}" ]; then
    GUEST_CC=$(command -v musl-gcc || true)
fi
PREPARE="${PREPARE:-}"
FIXTURES="${FIXTURES:-}"
if [ -n "$PREPARE" ]; then
    mkdir -p "${FIXTURES:?set FIXTURES to a directory}/bin" "$FIXTURES/native"
fi
prebuilt() { [ -n "$FIXTURES" ] && [ -z "$PREPARE" ]; }
prebuilt || test -n "$GUEST_CC" || { echo 'missing musl-gcc (set GUEST_CC to a static-capable C compiler)' >&2; exit 1; }
TIMEOUT_S="${TIMEOUT_S:-60}"
EINTR_TIMEOUT_S="${EINTR_TIMEOUT_S:-900}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
prebuilt || test "$(uname -m)" = aarch64 || { echo 'native AArch64 oracle required' >&2; exit 1; }
test -n "$PREPARE" || test -x "$ISH_BIN" || { echo "missing ish binary: $ISH_BIN" >&2; exit 1; }
# The realfs root's host path contains "minis": release builds used to print
# bind-mount diagnostics for such paths (regress_fd_path checks stderr).
ROOT="$TMP/minis-root"
mkdir -p "$ROOT/tmp" "$ROOT/proc"
# iSH started with SIGUSR1 blocked, as inside an app that starts guest
# processes from a GCD worker thread.
"$CC" -O2 -Wall "$HERE/host_block_sigusr1.c" -o "$TMP/block-sigusr1"
failed=0

wanted() { [ -z "${ONLY:-}" ] || [[ "$1" =~ $ONLY ]]; }

# from_fixtures <name>: the program made on Linux, if this run uses those.
from_fixtures() {
    prebuilt || return 1
    cp "$FIXTURES/bin/$1" "$ROOT/$1"
}

to_fixtures() {
    if [ -n "$PREPARE" ]; then cp "$ROOT/$1" "$FIXTURES/bin/"; fi
}

build() {
    local name=$1; shift
    wanted "$name" || return 0
    from_fixtures "$name" && return
    "$GUEST_CC" -O0 -static -Wall -pthread "$@" "$HERE/$name.c" -o "$ROOT/$name"
    to_fixtures "$name"
}

# build_glibc <output name> <fixture> static|dynamic: the same fixture against
# the host's glibc, for the Debian-style userland.
build_glibc() {
    local out=$1 name=$2 mode=$3
    local flags=()
    wanted "$name" || return 0
    from_fixtures "$out" && return
    [ "$mode" = static ] && flags=(-static)
    "$CC" -O0 -Wall -pthread "${flags[@]}" "$HERE/$name.c" -o "$ROOT/$out"
    to_fixtures "$out"
}

now_ms() {
    if [ "$(uname)" = Darwin ]; then
        perl -MTime::HiRes=time -e 'printf "%d\n", time * 1000'
    else
        echo $(($(date +%s%N) / 1000000))
    fi
}

result() {
    if [ -n "${RESULTS:-}" ]; then echo "$1|$2|$3" >> "$RESULTS"; fi
}

# host_check <fixture> <marker> [symbols to wrap...]: link the fixture with
# the build's libraries and run it on the host.
host_check() {
    local name=$1 marker=$2; shift 2
    local defs=(-DGUEST_ARM64=1 -DENGINE_ASBESTOS=1) wraps=(-pthread) libs symbol status=0
    if [ -n "$PREPARE" ] || ! wanted "$name"; then return 0; fi
    libs=("$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a")
    if [ "$(uname)" = Darwin ]; then
        # Apple's linker cannot put a test's function in the place of another.
        if [ "$#" != 0 ]; then echo "skip $name (host, needs --wrap)"; return; fi
        defs+=(-D_XOPEN_SOURCE=700 -D_DARWIN_C_SOURCE)
    else
        libs=(-Wl,--start-group "${libs[@]}" -Wl,--end-group -lrt)
    fi
    if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then defs+=(-DISH_JIT=1); fi
    for symbol in "$@"; do wraps+=("-Wl,--wrap=$symbol"); done
    if ! "$CC" -O2 -Wall "${defs[@]}" -I"$HOST_SRC" -I"$BUILD_DIR" "$HERE/$name.c" "${wraps[@]}" \
            "${libs[@]}" -lm -ldl -lsqlite3 -o "$TMP/$name" > "$TMP/$name.build" 2>&1; then
        echo "FAIL $name (host, does not build)"; cat "$TMP/$name.build"; failed=1
        result "$name" host FAIL
        return
    fi
    timeout -k 5 "$TIMEOUT_S" "$TMP/$name" > "$TMP/$name.log" 2>&1 || status=$?
    if [ "$status" != 0 ] || ! grep -Fxq -- "$marker" "$TMP/$name.log"; then
        echo "FAIL $name (host, exit $status)"; cat "$TMP/$name.log"; failed=1
        result "$name" host FAIL
    else
        echo "ok   $name (host)"
        result "$name" host ok
    fi
}

# check <fixture> <marker line> [args...]
# With MAX_MS set, each lane must also finish within that many milliseconds;
# with EXPECT_STATUS set, exit with that status instead of 0.
# LANES may add guest-sigusr1-blocked (iSH started with SIGUSR1 blocked) and
# guest-fakefs (the fakefs at ROOTFS) to the default native and guest lanes,
# and guest-as-limit (iSH under a host address-space limit of AS_LIMIT_KB).
# With SAME_AS_NATIVE set, each guest lane's stdout must equal the native one.
# With CLEAN_STDERR set, iSH must print nothing on stderr.
check() {
    local name=$1 marker=$2; shift 2
    local label="$name${*:+ $*}"
    local lane status log start ms
    wanted "$name" || return 0
    for lane in ${LANES:-native guest}; do
        log="$TMP/$name-$lane.log"
        local cmd=("$ROOT/$name" "$@")
        if [ "$lane" = native ] && prebuilt; then
            [ -z "${SAME_AS_NATIVE:-}" ] || cp "$FIXTURES/native/$name.log" "$log"
            continue
        elif [ "$lane" != native ] && [ -n "$PREPARE" ]; then
            continue
        fi
        case "$lane" in
            guest) cmd=("$ISH_BIN" -r "$ROOT" "/$name" "$@") ;;
            guest-sigusr1-blocked) cmd=("$TMP/block-sigusr1" "$ISH_BIN" -r "$ROOT" "/$name" "$@") ;;
            guest-as-limit) cmd=(bash -c 'ulimit -v "$1"; shift; exec "$@"' _ "$AS_LIMIT_KB" \
                "$ISH_BIN" -r "$ROOT" "/$name" "$@") ;;
            guest-fakefs)
                test -d "${ROOTFS:-}" || { echo "FAIL $label ($lane): set ROOTFS to a fakefs"; failed=1; continue; }
                # Stage through the guest; never write into the fakefs directly.
                tar -C "$ROOT" -cf - "$name" | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" \
                    /bin/sh -c 'mkdir -p /tmp/kernel-fixes && tar -xf - -C /tmp/kernel-fixes' > /dev/null 2>&1
                cmd=("$ISH_BIN" -f "$ROOTFS" "/tmp/kernel-fixes/$name" "$@") ;;
        esac
        status=0
        start=$(now_ms)
        timeout -k 5 "$TIMEOUT_S" "${cmd[@]}" > "$log" 2> "$log.err" || status=$?
        ms=$(($(now_ms) - start))
        if [ -n "$PREPARE" ] && [ -n "${SAME_AS_NATIVE:-}" ]; then cp "$log" "$FIXTURES/native/$name.log"; fi
        local same=1 clean=1
        if [ -n "${SAME_AS_NATIVE:-}" ] && [ "$lane" != native ] &&
                ! cmp -s "$TMP/$name-native.log" "$log"; then
            same=0
        fi
        if [ -n "${CLEAN_STDERR:-}" ] && [ "$lane" != native ] && [ -s "$log.err" ]; then
            clean=0
        fi
        if [ "$status" != "${EXPECT_STATUS:-0}" ] || [ "$same" = 0 ] || [ "$clean" = 0 ] ||
                { [ -n "$marker" ] && ! grep -Fxq -- "$marker" "$log"; } ||
                { [ -n "${MAX_MS:-}" ] && [ "$ms" -ge "$MAX_MS" ]; }; then
            echo "FAIL $label ($lane, exit $status, ${ms} ms)"
            if [ "$same" = 0 ]; then
                diff "$TMP/$name-native.log" "$log" || true
            else
                cat "$log"
            fi
            cat "$log.err"
            failed=1
            result "$label" "$lane" FAIL
        else
            echo "ok   $label ($lane, ${ms} ms)"
            result "$label" "$lane" ok
        fi
    done
}

build regress_futex_abs_clock
check regress_futex_abs_clock '0 failed'

build regress_fcntl_lock_noinode
check regress_fcntl_lock_noinode 'fcntl-lock-noinode: 0 failure(s)'

# F_SETLKW and flock wait for the holder, and a signal ends the wait.
build regress_lock_wait
LANES='native guest guest-fakefs' check regress_lock_wait 'lock-wait: 0 failure(s)'
# The same on a tmpfs the fixture mounts (guest root only).
LANES='guest guest-fakefs' check regress_lock_wait 'lock-wait: 0 failure(s)' tmpfs

# A lock granted after another thread closed the descriptor is taken back.
build regress_lock_close
LANES='native guest guest-fakefs' check regress_lock_close 'lock-close: 0 failure(s)'

# The same with a SEEK_END or SEEK_CUR range whose base moves during the wait.
build regress_lock_undo_range
LANES='native guest guest-fakefs' check regress_lock_undo_range 'lock-undo-range: 0 failure(s)'

# Open file description locks: shared by dup and fork, released on the last
# close of the description, in conflict with every other owner.
build regress_ofd_lock
LANES='native guest guest-fakefs' check regress_ofd_lock 'ofd-lock: 0 failure(s)'

# F_SETLKW that would close a circle of waiting processes fails with EDEADLK.
build regress_lock_deadlock
LANES='native guest guest-fakefs' check regress_lock_deadlock 'lock-deadlock: 0 failure(s)'

build regress_pipe_pollhup
check regress_pipe_pollhup 'pipe-pollhup: 0 failure(s)'

build regress_init_thread_exit
MAX_MS=2000 EXPECT_STATUS=7 check regress_init_thread_exit 'init-thread-exit-ok'

build regress_posix_timer
for c in normal fork signo ids thread_id stale exit thread_tid lock_order; do
    check regress_posix_timer "$c: 0 failure(s)" "$c"
done

build regress_kill_blocked
LANES='native guest guest-sigusr1-blocked' check regress_kill_blocked 'kill-blocked: 0 failure(s)'

build regress_unix_connect
LANES='native guest guest-fakefs' check regress_unix_connect 'unix-connect: 0 failure(s)'

build regress_writer_starve
check regress_writer_starve 'writer-starve: 0 failure(s)'

build regress_signal_thread
check regress_signal_thread 'signal-thread: 0 failure(s)'

# Signals against blocking calls: iSH must print what the host prints.
build regress_signal_eintr
if ! prebuilt && wanted regress_signal_eintr &&
        ! diff "$HERE/regress_signal_eintr.expected" - < <("$ROOT/regress_signal_eintr" 2>/dev/null) > "$TMP/eintr-expected.diff"; then
    echo "note: this host differs from the recorded arm64 Alpine output:"
    cat "$TMP/eintr-expected.diff"
fi
LANES='native guest-fakefs' SAME_AS_NATIVE=1 TIMEOUT_S=$EINTR_TIMEOUT_S check regress_signal_eintr ''

build regress_unlink_dir
LANES='native guest guest-fakefs' check regress_unlink_dir 'unlink-dir: 0 failure(s)'

# mknod and mkfifo over an existing name fail with EEXIST and leave the entry
# as it was. Each tree is checked again from a new process with the fakefs
# metadata cache in the other state, then removed.
build regress_mknod_exist
mknod_dir="/tmp/regress-mknod-exist-$$"
LANES='native guest guest-fakefs' check regress_mknod_exist 'mknod-exist: 0 failure(s)' setup "$mknod_dir"
ISH_FAKEFS_CACHE=0 LANES='native guest guest-fakefs' \
    check regress_mknod_exist 'mknod-exist: 0 failure(s)' verify "$mknod_dir"
ISH_FAKEFS_CACHE=0 LANES=guest-fakefs check regress_mknod_exist 'mknod-exist: 0 failure(s)' setup "$mknod_dir-nocache"
LANES=guest-fakefs check regress_mknod_exist 'mknod-exist: 0 failure(s)' verify "$mknod_dir-nocache"

# A start-up device node changed by the guest is reset at the next start
# (the fakefs only, where the runtime makes the nodes).
build regress_dev_node_reset
LANES=guest-fakefs check regress_dev_node_reset 'dev-node-reset: 0 failure(s)' change
LANES=guest-fakefs check regress_dev_node_reset 'dev-node-reset: 0 failure(s)' verify

# Buffers on PROT_NONE and read-only pages: EFAULT, not SIGSEGV.
build regress_efault_prot_none
LANES='native guest guest-fakefs' check regress_efault_prot_none 'efault-prot-none: 0 failure(s)'

# A page made PROT_NONE by mprotect faults on a read.
build regress_mprotect_none
check regress_mprotect_none 'mprotect-none: 0 failure(s)'

# A write to the vDSO made writable stays in the writing process (and its
# forks); taking its access away and giving it back leaves iSH running.
build regress_vdso_private
LANES='native guest guest-fakefs' check regress_vdso_private 'vdso-private: 0 failure(s)'

# flock on pipes, sockets, /proc files and device nodes, as on Linux.
build regress_flock_kinds
LANES='native guest guest-fakefs' check regress_flock_kinds 'flock-kinds: 0 failure(s)'

build regress_parent_write
LANES='native guest guest-fakefs' check regress_parent_write 'parent-write: 0 failure(s)'

# PROT_NONE reservations once the host cannot back them: give iSH 1 GiB of
# host address space beyond what it uses at rest, and reserve 3 GiB.
build regress_prot_none_reserve
check regress_prot_none_reserve 'prot-none-reserve: 0 failure(s)'
# Only Linux has such a limit, and only there does /proc give the size at rest.
on_linux=
if [ -z "$PREPARE" ] && [ "$(uname)" = Linux ]; then on_linux=1; fi
rest_kb=0
if [ -n "$on_linux" ] && wanted regress_prot_none_reserve; then
    "$ISH_BIN" -r "$ROOT" /regress_prot_none_reserve wait > /dev/null 2>&1 &
    ish_pid=$!
    sleep 1
    rest_kb=$(awk '/^VmSize:/ { print $2 }' "/proc/$ish_pid/status" 2>/dev/null || echo 0)
    wait "$ish_pid" || true
fi
if [ -z "$on_linux" ] || ! wanted regress_prot_none_reserve; then
    :
elif [ "${rest_kb:-0}" -gt 0 ]; then
    echo "iSH at rest: ${rest_kb} KiB of host address space"
    AS_LIMIT_KB=$((rest_kb + 1048576)) LANES=guest-as-limit \
        check regress_prot_none_reserve 'prot-none-reserve: 0 failure(s)'
else
    echo 'FAIL regress_prot_none_reserve (guest-as-limit): could not read the resting size'
    failed=1
fi

build regress_itimer_exit
check regress_itimer_exit 'itimer-exit: 0 failure(s)' 10 4

# clone3 per the Linux ABI, and threads under musl and glibc (glibc starts
# threads with clone3 only). The dynamic glibc binary needs the fakefs's libc.
build regress_clone3
check regress_clone3 'clone3: 0 failure(s)'
build regress_threads
check regress_threads 'threads: 0 failure(s)'
build_glibc regress_threads_glibc_static regress_threads static
check regress_threads_glibc_static 'threads: 0 failure(s)'
build_glibc regress_threads_glibc_dynamic regress_threads dynamic
LANES='native guest-fakefs' check regress_threads_glibc_dynamic 'threads: 0 failure(s)'

# Guest ranges that wrap past 2^64 or leave the 48-bit space fault.
build regress_user_range
check regress_user_range 'user-range: 0 failure(s)'

# Device numbers outside the device tables open with ENXIO (guest root only).
build regress_dev_numbers
LANES='guest guest-fakefs' check regress_dev_numbers 'dev-numbers: 0 failure(s)'

# Device nodes on a nodev mount do not open (guest root only).
build regress_mount_nodev
LANES='guest guest-fakefs' check regress_mount_nodev 'mount-nodev: 0 failure(s)'

# inotify watches do not keep a tmpfs from being unmounted (guest root only).
build regress_umount_watched
LANES='guest guest-fakefs' check regress_umount_watched 'umount-watched: 0 failure(s)'

# A descriptor closed or a directory changed by one thread while another
# uses it: the call in progress keeps the open file.
build regress_fd_close_race
LANES='native guest' check regress_fd_close_race 'fd-close-race: 0 failure(s)'

# setfsuid and setfsgid return the previous id, quietly (tmux calls them).
# listen() again on a listening socket, then close it and listen anew.
build regress_listen_twice
check regress_listen_twice 'listen-twice: 0 failure(s)'

# shutdown() on a listener ends a blocked accept(), as on Linux; Darwin
# leaves that to the emulator.
build regress_accept_shutdown
LANES='native guest guest-sigusr1-blocked' check regress_accept_shutdown 'accept-shutdown: 0 failure(s)'

# Paths of PATH_MAX bytes or more fail; long thread names are cut.
build regress_long_strings
LANES='native guest guest-fakefs' check regress_long_strings 'long-strings: 0 failure(s)'

# execve copies the effective ids to the saved ones (set-ID part on the
# fakefs only, where the guest can own files as another user).
build regress_exec_suid
LANES='native guest guest-fakefs' check regress_exec_suid 'exec-suid: 0 failure(s)'

build regress_setfsuid
CLEAN_STDERR=1 check regress_setfsuid 'setfsuid: 0 failure(s)'

# select and poll after root raised RLIMIT_NOFILE far past fs.nr_open.
build regress_select_nofile
check regress_select_nofile 'select-nofile: 0 failure(s)'

# /proc/sys/kernel/random/boot_id and uuid.
build regress_proc_random
check regress_proc_random 'proc-random: 0 failure(s)'

build regress_statx_cwd
check regress_statx_cwd 'statx-cwd: 0 failure(s)'

build regress_fd_path
CLEAN_STDERR=1 check regress_fd_path 'fd-path: 0 failure(s)'

# exit_group from a thread other than the leader, in every state of the
# leader, and from a multi-threaded Go program when a Go toolchain is there.
build regress_group_exit
LANES='native guest guest-fakefs' check regress_group_exit 'group-exit: 0 failure(s)' 0 1 2
# Known open bug, reported, not a pass condition: exit_group while other
# threads spin in guest code (cases 3 and 4) hangs under iSH. Record where
# iSH's host threads and each guest task are after 20 s.
for spin_case in 3 4; do
    if [ -z "$on_linux" ] || ! wanted regress_group_exit; then break; fi
    ISH_SYSTRACE=1 "$ISH_BIN" -r "$ROOT" /regress_group_exit "$spin_case" > "$TMP/group-exit-$spin_case.log" 2> "$TMP/group-exit-$spin_case.trace" &
    probe_pid=$!
    for _ in $(seq 1 20); do kill -0 "$probe_pid" 2> /dev/null || break; sleep 1; done
    if kill -0 "$probe_pid" 2> /dev/null; then
        echo "known issue: regress_group_exit $spin_case still running after 20 s; host threads:"
        ps -L -o tid,stat,pcpu,wchan:24,comm -p "$probe_pid" || true
        echo "last system call of each guest task:"
        grep -o 'pid=[0-9]* n=[0-9]*([^)]*)[^[]*' "$TMP/group-exit-$spin_case.trace" |
            awk '{ last[$1] = $0 } END { for (p in last) print last[p] }' | sort || true
        kill -9 "$probe_pid" 2> /dev/null
    else
        echo "note: regress_group_exit $spin_case finished: $(tail -n 1 "$TMP/group-exit-$spin_case.log")"
    fi
    wait "$probe_pid" 2> /dev/null || true
done
if ! wanted regress_go_exit; then
    :
elif prebuilt && [ -e "$FIXTURES/bin/regress_go_exit" ]; then
    build regress_go_exit
    EXPECT_STATUS=1 LANES='guest guest-fakefs' check regress_go_exit 'go-exit: exiting with 1'
elif ! prebuilt && command -v go > /dev/null; then
    (cd "$HERE" && CGO_ENABLED=0 GOARCH=arm64 go build -o "$ROOT/regress_go_exit" regress_go_exit.go)
    to_fixtures regress_go_exit
    EXPECT_STATUS=1 LANES='native guest guest-fakefs' check regress_go_exit 'go-exit: exiting with 1'
else
    echo 'note: no Go toolchain; the Go exit-status check did not run'
fi

# Probed system calls iSH does not implement fail quietly with the right errno.
build regress_syscall_probes
CLEAN_STDERR=1 LANES='native guest' check regress_syscall_probes 'syscall-probes: 0 failure(s)'

# Stop signals against a multithreaded process that is exiting.
build regress_stop_exit
TIMEOUT_S=600 check regress_stop_exit 'stop-exit: 0 failure(s)'

# SIGKILL and SIGSTOP reach a process whose main thread called pthread_exit.
build regress_leader_exit_kill
check regress_leader_exit_kill 'leader-exit-kill: 0 failure(s)'

# SIGCONT sent right after SIGSTOP leaves the process running.
build regress_stop_cont_race
check regress_stop_cont_race 'stop-cont-race: 0 failure(s)'

# A socket wait with a timeout ends with EINTR after an SA_RESTART handler.
build regress_sock_timeout_eintr
check regress_sock_timeout_eintr 'sock-timeout-eintr: 0 failure(s)'

# stat vsize and statm agree with status; NoNewPrivs follows prctl.
build regress_proc_vm_fields
check regress_proc_vm_fields 'proc-vm-fields: 0 failure(s)'
# statm follows mmap, mprotect, a no-reserve arena and munmap, also when
# the counts of an unchanged address space are reused.
build regress_proc_vm_follow
check regress_proc_vm_follow 'proc-vm-follow: 0 failure(s)'

# pidfd_send_signal signals the process the pidfd names.
build regress_pidfd_signal
check regress_pidfd_signal 'pidfd-signal: 0 failure(s)'

# ioctl FIOASYNC on sockets, pipes, FIFOs and ptys; ENOTTY on other files.
build regress_fioasync
LANES='native guest guest-fakefs' check regress_fioasync 'fioasync: 0 failure(s)'

# fcntl F_SETOWN and F_GETOWN keep and report the owner (nginx's channels).
build regress_fcntl_owner
LANES='native guest guest-fakefs' check regress_fcntl_owner 'fcntl-owner: 0 failure(s)'

# epoll_ctl EPOLLEXCLUSIVE with ADD (nginx's listening sockets), EINVAL with MOD.
build regress_epoll_exclusive
check regress_epoll_exclusive 'epoll-exclusive: 0 failure(s)'

# setsockopt and getsockopt TCP_CORK (nginx's responses); the errors on other
# sockets are the host kernel's.
build regress_tcp_cork
SAME_AS_NATIVE=1 check regress_tcp_cork 'tcp-cork: 0 failure(s)'

# A signalfd wakes poll, select and epoll when its signal, blocked, becomes
# pending, also a signal whose action ignores it (PostgreSQL's SIGURG).
build regress_signalfd_wake
check regress_signalfd_wake 'signalfd-wake: 0 failure(s)'

# sigtimedwait and a signalfd read leave a signal pending while an instance
# of it is still queued, and only then.
build regress_sigwait_pending
SAME_AS_NATIVE=1 check regress_sigwait_pending 'sigwait-pending: 0 failure(s)'

# sigaction that makes a signal ignored discards it where it is pending, in
# every thread, also while blocked.
build regress_sigaction_ignore
SAME_AS_NATIVE=1 check regress_sigaction_ignore 'sigaction-ignore: 0 failure(s)'

# Real-time signals queue in order up to RLIMIT_SIGPENDING; past it tgkill
# fails with EAGAIN, and standard signals are never refused.
build regress_rt_queue
SAME_AS_NATIVE=1 check regress_rt_queue 'rt-queue: 0 failure(s)'

# A signal sent to a process waits on a queue its threads share: every
# thread's sigpending, signalfd and sigtimedwait sees it, one thread takes
# it; tgkill stays with its thread; fork, execve and SIGCHLD.
build regress_signal_shared
SAME_AS_NATIVE=1 check regress_signal_shared 'signal-shared: 0 failure(s)'

# It ends an interruptible sleep once, in a thread that does not block it.
build regress_signal_shared_sleep
SAME_AS_NATIVE=1 check regress_signal_shared_sleep 'signal-shared-sleep: 0 failure(s)'

# Sent just as another thread starts to wait for it, 300 times from another
# thread and from another process: none lost, none twice, no hang.
build regress_signal_shared_race
SAME_AS_NATIVE=1 check regress_signal_shared_race 'signal-shared-race: 0 failure(s)'

# Stop, continue and kill of a process whose threads all wait for every
# signal in sigwaitinfo.
build regress_signal_shared_kill
SAME_AS_NATIVE=1 check regress_signal_shared_kill 'signal-shared-kill: 0 failure(s)'

# sigqueue and pthread_sigqueue (rt_sigqueueinfo, rt_tgsigqueueinfo) and
# pidfd_send_signal with a siginfo: the value reaches a handler,
# sigtimedwait and a signalfd; the queue limit; the si_code rule.
build regress_sigqueue
SAME_AS_NATIVE=1 check regress_sigqueue 'sigqueue: 0 failure(s)'

# sync_file_range checks its arguments as Linux does, quietly.
build regress_sync_file_range
CLEAN_STDERR=1 LANES='native guest guest-fakefs' check regress_sync_file_range 'sync-file-range: 0 failure(s)'

# setpgid into another process's group: kill(-pgid) reaches every member,
# a member's own child, and one that left the group and joined again.
build regress_setpgid_group
check regress_setpgid_group 'setpgid-group: 0 failure(s)'

# setpgid and setsid from a thread other than the main one name the
# process, and a thread id names none.
build regress_setpgid_thread
check regress_setpgid_thread 'setpgid-thread: 0 failure(s)'

# wait() for any child finds a child another thread forked.
build regress_wait_threads
check regress_wait_threads 'wait-threads: 0 failure(s)'

# timerfd_settime while the timer fires; a timer set again to an earlier
# time fires then; setting a timerfd drops its unread expirations.
build regress_timerfd_rearm
check regress_timerfd_rearm 'timerfd-rearm: 0 failure(s)'

# execveat from a descriptor (fexecve), relative to a directory descriptor,
# with AT_SYMLINK_NOFOLLOW; and the /proc/self/fd/N path fexecve falls back to.
build regress_execveat
LANES='native guest guest-fakefs' check regress_execveat 'execveat: 0 failure(s)'

# The resident size in /proc/PID/statm, stat and status.
build regress_proc_rss
check regress_proc_rss 'proc-rss: 0 failure(s)'

# An execve from a thread other than the first runs as the process, with
# its id.
build regress_exec_thread_leader
check regress_exec_thread_leader 'exec-thread-leader: 0 failure(s)'

# At most 65536 queued real-time signals per process, whatever the limit
# (beyond Linux, which bounds them only by memory: guest lanes only).
build regress_rt_queue_ceiling
LANES='guest guest-fakefs' check regress_rt_queue_ceiling 'rt-queue-ceiling: 0 failure(s)'

# SIGKILL or a fatal SIGTERM ends a process waiting in vfork.
build regress_vfork_kill
check regress_vfork_kill 'vfork-kill: 0 failure(s)'

# execveat from a descriptor leaves its file position alone; a script
# through a close-on-exec descriptor fails with ENOENT.
build regress_execveat_fd
LANES='native guest guest-fakefs' check regress_execveat_fd 'execveat-fd: 0 failure(s)'

# CPU-time clocks of a thread, of a process (threads that exited included)
# and of another process; clock_getres for them; getitimer; alarm's return.
build regress_cpu_clocks
check regress_cpu_clocks 'cpu-clocks: 0 failure(s)'

# The CPU time of a process with two threads, one ended, through times(),
# getrusage, CLOCK_PROCESS_CPUTIME_ID and /proc/self/stat; a child's through
# wait4, the children's times and the SIGCHLD siginfo, once waited for; the
# return value of times().
build regress_cpu_times
check regress_cpu_times 'cpu-times: 0 failure(s)'

# ppoll waits for timeouts under a millisecond and for long ones; a bad
# timespec is EINVAL; select counts every ready bit.
build regress_ppoll_timeout
check regress_ppoll_timeout 'ppoll-timeout: 0 failure(s)'

# getdents64 with a buffer too small for the next entry: EINVAL, and the
# entry comes with a larger buffer.
build regress_getdents_small
LANES='native guest guest-fakefs' check regress_getdents_small 'getdents-small: 0 failure(s)'

# mmap with an unaligned hint and no MAP_FIXED maps; with MAP_FIXED: EINVAL.
build regress_mmap_hint
check regress_mmap_hint 'mmap-hint: 0 failure(s)'

# A one-shot ITIMER_REAL that fires as the thread that set it ends still
# reaches the process.
build regress_itimer_exit_race
check regress_itimer_exit_race 'itimer-exit-race: 0 failure(s)'

# setitimer, timer_settime and timerfd_settime refuse values out of range,
# and an absolute zero disarms.
build regress_timer_values
check regress_timer_values 'timer-values: 0 failure(s)'

# A pipe read gets data written before a signal; flock waits on through
# signals other threads take; copy_file_range refuses a pipe.
build regress_eintr_retry
LANES='native guest guest-sigusr1-blocked guest-fakefs' check regress_eintr_retry 'eintr-retry: 0 failure(s)'

# copy_file_range takes regular files only, checks the open modes, and moves
# the input past what was written only, also when a write ends short.
build regress_copy_file_range
LANES='native guest guest-fakefs' check regress_copy_file_range 'copy-file-range: 0 failure(s)'

# ADR and ADRP (alone and fused with ADD) give all 64 bits of a target that
# wraps round from code below 4 GB.
build regress_adrp_high
SAME_AS_NATIVE=1 check regress_adrp_high 'adrp-high: 0 failure(s)'

# A thread clone whose CLONE_PARENT_SETTID write fails leaves no freed task
# in the process's list of threads.
build regress_clone_settid_fault
check regress_clone_settid_fault 'clone-settid-fault: 0 failure(s)'

# A signal sent as a thread goes to sleep in a kernel wait wakes it.
build regress_wait_signal_race
check regress_wait_signal_race 'wait-signal-race: 0 failure(s)'

# execve from the main thread or another one ends the other threads; the
# new program runs alone with the same pid.
build regress_exec_threads
LANES='native guest guest-fakefs' check regress_exec_threads 'exec-threads: 0 failure(s)'

# The same while other threads create threads as fast as they can, 200
# times, and while a thread waits in vfork for a child that sleeps on.
build regress_exec_clone_race
TIMEOUT_S=180 SAME_AS_NATIVE=1 check regress_exec_clone_race 'exec-clone-race: 0 failure(s)'

# kill's si_pid is the sender's process; SIGCHLD has CLD_* codes, the exit
# code or signal, and the child's process id; a stop reaches the parent.
build regress_sigchld_info
check regress_sigchld_info 'sigchld-info: 0 failure(s)'

# The parent's SIGCHLD action: SA_NOCLDSTOP, CLD_CONTINUED and WCONTINUED,
# and no zombies with SIGCHLD ignored or SA_NOCLDWAIT.
build regress_sigchld_flags
check regress_sigchld_flags 'sigchld-flags: 0 failure(s)'

# wait4 for a stopped or continued child, and the SIGCHLD of a stop, carry
# the child's CPU time so far.
build regress_wait_stopped_rusage
check regress_wait_stopped_rusage 'wait-stopped-rusage: 0 failure(s)'

# A background read of the terminal stops the reader's whole process group.
# It needs a pty, which the bare root of the guest lane has not.
build regress_ttin_group
LANES='native guest-fakefs' check regress_ttin_group 'ttin-group: 0 failure(s)'

# SIGTTOU for a background write with TOSTOP, tcsetattr, tcflush and
# tcsetpgrp, unless ignored or blocked; EIO in an orphaned group. A pty too.
build regress_ttou_group
LANES='native guest-fakefs' check regress_ttou_group 'ttou-group: 0 failure(s)'

# signalfd gives a POSIX timer's id in ssi_tid; alarm's SIGALRM is SI_KERNEL,
# and a wait that ends as the alarm comes still takes it.
build regress_signalfd_timer
TIMEOUT_S=20 check regress_signalfd_timer 'signalfd-timer: 0 failure(s)'

# Ids past the last pid iSH gives out name nothing: kill, setpgid, the
# sigqueue calls and the CPU-time clocks fail as for an unused id.
build regress_pid_range
check regress_pid_range 'pid-range: 0 failure(s)'

# Waits with a timeout too large to add to the clock (sleep infinity's)
# wait, and timers set as far ahead do not fire.
build regress_huge_timeout
LANES='native guest guest-fakefs' check regress_huge_timeout 'huge-timeout: 0 failure(s)'

# open with O_CREAT and O_EXCL fails with EEXIST on a symbolic link, also a
# dangling one, and creates nothing.
build regress_excl_symlink
LANES='native guest guest-fakefs' check regress_excl_symlink 'excl-symlink: 0 failure(s)'

# /proc for a process with threads: the start time of a process.
build regress_proc_threads
check regress_proc_threads 'proc-threads start: 0 failure(s)' start
# /proc/PID while the first thread has ended and another runs.
check regress_proc_threads 'proc-threads leader: 0 failure(s)' leader
# /proc/PID/task lists every thread, each with its own stat and status.
check regress_proc_threads 'proc-threads task: 0 failure(s)' task
# /proc lists processes, not the ids of their other threads.
check regress_proc_threads 'proc-threads root: 0 failure(s)' root

# Which waits restart after a stop or a handler: poll, select and sleeps go
# on after a stop, epoll_wait does not, none does after a handler.
build regress_restart_classes
TIMEOUT_S=180 check regress_restart_classes 'restart-classes: 0 failure(s)'

# futex waits refuse a timespec out of range with EINVAL.
build regress_futex_timespec
check regress_futex_timespec 'futex-timespec: 0 failure(s)'

# System V IPC waits sleep, and a semtimedop timeout lasts its time.
build regress_ipc_wait
check regress_ipc_wait 'ipc-wait: 0 failure(s)'

# semtimedop's timeout runs from the call, also while other semops wake it;
# a timeout out of range is EINVAL.
build regress_semtimedop_deadline
check regress_semtimedop_deadline 'semtimedop-deadline: 0 failure(s)'

# execve takes argv and envp up to a quarter of the stack limit together,
# and strings up to 32 pages.
build regress_arg_max
check regress_arg_max 'arg-max: 0 failure(s)'

# sigtimedwait refuses a timeout out of range with EINVAL.
build regress_sigtimedwait_inval
check regress_sigtimedwait_inval 'sigtimedwait-inval: 0 failure(s)'

# Pending signals go synchronous first, then lowest numbered, the thread's
# own before its process's.
build regress_signal_order
check regress_signal_order 'signal-order: 0 failure(s)'

# execve of a process sharing its handlers with another (CLONE_SIGHAND
# without CLONE_THREAD) leaves the other's handlers alone.
build regress_exec_sighand
check regress_exec_sighand 'exec-sighand: 0 failure(s)'

# A process with threads ends as soon as its threads have (no fixed polls
# and sleeps in exit_group).
build regress_exit_threads_fast
LANES='native guest guest-fakefs' check regress_exit_threads_fast 'exit-threads-fast: 0 failure(s)'

host_check host_kill_group kill-group-unlock-ok pthread_mutex_lock pthread_mutex_unlock
host_check host_mount_app_only mount-app-only-ok
host_check host_fd_refs fd-refs-ok
# chdir, fchdir and chroot release the old directory after fs->lock.
host_check host_chdir_release chdir-release-ok fd_close
# A copy of the file-system information retains pwd and root under fs->lock.
host_check host_fs_copy_lock fs-copy-lock-ok fd_retain
# munmap closes a file it held the last reference to after mem->lock.
host_check host_unmap_close unmap-close-ok fd_close
# Reads in a folder with a host watch cost no host stat; new names are
# inserted into the host snapshot in order, without a sort each.
host_check host_fsnotify_refresh fsnotify-refresh-ok fstatat fstatat64 qsort
host_check host_tty_open_leak tty-open-leak-ok malloc free
host_check host_listen_twice listen-twice-ok
# Switching net.listen off cuts off the sockets it let reach the network.
host_check host_net_listen_revoke net-listen-revoke-ok
# A socket that reaches the network just after the switch is cut off too.
host_check host_net_listen_late net-listen-late-ok bind accept
host_check host_setsockopt_leak setsockopt-leak-ok malloc free
host_check host_uname_long uname-long-ok
# Every error of the host is an error to the guest.
host_check host_errors errors-ok
# The app's line for an unrecovered host fault also goes to a file.
host_check host_fault_log fault-log-ok
host_check host_fakefs_cache fakefs-cache-ok
# Extended attributes in that database: upgrades, rebuilds, a full disk.
host_check host_fakefs_xattr fakefs-xattr-ok
# And in root archives, imported and exported.
if [ -n "$PREPARE" ] || ! wanted fakefs_xattr_archive; then
    :
elif bash "$HERE/fakefs_xattr_archive.sh" "$BUILD_DIR/tools/fakefsify"; then
    echo "ok   fakefs_xattr_archive (host)"
    result fakefs_xattr_archive host ok
else
    echo "FAIL fakefs_xattr_archive (host)"; failed=1
    result fakefs_xattr_archive host FAIL
fi
# What Linux answers at the edges of its calls: processes, memory, files,
# signals, sockets, programs, and the rest, each in a fixture of its own.
for edges in process memory files mounts xattrs signals pipes speed review darwin poll start mem2 proc2 fuzz hostcalls programs; do
    build "edges_$edges"
    LANES="native guest-fakefs" check "edges_$edges" "edges_$edges: ok"
done
# With no folder mounted, fakefs operations skip the mounted-folder table.
host_check host_fakefs_nobind fakefs-nobind-ok pthread_rwlock_rdlock
# A mount point is mounted, for the guest, from the moment its link exists.
host_check host_bind_mount_link bind-mount-link-ok symlinkat
# A file of a mounted folder is the same one with an earlier time.
host_check host_bind_times bind-times-ok statx
# A start with a copied meta.db leaves the files of a mounted folder alone.
host_check host_bind_rebuild bind-rebuild-ok
# Who owns a mounted folder, and that it changes once.
host_check host_bind_owner bind-owner-ok
host_check host_bind_unnamed bind-owner-ok platform_fd_get_path
# Guest writes to the vDSO never reach the app's copy, and its host pages
# keep their protection.
host_check host_vdso_private vdso-private-ok
# A reader behind a retrying writer waits about a millisecond of time, not a
# number of pauses that timer coalescing stretches.
if [ "$(uname)" = Darwin ]; then
    echo 'skip host_reader_pause (host, sets the timer slack of Linux)'
else
    host_check host_reader_pause reader-pause-ok
fi
# Names, holes, leases, handles, links, and times of files.
build edges_files2
LANES="native guest-fakefs" check edges_files2 "edges_files2: ok"
# getsockopt(SO_ERROR) of a socket XNU took away (host EBADF): ECONNRESET.
host_check host_sock_so_error sock-so-error-ok getsockopt

# The fakefs metadata cache in a guest fakefs (needs ROOTFS).
build regress_fakefs_meta -O1
if [ -z "$PREPARE" ] && [ -d "${ROOTFS:-}" ] && wanted regress_fakefs_meta; then
    if ISH_BIN="$ISH_BIN" ROOTFS="$ROOTFS" FIXTURE="$ROOT/regress_fakefs_meta" bash "$HERE/run_fakefs_meta.sh"; then
        result fakefs_meta guest-fakefs ok
    else
        echo "FAIL run_fakefs_meta.sh"
        result fakefs_meta guest-fakefs FAIL
        failed=1
    fi
fi

# Random sequences of calls, with a sum of what Linux printed for each: the
# seeds of call_sequences.expected (needs ROOTFS; made with --record).
if [ "$(uname)" = Darwin ]; then
    echo 'skip call_sequences (its list is for a Linux host)'
elif [ -z "$PREPARE" ] && [ -d "${ROOTFS:-}" ] && wanted call_sequences; then
    build call_sequences -O1
    tar -C "$ROOT" -cf - call_sequences | timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" \
        /bin/sh -c 'mkdir -p /tmp/kernel-fixes && tar -xf - -C /tmp/kernel-fixes' > /dev/null 2>&1
    if timeout -k 5 120 python3 "$HERE/call_sequences.py" --guest "$ISH_BIN -f $ROOTFS /tmp/kernel-fixes/call_sequences" \
            --expected "$HERE/call_sequences.expected"; then
        echo 'ok   call_sequences (guest-fakefs)'
        result call_sequences guest-fakefs ok
    else
        echo 'FAIL call_sequences (guest-fakefs)'
        result call_sequences guest-fakefs FAIL
        failed=1
    fi
fi

if [ "$failed" != 0 ]; then
    echo 'kernel-fixes: FAILED'
    exit 1
fi
echo 'kernel-fixes-ok'
