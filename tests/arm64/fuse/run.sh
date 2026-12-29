#!/usr/bin/env bash
# FUSE acceptance stages for the Linux CLI build. Each stage appends
# "stage<TAB>check<TAB>ok|fail|info<TAB>detail" lines to $FUSE_OUT/results.tsv.
#
#   run.sh rootfs    prepare an Alpine fakefs from the pinned minirootfs
#   run.sh proto     test daemon (raw protocol), natively and in the guest
#   run.sh bench     kernel round trip with the test daemon, native and guest
#   run.sh libfuse   libfuse 3.18.3 example filesystems built in the guest
#   run.sh sshfs     sshfs against a throwaway sshd on the runner, plus perf
#   run.sh git       git clone and a small build on an sshfs mount
#   run.sh rclone    rclone mount with a local backend
#
# Only "proto" fails the job; the other stages record what works.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
OUT=${FUSE_OUT:-$PROJECT/fuse-results}
RESULTS=$OUT/results.tsv
SSH_PORT=${SSH_PORT:-2222}
LIBFUSE_URL=https://github.com/libfuse/libfuse/releases/download/fuse-3.18.3/fuse-3.18.3.tar.gz
LIBFUSE_SHA256=bcd19582c5e30f7fe45dd86a5540e998590aa01903afc7ebcbeea6c8ac5421ee
mkdir -p "$OUT"
touch "$RESULTS"

record() { printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "${4:-}" | tee -a "$RESULTS"; }
guest() { timeout -k 10 "${GUEST_TIMEOUT:-900}" "$ISH_BIN" -f "$ROOTFS" "$@"; }
# put <host file> <guest dir>
put() { tar -C "$(dirname "$1")" -cf - "$(basename "$1")" | guest /bin/tar -xf - -C "$2"; }
# Collects "RESULT name status detail" lines printed by a guest script.
collect() {
    local stage=$1 log=$2
    grep '^RESULT ' "$log" | while read -r _ name status detail; do
        record "$stage" "$name" "$status" "$detail"
    done
}

# Native runs use a static glibc build; the guest gets a static musl build,
# like the Alpine programs it runs (static glibc pthread_create fails in the
# guest, see "pthread-min").
fusetest_bin() {
    if [ ! -x "$OUT/fusetest" ]; then
        "${CC:-clang}" -O2 -static -pthread -Wall -Wextra -o "$OUT/fusetest" "$HERE/fusetest.c" || return 1
        mkdir -p "$OUT/musl"
        musl-gcc -O2 -static -pthread -Wall -Wextra -o "$OUT/musl/fusetest" "$HERE/fusetest.c" || return 1
        put "$OUT/musl/fusetest" /tmp || return 1
        cp "$OUT/fusetest" "$OUT/fusetest-glibc"
        put "$OUT/fusetest-glibc" /tmp || return 1
    fi
}

apk_add() {
    local stage=$1; shift
    local start=$SECONDS
    if guest /bin/sh -c "apk add --no-cache $*" > "$OUT/apk-$stage.log" 2>&1; then
        record "$stage" "apk-add" info "$* in $((SECONDS - start))s"
    else
        record "$stage" "apk-add" fail "$(tail -n 3 "$OUT/apk-$stage.log" | tr '\n' ' ')"
        return 1
    fi
}

stage_rootfs() {
    local url sha tarball
    url=$(sed -n 's/^ROOTFS_URL = //p' "$PROJECT/app/GuestARM64.xcconfig")
    sha=$(sed -n 's/^ROOTFS_SHA256 = //p' "$PROJECT/app/GuestARM64.xcconfig")
    tarball=$OUT/$(basename "$url")
    curl -fsSL --retry 3 -o "$tarball" "https://$url"
    echo "$sha  $tarball" | sha256sum -c - || exit 1
    rm -rf "$ROOTFS"
    "$PROJECT/build-arm64-linux/tools/fakefsify" "$tarball" "$ROOTFS" || exit 1
    guest /bin/sh -c "grep -q '^nameserver' /etc/resolv.conf 2>/dev/null || echo 'nameserver 1.1.1.1' > /etc/resolv.conf; \
        sed -i 's|https://|http://|g' /etc/apk/repositories; apk update" > "$OUT/apk-update.log" 2>&1 \
        || { tail -n 20 "$OUT/apk-update.log"; exit 1; }
    record rootfs prepared info "$(basename "$url")"
}

