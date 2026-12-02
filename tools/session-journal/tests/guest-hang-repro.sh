#!/bin/sh
# Find which shell operation hangs (or crawls) inside the Termios guest, and
# whether the emulator is spinning or blocked when it does.
#
#   guest-hang-repro.sh OUTDIR [SHELL...]
#
# Runs on the AArch64 Linux host. Expects build-arm64-linux/ish and an Alpine
# fakefs with bash and zsh installed (override with ISH_BIN and ROOTFS). For
# each shell (default: sh bash zsh) and each operation it starts the emulator
# with one loop of N iterations as the guest's first process, directly, with
# no Python in between. A loop that runs longer than LIMIT seconds is
# diagnosed: CPU time of every host thread over 5 seconds (spinning threads
# gain time, blocked ones do not), the host kernel's wait channel of each
# thread, and, when gdb is installed, a backtrace of every thread. Then it is
# killed. Results: OUTDIR/hang-report.md and one log per case.
#
# Environment: N (iterations, default 20), LIMIT (seconds, default 90).
set -u
export LC_ALL=C

repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
shift
ish=${ISH_BIN:-$repo/build-arm64-linux/ish}
rootfs=${ROOTFS:-$repo/alpine-arm64-fakefs}
n=${N:-20}
limit=${LIMIT:-90}
[ $# -gt 0 ] || set -- sh bash zsh
report=$out/hang-report.md

# name|operation[|iterations]; the loop body runs N times unless given.
# The last two cases are the smallest reproductions: one read of a /proc
# file by BusyBox's read builtin, and poll(2) on a /proc file from Python
# (Linux reports a regular or /proc file readable at once; the case prints
# what poll returned within 2 seconds).
# shellcheck disable=SC2016
ops='builtin|:
cmdsub|x=$(:)
append|printf "x\n" >>/tmp/hang-append
uptime|read u x </proc/uptime
exec|/bin/true
pipe|: | :
subshell|( : )
tail|x=$(tail -n 1 /etc/passwd)
background|: & wait
read-once|read x </proc/uptime|1
poll-proc|python3 -c "import select; f = open(\"/proc/uptime\"); p = select.poll(); p.register(f, select.POLLIN); print(\"poll:\", p.poll(2000))"|1'

ticks() {
    # utime+stime of every host thread of process $1: "tid ticks wchan"
    for t in /proc/"$1"/task/*; do
        [ -r "$t/stat" ] || continue
        s=$(sed 's/.*) //' "$t/stat")
        # fields after the comm: state is 1, utime 12, stime 13
        # shellcheck disable=SC2086
        set -- $s
        u=${12:-0}
        k=${13:-0}
        w=$(cat "$t/wchan" 2>/dev/null)
        echo "${t##*/} $((u + k)) $1 ${w:-?}"
    done
}

{
    echo "## Guest shell operations: hang search"
    echo
    echo "$n iterations per case, limit $limit s. Emulator: \`$ish\`."
    echo
    echo "| Shell | Operation | Result | Seconds | ms per iteration |"
    echo "|---|---|---|---|---|"
} >"$report"

for shell in "$@"; do
    printf '%s\n' "$ops" | while IFS='|' read -r name op iters; do
        iters=${iters:-$n}
        if [ "$name" = poll-proc ] && [ "$shell" != sh ]; then
            continue
        fi
        case_log=$out/hang-$shell-$name.log
        script="i=0; while [ \$i -lt $iters ]; do $op; i=\$((i+1)); done; echo LOOP_DONE"
        start=$(date +%s.%N)
        : | "$ish" -f "$rootfs" "/bin/$shell" -c "$script" >"$case_log" 2>&1 &
        pid=$!
        result=ok
        while kill -0 "$pid" 2>/dev/null; do
            now=$(date +%s.%N)
            if [ "$(echo "$now - $start > $limit" | bc)" = 1 ]; then
                result=timeout
                break
            fi
            sleep 0.2
        done
        if [ "$result" = timeout ]; then
            {
                echo "== timeout after $limit s: $shell: $op"
                echo "== host threads: tid ticks state wchan (first sample)"
                ticks "$pid" | tee "$out/.t1"
                sleep 5
                echo "== host threads 5 s later"
                ticks "$pid" | tee "$out/.t2"
                echo "== ticks gained in 5 s (100 ticks = one CPU second)"
                join "$out/.t1" "$out/.t2" | awk '{ print $1, $5 - $2, $6, $7 }'
                if command -v gdb >/dev/null 2>&1; then
                    echo "== backtraces"
                    sudo -n gdb -p "$pid" -batch -ex "set pagination off" -ex "thread apply all bt 20" 2>&1 |
                        grep -v '^\[New LWP\|^warning:' | head -n 400
                fi
            } >>"$case_log" 2>&1
            spinning=$(join "$out/.t1" "$out/.t2" | awk '$5 - $2 > 50 { c++ } END { print c + 0 }')
            result="timeout ($spinning thread(s) spinning)"
            kill -KILL "$pid" 2>/dev/null
        fi
        wait "$pid" 2>/dev/null
        end=$(date +%s.%N)
        secs=$(echo "$end - $start" | bc)
        if [ "$result" = ok ] && ! grep -q LOOP_DONE "$case_log"; then
            result="exited early: $(grep -v '^GUEST_SHUTDOWN' "$case_log" | tail -n 1)"
        fi
        per=$(echo "scale=1; $secs * 1000 / $iters" | bc)
        if [ "$name" = poll-proc ]; then
            result="$result; $(grep '^poll:' "$case_log" | head -n 1)"
        fi
        # shellcheck disable=SC2016
        printf '| %s | `%s` | %s | %.1f | %s |\n' "$shell" "$op" "$result" "$secs" "$per" >>"$report"
        echo "$shell $name: $result (${secs}s)"
    done
done
rm -f "$out/.t1" "$out/.t2"
cat "$report"
