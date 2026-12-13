#!/bin/sh
# Unit tests for termios keep (tools/keep): arguments, records, restarts,
# warm start and exit codes, with a tmux stub. POSIX sh.
#
#   sh tools/keep/tests/unit.sh [SHELL]
#
# SHELL (default sh) runs the script under test, for example dash or
# "busybox sh". tmux is a stub that keeps its sessions as files; nothing
# else is started. The attach cases need script(1) for a terminal and are
# skipped without it.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
RUN_SHELL=${1:-sh}
# The script runs with a reduced PATH, so name the shell by its full path.
set -- $RUN_SHELL
first=$(command -v "$1") || { echo "no shell: $1" >&2; exit 2; }
shift
RUN_SHELL="$first $*"
TMP=$(mktemp -d) || exit 2
trap 'chmod -R u+w "$TMP" 2>/dev/null; rm -rf "${TMP:?}"' EXIT
PASS=0
FAIL=0
SKIP=0

# ---------------------------------------------------------------------------
# The tmux stub: one file per session in $STUB_SESS; every call is logged,
# arguments in brackets.

mkdir -p "$TMP/bin" "$TMP/notmux"
cat > "$TMP/bin/tmux" <<'EOF'
#!/bin/sh
[ "$1" = -L ] && { echo "socket $2" >> "$STUB_LOG"; shift 2; }
line=tmux
for a; do line="$line [$a]"; done
echo "$line" >> "$STUB_LOG"
case $1 in
    has-session) [ -e "$STUB_SESS/${3#=}" ] ;;
    new-session)
        name= prev=
        for a; do [ "$prev" = -s ] && name=$a; prev=$a; done
        # STUB_NEW_DELAY: a slow start, so that two starts overlap.
        [ -z "${STUB_NEW_DELAY:-}" ] || sleep "$STUB_NEW_DELAY"
        [ ! -e "$STUB_SESS/$name" ] || { echo "duplicate session: $name" >&2; exit 1; }
        # Each session has one pane, %N, named in its file.
        n=$(($(cat "$STUB_SESS/.panes" 2>/dev/null || echo 0) + 1))
        echo "$n" > "$STUB_SESS/.panes"
        echo "%$n" > "$STUB_SESS/$name"
        case " $* " in *' -P '*) echo "%$n" ;; esac ;;
    kill-session) rm -f "$STUB_SESS/${3#=}" ;;
    list-sessions) ls "$STUB_SESS" ;;
    capture-pane) [ -z "${STUB_NO_CAPTURE:-}" ] || exit 1
        # STUB_BUSY: a screen that changes at every look.
        if [ -n "${STUB_BUSY:-}" ]; then
            n=$(($(cat "$STUB_BUSY" 2>/dev/null || echo 0) + 1)); echo "$n" > "$STUB_BUSY"; echo "busy $n"; exit 0
        fi
        cat "$STUB_SCREEN" 2>/dev/null ;;
    copy-mode) [ -n "${STUB_STUCK_MODE:-}" ] || rm -f "$STUB_MODE" ;;
    send-keys) [ -z "${STUB_NO_KEYS:-}" ] || exit 1
        target=
        while [ $# -gt 0 ]; do [ "$1" = -t ] && target=$2; shift; done
        grep -qx -- "$target" "$STUB_SESS"/* 2>/dev/null ;;
    list-panes)
        for a; do [ "$prev" = -t ] && name=${a#=}; prev=$a; done
        [ -e "$STUB_SESS/$name" ] || exit 1
        printf '%s "%s" _run %s "%s"\n' "$(cat "$STUB_SESS/$name")" /usr/local/bin/termios-keep "$name" "'prog' " ;;
    display-message)
        for a; do [ "$prev" = -t ] && target=$a; prev=$a; done
        # STUB_MODE: a file holding 1 while the pane is in a mode.
        if [ "$a" = '#{pane_in_mode}' ]; then cat "$STUB_MODE" 2>/dev/null || echo 0; exit 0; fi
        # STUB_ACTIVITY: a file holding the session's last activity.
        if [ "$a" = '#{session_activity}' ]; then cat "$STUB_ACTIVITY" 2>/dev/null; exit 0; fi
        for f in "$STUB_SESS"/*; do
            [ "$(cat "$f" 2>/dev/null)" = "$target" ] && { echo "${f##*/}"; exit 0; }
        done
        echo ;;
    load-buffer) cat > "$STUB_BUF" ;;
    paste-buffer|send-keys)
        [ -n "${STUB_NO_PASTE:-}" ] && [ "$1" = paste-buffer ] && exit 1
        # STUB_PASTE_SHOWS: what the program prints once it has the text.
        [ -z "${STUB_PASTE_SHOWS:-}" ] || echo "$STUB_PASTE_SHOWS" >> "$STUB_SCREEN"
        target=
        while [ $# -gt 0 ]; do [ "$1" = -t ] && target=$2; shift; done
        grep -qx -- "$target" "$STUB_SESS"/* 2>/dev/null ;;
    *) exit 0 ;;
esac
EOF
chmod +x "$TMP/bin/tmux"
mkdir -p "$TMP/tools"
for c in sh awk sed grep cat tr cut head tail mkdir rmdir mv rm ls chmod date touch sleep env setsid pwd wc stat mktemp id; do
    p=$(command -v "$c" 2>/dev/null) && case $p in /*) ln -sf "$p" "$TMP/tools/$c" ;; esac
done
PATH_UNDER_TEST=$TMP/bin:$TMP/tools
SCRIPT=$KIT/termios-keep
export STUB_LOG="$TMP/stub.log" STUB_SESS="$TMP/sessions" STUB_BUF="$TMP/buffer" STUB_MODE="$TMP/mode" STUB_SCREEN="$TMP/screen"
export STUB_ACTIVITY="$TMP/activity"
STATE=$TMP/home/.local/state/termios/keep
INITTAB=$TMP/inittab
# The app's launch id: none (an older app) unless a case writes it.
export TERMIOS_KEEP_LAUNCH="$TMP/launch-id"

# ---------------------------------------------------------------------------
# Harness.

# run ARGS...: no terminal, stdin from /dev/null; sets OUT, ERR and RC.
run() {
    : > "$STUB_LOG"
    env PATH="${RUN_PATH:-$PATH_UNDER_TEST}" HOME="$TMP/home" TERM=xterm TERMIOS_KEEP_INITTAB="$INITTAB" \
        TMUX="${IN_TMUX:-}" TERMIOS_KEEP="${IN_KEEP:-}" SSH_CONNECTION="${IN_SSH:-}" TMUX_PANE="${IN_PANE:-}" \
        STUB_NO_PASTE="${STUB_NO_PASTE:-}" STUB_NO_KEYS="${STUB_NO_KEYS:-}" STUB_STUCK_MODE="${STUB_STUCK_MODE:-}" STUB_NO_CAPTURE="${STUB_NO_CAPTURE:-}" STUB_PASTE_SHOWS="${STUB_PASTE_SHOWS:-}" STUB_BUSY="${STUB_BUSY:-}" \
        TERMIOS_KEEP_SETTLE_MAX="${SETTLE_MAX:-}" STUB_NEW_DELAY="${STUB_NEW_DELAY:-}" \
        TERMIOS_KEEP_LOCK_WAIT="${LOCK_WAIT:-}" \
        setsid $RUN_SHELL "$SCRIPT" "$@" < "${RUN_STDIN:-/dev/null}" > "$TMP/out${TAG:-}" 2> "$TMP/err${TAG:-}"
    RC=$?
    echo "$RC" > "$TMP/rc${TAG:-}"
    OUT=$(cat "$TMP/out${TAG:-}")
    ERR=$(cat "$TMP/err${TAG:-}")
}

# run_tty ARGS...: the same on a terminal from script(1).
HAVE_SCRIPT=0
SCRIPT_BIN=$(command -v script 2>/dev/null)
if [ -n "$SCRIPT_BIN" ] && "$SCRIPT_BIN" -qec true /dev/null >/dev/null 2>&1; then
    HAVE_SCRIPT=1
fi
run_tty() {
    : > "$STUB_LOG"
    local cmd="$RUN_SHELL '$SCRIPT'"
    for a; do cmd="$cmd '$a'"; done
    env PATH="$PATH_UNDER_TEST" HOME="$TMP/home" TERM=xterm TERMIOS_KEEP_INITTAB="$INITTAB" \
        TMUX="${IN_TMUX:-}" TERMIOS_KEEP="${IN_KEEP:-}" SSH_CONNECTION="${IN_SSH:-}" \
        "$SCRIPT_BIN" -qec "$cmd" /dev/null < /dev/null > "$TMP/out" 2>&1
    RC=$?
    OUT=$(tr -d '\r' < "$TMP/out")
    ERR=
}

ok() { PASS=$((PASS + 1)); }
no() {
    FAIL=$((FAIL + 1))
    printf 'FAIL: %s\n  status: %s\n  stdout: %s\n  stderr: %s\n  tmux: %s\n' "$CASE" "$RC" "$OUT" "$ERR" \
        "$(cat "$STUB_LOG" 2>/dev/null)"
}
case_() { CASE=$*; }
expect_rc() { [ "$RC" = "$1" ] && ok || no; }
expect_out() { case $OUT in *"$1"*) ok ;; *) no ;; esac; }
expect_err() { case $ERR in *"$1"*) ok ;; *) no ;; esac; }
expect_no() { case "$OUT$ERR" in *"$1"*) no ;; *) ok ;; esac; }
expect_file() { grep -Fq -- "$2" "$1" 2>/dev/null && ok || no; }
expect_nofile() { grep -Fq -- "$2" "$1" 2>/dev/null && no || ok; }
expect_exists() { [ -e "$1" ] && ok || no; }
expect_gone() { [ -e "$1" ] && no || ok; }
expect_quiet() { [ -z "$OUT$ERR" ] && ok || no; }
expect_no_tmux() { [ -s "$STUB_LOG" ] && no || ok; }

reset() {
    chmod -R u+w "$TMP/home" 2>/dev/null
    rm -rf "${TMP:?}/home" "$STUB_SESS"
    mkdir -p "$TMP/home/proj" "$STUB_SESS"
    printf '::sysinit:/sbin/openrc sysinit\n' > "$INITTAB"
    cd "$TMP/home/proj" || exit 2
}

# record NAME DIR COMMAND RESUME [WARM]: a record as termios keep writes it.
record() {
    mkdir -p "$STATE"
    printf 'version=1\ndir=%s\ncommand=%s\nresume=%s\nwarm=%s\nhome=%s\npath=%s\n' \
        "$2" "$3" "$4" "${5:-0}" "$TMP/home" "$PATH_UNDER_TEST" > "$STATE/$1.conf"
}

reset

# ---------------------------------------------------------------------------
# Arguments.

case_ 'no arguments'; run; expect_rc 2; expect_err 'Usage:'
case_ 'help'; run help; expect_rc 0; expect_out 'termios keep NAME'; expect_out 'Ctrl-B then D'
for name in 'a.b' 'a b' '-x' '_x' list stop warm send screen "$(printf 'n%.0s' $(seq 70))" 'a/b'; do
    case_ "refuses name '$name'"; run status "$name"; expect_rc 2
done
case_ 'unknown option'; run demo --bogus; expect_rc 2; expect_err 'unknown option'
case_ 'command without --'; run demo prog; expect_rc 2; expect_err 'put the command after --'
case_ 'empty command after --'; run demo --; expect_rc 2
case_ '--resume needs a value'; run demo --resume; expect_rc 2
case_ 'command must be one line'; run demo -- prog "$(printf 'a\nb')"; expect_rc 2
case_ 'unknown NAME with no command'; run demo; expect_rc 1; expect_err 'nothing is kept as demo'
case_ 'missing directory'; run demo --dir "$TMP/nowhere" -- prog; expect_rc 1; expect_err 'no such directory'
case_ 'tmux missing'; RUN_PATH="$TMP/notmux:$TMP/tools" run demo -- prog
expect_rc 1; expect_err 'apk add tmux'

# ---------------------------------------------------------------------------
# Starting: without a terminal the program starts detached.

reset
case_ 'start detached'; run demo --resume 'prog --continue' -- prog 'it'\''s' two
expect_rc 0; expect_out 'Started demo'
expect_file "$STUB_LOG" 'socket termios-keep'
expect_file "$STUB_LOG" "tmux [new-session] [-d] [-P] [-F] [#{pane_id}] [-s] [demo] [-c] [$TMP/home/proj] [--] [$SCRIPT] [_run] [demo] ['prog' 'it'\\''s' 'two' ]"
case_ 'start records the program'\''s pane'; expect_file "$STATE/demo.pane" '%1'
expect_file "$STUB_LOG" "[set-hook] [-t] [=demo:] [client-attached] [run-shell -b \"touch '$STATE/demo.seen' '$STATE/demo.attached'\"]"
expect_file "$STATE/demo.conf" "dir=$TMP/home/proj"
expect_file "$STATE/demo.conf" "command='prog' 'it'\\''s' 'two'"
expect_file "$STATE/demo.conf" 'resume=prog --continue'
expect_exists "$STATE/demo.seen"
case_ 'state directory is private'; [ "$(ls -ld "$STATE" | cut -c1-10)" = drwx------ ] && ok || no
case_ 'record is private'; [ "$(ls -l "$STATE/demo.conf" | cut -c1-10)" = -rw------- ] && ok || no
case_ 'status alive'; run status demo; expect_rc 0
case_ 'list alive'; run list; expect_rc 0; expect_out 'demo'; expect_out 'alive'; expect_out "$TMP/home/proj"
case_ 'attach needs a terminal'; run demo; expect_rc 1; expect_err 'ssh -t'
case_ 'fresh refused while running'; run demo --fresh -- prog; expect_rc 1; expect_err 'stop it first'
case_ 'inside the kept program: no nesting'; IN_TMUX=/tmp/tmux-0/termios-keep,1,0 IN_KEEP=demo run demo
expect_rc 0; expect_err 'already inside demo'
expect_nofile "$STUB_LOG" 'attach-session'
case_ '--dir'; reset; run other --dir "$TMP" -- prog; expect_rc 0; expect_file "$STATE/other.conf" "dir=$TMP"

# ---------------------------------------------------------------------------
# After the app was stopped: a record, no session.

reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
case_ 'status stopped'; run status demo; expect_rc 1
case_ 'list stopped'; run list; expect_out 'stopped'
case_ 'restart resumes'; cd /; run demo; cd "$TMP/home/proj" || exit 2
expect_rc 0; expect_out "demo was running 'prog' in $TMP/home/proj, last seen"
expect_out 'continuing with: prog --continue'
expect_file "$STUB_LOG" "[-c] [$TMP/home/proj] [--] [$SCRIPT] [_run] [demo] [prog --continue ]"
reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
case_ 'restart with the same command resumes'; run demo -- prog
expect_rc 0; expect_out 'continuing with'; expect_file "$STUB_LOG" '[_run] [demo] [prog --continue ]'
reset
record demo "$TMP/home/proj" "'prog'" ''
case_ 'restart without a resume command'; run demo
expect_rc 0; expect_out 'starting it again'; expect_file "$STUB_LOG" "[_run] [demo] ['prog' ]"
reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
printf '3 1700000000\n' > "$STATE/demo.exit"
case_ 'ended by itself: the original command'; run demo
expect_rc 0; expect_out 'ended by itself (status 3'; expect_file "$STUB_LOG" "[_run] [demo] ['prog' ]"
expect_gone "$STATE/demo.exit"
case_ 'status after the end is alive again'; run status demo; expect_rc 0
reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
case_ '--fresh ignores the record'; run demo --fresh -- prog2
expect_rc 0; expect_no 'continuing'; expect_file "$STUB_LOG" "[_run] [demo] ['prog2' ]"
expect_file "$STATE/demo.conf" 'resume='; expect_nofile "$STATE/demo.conf" 'resume=prog'
reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
case_ 'another command replaces the record'; run demo -- other
expect_rc 0; expect_file "$STATE/demo.conf" "command='other'"; expect_file "$STUB_LOG" "[_run] [demo] ['other' ]"
reset
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
echo %90 > "$STUB_SESS/demo"
printf '1 1700000000\n' > "$STATE/demo.exit"
case_ 'a session left by an ended program is replaced'; run demo
expect_rc 0; expect_file "$STUB_LOG" 'kill-session'; expect_file "$STUB_LOG" 'new-session'
echo %90 > "$STUB_SESS/demo"
printf '1 1700000000\n' > "$STATE/demo.exit"
case_ 'a session left by an ended program is replaced by another command'; run demo --detached -- other
expect_rc 0; expect_file "$STUB_LOG" 'kill-session'; expect_file "$STUB_LOG" "[_run] [demo] ['other' ]"

# ---------------------------------------------------------------------------
# Damaged state: the running program is never lost.

reset
echo %90 > "$STUB_SESS/demo"
mkdir -p "$STATE"
printf 'garbage\0\n$(touch %s/pwned)\n' "$TMP" > "$STATE/demo.conf"
case_ 'corrupt record, program running: status'; run status demo; expect_rc 0
case_ 'corrupt record, program running: list'; run list; expect_rc 0; expect_out 'unreadable record'
case_ 'corrupt record is never run'; expect_gone "$TMP/pwned"
rm -f "$STUB_SESS/demo"
case_ 'corrupt record, stopped'; run demo; expect_rc 1; expect_err 'cannot be read'
case_ 'corrupt record replaced by a command'; run demo -- prog; expect_rc 0; expect_file "$STATE/demo.conf" 'version=1'
if [ "$(id -u)" != 0 ]; then
    reset
    mkdir -p "$STATE"
    chmod 500 "$STATE"
    case_ 'state not writable: the program still starts'; run demo -- prog
    expect_rc 0; expect_err 'could not save the record'; expect_file "$STUB_LOG" 'new-session'
    chmod 700 "$STATE"
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# stop, forget, status.

reset
record demo "$TMP/home/proj" "'prog'" ''
echo %90 > "$STUB_SESS/demo"
case_ 'forget a running program'; run forget demo; expect_rc 1; expect_err 'stop it first'
case_ 'stop'; run stop demo; expect_rc 0; expect_exists "$STATE/demo.stopping"; expect_file "$STUB_LOG" '[kill-session] [-t] [=demo]'
case_ 'stop again'; run stop demo; expect_rc 1
case_ 'status after stop'; run status demo; expect_rc 1
case_ 'forget'; echo %1 > "$STATE/demo.pane"; run forget demo; expect_rc 0; expect_gone "$STATE/demo.conf"
expect_gone "$STATE/demo.stopping"; expect_gone "$STATE/demo.pane"
case_ 'status unknown'; run status demo; expect_rc 2
case_ 'forget unknown'; run forget demo; expect_rc 1
case_ 'list empty'; run list; expect_rc 0; expect_out 'Nothing is kept.'
case_ 'status needs a name'; run status; expect_rc 2

# ---------------------------------------------------------------------------
# list --json, read by termios sessions: valid JSON whatever the records
# hold, and nothing written.

reset
case_ 'list --json with nothing kept'; run list --json; expect_rc 0
[ "$(printf '%s' "$OUT" | tr -d '\n')" = '[]' ] && ok || no
record demo "$TMP/home/pro\"j" "'prog' \"q\" \\x" 'prog --continue'
mkdir -p "$TMP/home/pro\"j"
echo %90 > "$STUB_SESS/demo"
printf 'version=1\ndir=%s\ncommand=a\tb\033[2Jc\nresume=\nwarm=1\n' "$TMP" > "$STATE/odd.conf"
printf 'garbage\n' > "$STATE/bad.conf"
# Valid UTF-8 (e acute, a euro sign), then bytes that are not: a lone 0xff,
# a cut sequence and an encoded surrogate.
printf 'version=1\ndir=%s\ncommand=caf\303\251 \342\202\254 \377 \342\202 \355\240\200\nresume=\nwarm=0\n' "$TMP" \
    > "$STATE/bytes.conf"
printf '0 1700000000\n' > "$STATE/done.exit"
record done "$TMP" "'true'" ''
case_ 'list --json'; run list --json; expect_rc 0
expect_out '"name":"demo","state":"alive","warm":false'
expect_out '"name":"odd","state":"stopped","warm":true,"attached":null'
expect_out '"name":"bad","state":"stopped","warm":false,"attached":null,"readable":false'
expect_out '"name":"done","state":"ended"'
expect_out '"directory":"'"$TMP"'/home/pro\"j"'
expect_out '"command":"ab[2Jc"'
case_ 'list --json writes nothing'; expect_gone "$STATE/demo.seen"
case_ 'list --json refuses other arguments'; run list --json x; expect_rc 2
if command -v python3 >/dev/null 2>&1; then
    run list --json
    cat > "$TMP/check.py" <<'PY'
import json, sys
rows = {row["name"]: row for row in json.loads(sys.stdin.buffer.read().decode("utf-8"))}
assert set(rows) == {"demo", "odd", "bad", "done", "bytes"}, rows
assert rows["bytes"]["command"] == "caf\u00e9 \u20ac ? ?? ???", rows["bytes"]
assert rows["demo"]["command"] == "'prog' \"q\" \\x", rows["demo"]
assert rows["demo"]["resume"] == "prog --continue", rows["demo"]
assert rows["odd"]["command"] == "ab[2Jc", rows["odd"]
PY
    case_ 'list --json parses'; printf '%s' "$OUT" | python3 "$TMP/check.py" && ok || no
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# The program's own end, recorded by _run.

reset
mkdir -p "$STATE"
case_ '_run records an exit'; run _run demo 'exit 3'; expect_rc 3; expect_file "$STATE/demo.exit" '3 '
expect_out 'ended with status 3'
case_ '_run sets TERMIOS_KEEP'; run _run demo 'echo "in=$TERMIOS_KEEP"'; expect_rc 0; expect_out 'in=demo'
expect_file "$STATE/demo.exit" '0 '
rm -f "$STATE/demo.exit"
: > "$STATE/demo.stopping"
case_ '_run after stop records nothing'; run _run demo 'exit 129'; expect_rc 129; expect_gone "$STATE/demo.exit"
rm -f "$STATE/demo.stopping"
case_ '_run in a tmux pane names it'; IN_PANE=%4 run _run demo 'cat ~/.local/state/termios/keep/demo.pane'
expect_rc 0; expect_out '%4'; expect_file "$STATE/demo.exit" '0 '
rm -f "$STATE/demo.exit"
case_ '_run whose pane a later start replaced records nothing'
IN_PANE=%4 run _run demo 'echo %9 > ~/.local/state/termios/keep/demo.pane; exit 1'
expect_rc 1; expect_gone "$STATE/demo.exit"
echo starting > "$STATE/demo.pane"
case_ '_run while a later start begins records nothing'
IN_PANE=%4 run _run demo 'echo starting > ~/.local/state/termios/keep/demo.pane; exit 1'; expect_gone "$STATE/demo.exit"

# ---------------------------------------------------------------------------
# Warm start: one line in the inittab while something is warm.

reset
LINE="::once:$SCRIPT _boot $STATE"
case_ 'warm unknown'; run warm demo on; expect_rc 1
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
record two "$TMP/home/proj" "'prog2'" ''
if case $SCRIPT$STATE in *[!A-Za-z0-9/._-]*) false ;; esac; then
    case_ 'warm on'; run warm demo on; expect_rc 0; expect_file "$INITTAB" "$LINE"; expect_file "$STATE/demo.conf" 'warm=1'
    expect_file "$INITTAB" '::sysinit:/sbin/openrc sysinit'
    case_ 'warm on twice: one line'; run warm demo on; expect_rc 0
    [ "$(grep -Fxc -- "$LINE" "$INITTAB")" = 1 ] && ok || no
    case_ 'warm shows the state'; run warm demo; expect_out 'demo: warm'
    case_ 'list shows warm'; run list; expect_out 'stopped,warm'
    case_ 'second warm'; run warm two on; expect_rc 0
    case_ 'one off, line stays'; run warm demo off; expect_rc 0; expect_file "$INITTAB" "$LINE"
    case_ '_boot starts the warm program'; run _boot "$STATE"
    expect_rc 0; expect_file "$STUB_LOG" "[_run] [two] ['prog2' ]"; expect_nofile "$STUB_LOG" '[demo]'
    case_ '_boot leaves a running program alone'; run _boot "$STATE"; expect_nofile "$STUB_LOG" 'new-session'
    case_ 'last off removes the line'; run warm two off; expect_rc 0; expect_nofile "$INITTAB" "$LINE"
    expect_nofile "$INITTAB" 'termios keep'; expect_file "$INITTAB" '::sysinit:/sbin/openrc sysinit'
    reset
    record demo "$TMP/home/proj" "'prog'" 'prog --continue' 1
    case_ '_boot resumes'; run _boot "$STATE"; expect_file "$STUB_LOG" '[_run] [demo] [prog --continue ]'
    case_ 'forgetting the last warm program removes the line'
    run warm demo on; rm -f "$STUB_SESS/demo"; run forget demo; expect_rc 0; expect_nofile "$INITTAB" "$LINE"
    reset
    record demo "$TMP/home/proj" "'prog'" ''
    printf '::sysinit:/sbin/openrc sysinit' > "$INITTAB"
    case_ 'warm on after a last line without a newline'; run warm demo on; expect_rc 0
    [ "$(grep -Fxc -- "$LINE" "$INITTAB")" = 1 ] && ok || no
    grep -Fqx '::sysinit:/sbin/openrc sysinit' "$INITTAB" && ok || no
    run warm demo off
    mkdir "$INITTAB.termios-lock"; touch -d '@1000000000' "$INITTAB.termios-lock"
    case_ 'warm on breaks a stale inittab lock'; run warm demo on; expect_rc 0; expect_file "$INITTAB" "$LINE"
    expect_gone "$INITTAB.termios-lock"
    run warm demo off
    # A lock whose editor has exited is broken at once, however new it is.
    sh -c 'exit 0' & dead=$!; wait "$dead"
    mkdir "$INITTAB.termios-lock"; printf '%s \n' "$dead" > "$INITTAB.termios-lock/pid"
    case_ 'warm on breaks the lock of an editor that exited'; run warm demo on; expect_rc 0
    expect_file "$INITTAB" "$LINE"; expect_gone "$INITTAB.termios-lock"
    run warm demo off
    # A lock dated ahead of the clock (the clock was set back) is broken.
    mkdir "$INITTAB.termios-lock"; touch -d '@4000000000' "$INITTAB.termios-lock"
    case_ 'warm on breaks a lock dated in the future'; run warm demo on; expect_rc 0; expect_file "$INITTAB" "$LINE"
    run warm demo off
    # A live editor keeps its lock; the wait ends with the real reason.
    sh -c 'while :; do sleep 1; done' termios-keep & holder=$!
    mkdir "$INITTAB.termios-lock"; printf '%s \n' "$holder" > "$INITTAB.termios-lock/pid"
    case_ 'warm on waits for a live editor, then says so'; run warm demo on; expect_rc 1
    expect_err 'another edit'; expect_exists "$INITTAB.termios-lock"; expect_nofile "$INITTAB" "$LINE"
    expect_file "$STATE/demo.conf" 'warm=0'
    # The same process ID in an earlier app launch is another process.
    printf 'B\n' > "$TERMIOS_KEEP_LAUNCH"; printf '%s A\n' "$holder" > "$INITTAB.termios-lock/pid"
    case_ 'warm on breaks a lock from an earlier launch'; run warm demo on; expect_rc 0
    expect_file "$INITTAB" "$LINE"; expect_gone "$INITTAB.termios-lock"
    run warm demo off
    rm -f "$TERMIOS_KEEP_LAUNCH"
    kill "$holder" 2>/dev/null; wait "$holder" 2>/dev/null
    if [ "$(id -u)" != 0 ]; then
        chmod 000 "$INITTAB"
        case_ 'warm on keeps an inittab it cannot read'; run warm demo on; expect_rc 1
        chmod 644 "$INITTAB"
        [ "$(cat "$INITTAB")" = '::sysinit:/sbin/openrc sysinit' ] && ok || no
    fi
    chmod 500 "$TMP"
    record demo "$TMP/home/proj" "'prog'" ''
    if [ "$(id -u)" != 0 ]; then
        case_ 'warm on without access to the inittab'; run warm demo on; expect_rc 1; expect_err 'needs root'
        expect_file "$STATE/demo.conf" 'warm=0'
    fi
    chmod 700 "$TMP"
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# status --brief, the login hint (_login) and auto resume.

reset
case_ 'brief with nothing kept: no output, no tmux'; run status --brief; expect_rc 0; expect_quiet; expect_no_tmux
case_ '_login with nothing kept: no output, no tmux, no marker'; run _login; expect_rc 0; expect_quiet
expect_no_tmux; expect_gone "$STATE/.hinted"
mkdir -p "$STATE"
case_ 'brief with an empty state folder'; run status --brief; expect_rc 0; expect_quiet; expect_no_tmux
record demo "$TMP/home/proj" "'prog'" 'prog --continue'
record two "$TMP/home/proj" "'prog2'" ''
record done "$TMP" "'prog3'" ''
printf '0 1700000000\n' > "$STATE/done.exit"
echo %91 > "$STUB_SESS/two"
case_ 'brief: one line per stopped program'; run status --brief; expect_rc 0
expect_out "kept: demo was stopped ($TMP/home/proj). Resume with: termios keep demo"
expect_no 'two'; expect_no 'done'
[ "$(printf '%s\n' "$OUT" | wc -l)" = 1 ] && ok || no
expect_nofile "$STUB_LOG" 'new-session'; expect_nofile "$STUB_LOG" 'start-server'
case_ 'brief takes no name'; run status --brief demo; expect_rc 2
case_ 'brief without tmux: none is running'; RUN_PATH="$TMP/notmux:$TMP/tools" run status --brief
expect_rc 0; expect_out 'kept: demo was stopped'; expect_out 'kept: two was stopped'; expect_no 'done'
case_ '_login prints the brief status'; run _login; expect_rc 0
expect_out "kept: demo was stopped ($TMP/home/proj). Resume with: termios keep demo"
expect_exists "$STATE/.hinted"; expect_nofile "$STUB_LOG" 'new-session'
case_ '_login prints only once'; run _login; expect_rc 0; expect_quiet; expect_no_tmux
case_ 'starting a kept program clears the marker'; run demo; expect_rc 0; expect_gone "$STATE/.hinted"
case_ '_login with every program running: nothing, no marker'; run _login; expect_rc 0; expect_quiet
expect_gone "$STATE/.hinted"
case_ 'auto is off by default'; run auto; expect_rc 0; expect_out 'auto resume: off'
case_ 'auto status'; run auto status; expect_out 'auto resume: off'
case_ 'auto takes on, off or status'; run auto maybe; expect_rc 2
case_ 'the name auto is refused'; run status auto; expect_rc 2
case_ 'auto on'; run auto on; expect_rc 0; expect_exists "$STATE/auto-resume"
run auto status; expect_out 'auto resume: on'
rm -f "$STUB_SESS/demo"
case_ 'auto on without a terminal: no resume'; run _login; expect_rc 0; expect_out 'kept: demo was stopped'
expect_no 'resuming'; expect_nofile "$STUB_LOG" 'new-session'
if [ $HAVE_SCRIPT = 1 ]; then
    rm -f "$STATE/.hinted"
    case_ 'auto on, on a terminal: resumes the only stopped program'; run_tty _login
    expect_out 'kept: demo was stopped'; expect_out 'auto resume is on, so resuming demo'
    expect_file "$STUB_LOG" '[_run] [demo] [prog --continue ]'; expect_file "$STUB_LOG" '[attach-session] [-t] [=demo]'
    rm -f "$STUB_SESS/demo" "$STATE/.hinted"
    case_ 'auto on over SSH: no resume'; IN_SSH='192.0.2.1 50000 192.0.2.2 22' run_tty _login
    expect_out 'kept: demo was stopped'; expect_no 'resuming'; expect_nofile "$STUB_LOG" 'new-session'
    rm -f "$STUB_SESS/two" "$STATE/.hinted"
    case_ 'auto on with two stopped: no resume'; run_tty _login
    expect_out 'kept: demo was stopped'; expect_out 'kept: two was stopped'; expect_no 'resuming'
    expect_nofile "$STUB_LOG" 'new-session'
else
    SKIP=$((SKIP + 1))
fi
case_ 'auto off'; run auto off; expect_rc 0; expect_gone "$STATE/auto-resume"; run auto; expect_out 'auto resume: off'

# Recorded commands and directories reach the terminal without control
# characters, and cut after 200 bytes.
reset
esc=$(printf '\033')
long=$(head -c 300 /dev/zero | tr '\0' y)
record demo "$TMP/home/p${esc}[2J" "'prog' '${esc}]0;title${esc}\\' '$long'" 'prog --continue'
mkdir -p "$TMP/home/p${esc}[2J"
case_ 'list: control characters dropped, long commands cut'; run list; expect_rc 0; expect_no "$esc"
expect_out "$TMP/home/p[2J"; expect_out "]0;title"; expect_out '...'; expect_no "$long"
case_ 'restart message: control characters dropped, cut'; run demo --detached; expect_rc 0; expect_no "$esc"
expect_out 'continuing with: prog --continue'; expect_no "$long"
if [ $HAVE_SCRIPT = 1 ]; then
    case_ 'warning while running: control characters dropped'; run_tty demo -- other
    case $OUT in *"$esc]0"*) no ;; *) ok ;; esac
fi
case_ 'list --json keeps the command whole'; run list --json; expect_out "$long"
reset
case_ 'a command over 4096 bytes is refused'; run demo --detached -- prog "$(head -c 4100 /dev/zero | tr '\0' z)"
expect_rc 2; expect_err 'longer than 4096 bytes'; expect_gone "$STATE/demo.conf"; expect_nofile "$STUB_LOG" 'new-session'
case_ 'a resume command over 4096 bytes is refused'
run demo --detached --resume "$(head -c 4100 /dev/zero | tr '\0' z)" -- prog; expect_rc 2; expect_gone "$STATE/demo.conf"
case_ 'a command of 4000 bytes is kept'; run demo --detached -- prog "$(head -c 4000 /dev/zero | tr '\0' z)"; expect_rc 0
# A record kept under a name that is a subcommand now is named by list.
reset
record send "$TMP/home/proj" "'prog'" ''
record screen "$TMP/home/proj" "'prog'" ''
record demo "$TMP/home/proj" "'prog'" ''
case_ 'list names records hidden by a subcommand'; run list; expect_rc 0; expect_out demo
expect_err "send.conf cannot be used: 'send' is a subcommand now"; expect_err "screen.conf cannot be used"
run list --json; expect_rc 0; expect_no '"name":"send"'

# A recorded directory reaches the terminal without control characters.
reset
esc=$(printf '\033')
record demo "$TMP/home/p${esc}]0;x" "'prog'" ''
case_ 'brief: control characters in the directory are dropped'; run status --brief; expect_rc 0
expect_out "kept: demo was stopped ($TMP/home/p]0;x)"; expect_no "$esc"

# With a launch id, _login runs tmux at most once per app launch, whatever
# it found, and a stopped program is named again at every launch.
reset
record demo "$TMP/home/proj" "'prog'" ''
echo %90 > "$STUB_SESS/demo"
echo 1700000000-41 > "$TMP/launch-id"
case_ '_login, all running: nothing, tmux once, launch marked'; run _login; expect_rc 0; expect_quiet
[ "$(grep -c '^tmux' "$STUB_LOG")" = 1 ] && ok || no; expect_file "$STATE/.hinted" '1700000000-41'
case_ '_login again in the same launch: no tmux'; run _login; expect_rc 0; expect_quiet; expect_no_tmux
rm -f "$STUB_SESS/demo"
echo 1700000100-42 > "$TMP/launch-id"
case_ '_login after a new launch: the hint'; run _login; expect_rc 0; expect_out 'kept: demo was stopped'
expect_file "$STATE/.hinted" '1700000100-42'
case_ '_login later in that launch: nothing, no tmux'; run _login; expect_quiet; expect_no_tmux
echo 1700000200-43 > "$TMP/launch-id"
case_ 'a hint left unanswered is given again at the next launch'; run _login; expect_out 'kept: demo was stopped'
reset
mkdir -p "$STATE"
case_ '_login with nothing kept: launch marked, no tmux'; run _login; expect_rc 0; expect_quiet; expect_no_tmux
expect_file "$STATE/.hinted" '1700000200-43'
rm -f "$TMP/launch-id"

# --snapshot, with a stand-in for termios-snapshot that logs its arguments
# and exits with $STUB_SNAP_RC.

mkdir -p "$TMP/snap"
cat > "$TMP/snap/termios-snapshot" <<'EOF2'
#!/bin/sh
line=snapshot
for a; do line="$line [$a]"; done
echo "$line" >> "$STUB_LOG"
[ "${STUB_SNAP_RC:-0}" = 0 ] || { echo "termios snapshot: store is full" >&2; exit "$STUB_SNAP_RC"; }
echo "created x: 3 entries"
EOF2
chmod +x "$TMP/snap/termios-snapshot"
export TERMIOS_KEEP_SNAPSHOT="$TMP/snap/termios-snapshot"
reset
case_ '--snapshot before the first start'; run demo --snapshot -- prog; expect_rc 0
expect_file "$STUB_LOG" "snapshot [create] [--name=keep-demo-"
expect_file "$STUB_LOG" "[--reason=termios keep demo: before its first start] [--] [$TMP/home/proj]"
expect_out 'taking snapshot keep-demo-'; expect_out 'termios snapshot restore keep-demo-'
expect_file "$STATE/demo.conf" 'snapshot=keep-demo-'
case_ 'the snapshot comes before the start'
[ "$(grep -n '^snapshot' "$STUB_LOG" | cut -d: -f1)" -lt "$(grep -n 'new-session' "$STUB_LOG" | cut -d: -f1)" ] && ok || no
case_ 'status names the snapshot'; run status demo; expect_rc 0; expect_out 'demo: snapshot keep-demo-'
case_ '--snapshot=bogus'; run x --snapshot=maybe -- prog; expect_rc 2
rm -f "$STUB_SESS/demo"
case_ 'no snapshot on a restart'; run demo --snapshot; expect_rc 0; expect_out 'starting it again'
expect_err 'applies only when a command first starts'; expect_nofile "$STUB_LOG" 'snapshot ['
expect_file "$STATE/demo.conf" 'snapshot=keep-demo-'
case_ 'no snapshot on re-attach'; run demo --snapshot; expect_nofile "$STUB_LOG" 'snapshot ['
case_ 'a record without --snapshot has none'; reset; run demo -- prog; expect_nofile "$STATE/demo.conf" 'snapshot='
run status demo; expect_no 'snapshot'
reset
case_ 'snapshot fails: starts anyway'; STUB_SNAP_RC=1 run demo --snapshot -- prog; expect_rc 0
expect_err 'snapshot failed: termios snapshot: store is full; starting demo anyway'
expect_file "$STUB_LOG" 'new-session'; expect_nofile "$STATE/demo.conf" 'snapshot='
reset
case_ 'snapshot fails with require: not started'; STUB_SNAP_RC=1 run demo --snapshot=require -- prog
expect_rc 1; expect_err 'was not started'; expect_nofile "$STUB_LOG" 'new-session'; expect_gone "$STATE/demo.conf"
reset
export TERMIOS_KEEP_SNAPSHOT="$TMP/snap/missing"
case_ 'snapshot command missing: starts anyway'; run demo --snapshot -- prog; expect_rc 0
expect_err 'is not installed'; expect_file "$STUB_LOG" 'new-session'
reset
case_ 'snapshot command missing with require: not started'; run demo --snapshot=require -- prog
expect_rc 1; expect_err 'is not installed'; expect_nofile "$STUB_LOG" 'new-session'
unset TERMIOS_KEEP_SNAPSHOT

# The profile line: nothing at all without termios-keep installed, and
# nothing in a shell that is not interactive.
PROFILE=$KIT/../setup/overlay/termios-setup.sh
case_ 'profile, not interactive: nothing'
OUT=$(env HOME="$TMP/home" PATH="$PATH_UNDER_TEST" $RUN_SHELL -c ". '$PROFILE'" < /dev/null 2>&1); RC=$?; ERR=
expect_rc 0; expect_quiet
if [ ! -e /usr/local/bin/termios-keep ]; then
    case_ 'profile without termios-keep: nothing'
    OUT=$(env HOME="$TMP/home" PATH="$PATH_UNDER_TEST" $RUN_SHELL -ic ". '$PROFILE'" < /dev/null 2>&1); RC=$?
    expect_no 'kept:'
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# --detached: start and record, never attach; a running program is left.

reset
case_ 'detached start'; run demo --detached --resume 'prog --continue' -- prog
expect_rc 0; expect_out 'Started demo'; expect_file "$STUB_LOG" '[new-session] [-d] [-P] [-F] [#{pane_id}] [-s] [demo]'
expect_file "$STATE/demo.conf" 'resume=prog --continue'; expect_nofile "$STUB_LOG" 'attach-session'
case_ 'detached with a command while running: exit 3, nothing started'; run demo --detached -- prog
expect_rc 3; expect_err 'demo is already running; nothing was started'; expect_err 'termios keep send demo'
expect_nofile "$STUB_LOG" 'new-session'; expect_nofile "$STUB_LOG" 'attach-session'; expect_nofile "$STUB_LOG" 'kill-session'
case_ 'detached without a command while running: exit 0'; run demo --detached
expect_rc 0; expect_err 'demo is already running; nothing was started'; expect_nofile "$STUB_LOG" 'new-session'
case_ 'detached inside the program itself'; IN_TMUX=/tmp/tmux-0/termios-keep,1,0 IN_KEEP=demo run demo --detached
expect_rc 0; expect_err 'already running'
case_ 'detached --fresh while running'; run demo --detached --fresh -- prog; expect_rc 1; expect_err 'stop it first'
rm -f "$TMP/sessions/demo"
case_ 'detached restart of the record'; run demo --detached
expect_rc 0; expect_out 'continuing with: prog --continue'; expect_file "$STUB_LOG" '[_run] [demo] [prog --continue ]'
expect_nofile "$STUB_LOG" 'attach-session'
case_ 'detached with nothing kept'; run other --detached; expect_rc 1; expect_err 'nothing is kept as other'
if [ $HAVE_SCRIPT = 1 ]; then
    reset
    case_ 'detached on a terminal does not attach'; run_tty demo --detached -- prog
    expect_out 'Started demo'; expect_nofile "$STUB_LOG" 'attach-session'
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# --prompt: the last argument of this one start, never recorded.

reset
case_ '--prompt: the last argument of the first start'
run demo --detached --resume 'prog --continue' --prompt "it's \"one\"$(printf '\n\033')two" -- prog -x
expect_rc 0; expect_file "$STUB_LOG" "[_run] [demo] ['prog' '-x' 'it'\\''s \"one\" two' ]"
case_ '--prompt: not in the record, nor in list'
expect_file "$STATE/demo.conf" "command='prog' '-x'"; expect_nofile "$STATE/demo.conf" 'one'
run list; expect_rc 0; expect_no 'one'; run list --json; expect_no 'one'
case_ '--prompt: list --json shows the command as given after --'
expect_out '"command":"'"'prog' '-x'"'","resume":"prog --continue",'
rm -f "$STUB_SESS/demo"
case_ '--prompt: a later start from the record runs without it'; run demo --detached
expect_rc 0; expect_file "$STUB_LOG" '[_run] [demo] [prog --continue ]'; expect_no 'one'
rm -f "$STUB_SESS/demo"
case_ '--prompt: after the resume command'; run demo --detached --prompt 'next step' -- prog -x
expect_rc 0; expect_file "$STUB_LOG" "[_run] [demo] [prog --continue 'next step' ]"
expect_file "$STATE/demo.conf" 'resume=prog --continue'; expect_nofile "$STATE/demo.conf" 'next step'
case_ '--prompt while running, detached: exit 3, nothing started'; run demo --detached --prompt 'more'
expect_rc 3; expect_err 'already running'; expect_nofile "$STUB_LOG" 'new-session'
rm -f "$STUB_SESS/demo"
printf '0 1700000000\n' > "$STATE/demo.exit"
case_ '--prompt: after the recorded command when the program ended'; run demo --detached --prompt 'again'
expect_rc 0; expect_file "$STUB_LOG" "[_run] [demo] ['prog' '-x' 'again' ]"
rm -f "$STUB_SESS/demo"
case_ '--prompt: _boot never passes it'; run warm demo on >/dev/null 2>&1; run _boot "$STATE"
expect_nofile "$STUB_LOG" 'again'; run warm demo off
rm -f "$STUB_SESS/demo"
for r in 'prog --continue;' 'prog &' 'prog |' 'prog >' 'prog # note' 'prog \\' 'prog --continue && ' 'prog (' ; do
    record demo "$TMP/home/proj" "'prog'" "$r"
    case_ "--prompt refused after the resume command '$r'"; run demo --detached --prompt 'x'
    expect_rc 2; expect_err 'cannot follow the resume command'; expect_nofile "$STUB_LOG" 'new-session'
    expect_file "$STATE/demo.conf" "resume=$r"
done
record demo "$TMP/home/proj" "'prog'" 'prog --tag=#1'
case_ '--prompt after a resume command with a # inside a word'; run demo --detached --prompt 'x'
expect_rc 0; expect_file "$STUB_LOG" "[_run] [demo] [prog --tag=#1 'x' ]"
rm -f "$STUB_SESS/demo"
case_ '--prompt: empty, or only control characters and spaces'; run demo --detached --prompt ''; expect_rc 2
run demo --detached --prompt "$(printf ' \033\a ')"; expect_rc 2; expect_nofile "$STUB_LOG" 'new-session'
run demo --detached --prompt; expect_rc 2
case_ '--prompt: at most 8000 bytes'
run demo --detached --prompt "$(head -c 8001 /dev/zero | tr '\0' x)"; expect_rc 2; expect_err 'longer than 8000'
run demo --detached --prompt "$(head -c 8000 /dev/zero | tr '\0' x)"; expect_rc 0

# ---------------------------------------------------------------------------
# One start of a NAME at a time.

# Two detached starts of one stopped NAME at once: one starts, the other
# waits for it, then finds it running and starts nothing.
reset
record demo "$TMP/home/proj" "'prog'" ''
( TAG=.a STUB_NEW_DELAY=1 run demo --detached -- prog A ) &
a=$!
sleep 0.3
( TAG=.b run demo --detached -- prog B ) &
b=$!
wait "$a" "$b"
case_ 'two starts at once: the first starts'; [ "$(cat "$TMP/rc.a")" = 0 ] && ok || no
grep -q 'Started demo' "$TMP/out.a" && ok || no
case_ 'two starts at once: the second starts nothing, exit 3'; [ "$(cat "$TMP/rc.b")" = 3 ] && ok || no
grep -q 'already running' "$TMP/err.b" && ok || no
case_ 'two starts at once: one session, the first one'\''s record'
[ "$(ls "$STUB_SESS" | wc -l)" -eq 1 ] && ok || no
expect_file "$STATE/demo.conf" "command='prog' 'A'"; expect_nofile "$STATE/demo.conf" "'B'"
expect_nofile "$STUB_LOG" 'kill-session'
expect_gone "$STATE/.demo.start"
# The same with two different commands for a NAME never kept before.
reset
( TAG=.a STUB_NEW_DELAY=1 run fresh1 --detached -- prog A ) &
a=$!
sleep 0.3
( TAG=.b run fresh1 --detached -- prog B ) &
b=$!
wait "$a" "$b"
case_ 'two first starts at once'; [ "$(cat "$TMP/rc.a") $(cat "$TMP/rc.b")" = '0 3' ] && ok || no
expect_file "$STATE/fresh1.conf" "command='prog' 'A'"
# An ended program's session is replaced; a running program's never is.
reset
record demo "$TMP/home/proj" "'prog'" ''
echo %90 > "$STUB_SESS/demo"
case_ 'a running program is left by a start'; run demo --detached -- prog; expect_rc 3
expect_nofile "$STUB_LOG" 'kill-session'
# Locks left behind are broken: a holder that exited, one from an earlier
# app launch, one without a pid file that is old; a live holder is waited
# for and then named.
reset
record demo "$TMP/home/proj" "'prog'" ''
sh -c 'exit 0' & dead=$!; wait "$dead"
mkdir -p "$STATE/.demo.start"; printf '%s \n' "$dead" > "$STATE/.demo.start/pid"
case_ 'start lock of a holder that exited is broken'; LOCK_WAIT=2 run demo --detached; expect_rc 0
expect_out 'Started demo'; expect_gone "$STATE/.demo.start"
reset
record demo "$TMP/home/proj" "'prog'" ''
mkdir -p "$STATE/.demo.start"; touch -d '@1000000000' "$STATE/.demo.start"
case_ 'old start lock without a pid file is broken'; LOCK_WAIT=2 run demo --detached; expect_rc 0
expect_gone "$STATE/.demo.start"
reset
record demo "$TMP/home/proj" "'prog'" ''
sh -c 'while :; do sleep 1; done' termios-keep & holder=$!
mkdir -p "$STATE/.demo.start"; printf '%s \n' "$holder" > "$STATE/.demo.start/pid"
case_ 'a live start lock is waited for, then named'; LOCK_WAIT=1 run demo --detached; expect_rc 1
expect_err 'another start of demo is still in progress'; expect_nofile "$STUB_LOG" 'new-session'
expect_exists "$STATE/.demo.start"
printf 'B\n' > "$TERMIOS_KEEP_LAUNCH"; printf '%s A\n' "$holder" > "$STATE/.demo.start/pid"
case_ 'start lock from an earlier app launch is broken'; LOCK_WAIT=2 run demo --detached; expect_rc 0
expect_gone "$STATE/.demo.start"
rm -f "$TERMIOS_KEEP_LAUNCH"
kill "$holder" 2>/dev/null; wait "$holder" 2>/dev/null
reset
record demo "$TMP/home/proj" "'prog'" ''
case_ 'the start lock goes after a failed start'; run demo --dir "$TMP/nowhere" --detached; expect_rc 1
expect_gone "$STATE/.demo.start"

# ---------------------------------------------------------------------------
# send: a line typed into a running program, as a paste, then Enter.

reset
# buffer_is TEXT: the text the last send loaded into its tmux buffer.
buffer_is() { [ "$(cat "$STUB_BUF" 2>/dev/null; echo .)" = "$1." ] && ok || no; }
# calls: the tmux subcommands of the last run, in order.
calls() { grep '^tmux' "$STUB_LOG" | sed 's/^tmux \[\([a-z-]*\)\].*/\1/' | tr '\n' ' '; }
case_ 'send: a name is needed'; run send; expect_rc 2
case_ 'send: invalid name'; run send 'a b' hi; expect_rc 2
case_ 'send: unknown option'; run send demo --bogus hi; expect_rc 2; expect_err 'unknown option'
case_ 'send: unknown NAME'; run send demo hi; expect_rc 2; expect_err 'nothing is kept as demo'
expect_nofile "$STUB_LOG" 'paste-buffer'
case_ 'send: "send" is not a name'; run send -- prog; expect_rc 2
record demo "$TMP/home/proj" "'prog'" ''
case_ 'send: recorded, not running'; run send demo hi; expect_rc 1; expect_err 'demo is not running'
expect_nofile "$STUB_LOG" 'load-buffer'
echo %90 > "$TMP/sessions/demo"
printf '0 1700000000\n' > "$STATE/demo.exit"
case_ 'send: ended, waiting for Enter'; run send demo hi; expect_rc 1; expect_err 'demo has ended'
expect_nofile "$STUB_LOG" 'send-keys'
rm -f "$STATE/demo.exit"
touch -t 200001010000 "$STATE/demo.seen"
case_ 'send: words joined by spaces, pasted, then Enter'; rm -f "$TMP/buffer"; run send demo -- hello '-n' 'two  words;'
expect_rc 0; expect_quiet; buffer_is 'hello -n two  words;'
expect_file "$STUB_LOG" 'tmux [load-buffer] [-b] [termios-keep-send-'
expect_file "$STUB_LOG" '[paste-buffer] [-d] [-p] [-b] [termios-keep-send-'
expect_file "$STUB_LOG" '[paste-buffer] [-d] [-p] [-b] [termios-keep-send-'
expect_file "$STUB_LOG" '[-t] [%90]'; expect_file "$STUB_LOG" 'tmux [send-keys] [-t] [%90] [Enter]'
[ "$(calls)" = 'has-session list-panes display-message display-message load-buffer paste-buffer display-message send-keys ' ] && ok || no
expect_gone "$STATE/.demo.send"
case_ 'send: last seen unchanged'; [ "$(date -r "$STATE/demo.seen" +%Y)" = 2000 ] && ok || no
case_ 'send: no attach, no start'; expect_nofile "$STUB_LOG" 'attach-session'; expect_nofile "$STUB_LOG" 'new-session'
case_ 'send: --no-enter'; run send demo --no-enter -- partial; expect_rc 0; buffer_is 'partial'
expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send: control characters, newlines, tabs and bad UTF-8 cleaned'
rm -f "$TMP/buffer"
printf '\n\tone\r\n\n\ttwo\033[1m\a three\302\205\177\377 \303\251\342\202\254\000x\n\n' > "$TMP/input"
CLEANED=$(printf 'one two[1m three? \303\251\342\202\254x')
RUN_STDIN="$TMP/input" run send demo -
expect_rc 0; buffer_is "$CLEANED"
case_ 'send: standard input without "-" when it is not a terminal'; rm -f "$TMP/buffer"
RUN_STDIN="$TMP/input" run send demo; expect_rc 0; buffer_is "$CLEANED"
case_ 'send: the same cleaning for arguments'; rm -f "$TMP/buffer"
run send demo -- "$(printf 'a\tb\033c\302\233d')" "$(printf 'e\nf')"; expect_rc 0; buffer_is 'a bcd e f'
case_ 'send: an empty argument presses Enter only'; rm -f "$TMP/buffer"; run send demo ''
expect_rc 0; expect_nofile "$STUB_LOG" 'load-buffer'; expect_file "$STUB_LOG" '[send-keys] [-t] [%90] [Enter]'
run send demo -- ''; expect_rc 0; expect_file "$STUB_LOG" '[send-keys] [-t] [%90] [Enter]'
case_ 'send: empty standard input is refused'; run send demo
expect_rc 2; expect_err 'no text on standard input'; expect_nofile "$STUB_LOG" 'send-keys'
RUN_STDIN=/dev/null run send demo -; expect_rc 2; expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send: standard input of control characters only is refused'
printf '\033\001\a\n\t\n\302\233' > "$TMP/input"; RUN_STDIN="$TMP/input" run send demo -
expect_rc 2; expect_err 'no text on standard input'; expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send: arguments of control characters only are refused'
run send demo -- "$(printf '\033')" "$(printf '\a\t')"
expect_rc 2; expect_err "an empty argument '' presses Enter alone"; expect_nofile "$STUB_LOG" 'send-keys'
run send demo '' ''; expect_rc 2; expect_nofile "$STUB_LOG" 'send-keys'
run send demo -- '   '; expect_rc 2; expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send: --no-enter with nothing to send'; run send demo --no-enter ''; expect_rc 2
case_ 'send: "-" comes last'; run send demo - more; expect_rc 2
case_ 'send: no text after --'; run send demo --; expect_rc 2
case_ 'send: 8000 bytes'; head -c 8000 /dev/zero | tr '\0' x > "$TMP/input"
RUN_STDIN="$TMP/input" run send demo -; expect_rc 0
[ "$(wc -c < "$TMP/buffer")" -eq 8000 ] && ok || no
case_ 'send: 8001 bytes is a usage error'; printf y >> "$TMP/input"; rm -f "$TMP/buffer"
RUN_STDIN="$TMP/input" run send demo -; expect_rc 2; expect_err 'longer than 8000 bytes'
expect_nofile "$STUB_LOG" 'load-buffer'
case_ 'send: 8001 bytes of arguments'; run send demo -- "$(cat "$TMP/input")"; expect_rc 2
case_ 'send: counted after cleaning'; tr y '\033' < "$TMP/input" > "$TMP/input2"; printf '\033\n\n' >> "$TMP/input2"
RUN_STDIN="$TMP/input2" run send demo -; expect_rc 0
case_ 'send: a paste that fails'; STUB_NO_PASTE=1 run send demo hi
expect_rc 4; expect_err 'could not send to demo (tmux failed); nothing was sent'; expect_file "$STUB_LOG" '[delete-buffer] [-b] [termios-keep-send-'
expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send: to the pane named in NAME.pane'; echo %90 > "$STATE/demo.pane"; run send demo hi
expect_rc 0; expect_nofile "$STUB_LOG" 'list-panes'; expect_file "$STUB_LOG" 'tmux [send-keys] [-t] [%90] [Enter]'
case_ 'send: the program'\''s pane is gone'; echo %77 > "$STATE/demo.pane"; run send demo hi
expect_rc 1; expect_err 'no longer runs in its session'; expect_nofile "$STUB_LOG" 'load-buffer'
expect_nofile "$STUB_LOG" 'send-keys'
rm -f "$STATE/demo.pane"
case_ 'send: Enter that fails after the text'; STUB_NO_KEYS=1 run send demo hi
expect_rc 4; expect_err 'the text was typed into demo, but Enter could not be pressed'
case_ 'send: Enter alone that fails'; STUB_NO_KEYS=1 run send demo ''
expect_rc 4; expect_err 'could not press Enter in demo'
case_ 'send: a pane in copy mode leaves it first'; echo 1 > "$STUB_MODE"; run send demo hi
expect_rc 0; expect_file "$STUB_LOG" 'tmux [copy-mode] [-q] [-t] [%90]'; expect_gone "$STUB_MODE"
[ "$(calls)" = 'has-session list-panes display-message display-message copy-mode display-message load-buffer paste-buffer display-message send-keys ' ] && ok || no
case_ 'send: a mode that cannot be left'; echo 1 > "$STUB_MODE"; STUB_STUCK_MODE=1 run send demo hi
expect_rc 4; expect_err 'could not be left; nothing was sent'; expect_nofile "$STUB_LOG" 'load-buffer'
rm -f "$STUB_MODE"
sh -c 'while :; do sleep 1; done' termios-keep & holder=$!
mkdir -p "$STATE/.demo.send"; printf '%s \n' "$holder" > "$STATE/.demo.send/pid"
case_ 'send: another send holds NAME'; LOCK_WAIT=1 run send demo hi
expect_rc 4; expect_err 'another send to demo is still in progress; nothing was sent'
expect_nofile "$STUB_LOG" 'load-buffer'; expect_exists "$STATE/.demo.send"
kill "$holder" 2>/dev/null; wait "$holder" 2>/dev/null
case_ 'send: the lock of a send that exited is broken'; LOCK_WAIT=2 run send demo hi
expect_rc 0; expect_gone "$STATE/.demo.send"
case_ 'send: tmux missing, recorded'; RUN_PATH="$TMP/notmux:$TMP/tools" run send demo hi; expect_rc 1
case_ 'send: tmux missing, unknown'; RUN_PATH="$TMP/notmux:$TMP/tools" run send other hi; expect_rc 2

# ---------------------------------------------------------------------------
# screen: the text the program shows, from its own pane.

reset
printf 'first\n\033[1mbold\a line\n\nlast\tline\n\n\n' > "$STUB_SCREEN"
case_ 'screen: unknown NAME'; run screen demo; expect_rc 2; expect_err 'nothing is kept as demo'
case_ 'screen: a name is needed'; run screen; expect_rc 2
case_ 'screen: one name'; run screen demo other; expect_rc 2
record demo "$TMP/home/proj" "'prog'" ''
case_ 'screen: not running'; run screen demo; expect_rc 1; expect_err 'demo is not running'
echo %90 > "$STUB_SESS/demo"
case_ 'screen: the text, control characters removed, no empty lines at the end'; run screen demo
expect_rc 0; [ "$OUT" = "$(printf 'first\n[1mbold line\n\nlast\tline')" ] && ok || no
expect_file "$STUB_LOG" 'tmux [capture-pane] [-p] [-t] [%90]'
expect_nofile "$STUB_LOG" 'send-keys'; expect_nofile "$STUB_LOG" 'paste-buffer'
case_ 'screen: --lines'; run screen demo --lines 2; expect_rc 0
[ "$OUT" = "$(printf '\nlast\tline')" ] && ok || no
expect_file "$STUB_LOG" 'tmux [capture-pane] [-p] [-t] [%90] [-S] [-2]'
run screen demo --lines=1; [ "$OUT" = "$(printf 'last\tline')" ] && ok || no
for bad in 0 -1 x 01 100000 ''; do
    case_ "screen: --lines '$bad' refused"; run screen demo --lines "$bad"; expect_rc 2
done
case_ 'screen: tmux fails'; STUB_NO_CAPTURE=1 run screen demo; expect_rc 4; expect_err 'could not read the screen'
case_ 'screen: an empty screen prints nothing'; : > "$STUB_SCREEN"; run screen demo; expect_rc 0; expect_quiet
echo %90 > "$STATE/demo.pane"
case_ 'send --unless-screen: a pattern is needed'; run send demo --unless-screen '' hi; expect_rc 2
run send demo --unless-screen; expect_rc 2
case_ 'send --unless-screen: an invalid pattern'; run send demo --unless-screen '[' hi; expect_rc 2
expect_err 'grep cannot use the pattern'; expect_nofile "$STUB_LOG" 'capture-pane'
printf 'some output\nDo you want to proceed?\n> 1. Yes\n' > "$STUB_SCREEN"
case_ 'send --unless-screen: matches before the text'
run send demo --unless-screen 'want to proceed\?' -- hello; expect_rc 3
expect_err 'the screen of demo matches the --unless-screen pattern; nothing was sent'
expect_nofile "$STUB_LOG" 'load-buffer'; expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send --unless-screen: Enter alone is refused the same way'
run send demo --unless-screen='^> 1\. Yes' ''; expect_rc 3; expect_nofile "$STUB_LOG" 'send-keys'
printf 'some output\n> \n' > "$STUB_SCREEN"
case_ 'send --unless-screen: no match, checked before the text and before Enter'
rm -f "$TMP/buffer"; run send demo --unless-screen 'want to proceed\?' -- hello; expect_rc 0; buffer_is hello
[ "$(calls)" = 'has-session display-message display-message capture-pane load-buffer paste-buffer display-message capture-pane send-keys ' ] && ok || no
case_ 'send --unless-screen: matches once the text was typed'
STUB_PASTE_SHOWS='Do you want to proceed?' run send demo --unless-screen 'want to proceed\?' -- hello; expect_rc 3
expect_err 'once the text was typed: the text is in its input, and Enter was not pressed'
expect_file "$STUB_LOG" 'paste-buffer'; expect_nofile "$STUB_LOG" 'send-keys'
case_ 'send --unless-screen: a screen that cannot be read counts as a match'
STUB_NO_CAPTURE=1 run send demo --unless-screen x hi
expect_rc 3; expect_err 'could not be read, which counts as a match for --unless-screen; nothing was sent'
expect_nofile "$STUB_LOG" 'load-buffer'

# A grep that compiles the pattern only when it reads a line, as BusyBox
# grep does, and one that fails on the screen itself, with status 1 and a
# message or with status 2: neither may count as "no match".
REAL_GREP=$(command -v grep)
mkdir -p "$TMP/lazy" "$TMP/fail1" "$TMP/fail2"
cat > "$TMP/lazy/grep" <<EOF
#!/bin/sh
for a; do case \$a in '('|'[') bad=1 ;; esac; done
IFS= read -r line || exit 1
[ -z "\$bad" ] || { echo 'grep: bad regex' >&2; exit 1; }
{ printf '%s\\n' "\$line"; cat; } | "$REAL_GREP" "\$@"
EOF
for rc in 1 2; do
    cat > "$TMP/fail$rc/grep" <<EOF