stage_proto() {
    fusetest_bin || { record proto build fail "compile"; return 1; }
    local native_rc guest_rc
    sudo timeout -k 5 300 "$OUT/fusetest" all /tmp/fusetest-native-a /tmp/fusetest-native-b > "$OUT/proto-native.log" 2>&1
    native_rc=$?
    guest /tmp/fusetest all /mnt/fusetest-a /mnt/fusetest-b > "$OUT/proto-guest.log" 2>&1
    guest_rc=$?
    # threads of one process on a FUSE file, and the same without FUSE
    sudo timeout -k 5 120 "$OUT/fusetest" threads /tmp/fusetest-native-t > "$OUT/threads-native.log" 2>&1
    record proto threads-native info "exit $? $(tr '\n' ' ' < "$OUT/threads-native.log")"
    GUEST_TIMEOUT=300 guest /tmp/fusetest threads /mnt/fusetest-t > "$OUT/threads-guest.log" 2>&1
    record proto threads-guest-fuse info "exit $? $(tail -n 3 "$OUT/threads-guest.log" | tr '\n' ' ')"
    GUEST_TIMEOUT=120 guest /tmp/fusetest-glibc pthread-min > "$OUT/pthread-min.log" 2>&1
    record proto pthread-min-guest-glibc info "exit $? $(tr '\n' ' ' < "$OUT/pthread-min.log")"
    GUEST_TIMEOUT=300 guest /tmp/fusetest threads-plain /tmp/threads-plain > "$OUT/threads-plain.log" 2>&1
    record proto threads-guest-plain info "exit $? $(tail -n 3 "$OUT/threads-plain.log" | tr '\n' ' ')"
    echo "--- native (exit $native_rc)"; cat "$OUT/proto-native.log"
    echo "--- guest (exit $guest_rc)"; cat "$OUT/proto-guest.log"
    grep -E '^(ok|FAIL) ' "$OUT/proto-native.log" | sed 's/:.*//' | sort > "$OUT/proto-native.set"
    grep -E '^(ok|FAIL) ' "$OUT/proto-guest.log" | sed 's/:.*//' | sort > "$OUT/proto-guest.set"
    while read -r line; do
        local status=${line%% *} name=${line#* }
        if grep -qx "ok $name" "$OUT/proto-native.set"; then
            record proto "$name" "$([ "$status" = ok ] && echo ok || echo fail)" "native ok"
        else
            record proto "$name" "$([ "$status" = ok ] && echo ok || echo fail)" "native: $(grep -E "^(ok|FAIL) $name" "$OUT/proto-native.log" | head -1)"
        fi
    done < "$OUT/proto-guest.set"
    grep '^info ' "$OUT/proto-native.log" | sed 's/^info /native /' | while read -r l; do record proto "${l%%:*}" info "${l#*: }"; done
    grep '^info ' "$OUT/proto-guest.log" | sed 's/^info /guest /' | while read -r l; do record proto "${l%%:*}" info "${l#*: }"; done
    # one descriptor used by several threads at once (clone, readdir)
    sudo timeout -k 5 300 "$OUT/fusetest" races /tmp/fusetest-native-r /tmp/fusetest-native-r2 > "$OUT/races-native.log" 2>&1
    record proto races-native info "exit $? $(tail -n 1 "$OUT/races-native.log")"
    GUEST_TIMEOUT=600 guest /tmp/fusetest races /mnt/fusetest-r /mnt/fusetest-r2 > "$OUT/races-guest.log" 2>&1
    local races_rc=$?
    cat "$OUT/races-guest.log"
    grep -E '^(ok|FAIL) ' "$OUT/races-guest.log" | while read -r st name rest; do
        record proto "$name" "$([ "$st" = ok ] && echo ok || echo fail)" "guest ${rest#: }"
    done
    # request timeout (emulator only: Linux configures it differently)
    ISH_FUSE_REQUEST_TIMEOUT=2 guest /tmp/fusetest abort-timeout /mnt/fusetest-timeout > "$OUT/timeout-guest.log" 2>&1
    local timeout_rc=$?
    cat "$OUT/timeout-guest.log"
    grep -E '^(ok|FAIL) ' "$OUT/timeout-guest.log" | while read -r st name rest; do
        record proto "$name" "$([ "$st" = ok ] && echo ok || echo fail)" "guest only ${rest#: }"
    done
    if ! diff "$OUT/proto-native.set" "$OUT/proto-guest.set"; then
        echo "native and guest results differ"
    fi
    [ "$native_rc" = 0 ] && [ "$guest_rc" = 0 ] && [ "$timeout_rc" = 0 ] && [ "$races_rc" = 0 ]
}

stage_bench() {
    fusetest_bin || return 1
    sudo "$OUT/fusetest" bench /tmp/fusetest-bench 5000 > "$OUT/bench-native.log" 2>&1
    record bench native info "$(grep '^bench' "$OUT/bench-native.log")"
    guest /tmp/fusetest bench /mnt/fusetest-bench 1000 > "$OUT/bench-guest.log" 2>&1
    record bench guest info "$(grep '^bench' "$OUT/bench-guest.log" || tail -n 3 "$OUT/bench-guest.log")"
    # the same measurement without FUSE: guest tmp directory on fakefs
    guest /bin/sh -c 'dd if=/dev/zero of=/tmp/plain.bin bs=1M count=4 2>/dev/null; /tmp/fusetest opbench /tmp/plain.bin 1000; /tmp/fusetest seq /tmp/plain.bin; rm /tmp/plain.bin' \
        > "$OUT/bench-guest-fakefs.log" 2>&1
    record bench guest-fakefs-baseline info "$(tr '\n' ' ' < "$OUT/bench-guest-fakefs.log")"
}

stage_libfuse() {
    local src=$OUT/libfuse
    mkdir -p "$src"
    curl -fsSL --retry 5 --retry-all-errors -o "$src/fuse.tar.gz" "$LIBFUSE_URL" ||
        { record libfuse download fail "curl exit $?"; return 0; }
    echo "$LIBFUSE_SHA256  $src/fuse.tar.gz" | sha256sum -c - || { record libfuse download fail checksum; return 0; }
    tar -C "$src" -xzf "$src/fuse.tar.gz" fuse-3.18.3/example
    mkdir -p "$src/fx"
    cp "$src/fuse-3.18.3/example/"{hello.c,hello_ll.c,passthrough.c,passthrough_ll.c,passthrough_helpers.h} "$src/fx/"
    cat "$HERE/guest-common.sh" "$HERE/guest-libfuse.sh" > "$src/fx/guest-libfuse.sh"
    apk_add libfuse build-base fuse3 fuse3-dev pkgconf || return 0
    put "$src/fx" /root
    guest /bin/sh /root/fx/guest-libfuse.sh > "$OUT/libfuse.log" 2>&1
    cat "$OUT/libfuse.log"
    collect libfuse "$OUT/libfuse.log"
}

sshd_start() {
    local d=$OUT/sshd
    rm -rf "$d"; mkdir -p "$d" "$OUT/export/tree"
    ssh-keygen -q -t ed25519 -N '' -f "$d/host_key"
    ssh-keygen -q -t ed25519 -N '' -f "$d/client_key"
    cp "$d/client_key.pub" "$d/authorized_keys"
    chmod 600 "$d/authorized_keys"
    cat > "$d/sshd_config" <<EOF
Port $SSH_PORT
ListenAddress 127.0.0.1
HostKey $d/host_key
AuthorizedKeysFile $d/authorized_keys
PasswordAuthentication no
KbdInteractiveAuthentication no
StrictModes no
UsePAM yes
PidFile $d/sshd.pid
Subsystem sftp internal-sftp
EOF
    sudo mkdir -p /run/sshd
    sudo /usr/sbin/sshd -t -f "$d/sshd_config" || return 1
    sudo /usr/sbin/sshd -f "$d/sshd_config" -E "$d/sshd.log" || return 1
    if ! ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -i "$d/client_key" \
            -p "$SSH_PORT" "$(id -un)@127.0.0.1" true > "$d/probe.log" 2>&1; then
        echo "--- native ssh probe failed"; cat "$d/probe.log"; sudo cat "$d/sshd.log"
        return 1
    fi
    printf 'hello from runner\n' > "$OUT/export/hello.txt"
    for i in $(seq 1 200); do printf 'file %d\n' "$i" > "$OUT/export/tree/f$i.txt"; done
    mkdir -p "$OUT/keyput/.ssh"
    cp "$d/client_key" "$OUT/keyput/.ssh/fuse_test_key"
    chmod 700 "$OUT/keyput/.ssh"; chmod 600 "$OUT/keyput/.ssh/fuse_test_key"
    guest /bin/mkdir -p /root/.ssh
    tar -C "$OUT/keyput/.ssh" -cf - fuse_test_key | guest /bin/tar -xf - -C /root/.ssh
}

native_sshfs_perf() {
    local m=/tmp/native-sshfs
    mkdir -p "$m"
    sshfs -o "StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null,IdentityFile=$OUT/sshd/client_key,port=$SSH_PORT" \
        "$(id -un)@127.0.0.1:$OUT/export" "$m" || { record sshfs native-mount fail "sshfs exit $?"; return; }
    "$OUT/fusetest" seqw "$m/native-w.bin" 8 > "$OUT/sshfs-native-perf.log" 2>&1
    "$OUT/fusetest" seq "$m/native-w.bin" >> "$OUT/sshfs-native-perf.log" 2>&1
    "$OUT/fusetest" opbench "$m/hello.txt" 200 >> "$OUT/sshfs-native-perf.log" 2>&1
    local s=$SECONDS; ls -lR "$m/tree" > /dev/null; echo "lsR_secs=$((SECONDS - s))" >> "$OUT/sshfs-native-perf.log"
    fusermount3 -u "$m"
    rm -f "$OUT/export/native-w.bin"
    record sshfs native-perf info "$(tr '\n' ' ' < "$OUT/sshfs-native-perf.log")"
    # the same without the Linux page cache, closer to this kernel's model
    sshfs -o "direct_io,StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null,IdentityFile=$OUT/sshd/client_key,port=$SSH_PORT" \
        "$(id -un)@127.0.0.1:$OUT/export" "$m" || return
    "$OUT/fusetest" seqw "$m/native-w.bin" 8 > "$OUT/sshfs-native-direct.log" 2>&1
    "$OUT/fusetest" seq "$m/native-w.bin" >> "$OUT/sshfs-native-direct.log" 2>&1
    "$OUT/fusetest" opbench "$m/hello.txt" 200 >> "$OUT/sshfs-native-direct.log" 2>&1
    fusermount3 -u "$m"
    rm -f "$OUT/export/native-w.bin"
    record sshfs native-perf-direct-io info "$(tr '\n' ' ' < "$OUT/sshfs-native-direct.log")"
}

stage_sshfs() {
    fusetest_bin || return 0
    sshd_start || { record sshfs sshd fail "could not start"; return 0; }
    apk_add sshfs sshfs openssh-client fuse3 || return 0
    cat "$HERE/guest-common.sh" "$HERE/guest-sshfs.sh" > "$OUT/guest-sshfs.sh"
    put "$OUT/guest-sshfs.sh" /root
    guest /bin/sh /root/guest-sshfs.sh "$(id -un)" "$SSH_PORT" "$OUT/export" > "$OUT/sshfs.log" 2>&1
    cat "$OUT/sshfs.log"
    collect sshfs "$OUT/sshfs.log"
    # host-side checks of what the guest wrote
    if [ "$(cat "$OUT/export/renamed.txt" 2>/dev/null)" = "written in guest" ]; then
        record sshfs host-sees-write ok
    else
        record sshfs host-sees-write fail "$(ls -la "$OUT/export" | head -n 20 | tr '\n' ' ')"
    fi
    local want got
    want=$(cut -d ' ' -f 1 "$OUT/export/big.bin.sha256" 2>/dev/null)
    got=$(sha256sum "$OUT/export/big.bin" 2>/dev/null | cut -d ' ' -f 1)
    if [ -n "$want" ] && [ "$want" = "$got" ]; then
        record sshfs host-checksum ok "$got"
    else
        record sshfs host-checksum fail "guest $want host $got"
    fi
    native_sshfs_perf
}

stage_git() {
    [ -f "$OUT/sshd/sshd.pid" ] || sshd_start || return 0
    local r=$OUT/export/repo-src
    rm -rf "$r" "$OUT/export/repo.git" "$OUT/export/work"
    mkdir -p "$r"
    printf '#include <stdio.h>\nint main(void) { puts("built on sshfs"); return 0; }\n' > "$r/hello.c"
    printf 'hello: hello.c\n\tcc -O2 -o hello hello.c\n' > "$r/Makefile"
    git -C "$r" init -q -b main
    git -C "$r" -c user.name=t -c user.email=t@example.invalid add .
    git -C "$r" -c user.name=t -c user.email=t@example.invalid commit -q -m init
    git clone -q --bare "$r" "$OUT/export/repo.git"
    apk_add git git build-base sshfs openssh-client fuse3 || return 0
    cat "$HERE/guest-common.sh" "$HERE/guest-git.sh" > "$OUT/guest-git.sh"
    put "$OUT/guest-git.sh" /root
    guest /bin/sh /root/guest-git.sh "$(id -un)" "$SSH_PORT" "$OUT/export" > "$OUT/git.log" 2>&1
    cat "$OUT/git.log"
    collect git "$OUT/git.log"
    # the same clone on the runner's own kernel and sshfs
    local m=/tmp/native-gitfs
    mkdir -p "$m"
    if sshfs -o "StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null,IdentityFile=$OUT/sshd/client_key,port=$SSH_PORT" \
            "$(id -un)@127.0.0.1:$OUT/export" "$m"; then
        rm -rf "$m/native-work"
        if git clone -q "$m/repo.git" "$m/native-work" > "$OUT/git-native.log" 2>&1; then
            record git native-clone-hardlinks ok
        else
            record git native-clone-hardlinks info "$(tr '\n' ' ' < "$OUT/git-native.log")"
        fi
        rm -rf "$m/native-work"
        fusermount3 -u "$m"
    fi
}

stage_rclone() {
    apk_add rclone rclone fuse3 || return 0
    cat "$HERE/guest-common.sh" "$HERE/guest-rclone.sh" > "$OUT/guest-rclone.sh"
    put "$OUT/guest-rclone.sh" /root
    GUEST_TIMEOUT=1500 guest /bin/sh /root/guest-rclone.sh > "$OUT/rclone.log" 2>&1
    record rclone guest-exit info "$?"
    cat "$OUT/rclone.log"
    collect rclone "$OUT/rclone.log"
}

case "${1:-}" in
    rootfs) stage_rootfs ;;
    proto) stage_proto ;;
    bench) stage_bench ;;
    libfuse) stage_libfuse ;;
    sshfs) stage_sshfs ;;
    git) stage_git ;;
    rclone) stage_rclone ;;
    *) echo "usage: $0 rootfs|proto|bench|libfuse|sshfs|git|rclone" >&2; exit 2 ;;
esac
