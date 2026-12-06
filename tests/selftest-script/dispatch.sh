#!/bin/sh
# Checks the guest script /usr/local/bin/termios (app/TermiosDispatch.h, as
# printed by dispatch-script.c): "termios SUB" runs the program termios-SUB
# from PATH with the arguments and exit status unchanged, and refuses names
# it cannot run. Prints PASS or FAIL per check; exits 1 when anything failed.
#
#   sh tests/selftest-script/dispatch.sh SCRIPT WORK-DIRECTORY

SCRIPT=${1:?usage: dispatch.sh SCRIPT WORK-DIRECTORY}
WORK=${2:?usage: dispatch.sh SCRIPT WORK-DIRECTORY}
failed=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1${2:+ ($2)}"; failed=$((failed + 1)); }

rm -rf "$WORK"
mkdir -p "$WORK/bin" "$WORK/other" || exit 1
cat > "$WORK/bin/termios-args" <<'SH'
#!/bin/sh
printf '[%s]' "$@"
echo
SH
cat > "$WORK/bin/termios-exit" <<'SH'
#!/bin/sh
exit "$1"
SH
cat > "$WORK/other/termios-later" <<'SH'
#!/bin/sh
echo later
SH
# Same name further down PATH: the first one wins and is listed once.
cat > "$WORK/other/termios-args" <<'SH'
#!/bin/sh
echo shadowed
SH
# A stub for an app subcommand is not listed as a program.
printf '#!/bin/sh\nexit 127\n' > "$WORK/bin/termios-version"
printf 'not executable\n' > "$WORK/bin/termios-plain"
chmod +x "$WORK/bin/termios-args" "$WORK/bin/termios-exit" "$WORK/other/termios-later" \
    "$WORK/other/termios-args" "$WORK/bin/termios-version"
PATH="$WORK/bin:$WORK/other:$PATH"
export PATH

# run EXPECTED-STATUS ARGUMENT...: runs the script, output in out and err.
run() {
    expected=$1
    shift
    sh "$SCRIPT" "$@" > "$WORK/out" 2> "$WORK/err"
    status=$?
    [ "$status" -eq "$expected" ]
}
check() {
    name=$1
    shift
    if run "$@"; then pass "$name"; else fail "$name" "status $status, expected $1: $(head -c 200 "$WORK/err")"; fi
}
out_is() {
    if [ "$(cat "$WORK/out")" = "$2" ]; then pass "$1"; else fail "$1" "printed '$(head -c 200 "$WORK/out")'"; fi
}
err_has() {
    if grep -q -- "$2" "$WORK/err"; then pass "$1"; else fail "$1" "stderr '$(head -c 200 "$WORK/err")'"; fi
}
out_has() {
    if grep -q -- "$2" "$WORK/out"; then pass "$1"; else fail "$1" "missing '$2'"; fi
}
out_lacks() {
    if grep -q -- "$2" "$WORK/out"; then fail "$1" "has '$2'"; else pass "$1"; fi
}

check "external subcommand runs" 0 args one
out_is "arguments arrive unchanged" "[one]"
check "arguments with spaces" 0 args 'a b' '' ' c ' '*' '$HOME'
out_is "spaces, empty and special arguments pass through" '[a b][][ c ][*][$HOME]'
check "exit status 0 passes through" 0 exit 0
check "exit status 1 passes through" 1 exit 1
check "exit status 7 passes through" 7 exit 7
check "exit status 130 passes through" 130 exit 130
check "program found later on PATH" 0 later
out_is "later program output" "later"
check "unknown subcommand exits 2" 2 no-such-subcommand
err_has "unknown subcommand is named" "termios: unknown subcommand 'no-such-subcommand'"
check "non-executable file is not run" 2 plain
check "slash in the name exits 2" 2 ../bin/termios-args
err_has "slash is refused before any lookup" "is not a subcommand name"
check "absolute path exits 2" 2 /bin/true
check "leading dash exits 2" 2 --version
err_has "leading dash is refused" "is not a subcommand name"
check "single dash exits 2" 2 -x
check "app subcommand without the app exits 127" 127 version
err_has "app subcommand message" "the command provided by the app is unavailable"
check "bare termios exits 2" 2
if grep -q '^usage: termios SUBCOMMAND' "$WORK/err"; then pass "bare termios prints usage on stderr"
else fail "bare termios prints usage on stderr"; fi
check "empty subcommand exits 2" 2 ''
for flag in help -h --help; do
    check "$flag exits 0" 0 "$flag"