#!/bin/sh
[ "\$1" = -Eq ] || exec "$REAL_GREP" "\$@"
IFS= read -r line || exit 1
[ "\$line" = x ] && exit 1
echo 'grep: out of memory' >&2
exit $rc
EOF
done
chmod +x "$TMP/lazy/grep" "$TMP/fail1/grep" "$TMP/fail2/grep"
printf 'some output\nDo you want to proceed?\n' > "$STUB_SCREEN"
for bad in '(' '['; do
    case_ "send --unless-screen: '$bad' refused by a grep that compiles late"
    RUN_PATH="$TMP/lazy:$PATH_UNDER_TEST" run send demo --unless-screen "$bad" hi; expect_rc 2
    expect_err 'grep cannot use the pattern'; expect_nofile "$STUB_LOG" 'load-buffer'
done
case_ 'send --unless-screen: a grep that compiles late still matches'
RUN_PATH="$TMP/lazy:$PATH_UNDER_TEST" run send demo --unless-screen 'want to proceed\?' hi; expect_rc 3
expect_nofile "$STUB_LOG" 'load-buffer'
for rc in 1 2; do
    case_ "send --unless-screen: grep failing on the screen (status $rc, a message) counts as a match"
    RUN_PATH="$TMP/fail$rc:$PATH_UNDER_TEST" run send demo --unless-screen 'no such line' hi; expect_rc 3
    expect_err 'could not be checked against the --unless-screen pattern, which counts as a match; nothing was sent'
    expect_nofile "$STUB_LOG" 'load-buffer'; expect_nofile "$STUB_LOG" 'send-keys'
