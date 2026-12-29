#!/usr/bin/env bash
# The guest fixtures on the kernel's Darwin code: the command-line runtime,
# built natively on an Apple silicon Mac with the app's options, is the nearest
# thing to the iPhone that a script can test. kqueue instead of epoll, Darwin's
# pipes, sockets, locks and threads, 16 KB pages, and APFS are the phone's.
#
#   run_darwin.sh prepare DIR   on AArch64 Linux: build the fixtures, check
#                               them against that kernel, leave them in DIR
#   run_darwin.sh build         on the Mac: build the runtime
#   run_darwin.sh run DIR       on the Mac: run them, with DIR from Linux
#
# BUILD_DIR is where the runtime is built (default build-arm64-darwin). RESULTS
# and ONLY are those of run_kernel_fixes.sh.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
mode=${1:-}
dir=${2:-}
BUILD_DIR="${BUILD_DIR:-$PROJECT/build-arm64-darwin}"

# The fixtures of tests/arm64 whose own scripts build and check on Linux:
#   program | arguments (@ is a directory of the test's own) | what it must
#   print: this at the start of a line, or "same" as on Linux | "guest" when
#   only the guest can run it
# Not among them: fs/cow-truncate. A Mac keeps what a private mapping of a file
# had when the file is truncated, and there is no fault to pass on.
arm64_tests() {
    cat <<'EOF'
fs/chroot-paths|@/chroot-paths.root|chroot-paths-ok|guest
fs/etxtbsy|@|etxtbsy-ok|
fs/exec-truncate|@|exec-truncate-ok|
fs/flock-nb|@/flock-nb.lock|same|
fs/opath|@|same|
fs/poll-kinds||same|
fs/poll-regular||same|
fs/pty-burst|raw|pty-burst-ok|
fs/pty-hangup||pty-hangup-ok|
fs/pty-kill|fg|pty-kill-ok|
fs/pty-kill|bg|pty-kill-ok|
fs/pty-kill|master-first|pty-kill-ok|
fs/pty-kill|concurrent|pty-kill-ok|
fs/pty-resize-exit|300 60|pty-resize-exit-ok|guest
fs/rwv2||same|
fs/short-read||short-read-ok|
fs/symlink-types|@|same|
fs/tmpfs-limits|@|tmpfs-limits-ok|guest
fs/tmpfs-ops|@|tmpfs-ops-done|guest
fs/umount-tmpfs|@|umount-tmpfs-ok|guest
memory/fault-resume|@|fault-resume-ok|
memory/helper-fault|@|helper-fault-ok|
memory/private-file-charge|accounting @|private-file-accounting ok|guest
memory/range-cost|check|range-cost-ok|guest
memory/ro-shared-mprotect|@|ro-shared-mprotect-ok|
memory/truncate-race|@ 5000|truncate-race-ok|
net/net-policy||net-policy-ok|guest
proc/memfd-prctl||memfd-prctl-ok|guest
proc/proc-mem-seek||proc-mem-seek-ok|
proc/proc-status||proc-status-ok|
proc/proc-zombie||same|
proc/uname-release|-termios|uname-release-ok|guest
signals/poke-stress||poke-stress-ok|
threads/thread-churn||same|
EOF
    local c
    for c in stream dgram seqpacket accepted dgram-named child peek ctrunc sender-closed in-flight-socket self \
            memfd limit full cycles in-flight-limit close-race; do
        echo "net/scm-rights|@ $c|scm-rights-ok|"
    done
}

