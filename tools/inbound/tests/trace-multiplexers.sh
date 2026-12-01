#!/usr/bin/env bash
# Run tmux, screen, dtach and abduco attached to a terminal under a CLI built
# with -Dlog=strace, keeping each trace for diagnosis.
#
# Environment: ISH_STRACE (traced ish binary), FAKEFS (Alpine fakefs with the
# multiplexers installed), OUT (directory for the traces).
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ISH_STRACE=$(realpath "${ISH_STRACE:?}")
FAKEFS=$(realpath "${FAKEFS:?}")
OUT=${OUT:?}
mkdir -p "$OUT"
export TERM=xterm-256color

# run NAME SECONDS KEYS GUEST-COMMAND: start the command on a terminal, type
# KEYS after a pause, stop after SECONDS.
run() {
    local name=$1 t=$2 keys=$3 cmd=$4 in=$OUT/$1.in
    rm -f "$in"; mkfifo "$in"
    : > "$OUT/$name.trace"
    python3 -I "$HERE/ptyrun.py" "$in" "$OUT/$name.trace" -- \
        timeout -k 5 "$t" "$ISH_STRACE" -f "$FAKEFS" /bin/sh -c "cd /root; $cmd; echo exit-status=\$?" &
    local p=$!
    sleep $((t / 2))
    [ -n "$keys" ] && printf '%b' "$keys" > "$in"
    wait "$p"
    echo "$name: ptyrun exit $?" >> "$OUT/index.txt"
    # Keep traces small enough to upload: the start, and every failing call.
    grep -c . "$OUT/$name.trace" >> "$OUT/index.txt"
}

run tmux-attached 120 'echo typed-into-tmux\r' 'tmux new-session -s trace'
run tmux-detached 90 '' 'tmux new-session -d -s trace2 "sleep 30"; tmux ls; tmux kill-server'
run screen-attached 120 'echo typed-into-screen\r' 'screen -S trace'
run dtach-attached 90 'echo typed-into-dtach\r' 'dtach -c /tmp/trace.dtach -z sh'
run abduco-attached 90 'echo typed-into-abduco\r' 'abduco -c trace sh'