done
out_has "help lists app subcommands" '^  version      print the Termios version and build$'
out_has "help keeps quotes in summaries" "the app's signature"
out_has "help lists selftest" '^  selftest  '
out_has "help lists installed programs" "^  args         $WORK/bin/termios-args\$"
out_has "help lists programs further down PATH" "^  later        $WORK/other/termios-later\$"
out_lacks "help lists a shadowed program once" "$WORK/other/termios-args"
out_lacks "help leaves out app subcommand stubs" "$WORK/bin/termios-version"
out_lacks "help leaves out non-executable files" "termios-plain"
out_lacks "help uses no hyphenated names" '^usage: termios-'
# termios diff: git runs in the guest with the arguments; termios-diff (the
# app's viewer, a stand-in here) reads its output on stdin.
mkdir -p "$WORK/git"
cat > "$WORK/git/git" <<'SH'
#!/bin/sh
printf '[%s]' "$@" > "$WORK_GIT_ARGS"
case $* in
*--fail*) echo "fatal: not a git repository" >&2; exit 128 ;;
*--exit-code*) printf 'diff --git a/x b/x\n'; exit 1 ;;
esac
printf 'diff --git a/x b/x\n'
SH
cat > "$WORK/bin/termios-diff" <<'SH'
#!/bin/sh
if [ "${1-}" = --help ]; then echo "viewer help"; exit 0; fi
[ $# -eq 0 ] || { echo "viewer got arguments" >&2; exit 2; }
cat > "$WORK_VIEWED"
exit "${VIEW_STATUS:-0}"
SH
chmod +x "$WORK/git/git" "$WORK/bin/termios-diff"
WORK_GIT_ARGS=$WORK/git-args WORK_VIEWED=$WORK/viewed
export WORK_GIT_ARGS WORK_VIEWED
saved_path=$PATH
PATH="$WORK/git:$PATH"
check "diff runs git and the viewer" 0 diff --cached -- 'a b.c'
if [ "$(cat "$WORK_GIT_ARGS")" = '[--no-pager][diff][--no-color][--no-ext-diff][--cached][--][a b.c]' ]; then
    pass "diff passes its arguments to git diff"
else fail "diff passes its arguments to git diff" "$(cat "$WORK_GIT_ARGS")"; fi
if [ "$(cat "$WORK_VIEWED")" = 'diff --git a/x b/x' ]; then pass "the viewer reads git's output"
else fail "the viewer reads git's output" "$(cat "$WORK_VIEWED")"; fi
check "a git failure is reported with git's status" 128 diff --fail
err_has "git's message is shown" "not a git repository"
check "git diff --exit-code keeps its status" 1 diff --exit-code
export VIEW_STATUS=5
check "a viewer failure (a denial) is the status" 5 diff
unset VIEW_STATUS
echo 'piped diff' > "$WORK/piped"
rm -f "$WORK_VIEWED"
sh "$SCRIPT" diff - < "$WORK/piped" > "$WORK/out" 2> "$WORK/err"
if [ "$(cat "$WORK_VIEWED")" = 'piped diff' ]; then pass "diff - hands stdin to the viewer"
else fail "diff - hands stdin to the viewer"; fi
check "diff -h shows the viewer's help" 0 diff -h
out_is "diff help text" "viewer help"
# Interrupted while the view is open: no temporary file is left.
mkdir -p "$WORK/tmp"
cat > "$WORK/bin/termios-diff" <<'SH'
#!/bin/sh
cat > /dev/null
echo $$ > "$WORK_VIEWED.started"
exec sleep 30
SH
rm -f "$WORK_VIEWED.started"
TMPDIR=$WORK/tmp sh "$SCRIPT" diff > /dev/null 2>&1 &
diff_pid=$!
tries=0
while [ ! -f "$WORK_VIEWED.started" ] && [ "$tries" -lt 100 ]; do sleep 0.1; tries=$((tries + 1)); done
# A terminal's Ctrl-C or hangup reaches the whole job: the script and the
# view. (A background job ignores SIGINT, so SIGTERM stands in here.)
kill -TERM "$diff_pid" 2>/dev/null
kill -TERM "$(cat "$WORK_VIEWED.started")" 2>/dev/null
wait "$diff_pid" 2>/dev/null
if [ -z "$(ls "$WORK/tmp")" ]; then pass "an interrupted diff leaves no temporary file"
else fail "an interrupted diff leaves no temporary file" "$(ls "$WORK/tmp")"; fi
PATH=$saved_path
rm "$WORK/bin/termios-diff"

# termios dev: the app's termios-dev (a stand-in here) gets everything but
# diff; termios dev diff compares the bundled copy it prints with the file.
mkdir -p "$WORK/guest"
printf 'one\ntwo\n' > "$WORK/guest/motd"
printf 'one\n2\n' > "$WORK/guest/edited"
cat > "$WORK/bin/termios-dev" <<'SH'
#!/bin/sh
[ -n "${DEV_OFF:-}" ] && { echo "termios dev: developer mode is off" >&2; exit 1; }
case $1 in
path) case $2 in motd|edited|gone) echo "$WORK_GUEST/$2" ;; *) echo "not a guest file" >&2; exit 2 ;; esac ;;
bundled) printf 'one\ntwo\n' ;;
*) printf '[%s]' "$@"; echo ;;
esac
SH
chmod +x "$WORK/bin/termios-dev"
WORK_GUEST=$WORK/guest
export WORK_GUEST
check "dev passes other actions to termios-dev" 0 dev status
out_is "dev arguments arrive unchanged" "[status]"
check "dev reset passes its files" 0 dev reset 'a b' --all
out_is "dev reset arguments" "[reset][a b][--all]"
check "dev diff of an unchanged file exits 0" 0 dev diff motd
out_is "dev diff of an unchanged file prints nothing" ""
check "dev diff of an edited file exits 1" 1 dev diff edited
out_has "dev diff labels the bundled copy" "^--- $WORK/guest/edited (bundled)"
out_has "dev diff labels the file" "^+++ $WORK/guest/edited"
out_has "dev diff shows the change" '^+2$'
check "dev diff of a deleted file exits 1" 1 dev diff gone
out_has "dev diff of a deleted file removes every line" '^-two$'
check "dev diff of an unknown file keeps termios-dev's status" 2 dev diff nothing
err_has "dev diff of an unknown file says so" "not a guest file"
check "dev diff without a file exits 2" 2 dev diff
check "dev diff with two files exits 2" 2 dev diff motd edited
export DEV_OFF=1
check "dev diff while developer mode is off exits 1" 1 dev diff motd
err_has "dev diff says developer mode is off" "developer mode is off"
check "dev while developer mode is off keeps termios-dev's status" 1 dev status
unset DEV_OFF
mkdir -p "$WORK/tmp"
TMPDIR=$WORK/tmp sh "$SCRIPT" dev diff edited > /dev/null 2>&1
if [ -z "$(ls "$WORK/tmp")" ]; then pass "dev diff leaves no temporary file"
else fail "dev diff leaves no temporary file" "$(ls "$WORK/tmp")"; fi
check "help lists dev" 0 help
out_lacks "help leaves out the termios-dev stub" "$WORK/bin/termios-dev"
rm "$WORK/bin/termios-dev"