done
# GNU grep 3.8 and later warn about some patterns they still use: a warning
# is no refusal.
mkdir -p "$TMP/warn"
cat > "$TMP/warn/grep" <<EOF
#!/bin/sh
echo 'grep: warning: stray \\ before /' >&2
exec "$REAL_GREP" "\$@"
EOF
chmod +x "$TMP/warn/grep"
case_ 'send --unless-screen: a grep warning is not a refusal (no match)'
rm -f "$TMP/buffer"
RUN_PATH="$TMP/warn:$PATH_UNDER_TEST" run send demo --unless-screen 'Allow\/Deny' hi; expect_rc 0; buffer_is hi
case_ 'send --unless-screen: a grep warning is not a refusal (a match)'
RUN_PATH="$TMP/warn:$PATH_UNDER_TEST" run send demo --unless-screen 'want to proceed\?' hi; expect_rc 3
expect_err 'matches the --unless-screen pattern'
case_ 'send --unless-screen: the refusal names what grep printed'
RUN_PATH="$TMP/lazy:$PATH_UNDER_TEST" run send demo --unless-screen '(' hi; expect_rc 2
expect_err '(it printed: grep: bad regex)'

# BusyBox grep itself, where it has the applet.
BUSYBOX=$(command -v busybox 2>/dev/null)
if [ -n "$BUSYBOX" ] && echo x | "$BUSYBOX" grep -Eq x 2>/dev/null; then
    mkdir -p "$TMP/bbgrep"
    printf '#!/bin/sh\nexec "%s" grep "$@"\n' "$BUSYBOX" > "$TMP/bbgrep/grep"
    chmod +x "$TMP/bbgrep/grep"
    for bad in '(' '['; do
        case_ "send --unless-screen: '$bad' refused under BusyBox grep"
        RUN_PATH="$TMP/bbgrep:$PATH_UNDER_TEST" run send demo --unless-screen "$bad" hi; expect_rc 2
        expect_err 'grep cannot use the pattern'; expect_nofile "$STUB_LOG" 'load-buffer'
    done
    case_ 'send --unless-screen: a match under BusyBox grep'
    RUN_PATH="$TMP/bbgrep:$PATH_UNDER_TEST" run send demo --unless-screen 'want to (proceed|go)\?' hi; expect_rc 3
    case_ 'send --unless-screen: no match under BusyBox grep'
    rm -f "$TMP/buffer"
    RUN_PATH="$TMP/bbgrep:$PATH_UNDER_TEST" run send demo --unless-screen '^Allow' hi; expect_rc 0; buffer_is hi
