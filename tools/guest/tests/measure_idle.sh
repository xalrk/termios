#!/usr/bin/env bash
# Measures the host CPU time the emulator uses while the guest is idle, with
# and without termios jobd, on an AArch64 Linux host with the command-line
# build. Prints one JSON object per case.
#
#   measure_idle.sh ISH FAKEFS [SECONDS]
#
# The tools must be installed in the guest at /opt/jobspool (as the CI
# workflow does). SETTLE (default 60) is how long each guest runs before the
# measurement starts, so start-up is not counted.
set -euo pipefail

ish=$1
fakefs=$2
seconds=${3:-120}
settle=${SETTLE:-60}
tck=$(getconf CLK_TCK)

cpu_ticks() {
    # utime + stime of the whole emulator process (all threads), fields 14 and 15.
    local stat
    stat=$(cat "/proc/$1/stat")
    stat=${stat##*) }
    set -- $stat
    echo $((${12} + ${13}))
}

measure() {
    local label=$1 command=$2 pid a b
    "$ish" -f "$fakefs" /bin/sh -c "$command" </dev/null >/dev/null 2>&1 &
    pid=$!
    sleep "$settle"
    if ! kill -0 "$pid" 2>/dev/null; then
        echo "{\"case\": \"$label\", \"error\": \"the guest exited during start-up\"}"
        return
    fi
    a=$(cpu_ticks "$pid")
    sleep "$seconds"
    b=$(cpu_ticks "$pid")
    kill -TERM "$pid" 2>/dev/null || true
    sleep 2
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    awk -v l="$label" -v a="$a" -v b="$b" -v t="$tck" -v s="$seconds" 'BEGIN {
        cpu = (b - a) / t
        printf "{\"case\": \"%s\", \"seconds\": %d, \"cpu_seconds\": %.3f, \"cpu_percent\": %.3f}\n", l, s, cpu, 100 * cpu / s
    }'
}

prepare='rm -rf /tmp/idle && mkdir -p /tmp/idle && chmod 700 /tmp/idle'
export_env='export TERMIOS_SPOOL=/tmp/idle/spool TERMIOS_JOBS_CONF=/tmp/idle/jobs.conf HOME=/root'

measure "guest idle (sleep only)" "sleep 100000"
measure "termios jobd, default settings" \
    "$prepare && printf 'pointer_file =\n' > /tmp/idle/jobs.conf && $export_env && (python3 -I /opt/jobspool/termios-jobd &) ; sleep 100000"
measure "termios jobd, one hourly schedule" \
    "$prepare && printf 'pointer_file =\n' > /tmp/idle/jobs.conf && $export_env && python3 -I /opt/jobspool/termios-job schedule add hourly --every 1h -- true >/dev/null && (python3 -I /opt/jobspool/termios-jobd &) ; sleep 100000"
measure "termios jobd, polling every 5 s (no wake FIFO)" \
    "$prepare && printf 'pointer_file =\nwatch = poll\n' > /tmp/idle/jobs.conf && $export_env && (python3 -I /opt/jobspool/termios-jobd &) ; sleep 100000"
