#!/bin/sh
# Guest side of guest-run.sh: one step per invocation.
#
#   guest-steps.sh STEP NAMESERVER
#
# Runs inside the TermiOS guest. /mnt/src is the repository (read-only) and
# /mnt/out the report directory. Prints "__STEP_STATUS N" last.
set -u
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/root LANG=C.UTF-8
export PYTHONDONTWRITEBYTECODE=1
step=$1
nameserver=${2:-1.1.1.1}
src=/mnt/src
out=/mnt/out
# Test trees live on the guest's own fakefs, not on the bind mounts.
export TMPDIR=/root/test-tmp
mkdir -p "$TMPDIR"

# shellcheck disable=SC2329 # called as "step_$step"
step_packages() {
    printf 'nameserver %s\n' "$nameserver" >/etc/resolv.conf
    apk update || { sed -i 's|https://|http://|g' /etc/apk/repositories; apk update; } || return 1
    apk add --no-cache python3 git bash zsh || return 1
    python3 --version && git --version && bash --version | head -1 && zsh --version
    busybox | head -1
}

# shellcheck disable=SC2329 # called as "step_$step"
step_probe() {
    {
        echo "## Guest filesystem capabilities"
        echo
        echo "Probed by tools/snapshot/tests/fscaps.py inside the guest."
        echo
        python3 "$src/tools/snapshot/tests/fscaps.py" /root /tmp
    } >"$out/fscaps.md"
    rc=$?
    cat "$out/fscaps.md"
    {
        echo "## Shell operation costs in the guest"
        echo
        python3 "$src/tools/session-journal/tests/shellcost.py" 200
    } >"$out/shellcost.md" || rc=1
    cat "$out/shellcost.md"
    return "$rc"
}

# shellcheck disable=SC2329 # called as "step_$step"
step_snapshot() {
    cd "$src/tools/snapshot/tests" || return 1
    TSNAP_REPORT=$out/snapshot-report.md python3 -m unittest -v test_snapshot 2>&1
}

# shellcheck disable=SC2329 # called as "step_$step"
step_journal() {
    cd "$src/tools/session-journal/tests" || return 1
    TJ_REPORT=$out/journal-report.md python3 -m unittest -v test_journal 2>&1
}

case $step in
    packages|probe|snapshot|journal) "step_$step"; rc=$? ;;
    *) echo "unknown step $step"; rc=2 ;;
esac
echo "__STEP_STATUS $rc"
exit "$rc"