else
    SKIP=$((SKIP + 1))
fi
printf 'ready>\n' > "$STUB_SCREEN"
case_ 'send --settle: a quiet screen'; rm -f "$TMP/buffer"; run send demo --settle 400 -- hi
expect_rc 0; buffer_is hi
[ "$(grep -c 'capture-pane' "$STUB_LOG")" -ge 3 ] && ok || no
[ "$(grep -n capture-pane "$STUB_LOG" | tail -n 1 | cut -d: -f1)" -lt "$(grep -n load-buffer "$STUB_LOG" | cut -d: -f1)" ] && ok || no
case_ 'send --settle: a screen that keeps changing is not ready'
STUB_BUSY="$TMP/busy" SETTLE_MAX=1 run send demo --settle=400 -- hi
expect_rc 5; expect_err 'demo is not ready'; expect_err 'nothing was sent'; expect_nofile "$STUB_LOG" 'load-buffer'
expect_gone "$STATE/.demo.send"
case_ 'send --settle: the screen cannot be read'; STUB_NO_CAPTURE=1 run send demo --settle 400 hi
expect_rc 4; expect_nofile "$STUB_LOG" 'load-buffer'
for bad in 0 99 10001 x 0400 ''; do
    case_ "send --settle '$bad' refused"; run send demo --settle "$bad" hi; expect_rc 2