# run_arm64 native|guest: each of them, with its programs in $dir/arm64.
run_arm64() {
    local lane=$1 test args want only name label log base status failed=0
    base=/tmp/arm64
    if [ "$lane" = native ]; then
        base=$(mktemp -d)
        mkdir "$base/work"
    fi
    log=$(mktemp)
    while IFS='|' read -r test args want only <&3; do
        name=${test##*/}
        label="$name${args:+ $args}"
        if [ -n "${ONLY:-}" ] && ! [[ $name =~ $ONLY ]]; then continue; fi
        if [ "$lane" = native ] && [ "$only" = guest ]; then continue; fi
        local cmd=(setsid -w "$dir/arm64/$name")
        [ "$lane" = native ] ||
            cmd=("$ISH_BIN" -f "$ROOTFS" /usr/bin/env SCM_RIGHTS_GUEST=1 "$base/$name")
        # The arguments are split on purpose.
        # shellcheck disable=SC2086
        set -- ${args//@/$base/work}
        status=0
        timeout -k 5 300 "${cmd[@]}" "$@" < /dev/null > "$log" 2> "$log.err" || status=$?
        if [ "$status" = 0 ] && [ "$want" = same ]; then
            if [ "$lane" = native ]; then cp "$log" "$dir/arm64/$name.out"
            else diff "$dir/arm64/$name.out" "$log" >> "$log.err" || status=differs; fi
        elif [ "$status" = 0 ] && ! grep -Eq "^$want( |:|$)" "$log"; then
            status='0, no result'
        fi
        if [ "$status" = 0 ]; then
            echo "ok   $label ($lane)"
        else
            echo "FAIL $label ($lane, exit $status)"
            tail -n 60 "$log" "$log.err"
            failed=1
        fi
        [ -z "${RESULTS:-}" ] || echo "$label|$lane|$([ "$status" = 0 ] && echo ok || echo FAIL)" >> "$RESULTS"
    done 3< <(arm64_tests)
    rm -f "$log" "$log.err"
    [ "$lane" = guest ] || rm -rf "$base"
    return "$failed"
}

case "$mode" in
prepare)
    test -n "$dir" || { echo 'usage: run_darwin.sh prepare DIR' >&2; exit 2; }
    mkdir -p "$dir"
    dir="$(cd "$dir" && pwd)"
    conf=$PROJECT/app/GuestARM64.xcconfig
    curl --fail --location --retry 3 --silent --show-error --output "$dir/root.tar.gz" \
        "https://$(sed -n 's/^ROOTFS_URL = //p' "$conf")"
    echo "$(sed -n 's/^ROOTFS_SHA256 = //p' "$conf")  $dir/root.tar.gz" | sha256sum -c -
    PREPARE="$dir/user-boundary" bash "$PROJECT/tests/user-boundary/run.sh"
    PREPARE=1 FIXTURES="$dir" bash "$HERE/run_kernel_fixes.sh"
    # The C library that the fixture linked to a shared one needs: the guest
    # is Alpine, and has only its own.
    mkdir -p "$dir/glibc" "$dir/arm64"
    cp -L /lib/ld-linux-aarch64.so.1 "$(dirname "$(gcc -print-file-name=libc.so.6)")/libc.so.6" "$dir/glibc/"
    for test in $(arm64_tests | cut -d'|' -f1 | sort -u); do
        "${CC:-clang}" -O2 -static -pthread -march=armv8.1-a -Wall -Wextra -Wno-missing-field-initializers -Werror \
            "$PROJECT/tests/arm64/$test.c" -o "$dir/arm64/${test##*/}" -lutil
    done
    run_arm64 native
    exit
    ;;
build)
    # The options of app/xcode-meson.sh for a release, but for the log, which
    # goes to standard error.
    test -d "$BUILD_DIR" || meson setup "$BUILD_DIR" "$PROJECT" -Dguest_arch=arm64 -Djit=false -Djit_emit=false \
        -Dbuildtype=debugoptimized -Db_ndebug=false
    ninja -C "$BUILD_DIR"
    test -s "$BUILD_DIR/vdso/arm64/libvdso.so.elf" ||
        { echo 'the vDSO was not built: ld.lld is missing' >&2; exit 1; }
    exit
    ;;
run) ;;
*)
    echo 'usage: run_darwin.sh prepare DIR | build | run DIR' >&2
    exit 2
    ;;
esac

test "$(uname -s) $(uname -m)" = 'Darwin arm64' || { echo 'an Apple silicon Mac is required' >&2; exit 1; }
test -d "$dir/bin" || { echo 'usage: run_darwin.sh run DIR, with DIR from run_darwin.sh prepare' >&2; exit 2; }
dir="$(cd "$dir" && pwd)"
export ISH_BIN="${ISH_BIN:-$BUILD_DIR/ish}" BUILD_DIR
work="$(mktemp -d)"
cleanup() {
    cd /
    hdiutil detach -quiet -force "$work/disk" 2> /dev/null || true
    rm -rf "$work"
}
trap cleanup EXIT

# The phone's file system tells names apart by case; a Mac's does not.
mkdir "$work/disk" "$work/bin"
hdiutil create -quiet -size 8g -type SPARSE -fs 'Case-sensitive APFS' -volname darwin-kernel "$work/disk.sparseimage"
hdiutil attach -quiet -nobrowse -mountpoint "$work/disk" "$work/disk.sparseimage"
mkdir "$work/disk/tmp"
export TMPDIR="$work/disk/tmp"

# macOS has no timeout. This one also prints where a program that hangs is.
cat > "$work/bin/timeout" <<'PERL'
#!/usr/bin/perl
use strict;
use Errno;
use POSIX;
my $after = 0;
if ($ARGV[0] eq '-k') { shift; $after = shift; }
my $limit = shift;
my $pid = fork;
if ($pid == 0) {
    setpgid(0, 0);
    exec { $ARGV[0] } @ARGV or POSIX::_exit(127);
}
my $late = 0;
$SIG{ALRM} = sub {
    if ($late++) { kill 'KILL', -$pid; return; }
    my $file = "$ENV{TMPDIR}/sample-$pid.txt";
    system("sample $pid 1 -mayDie -file $file > /dev/null 2>&1; sed -n '/^Call graph/,/^Total number/p' $file | head -n 250 >&2; rm -f $file");
    kill 'TERM', -$pid;
    alarm $after if $after;
};
alarm $limit;
while (waitpid($pid, 0) < 0) { last unless $!{EINTR}; }
my $status = $?;
exit 124 if $late;
exit($status & 127 ? 128 + ($status & 127) : $status >> 8);
PERL
chmod +x "$work/bin/timeout"
export PATH="$work/bin:$PATH"