# termios sessions: termios keep and termios job (stand-ins here) run within
# a time limit; the app's termios-sessions (a stand-in that keeps what it
# was given) gets their output on stdin in frames, and the other arguments.
mkdir -p "$WORK/sessions" "$WORK/tmp"
cat > "$WORK/bin/termios-sessions" <<'SH'
#!/bin/sh
if [ "${1-}" = --help ]; then echo "sessions help"; exit 0; fi
printf '[%s]' "$@" > "$WORK_SESSIONS/args"
cat > "$WORK_SESSIONS/input"
case " $* " in *" --json "*) printf '{"format":"termios-sessions/1","sessions":[]}\n' ;; esac
exit "${SESSIONS_STATUS:-0}"
SH
cat > "$WORK/bin/termios-keep" <<'SH'
#!/bin/sh
printf '%s ' "$@" > "$WORK_SESSIONS/keep-args"
[ -n "${KEEP_HANG-}" ] && exec sleep 60
echo 'keep warning' >&2
printf '[{"name":"agent"}]\n'
SH
cat > "$WORK/bin/termios-job" <<'SH'
#!/bin/sh
printf '%s ' "$@" > "$WORK_SESSIONS/job-args"
[ -n "${JOB_FAIL-}" ] && { echo 'termios job: no spool' >&2; exit 3; }
printf '[]'
SH
chmod +x "$WORK/bin/termios-sessions" "$WORK/bin/termios-keep" "$WORK/bin/termios-job"
WORK_SESSIONS=$WORK/sessions
export WORK_SESSIONS
check "sessions runs" 0 sessions --json
if [ "$(cat "$WORK_SESSIONS/args")" = '[--sources][-][--json]' ]; then pass "sessions passes --sources - and the arguments"
else fail "sessions passes --sources - and the arguments" "$(cat "$WORK_SESSIONS/args")"; fi
if [ "$(cat "$WORK_SESSIONS/keep-args")" = 'list --json ' ]; then pass "sessions asks termios keep list --json"
else fail "sessions asks termios keep list --json" "$(cat "$WORK_SESSIONS/keep-args")"; fi
if [ "$(cat "$WORK_SESSIONS/job-args")" = 'list --state incoming,running --json ' ]; then
    pass "sessions asks termios job for queued and running jobs"