done
case_ 'send without --settle reads no screen'; run send demo hi; expect_rc 0; expect_nofile "$STUB_LOG" 'capture-pane'
case_ 'screen: the pane is gone'; echo %77 > "$STATE/demo.pane"; run screen demo; expect_rc 1
expect_err 'no longer runs'

# ---------------------------------------------------------------------------
# send and --detached with the real tmux, when this machine has it.

REAL_TMUX=$(command -v tmux 2>/dev/null)
if [ -n "$REAL_TMUX" ] && command -v stty >/dev/null 2>&1 && command -v od >/dev/null 2>&1; then
    reset
    SOCK=termios-keep-test-$$
    real() {
        env PATH="$PATH" HOME="$TMP/home" TERM=xterm TMUX= TERMIOS_KEEP= TERMIOS_KEEP_TMUX="$REAL_TMUX" \
            TERMIOS_KEEP_SOCKET="$SOCK" setsid $RUN_SHELL "$SCRIPT" "$@" < "${RUN_STDIN:-/dev/null}" \
            > "$TMP/out${TAG:-}" 2> "$TMP/err${TAG:-}"
        RC=$?
        echo "$RC" > "$TMP/rc${TAG:-}"
        OUT=$(cat "$TMP/out${TAG:-}")
        ERR=$(cat "$TMP/err${TAG:-}")
    }
    # wait_for FILE TEXT: up to 10 s for FILE to hold TEXT.
    wait_for() {
        local n=0
        while [ $n -lt 100 ]; do grep -Fq -- "$2" "$1" 2>/dev/null && return 0; sleep 0.1; n=$((n + 1)); done
        return 1
    }
    : > "$STUB_LOG"
    case_ 'real tmux: detached start without a terminal'
    real reader --detached -- sh -c "while IFS= read -r l; do printf '<%s>\\n' \"\$l\" >> '$TMP/lines'; done"
    expect_rc 0; expect_out 'Started reader'
    "$REAL_TMUX" -L "$SOCK" has-session -t =reader 2>/dev/null && ok || no
    case_ 'real tmux: detached again starts nothing'; real reader --detached -- sh -c 'exit 0'
    expect_rc 3; expect_err 'already running'
    [ "$("$REAL_TMUX" -L "$SOCK" list-sessions -F '#{session_name}' | wc -l)" -eq 1 ] && ok || no
    case_ 'real tmux: lines arrive in a program reading its terminal'
    real send reader -- 'first line;' "$(printf 'a\tb\033c')"
    expect_rc 0; wait_for "$TMP/lines" '<first line; a bc>' && ok || no
    real send reader --no-enter -- 'part'
    real send reader -- ' two'
    wait_for "$TMP/lines" '<part two>' && ok || no
    # A program that asked for bracketed paste gets the text inside the
    # markers and Enter (a carriage return) after them, not within.
    case_ 'real tmux: bracketed paste, then a separate Enter'
    real raw --detached -- sh -c "printf '\\033[?2004h'; stty raw -echo; exec cat > '$TMP/raw'"
    sleep 1
    real send raw -- 'hi there'
    expect_rc 0
    wait_for "$TMP/raw" "$(printf '\r')" && ok || no
    [ "$(od -An -c "$TMP/raw" | tr -s ' \n' '  ')" = ' 033 [ 2 0 0 ~ h i t h e r e 033 [ 2 0 1 ~ \r ' ] && ok || no
    case_ 'real tmux: screen shows what the program printed'
    real show --detached -- sh -c "printf 'one\\n\\033[1mtwo\\033[0m\\n'; for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do echo row\$i; done; printf 'end'; exec sleep 60"
    n=0; while [ $n -lt 50 ]; do real screen show; case $OUT in *end) break ;; esac; sleep 0.1; n=$((n + 1)); done
    expect_rc 0; expect_out 'row30'; expect_no 'one'
    case $OUT in *end) ok ;; *) no ;; esac
    real screen show --lines 2; expect_rc 0; [ "$OUT" = "$(printf 'row30\nend')" ] && ok || no
    real screen show --lines 40; expect_rc 0; expect_out 'one'; expect_out 'two'; expect_no "$(printf '\033')"
    real stop show
    case_ 'real tmux: --prompt is the last argument of this start only'
    real args --detached --prompt "it's  two" -- sh -c 'printf "<%s>" "$@" >> "$0"; echo >> "$0"; exec sleep 60' "$TMP/args" first
    expect_rc 0; wait_for "$TMP/args" "<first><it's  two>" && ok || no
    real stop args; real args --detached; expect_rc 0
    wait_for "$TMP/args" '<first>' && ok || no
    [ "$(tail -n 1 "$TMP/args")" = '<first>' ] && ok || no
    real stop args
    # The program draws for 2 s (a new dot every 0.3 s), then says so in a
    # file and reads a line: a send that waited for the screen to stay the
    # same cannot return before that file exists.
    case_ 'real tmux: --settle waits for a program that is still starting'
    real slow --detached -- sh -c "printf 'starting'; for i in 1 2 3 4 5 6 7; do sleep 0.3; printf .; done; printf '\\nready> '; : > '$TMP/slow.ready'; IFS= read -r l; echo \"<\$l>\" >> '$TMP/slow'; exec sleep 60"
    real send slow --settle 1000 -- 'first words'
    expect_rc 0; [ -e "$TMP/slow.ready" ] && ok || no
    wait_for "$TMP/slow" '<first words>' && ok || no
    real stop slow
    # A program that asks a question of its own: --unless-screen keeps the
    # line and its Enter from answering it.
    case_ 'real tmux: --unless-screen, a question already on the screen'
    real ask --detached -- sh -c "printf 'Allow this? (y/n) '; IFS= read -r l; echo \"<\$l>\" >> '$TMP/ask'; exec sleep 60"
    n=0; while [ $n -lt 50 ]; do real screen ask; case $OUT in *Allow*) break ;; esac; sleep 0.1; n=$((n + 1)); done
    real send ask --unless-screen 'Allow this\?' -- 'y'; expect_rc 3; expect_err 'nothing was sent'
    sleep 0.5; [ ! -e "$TMP/ask" ] && ok || no
    real screen ask; [ "$OUT" = 'Allow this? (y/n)' ] && ok || no
    real stop ask
    case_ 'real tmux: --unless-screen, a question that comes with the text'
    real ask2 --detached -- sh -c "stty raw -echo; dd bs=1 count=1 2>/dev/null > '$TMP/ask2'; printf 'Allow this? '; exec cat >> '$TMP/ask2'"
    sleep 1
    real send ask2 --unless-screen 'Allow this\?' -- 'hello'; expect_rc 3
    expect_err 'the text is in its input, and Enter was not pressed'
    wait_for "$TMP/ask2" 'ello' && ok || no
    sleep 0.5; grep -q "$(printf '\r')" "$TMP/ask2" && no || ok
    real stop ask2
    case_ 'real tmux: no buffer left'
    [ -z "$("$REAL_TMUX" -L "$SOCK" list-buffers 2>/dev/null)" ] && ok || no
    # Another window and a split pane, each now current in the session: the
    # line still reaches the kept program, and nothing else.
    case_ 'real tmux: the line reaches the program, not the current pane'
    "$REAL_TMUX" -L "$SOCK" new-window -t =reader: "cat > '$TMP/other1'"
    "$REAL_TMUX" -L "$SOCK" split-window -t =reader: "cat > '$TMP/other2'"
    real send reader -- 'to the program'
    expect_rc 0; wait_for "$TMP/lines" '<to the program>' && ok || no
    sleep 0.3
    [ ! -s "$TMP/other1" ] && [ ! -s "$TMP/other2" ] && ok || no
    # Four sends at once: four lines, none merged with another.
    case_ 'real tmux: sends at once arrive as separate lines'
    for w in one two three four; do
        ( TAG=.$w real send reader -- "at once $w" ) &
    done
    wait
    for w in one two three four; do
        [ "$(cat "$TMP/rc.$w")" = 0 ] && ok || no
        wait_for "$TMP/lines" "<at once $w>" && ok || no
    done
    [ "$(grep -c '^<at once' "$TMP/lines")" = 4 ] && ok || no
    case_ 'real tmux: a pane left in copy mode or another mode'
    "$REAL_TMUX" -L "$SOCK" select-window -t "$(cat "$STATE/reader.pane")"
    "$REAL_TMUX" -L "$SOCK" copy-mode -t "$(cat "$STATE/reader.pane")"
    real send reader -- 'after copy mode'
    expect_rc 0; wait_for "$TMP/lines" '<after copy mode>' && ok || no
    "$REAL_TMUX" -L "$SOCK" choose-tree -t "$(cat "$STATE/reader.pane")"
    real send reader -- 'after tree mode'
    expect_rc 0; wait_for "$TMP/lines" '<after tree mode>' && ok || no
    case_ 'real tmux: the program'\''s pane gone, its session left: not running'
    "$REAL_TMUX" -L "$SOCK" kill-pane -t "$(cat "$STATE/reader.pane")"
    real send reader -- 'lost'; expect_rc 1; expect_err 'no longer runs'
    sleep 0.3
    [ ! -s "$TMP/other1" ] && [ ! -s "$TMP/other2" ] && ok || no
    case_ 'real tmux: stopped program'; real stop reader; real send reader hi; expect_rc 1
    # Two detached starts of one NAME at once, each with its own command:
    # one runs, the other exits 3, and the record is the running one's.
    for i in 1 2 3; do
        ( TAG=.a real race --detached -- sh -c 'sleep 60' A ) &
        a=$!
        ( TAG=.b real race --detached -- sh -c 'sleep 60' B ) &
        b=$!
        wait "$a" "$b"
        case_ "real tmux: two starts at once ($i)"
        case "$(cat "$TMP/rc.a") $(cat "$TMP/rc.b")" in
            '0 3') won=A ;;
            '3 0') won=B ;;
            *) won= ;;
        esac
        [ -n "$won" ] && ok || no
        [ "$("$REAL_TMUX" -L "$SOCK" list-sessions -F '#{session_name}' | grep -c '^race$')" -eq 1 ] && ok || no
        expect_file "$STATE/race.conf" "command='sh' '-c' 'sleep 60' '$won'"
        "$REAL_TMUX" -L "$SOCK" list-panes -t =race -F '#{pane_start_command}' | grep -q "'$won'" && ok || no
        real stop race; real forget race
    done
    "$REAL_TMUX" -L "$SOCK" kill-server 2>/dev/null
