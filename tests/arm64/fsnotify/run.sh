#!/usr/bin/env bash
# inotify gates. Each mode prints one "...-ok" marker on success.
#   unit   native unit tests linked against the built libish archives: the
#          queue (queue.c) and the host-change logic with a fake backend
#          (host-core.c)
#   guest  guest-watch.c natively (the Linux oracle) and under the emulator on
#          fakefs, tmpfs, a fakefs bind mount and a realfs root; outputs must
#          match byte for byte. Also the multi-process stress mode.
#   host   changes made by the host to a bind mount and to a realfs directory
#          while a guest program watches (needs ISH_FSNOTIFY_HOST=1 support)
#   spec   guest-watch.c against a build that may lack inotify; records the
#          result without failing (used for the baseline)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
CC=${CC:-clang}
GUEST_CC=${GUEST_CC:-musl-gcc}
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-120}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
test "$(uname -m)" = aarch64 || { echo 'native AArch64 host required' >&2; exit 1; }

build_guest() {
    [ -x "$TMP/guest-watch" ] && return 0
    # musl, the guest's C library: static glibc threads do not start under the
    # emulator (pthread_create returns EINVAL), musl threads do.
    "$GUEST_CC" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/guest-watch.c" -o "$TMP/guest-watch"
    "$GUEST_CC" -O2 -static -Wall -Wextra -Werror "$HERE/host-watch.c" -o "$TMP/host-watch"
    tar -C "$TMP" -cf - guest-watch host-watch |
        timeout 60 "$ISH_BIN" -f "$ROOTFS" /bin/sh -c 'mkdir -p /tmp/fsn && tar -xf - -C /tmp/fsn'
}

