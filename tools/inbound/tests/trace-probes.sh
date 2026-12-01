#!/usr/bin/env bash
# Run the programs whose failures the inbound checks report (screen, the
# SFTP server) and the multiplexers that work, on a terminal with every guest
# system call traced (ISH_SYSTRACE=1), and summarise the calls that failed.
#
# Environment: ISH (ish binary), FAKEFS (Alpine fakefs with the multiplexers
# installed), OUT (directory for the results).
#
# The terminal is the CLI's console, as in the app; the trace goes to the
# host's standard error, kept apart from the terminal output.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ISH=$(realpath -e "${ISH:?}") || exit 1
FAKEFS=$(realpath "${FAKEFS:?}")
OUT=${OUT:?}
mkdir -p "$OUT"
OUT=$(realpath "$OUT")
export TERM=xterm-256color

# run NAME SECONDS KEYS GUEST-COMMAND: start the command on a terminal, type
# KEYS halfway through, stop after SECONDS.
run() {
    local name=$1 t=$2 keys=$3 cmd=$4 in=$OUT/$1.in
    rm -f "$in"; mkfifo "$in"
    : > "$OUT/$name.screen"
    ISH_SYSTRACE=1 python3 -I "$HERE/ptyrun.py" "$in" "$OUT/$name.screen" -- \
        sh -c 'exec 2> "$1"; shift; exec "$@"' sh "$OUT/$name.trace" \
        timeout -k 5 "$t" "$ISH" -f "$FAKEFS" /bin/sh -c "cd /root; $cmd; echo exit-status=\$?" &
    local p=$!
    sleep $((t / 2))
    # Opening a FIFO with no reader blocks for ever; give up after 10 s.
    [ -n "$keys" ] && timeout 10 bash -c 'printf "%b" "$2" > "$1"' feed "$in" "$keys"
    wait "$p"
    python3 -I "$HERE/systrace-errors.py" "$OUT/$name.trace" > "$OUT/$name.errors"
    {
        echo "== $name"
        tr -d '\r' < "$OUT/$name.screen" | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | grep -v '^\s*$' | tail -n 8
        echo "-- failing system calls"
        head -n 25 "$OUT/$name.errors"
    } >> "$OUT/summary.txt"
    gzip -f "$OUT/$name.trace"
}

: > "$OUT/summary.txt"
run tmux-attached 120 'echo typed-into-tmux\r' 'tmux new-session -s trace'
run tmux-detached 90 '' 'tmux new-session -d -s trace2 "sleep 30"; tmux ls; tmux kill-server'
run screen-attached 120 'echo typed-into-screen\r' 'screen -S trace'
# The app creates /dev/tty1 for its console; the CLI does not, and screen
# needs ttyname() to resolve. Again with the node, as in the app.
run screen-attached-tty1 120 'echo typed-into-screen\r' '[ -e /dev/tty1 ] || mknod /dev/tty1 c 4 1; ls -l /dev/tty1; screen -S trace'
run dtach-attached 90 'echo typed-into-dtach\r' 'dtach -c /tmp/trace.dtach -z sh'
run abduco-attached 90 'echo typed-into-abduco\r' 'abduco -c trace sh'
# An SFTP INIT request (version 3); a working server answers VERSION (type 2).
run sftp-server 40 '' 'printf "\000\000\000\005\001\000\000\000\003" | /usr/lib/ssh/sftp-server -e -l DEBUG3 | od -An -tx1'
cat "$OUT/summary.txt"