else
    SKIP=$((SKIP + 1))
fi

# ---------------------------------------------------------------------------
# waiting: a running program marked as waiting for an answer, shown by list,
# list --json and status, and gone after input, its end, a stop or --clear.

reset
rm -f "$STUB_ACTIVITY"
case_ 'waiting: a name is needed'; run waiting; expect_rc 2
case_ 'waiting: "waiting" is not a name'; run waiting -- x; expect_rc 2
case_ 'waiting: unknown NAME'; run waiting demo 'Approve?'; expect_rc 2; expect_err 'nothing is kept as demo'
record demo "$TMP/home/proj" "'prog'" ''
case_ 'waiting: not running'; run waiting demo 'Approve?'; expect_rc 1; expect_err 'demo is not running'
expect_gone "$STATE/demo.waiting"
echo %90 > "$TMP/sessions/demo"
echo %90 > "$STATE/demo.pane"
case_ 'waiting: marked, the text cleaned'
run waiting demo -- "$(printf 'Approve\tthe \033[1mplan?')"; expect_rc 0; expect_quiet
[ "$(sed -n 2p "$STATE/demo.waiting")" = 'Approve the [1mplan?' ] && ok || no
case_ 'waiting: list shows it'; run list; expect_rc 0; expect_out 'waiting for you: Approve the [1mplan?'
case_ 'waiting: status shows it'; run status demo; expect_rc 0; expect_out 'demo is waiting for you: Approve the'
case_ 'waiting: list --json'; run list --json; expect_rc 0
expect_out '"waiting":true,"waiting_text":"Approve the [1mplan?","waiting_since":'
case_ 'waiting: without text'; run waiting demo; expect_rc 0; run list --json
expect_out '"waiting":true,"waiting_text":"","waiting_since":'
case_ 'waiting: 201 bytes is a usage error'; run waiting demo "$(head -c 201 /dev/zero | tr '\0' x)"
expect_rc 2; expect_err 'longer than 200 bytes'
case_ 'waiting: --clear'; run waiting demo --clear; expect_rc 0; expect_gone "$STATE/demo.waiting"
run list --json; expect_out '"waiting":false,"waiting_text":"","waiting_since":null'
case_ 'waiting: --clear takes nothing more'; run waiting demo --clear x; expect_rc 2

