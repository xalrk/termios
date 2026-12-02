#!/bin/sh
# Run the snapshot and session-journal tests inside the Termios guest (the
# AArch64 interpreter built for Linux), on the guest's fakefs.
#
#   guest-run.sh WORKDIR [STEP...]
#
# Expects, relative to the repository root, build-arm64-linux/ish and an
# Alpine fakefs in alpine-arm64-fakefs (override with ISH_BIN and ROOTFS).
# The two tool directories are copied to WORKDIR/src, which is bind-mounted
# read-only at /mnt/src, and WORKDIR/out read-write at /mnt/out. Reports
# land in WORKDIR/out. Default steps: packages snapshot journal repeat probe.
#
# Workaround for the compute_relative_path bug in fs/fake.c (one ".." too
# many when the bind target is an ancestor of the fakefs): the repository,
# which holds the fakefs, is not bind-mounted; the tools are copied out.
# Bind the repository directly once that is fixed.
set -u

repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
mkdir -p "$1/out"
work=$(cd "$1" && pwd -P)
out=$work/out
src=$work/src
rm -rf "$src"
mkdir -p "$src/tools"
cp -R "$repo/tools/snapshot" "$repo/tools/session-journal" "$src/tools/"
ish=${ISH_BIN:-$repo/build-arm64-linux/ish}
rootfs=${ROOTFS:-$repo/alpine-arm64-fakefs}
timeout_s=${GUEST_STEP_TIMEOUT:-2400}
shift
[ $# -gt 0 ] || set -- packages snapshot journal repeat probe

nameserver=$(awk '/^nameserver/ { print $2; exit }' /run/systemd/resolve/resolv.conf 2>/dev/null)
[ -n "$nameserver" ] || nameserver=1.1.1.1

failures=0
for step in "$@"; do
    echo "== guest step $step"
    start=$(date +%s)
    # A pipe as standard input: the guest shell must not wait on the runner's
    # terminal. Emulator diagnostics on standard error go to the log too.
    : | ISH_BIND_MOUNTS="/mnt/src=$src:ro,/mnt/out=$out:rw" timeout "$timeout_s" \
        "$ish" -f "$rootfs" /bin/sh /mnt/src/tools/snapshot/tests/guest-steps.sh "$step" "$nameserver" \
        >"$out/step-$step.log" 2>&1
    rc=$?
    grep -v '^fakefs_bind_mount\|^create_relative_symlink' "$out/step-$step.log"
    # The emulator exits 0 even when its first process fails; the steps
    # script prints its own status line.
    if ! grep -q "^__STEP_STATUS 0$" "$out/step-$step.log"; then
        [ $rc -ne 0 ] || rc=1
    fi
    echo "== guest step $step: status $rc ($(( $(date +%s) - start )) s)"
    [ "$rc" -eq 0 ] || failures=$((failures + 1))
done
[ $failures -eq 0 ] || { echo "guest steps failed: $failures"; exit 1; }