# Guest stdout goes to the log; emulator diagnostics on stderr (printk lines
# such as GUEST_SHUTDOWN, the realfs /dev/shm warning) go to log.err.
# A run that outlives TIMEOUT_S gets its host threads' backtraces written to
# log.gdb (when gdb and passwordless sudo exist), then is killed.
guest_run() { # log, then emulator arguments
    local log=$1; shift
    "$ISH_BIN" "$@" > "$log" 2> "$log.err" &
    local pid=$! waited=0
    while kill -0 "$pid" 2>/dev/null && [ "$waited" -lt "$TIMEOUT_S" ]; do
        sleep 1
        waited=$((waited + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        echo "timeout after ${TIMEOUT_S}s: $*" >> "$log.err"
        if command -v gdb >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
            sudo -n gdb -p "$pid" -batch -ex 'thread apply all bt' > "$log.gdb" 2>&1 || true
            echo "backtraces: $log.gdb"
            grep -E '^Thread|^#[0-9]+ ' "$log.gdb" | grep -v '^#[0-9]+ .* in (__GI_|___pthread|__futex|futex_wait|pthread_cond_wait|__pthread_clockjoin|clock_nanosleep|__libc_)' | head -n 80 || true
        fi
        kill -9 "$pid" 2>/dev/null || true
    fi
    wait "$pid" 2>/dev/null || true
}

mode_unit() {
    local build_dir libs defs
    build_dir=$(dirname "$ISH_BIN")
    defs=(-DGUEST_ARM64=1 -DENGINE_ASBESTOS=1)
    if grep -q -- "-DISH_JIT=1" "$build_dir/compile_commands.json"; then defs+=(-DISH_JIT=1); fi
    libs=(-Wl,--start-group "$build_dir/libish.a" "$build_dir/libish_emu.a" "$build_dir/libfakefs.a"
        -Wl,--end-group -lrt -lm -ldl -lsqlite3)
    "$CC" -O2 -g -Wall -Wextra -Werror "${defs[@]}" -I"$PROJECT" -I"$build_dir" -pthread \
        "$HERE/queue.c" "${libs[@]}" -o "$TMP/queue"
    "$CC" -O2 -g -Wall -Wextra -Werror "${defs[@]}" -I"$PROJECT" -I"$build_dir" -pthread \
        "$HERE/host-core.c" "${libs[@]}" -o "$TMP/host-core"
    timeout 120 "$TMP/queue" | tee "$TMP/unit.log"
    grep -qx 'fsnotify-queue-ok' "$TMP/unit.log"
    timeout 120 "$TMP/host-core" | tee "$TMP/host-core.log"
    grep -qx 'fsnotify-host-core-ok' "$TMP/host-core.log"
    echo fsnotify-unit-ok
}

mode_guest() {
    build_guest
    mkdir -p "$TMP/native-dir"
    "$TMP/guest-watch" "$TMP/native-dir" > "$TMP/native.log" 2>&1 || { cat "$TMP/native.log"; exit 1; }
    grep -qx 'guest-watch-ok' "$TMP/native.log"
    local status=0 name
    guest_run "$TMP/guest-fakefs.log" -f "$ROOTFS" /tmp/fsn/guest-watch /tmp
    guest_run "$TMP/guest-tmpfs.log" -f "$ROOTFS" /bin/sh -c \
        'mkdir -p /mnt/fsn-tmpfs && mount -t tmpfs none /mnt/fsn-tmpfs && /tmp/fsn/guest-watch /mnt/fsn-tmpfs'
    mkdir -p "$TMP/bind-src"
    ISH_BIND_MOUNTS="/mnt/fsn-bind=$TMP/bind-src:rw" \
        guest_run "$TMP/guest-bind.log" -f "$ROOTFS" /tmp/fsn/guest-watch /mnt/fsn-bind
    mkdir -p "$TMP/realfs-dir"
    guest_run "$TMP/guest-realfs.log" -r / "$TMP/guest-watch" "$TMP/realfs-dir"
    for name in fakefs bind realfs tmpfs; do
        if cmp -s "$TMP/native.log" "$TMP/guest-$name.log"; then
            echo "guest-watch $name: identical to native Linux"
        else
            echo "guest-watch $name: DIFFERS from native Linux"
            diff -u "$TMP/native.log" "$TMP/guest-$name.log" || true
            tail -n 5 "$TMP/guest-$name.log.err"
            status=1
        fi
    done
    # /proc/sys/fs/inotify limits: defaults, a write, and a rejected write.
    guest_run "$TMP/guest-procsys.log" -f "$ROOTFS" /bin/sh -c '
        cd /proc/sys/fs/inotify && cat max_queued_events max_user_instances max_user_watches
        echo 100 > max_queued_events && cat max_queued_events
        { echo bad > max_queued_events; } 2>/dev/null || echo rejected
        { echo 100000 > max_host_watches; } 2>/dev/null || echo ceiling
        echo 16 > max_host_watches && cat max_host_watches
        { echo 500 > host_poll_ms; } 2>/dev/null || echo too-short'
    if printf '16384\n128\n65536\n100\nrejected\nceiling\n16\ntoo-short\n' | cmp -s - "$TMP/guest-procsys.log"; then
        echo "proc/sys/fs/inotify: ok"
    else
        echo "proc/sys/fs/inotify: FAILED"; cat "$TMP/guest-procsys.log"; status=1
    fi
    "$TMP/guest-watch" stress "$TMP/native-dir" | tee "$TMP/native-stress.log"
    guest_run "$TMP/guest-stress.log" -f "$ROOTFS" /tmp/fsn/guest-watch stress /tmp
    cat "$TMP/guest-stress.log"
    grep -qx 'guest-watch-stress-ok' "$TMP/guest-stress.log" || status=1
    [ "$status" = 0 ] && echo fsnotify-guest-ok
    return "$status"
}

# Runs host-watch in the guest and performs one host operation per expected
# event line, waiting for each line before the next operation.
host_session() { # name, host dir, then emulator arguments
    local name=$1 dir=$2; shift 2
    local log="$TMP/host-$name.log" expect="$TMP/host-$name.expect"
    printf '%s\n' ready 'CREATE a' 'MODIFY a' 'ATTRIB a' 'MOVED_FROM cookie=C1 a' \
        'MOVED_TO cookie=C1 b' 'CREATE|ISDIR d' 'DELETE b' 'CREATE guest-file' \
        'DELETE|ISDIR d' host-watch-done > "$expect"
    : > "$log"
    ISH_FSNOTIFY_HOST=1 timeout -k 5 120 "$ISH_BIN" "$@" > "$log" 2> "$log.err" &
    local pid=$!
    wait_lines() {
        local n=$1 i
        for i in $(seq 1 200); do
            [ "$(wc -l < "$log")" -ge "$n" ] && return 0
            sleep 0.1
        done
        echo "host-$name: timed out waiting for line $n" >&2
        return 1
    }
    local ok=0
    wait_lines 1 || ok=1
    [ $ok = 0 ] && { printf hi > "$dir/a"; wait_lines 2 || ok=1; }
    [ $ok = 0 ] && { printf more >> "$dir/a"; wait_lines 3 || ok=1; }
    [ $ok = 0 ] && { chmod 600 "$dir/a"; wait_lines 4 || ok=1; }
    [ $ok = 0 ] && { mv "$dir/a" "$dir/b"; wait_lines 6 || ok=1; }
    [ $ok = 0 ] && { mkdir "$dir/d"; wait_lines 7 || ok=1; }
    # The guest creates guest-file itself after its seventh event (DELETE b).
    [ $ok = 0 ] && { rm "$dir/b"; wait_lines 9 || ok=1; }
    [ $ok = 0 ] && { sleep 1; rmdir "$dir/d"; }
    wait "$pid" || ok=1
    if [ $ok = 0 ] && cmp -s "$expect" "$log"; then
        echo "host-$name: outside changes reported"
        return 0
    fi
    echo "host-$name: FAILED"
    diff -u "$expect" "$log" || true
    cat "$log.err"
    return 1
}

# A watch with IN_DONT_FOLLOW on a host link in a mounted folder that leads
# to a directory outside it watches the link, not the directory: changes out
# there must not reach the guest.
host_link_session() {
    local base="$TMP/host-link" log="$TMP/host-link.log"
    mkdir -p "$base/folder" "$base/outside"
    ln -sfn "$base/outside" "$base/folder/L"
    printf '%s\n' ready 'timeout after 0 events' > "$TMP/host-link.expect"
    ISH_BIND_MOUNTS="/mnt/fsn-link=$base/folder:rw" ISH_FSNOTIFY_HOST=1 timeout -k 5 60 \
        "$ISH_BIN" -f "$ROOTFS" /tmp/fsn/host-watch /mnt/fsn-link/L 1 4 -1 nofollow > "$log" 2> "$log.err" &
    local pid=$! i
    for i in $(seq 1 200); do grep -qx ready "$log" && break; sleep 0.1; done
    printf leak > "$base/outside/leak"
    mkdir "$base/outside/leakdir"
    wait "$pid" || true
    if cmp -s "$TMP/host-link.expect" "$log"; then
        echo "host-link: nothing from outside the folder"
        return 0
    fi
    echo "host-link: FAILED"
    diff -u "$TMP/host-link.expect" "$log" || true
    cat "$log.err"
    return 1
}

mode_host() {
    build_guest
    local status=0
    mkdir -p "$TMP/host-bind"
    ISH_BIND_MOUNTS="/mnt/fsn-host=$TMP/host-bind:rw" \
        host_session bind "$TMP/host-bind" -f "$ROOTFS" /tmp/fsn/host-watch /mnt/fsn-host 9 20 7 || status=1
    mkdir -p "$TMP/host-real"
    host_session realfs "$TMP/host-real" -r / "$TMP/host-watch" "$TMP/host-real" 9 20 7 || status=1
    host_link_session || status=1
    [ "$status" = 0 ] && echo fsnotify-host-ok
    return "$status"
}

mode_spec() {
    build_guest
    mkdir -p "$TMP/native-dir"
    "$TMP/guest-watch" "$TMP/native-dir" > "$TMP/native.log" 2>&1 || true
    TIMEOUT_S=120 guest_run "$TMP/guest-fakefs.log" -f "$ROOTFS" /tmp/fsn/guest-watch /tmp
    echo "native: $(tail -n 1 "$TMP/native.log")"
    echo "guest:  $(tail -n 1 "$TMP/guest-fakefs.log")"
    echo "lines that differ from native Linux: $(diff "$TMP/native.log" "$TMP/guest-fakefs.log" | grep -c '^[<>]' || true)"
    diff -u "$TMP/native.log" "$TMP/guest-fakefs.log" | head -n 80 || true
}

case "${1:-all}" in
    unit) mode_unit ;;
    guest) mode_guest ;;
    host) mode_host ;;
    spec) mode_spec ;;
    all) mode_unit && mode_guest && mode_host ;;
    *) echo "usage: $0 unit|guest|host|spec|all" >&2; exit 2 ;;
esac