else fail "sessions asks termios job for queued and running jobs" "$(cat "$WORK_SESSIONS/job-args")"; fi
printf 'termios-sessions-sources/1\nkeep 0 19 13\n[{"name":"agent"}]\nkeep warning\njobs 0 2 0\n[]' > "$WORK/expected"
if cmp -s "$WORK/expected" "$WORK_SESSIONS/input"; then pass "sessions frames each source's output and errors"
else fail "sessions frames each source's output and errors" "$(od -c "$WORK_SESSIONS/input" | head -n 8)"; fi
export JOB_FAIL=1
check "sessions reports a failing source" 0 sessions
if grep -q '^jobs 3 0 22$' "$WORK_SESSIONS/input" && grep -q 'termios job: no spool' "$WORK_SESSIONS/input"; then
    pass "a failing source's status and message are passed on"
else fail "a failing source's status and message are passed on" "$(head -c 300 "$WORK_SESSIONS/input")"; fi
unset JOB_FAIL
export KEEP_HANG=1
start=$(date +%s)
TMPDIR=$WORK/tmp sh "$SCRIPT" sessions --json --timeout 2 > "$WORK/out" 2> "$WORK/err"
status=$?
took=$(( $(date +%s) - start ))
if [ "$status" -eq 0 ] && [ "$took" -le 4 ]; then pass "a hanging source is cut off at the time limit (${took}s)"
else fail "a hanging source is cut off at the time limit" "status $status after ${took}s"; fi
# The kill of the stuck source is silent: no job message from the shell on
# either stream, so --json output stays one JSON document.
printf '{"format":"termios-sessions/1","sessions":[]}\n' > "$WORK/expected"
if cmp -s "$WORK/expected" "$WORK/out"; then pass "with a hanging source, stdout is exactly the JSON"
else fail "with a hanging source, stdout is exactly the JSON" "$(od -c "$WORK/out" | head -n 8)"; fi
if [ ! -s "$WORK/err" ]; then pass "with a hanging source, stderr is empty"
else fail "with a hanging source, stderr is empty" "$(od -c "$WORK/err" | head -n 8)"; fi
if grep -q '^keep timeout 0 0$' "$WORK_SESSIONS/input" && grep -q '^jobs 0 2 0$' "$WORK_SESSIONS/input"; then
    pass "the hanging source is reported as timed out, the other one answers"
else fail "the hanging source is reported as timed out, the other one answers" "$(head -c 300 "$WORK_SESSIONS/input")"; fi
if [ -z "$(ls "$WORK/tmp")" ]; then pass "sessions leaves no temporary files"
else fail "sessions leaves no temporary files" "$(ls "$WORK/tmp")"; fi
unset KEEP_HANG
rm "$WORK/bin/termios-job"
saved_path=$PATH
PATH=$WORK/bin:/usr/bin:/bin
check "sessions without termios job" 0 sessions
PATH=$saved_path
if grep -q '^jobs 127 0 0$' "$WORK_SESSIONS/input"; then pass "a missing source is reported with status 127"
else fail "a missing source is reported with status 127" "$(head -c 300 "$WORK_SESSIONS/input")"; fi
export SESSIONS_STATUS=5
check "sessions keeps termios-sessions' status" 5 sessions
unset SESSIONS_STATUS
check "sessions --timeout without a value exits 2" 2 sessions --timeout
check "sessions --timeout 0 exits 2" 2 sessions --timeout 0
check "sessions --timeout 121 exits 2" 2 sessions --timeout=121
check "sessions --timeout x exits 2" 2 sessions --timeout x
check "sessions -h shows termios-sessions' help" 0 sessions -h
out_is "sessions help text" "sessions help"
rm "$WORK/bin/termios-sessions" "$WORK/bin/termios-keep"

# The self-test script from this checkout in place of the installed one.
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
sed "s#/usr/local/share/termios/selftest.sh#$ROOT/app/termios-selftest.sh#" "$SCRIPT" > "$WORK/termios"
SCRIPT=$WORK/termios
check "selftest -h reaches the self-test script" 0 selftest -h
out_has "selftest help names the report" "termios-selftest-RUN.json"
check "doctor -h reaches the self-test script" 0 doctor -h

if [ "$failed" -ne 0 ]; then
    echo "$failed failed"
    exit 1
fi
echo "all passed"