# As many host descriptors as the app asks for at its start (app/main.m).
ulimit -n 10240

"$BUILD_DIR/tools/fakefsify" "$dir/root.tar.gz" "$work/disk/root" > /dev/null
failed=0
export ROOTFS="$work/disk/root"
tar -C "$dir" -cf - arm64 | "$ISH_BIN" -f "$ROOTFS" /bin/sh -c 'tar -xf - -C /tmp && mkdir -p /tmp/arm64/work'
tar -C "$dir/glibc" -cf - ld-linux-aarch64.so.1 libc.so.6 | "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /lib
# The names a Linux system has for a process's own descriptors: Alpine's
# archive has an empty /dev.
"$ISH_BIN" -f "$ROOTFS" /bin/sh -c 'cd /dev && for link in fd:/proc/self/fd stdin:fd/0 stdout:fd/1 stderr:fd/2; do
    test -L "${link%%:*}" || ln -s "${link#*:}" "${link%%:*}"; done'
FIXTURES="$dir" bash "$HERE/run_kernel_fixes.sh" || failed=1
echo '--- the fixtures of tests/arm64'
run_arm64 guest || failed=1
if [ -z "${ONLY:-}" ] || [[ user-boundary =~ $ONLY ]]; then
    echo '--- the ordinary user as a security boundary'
    FIXTURES="$dir/user-boundary" ROOTFS_ARCHIVE="$dir/root.tar.gz" FAKEFSIFY="$BUILD_DIR/tools/fakefsify" \
        bash "$PROJECT/tests/user-boundary/run.sh" || failed=1
fi
# Folders mounted from the Mac's own disk, which takes a name in other case or
# Unicode form for the same file. Its temporary folder is below /var, a link
# to /private/var; each of the two is mounted by one of these names.
mounted_names() {
    local mac session failed=0 spec
    mac=$(cd "$work" && pwd -P)
    mkdir "$mac/names" "$mac/names/plain" "$mac/names/private" "$mac/names/tools"
    cp "$PROJECT/tests/mounts/spelling.sh" "$mac/names/tools/"
    test -e "$mac/names/PLAIN" || { echo 'note the disk tells names apart by case'; return 1; }
    spec="/mnt/plain=${mac#/private}/names/plain,/mnt/private=$mac/names/private,/mnt/tools=$mac/names/tools:ro"
    echo "mounted: $spec"
    # What the volume does with the time a file was made (fs/fake.c, bind_set_times).
    touch "$mac/names/born"
    echo "made at $(stat -f %B "$mac/names/born")"
    touch -t 200001010000 "$mac/names/born"
    echo "made at $(stat -f %B "$mac/names/born") with a change in 2000"
    for session in 1 2 3; do
        local folder name=host
        [ "$session" = 1 ] || name=next
        if [ "$session" = 3 ]; then
            name=third
            for folder in plain private; do
                mkdir "$mac/names/$folder/Docs"
                echo 'new text' > "$mac/names/$folder/Docs/plan"
                echo 'new text' > "$mac/names/$folder/moved" && mv "$mac/names/$folder/moved" "$mac/names/$folder/pair-b"
            done
            # Another inode number, as in a copied system.
            cp "$ROOTFS/meta.db" "$ROOTFS/meta.copy" && mv "$ROOTFS/meta.copy" "$ROOTFS/meta.db"
        fi
        for folder in plain private; do
            echo mac > "$mac/names/$folder/$name.txt"
            echo mac > "$mac/names/$folder/$name-$(printf 'caf\303\251')"
            mkdir "$mac/names/$folder/$name-dir"
            echo mac > "$mac/names/$folder/$name-dir/inner.txt"
        done
        for folder in plain private; do
            ISH_BIND_MOUNTS=$spec ISH_BIND_OWNER=1000:1000:/home/walker timeout -k 5 300 "$ISH_BIN" -f "$ROOTFS" \
                /bin/sh /mnt/tools/spelling.sh "$session" "/mnt/$folder" < /dev/null 2>&1 || failed=1
        done
    done
    return "$failed"
}
if [ -z "${ONLY:-}" ] || [[ mounted-names =~ $ONLY ]]; then
    echo '--- the names of files in mounted folders'
    status=ok
    mounted_names || { status=FAIL; failed=1; }
    echo "$status mounted-names (guest)"
    [ -z "${RESULTS:-}" ] || echo "mounted-names|guest|$status" >> "$RESULTS"
fi
if [ "$failed" != 0 ]; then
    echo 'darwin-kernel: FAILED'
    exit 1
fi
echo 'darwin-kernel-ok'
