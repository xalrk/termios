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
FIXTURES="$dir" ROOTFS="$work/disk/root" bash "$HERE/run_kernel_fixes.sh" || failed=1
if [ -z "${ONLY:-}" ] || [[ user-boundary =~ $ONLY ]]; then
    echo '--- the ordinary user as a security boundary'
    FIXTURES="$dir/user-boundary" ROOTFS_ARCHIVE="$dir/root.tar.gz" FAKEFSIFY="$BUILD_DIR/tools/fakefsify" \
        bash "$PROJECT/tests/user-boundary/run.sh" || failed=1
fi
if [ "$failed" != 0 ]; then
    echo 'darwin-kernel: FAILED'
    exit 1
fi
echo 'darwin-kernel-ok'
