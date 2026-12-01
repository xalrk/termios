#!/usr/bin/env bash
# inotify gates. Each mode prints one "...-ok" marker on success.
#   unit   native unit test linked against the built libish archives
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
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TIMEOUT_S=${TIMEOUT_S:-300}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [ -z "${EVIDENCE_DIR:-}" ]; then trap 'rm -rf "$TMP"' EXIT; fi
test "$(uname -m)" = aarch64 || { echo 'native AArch64 host required' >&2; exit 1; }

build_guest() {
    [ -x "$TMP/guest-watch" ] && return 0
    "$CC" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/guest-watch.c" -o "$TMP/guest-watch"
    "$CC" -O2 -static -Wall -Wextra -Werror "$HERE/host-watch.c" -o "$TMP/host-watch"
    tar -C "$TMP" -cf - guest-watch host-watch |
        timeout 60 "$ISH_BIN" -f "$ROOTFS" /bin/sh -c 'mkdir -p /tmp/fsn && tar -xf - -C /tmp/fsn'
}

guest_run() { # log, then emulator arguments
    local log=$1; shift
    timeout -k 5 "$TIMEOUT_S" "$ISH_BIN" "$@" > "$log" 2>&1 || true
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
    timeout 120 "$TMP/queue" | tee "$TMP/unit.log"
    grep -qx 'fsnotify-queue-ok' "$TMP/unit.log"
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
    guest_run "$TMP/guest-realfs-raw.log" -r / "$TMP/guest-watch" "$TMP/realfs-dir"
    # The realfs launcher can warn about /dev/shm on a host root.
    grep -v '^init: failed to chmod /dev/shm' "$TMP/guest-realfs-raw.log" > "$TMP/guest-realfs.log" || true
    for name in fakefs tmpfs bind realfs; do
        if cmp -s "$TMP/native.log" "$TMP/guest-$name.log"; then
            echo "guest-watch $name: identical to native Linux"
        else
            echo "guest-watch $name: DIFFERS from native Linux"
            diff -u "$TMP/native.log" "$TMP/guest-$name.log" || true
            status=1
        fi
    done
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
    ISH_FSNOTIFY_HOST=1 timeout -k 5 120 "$ISH_BIN" "$@" > "$log" 2>&1 &
    local pid=$!
    wait_lines() {
        local n=$1 i
        for i in $(seq 1 200); do
            [ "$(grep -cv '^init: ' "$log" || true)" -ge "$n" ] && return 0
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
    grep -v '^init: ' "$log" > "$log.clean" || true
    if [ $ok = 0 ] && cmp -s "$expect" "$log.clean"; then
        echo "host-$name: outside changes reported"
        return 0
    fi
    echo "host-$name: FAILED"
    diff -u "$expect" "$log.clean" || true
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