case_ 'waiting: keys typed after the mark end it'
run waiting demo 'Q?'; since=$(sed -n 1p "$STATE/demo.waiting")
echo $((since + 5)) > "$STUB_ACTIVITY"
run list --json; expect_out '"waiting":false'
run status demo; expect_no 'waiting for you'
case_ 'waiting: activity before the mark leaves it'
echo $((since - 5)) > "$STUB_ACTIVITY"
run list --json; expect_out '"waiting":true'
case_ 'waiting: an attach after the mark leaves it'
echo $((since + 5)) > "$STUB_ACTIVITY"
touch -d "@$((since + 5))" "$STATE/demo.attached" 2>/dev/null ||
    touch -t "$(date -d "@$((since + 5))" +%Y%m%d%H%M.%S 2>/dev/null)" "$STATE/demo.attached"
run list --json; expect_out '"waiting":true'
case_ 'waiting: keys typed after that attach end it'
echo $((since + 10)) > "$STUB_ACTIVITY"
run list --json; expect_out '"waiting":false'
rm -f "$STUB_ACTIVITY" "$STATE/demo.attached"

case_ 'waiting: send ends it'; run waiting demo 'Q?'; run send demo -- yes; expect_rc 0
expect_gone "$STATE/demo.waiting"
case_ 'waiting: Enter alone ends it'; run waiting demo 'Q?'; run send demo ''; expect_rc 0
expect_gone "$STATE/demo.waiting"
case_ 'waiting: --no-enter text ends it'; run waiting demo 'Q?'; run send demo --no-enter -- y; expect_rc 0
expect_gone "$STATE/demo.waiting"
case_ 'waiting: a send that failed leaves it'; run waiting demo 'Q?'
STUB_NO_PASTE=1 run send demo -- yes; expect_rc 4; expect_exists "$STATE/demo.waiting"
case_ 'waiting: the end of the program ends it'; run _run demo true; expect_rc 0
expect_gone "$STATE/demo.waiting"
rm -f "$STATE/demo.exit"
case_ 'waiting: an ended program is not waiting'; run waiting demo 'Q?'
printf '0 1700000000\n' > "$STATE/demo.exit"
run list --json; expect_out '"state":"ended"'; expect_out '"waiting":false'
rm -f "$STATE/demo.exit"
case_ 'waiting: stop ends it'; run waiting demo 'Q?'; run stop demo; expect_rc 0
expect_gone "$STATE/demo.waiting"
case_ 'waiting: a start removes an old mark'; printf '1\nold\n' > "$STATE/demo.waiting"
run demo --detached; expect_rc 0; expect_gone "$STATE/demo.waiting"
case_ 'waiting: forget removes it'
rm -f "$TMP/sessions/demo"; printf '1\nold\n' > "$STATE/demo.waiting"; run forget demo; expect_rc 0
expect_gone "$STATE/demo.waiting"

