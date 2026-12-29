#!/bin/sh
# Guest side of guest-run.sh: one step per invocation.
#
#   guest-steps.sh STEP NAMESERVER
#
# Runs inside the Termios guest. /mnt/src holds the tools (read-only), copied
# to /root/src, and /mnt/out is the report directory. Prints "__STEP_STATUS N" last.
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
# The guest refused to execute programs on the read-only bind mount (status
# 126, Permission denied); say whether it still does, and run the tools from
# a copy on the fakefs either way.
/mnt/src/tools/session-journal/termios-journal status >/dev/null 2>&1
echo "executing a program on the bind mount: status $?"
rm -rf /root/src && cp -R /mnt/src /root/src || exit 1
src=/root/src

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
        python3 "$src/tools/session-journal/tests/shellcost.py" 50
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
    # One process per test, each with a time limit, so that one hang cannot
    # hide the other results.
    cd "$src/tools/session-journal/tests" || return 1
    tests=$(python3 -c 'import unittest
for c in unittest.defaultTestLoader.loadTestsFromName("test_journal"):
    for t in c:
        print(t.id())')
    failed=0
    # The per-prompt cost limit (5 ms) is wall-clock time: under the
    # interpreter on a shared runner it measures the emulator and the
    # runner more than the journal. Here it is measured and reported
    # (journal-report.md) against a loose bound; the native job keeps 5 ms.
    for t in $tests; do
        TJ_REPORT=$out/journal-report.md TJ_TEST_TIMEOUT=600 TJ_MAX_OVERHEAD_MS=${TJ_MAX_OVERHEAD_MS:-40} \
            timeout 700 python3 -m unittest -v "$t" 2>&1 ||
            failed=$((failed + 1))
    done
    echo "journal tests failed: $failed"
    [ "$failed" -eq 0 ]
}

# shellcheck disable=SC2329 # called as "step_$step"
step_repeat() {
    # The bash crash-recovery test, 30 times: a flaky recovery is a defect.
    cd "$src/tools/session-journal/tests" || return 1
    pass=0
    i=1
    while [ "$i" -le 30 ]; do
        if python3 -m unittest test_journal.CrashRecovery.test_bash >/tmp/repeat.log 2>&1; then
            pass=$((pass + 1))
        else
            echo "run $i failed:"
            tail -n 30 /tmp/repeat.log
        fi
        i=$((i + 1))
    done
    printf '## Bash crash-recovery test in the guest, repeated\n\n%d of 30 passed.\n' "$pass" | tee "$out/repeat-report.md"
    [ "$pass" -eq 30 ]
}

case $step in
    packages|probe|snapshot|journal|repeat) "step_$step"; rc=$? ;;
    *) echo "unknown step $step"; rc=2 ;;
esac
echo "__STEP_STATUS $rc"
exit "$rc"
