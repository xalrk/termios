#!/usr/bin/env bash
# Guest fixtures for bounds and lifetime fixes, run in a fakefs under an
# emulator built with a sanitizer (sanitizer-tests.yml): out-of-range device
# numbers, wrapping guest ranges, a socket listened on twice, unterminated guest strings, and descriptors used by several threads
# while another closes them; also the emulated flock and mknod over existing
# entries. Without the fixes these read or write past
# tables or use freed memory, which only a sanitizer reliably reports; the
# sanitizer's own log files (ASAN_OPTIONS=log_path=...) decide the job. Each
# fixture must also exit 0 and print its marker line.
#
#   ISH_BIN=... ROOTFS=<fakefs> [BUILD_DIR=<sanitizer build>] run_sanitizer_fixtures.sh
# With BUILD_DIR, the host-linked checks are linked against that build too.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
ISH_BIN="${ISH_BIN:?set ISH_BIN}"
ROOTFS="${ROOTFS:?set ROOTFS to a fakefs}"
GUEST_CC="${GUEST_CC:-$(command -v musl-gcc || true)}"
test -n "$GUEST_CC" || { echo 'missing musl-gcc (set GUEST_CC)' >&2; exit 1; }
TIMEOUT_S="${TIMEOUT_S:-900}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/bin"
failed=0

guest() { timeout -k 10 "$TIMEOUT_S" "$ISH_BIN" -f "$ROOTFS" "$@"; }

build() {
    local src=$1 name
    name=$(basename "$src" .c)
    "$GUEST_CC" -O1 -static -pthread -Wall "$src" -o "$TMP/bin/$name"
}

# check <fixture> <marker> [args...]
check() {
    local name=$1 marker=$2; shift 2
    local status=0
    guest "/tmp/sanitizer-fixtures/$name" "$@" > "$TMP/$name.log" 2>&1 < /dev/null || status=$?
    cat "$TMP/$name.log"
    if [ "$status" != 0 ] || ! grep -Fxq -- "$marker" "$TMP/$name.log"; then
        echo "FAIL $name $* (exit $status)"
        failed=1
    else
        echo "ok   $name $*"
    fi
}

build "$HERE/regress_dev_numbers.c"
build "$HERE/regress_user_range.c"
build "$HERE/regress_fd_close_race.c"
build "$HERE/regress_listen_twice.c"
build "$HERE/regress_long_strings.c"
build "$HERE/regress_flock_kinds.c"
build "$HERE/regress_mknod_exist.c"
build "$HERE/edges_mem2.c"
build "$PROJECT/tests/arm64/fuse/fusetest.c"
tar -C "$TMP/bin" -cf - . | guest /bin/sh -c 'mkdir -p /tmp/sanitizer-fixtures && tar -xf - -C /tmp/sanitizer-fixtures'

check regress_dev_numbers 'dev-numbers: 0 failure(s)'
check regress_user_range 'user-range: 0 failure(s)'
check fusetest 'fusetest-summary: 5 passed, 0 failed' races /mnt/sanitizer-races /mnt/sanitizer-races-2
check regress_fd_close_race 'fd-close-race: 0 failure(s)'
check regress_listen_twice 'listen-twice: 0 failure(s)'
check regress_long_strings 'long-strings: 0 failure(s)'
# The emulated flock's lock table, and mknod over existing entries.
check regress_flock_kinds 'flock-kinds: 0 failure(s)'
check regress_mknod_exist 'mknod-exist: 0 failure(s)' setup /tmp/sanitizer-mknod-exist
check regress_mknod_exist 'mknod-exist: 0 failure(s)' verify /tmp/sanitizer-mknod-exist

# Mappings moved, dropped, shared and looked at, by several threads too.
check edges_mem2 'edges_mem2: ok'

# Host-linked checks against the sanitizer build's own libraries.
host() {
    local name=$1 marker=$2 status=0
    if ! "${CC:-clang}" -O1 -Wall -fsanitize=address -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -I"$PROJECT" -I"$BUILD_DIR" \
            -pthread "$HERE/$name.c" -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" \
            "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/$name"; then
        echo "FAIL $name (does not build)"
        failed=1
        return
    fi
    timeout -k 5 120 "$TMP/$name" > "$TMP/$name.log" 2>&1 || status=$?
    cat "$TMP/$name.log"
    if [ "$status" != 0 ] || ! grep -Fxq -- "$marker" "$TMP/$name.log"; then
        echo "FAIL $name (exit $status)"
        failed=1
    else
        echo "ok   $name"
    fi
}
if [ -n "${BUILD_DIR:-}" ]; then
    host host_fd_refs fd-refs-ok
    host host_mount_app_only mount-app-only-ok
    host host_fakefs_cache fakefs-cache-ok
    # Sockets cut off and released while other threads wait on them.
    host host_net_listen_revoke net-listen-revoke-ok
fi

# The fakefs metadata cache: transcripts with and without it, and the
# chmod/stat race, under the sanitizer build.
if ! ISH_BIN="$ISH_BIN" ROOTFS="$ROOTFS" GUEST_CC="$GUEST_CC" STEPS=1500 SEEDS="1 2" \
        bash "$HERE/run_fakefs_meta.sh"; then
    echo "FAIL run_fakefs_meta.sh"
    failed=1
fi

guest /bin/rm -rf /tmp/sanitizer-fixtures > /dev/null 2>&1 || true
if [ "$failed" != 0 ]; then
    echo 'sanitizer-fixtures: FAILED'
    exit 1
fi
echo 'sanitizer-fixtures-ok'