# A mark written by another program: cleaned on every read, a time only when
# it is plain decimal, and never a reason for list --json to be invalid.
reset
rm -f "$STUB_ACTIVITY"
record demo "$TMP/home/proj" "'prog'" ''
record other "$TMP/home/proj" "'prog2'" ''
echo %90 > "$TMP/sessions/demo"; echo %91 > "$TMP/sessions/other"
echo %90 > "$STATE/demo.pane"; echo %91 > "$STATE/other.pane"
printf '0123\n\033]0;title\007Q\033[2J?\302\205\n' > "$STATE/demo.waiting"
case_ 'waiting by hand: list prints the text cleaned'; run list; expect_rc 0
expect_out 'waiting for you: ]0;titleQ[2J?'; expect_no "$(printf '\033')"; expect_no "$(printf '\302\205')"
case_ 'waiting by hand: status prints it cleaned'; run status demo; expect_rc 0
expect_out 'demo is waiting for you: ]0;titleQ'; expect_no "$(printf '\033')"
case_ 'waiting by hand: a time with a leading zero is no time'; run list --json; expect_rc 0
expect_out '"waiting":true,"waiting_text":"]0;titleQ[2J?","waiting_since":null'
expect_out '"name":"other"'
for since in 0123 '+5' '-5' ' 5' 5x '' 12345678901 \
        "$(head -c 300 /dev/zero | tr '\0' 9)"; do
    printf '%s\nQ\n' "$since" > "$STATE/demo.waiting"
    case_ "waiting by hand: time '$(printf '%s' "$since" | cut -c1-12)' gives valid JSON"
    run list --json; expect_rc 0; expect_out '"waiting_since":null'
    if command -v python3 >/dev/null 2>&1; then
        printf '%s' "$OUT" | python3 -c 'import json, sys; rows = json.load(sys.stdin); assert len(rows) == 2' && ok || no
    fi
done
case_ 'waiting by hand: a plain time stays'; printf '1700000000\nQ\n' > "$STATE/demo.waiting"
run list --json; expect_out '"waiting":true,"waiting_text":"Q","waiting_since":1700000000'
case_ 'waiting by hand: a long text is cut'
{ printf '1700000000\n'; head -c 5000 /dev/zero | tr '\0' y; printf '\n'; } > "$STATE/demo.waiting"
run list; expect_rc 0; expect_out 'yyy...'
[ "$(printf '%s\n' "$OUT" | awk '/waiting for you/ { print length($0) }')" -le 240 ] && ok || no
case_ 'waiting by hand: NUL bytes and no newline'
printf '17\000\nA\000B' > "$STATE/demo.waiting"; run list --json; expect_rc 0
expect_out '"waiting_text":"AB","waiting_since":17'
case_ 'list --json drops C1 controls from a record'
record other "$TMP/home/proj" "$(printf 'a\302\205b')" ''
run list --json; expect_out '"command":"ab"'

# ---------------------------------------------------------------------------
# Attaching, on a terminal.

if [ $HAVE_SCRIPT = 1 ]; then
    reset
    case_ 'start on a terminal attaches with the detach keys'; run_tty demo -- prog
    expect_file "$STUB_LOG" '[attach-session] [-t] [=demo] [;] [display-message] [-d] [6000]'
    expect_file "$STUB_LOG" 'Detach: #{prefix} then d'
    case_ 'fast path: attach, nothing else'; run_tty demo
    expect_file "$STUB_LOG" 'tmux [attach-session] [-t] [=demo]'
    expect_nofile "$STUB_LOG" 'display-message'; expect_nofile "$STUB_LOG" 'new-session'
    [ "$(grep -c '^tmux' "$STUB_LOG")" = 2 ] && ok || no
    case_ 'a different command while running'; run_tty demo -- other; expect_out 'already running'
    case_ 'inside another kept program: switch'; IN_TMUX=/tmp/tmux-0/termios-keep,1,0 IN_KEEP=x run_tty demo
    expect_file "$STUB_LOG" '[switch-client] [-t] [=demo]'
    case_ 'inside another tmux: nested client'; IN_TMUX=/tmp/tmux-0/default,1,0 run_tty demo
    expect_file "$STUB_LOG" 'tmux [attach-session] [-t] [=demo]'
else
    SKIP=$((SKIP + 1))
fi

echo "unit tests ($RUN_SHELL): $PASS passed, $FAIL failed, $SKIP groups skipped"
[ $FAIL = 0 ]
