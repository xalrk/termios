#!/bin/sh
# Termios-managed: the self-test behind "termios selftest" (also "termios
# doctor"). Termios installs this file at /usr/local/share/termios/selftest.sh
# and rewrites it at startup; the report format is described in
# docs/SELFTEST.md.
#
#   termios selftest                  every check that needs no person
#   termios selftest --interactive    the guided checks that need a person
#   termios selftest --resume [...]   continue the latest run where it stopped
#   termios doctor terminal           the terminal's layout, asked of the app
#
# Each check runs in its own process under a time limit and is recorded as it
# finishes, so a hang or crash costs one check, not the run. The report is
# written to ~/termios-selftest-RUN.json and ~/termios-selftest-RUN.txt.

FORMAT=termios-selftest/1
STATE=${TERMIOS_SELFTEST_STATE:-$HOME/.termios-selftest}
OUT=${TERMIOS_SELFTEST_OUT:-$HOME}
PORT=${TERMIOS_SELFTEST_PORT:-8765}
CLIPBOARD=${TERMIOS_SELFTEST_CLIPBOARD:-/dev/clipboard}
HEARTBEAT=${TERMIOS_SELFTEST_HEARTBEAT:-90}

# termios doctor terminal: the app answers OSC 6973 "?" on the terminal with
# its layout report, base64-encoded, as input; it is read here in raw mode.
# The query carries the time: the app leaves one that waited behind output for
# longer than the reads below last unanswered, as the answer would arrive on
# the shell's command line.
terminal_report() {
    if ! saved=$(stty -g < /dev/tty 2>/dev/null); then
        echo "termios doctor terminal: needs to run in a terminal" >&2
        return 2
    fi
    trap 'stty "$saved" < /dev/tty' EXIT
    trap 'exit 130' INT TERM HUP
    # Each read waits up to 5 s; the answer may wait behind output the
    # terminal is still drawing. Gives up after 15 s without a byte.
    stty raw -echo min 0 time 50 < /dev/tty
    bel=$(printf '\007')
    printf '\033]6973;?;%s\007' "$(date +%s)" > /dev/tty
    reply= waits=0
    while [ "$waits" -lt 3 ]; do
        chunk=$(dd bs=4096 count=1 < /dev/tty 2>/dev/null)
        if [ -z "$chunk" ]; then
            waits=$((waits + 1))
            continue
        fi
        waits=0
        reply=$reply$chunk
        case $reply in *"$bel"*) break ;; esac
    done
    stty "$saved" < /dev/tty
    trap - EXIT
    case $reply in
    *"]6973;"*"$bel"*)
        body=${reply#*]6973;}
        printf '%s' "${body%%"$bel"*}" | base64 -d
        echo "guest: stty size $(stty size < /dev/tty 2>/dev/null), TERM ${TERM:-unset}"
        ;;
    *)
        echo "termios doctor terminal: the terminal did not answer (a Termios without this report, or a program such as tmux in between)" >&2
        return 1 ;;
    esac
}

if [ "${1-}" = terminal ]; then
    terminal_report
    exit
fi

interactive=0
resume=0
memory=1
benchmarks=1
for argument in "$@"; do
    case $argument in
    --interactive|-i) interactive=1 ;;
    --resume|-r) resume=1 ;;
    --no-memory) memory=0 ;;
    --quick) memory=0 benchmarks=0 ;;
    -h|--help|help)
        cat <<'EOF'
usage: termios selftest [--interactive] [--resume] [--no-memory] [--quick]
       termios doctor terminal
Checks what works on this device and writes ~/termios-selftest-RUN.json and
~/termios-selftest-RUN.txt.
  (no option)     run every check that needs no person (about two minutes)
  --interactive   walk through the checks that need a person, one at a time,
                  adding the answers to the latest report
  --resume        continue the latest run, skipping checks already recorded
  --no-memory     leave out the memory ceiling measurements
  --quick         leave out the memory measurements and the benchmarks
termios doctor terminal prints the terminal's layout as the app sees it: the
views, the keyboard and the page's grid, in points.
EOF
        exit 0 ;;
    *) echo "termios selftest: unknown option $argument (see termios selftest -h)" >&2; exit 2 ;;
    esac
done

mkdir -p "$STATE" || exit 1
if [ "$resume" = 1 ] || [ "$interactive" = 1 ]; then
    RUN=$(cat "$STATE/latest" 2>/dev/null)
fi
if [ -z "$RUN" ]; then
    RUN=$(date +%Y%m%d-%H%M%S)
    resume=0
fi
echo "$RUN" > "$STATE/latest"
RECORDS=$STATE/$RUN.jsonl
TABLE=$STATE/$RUN.tsv
W=$STATE/$RUN.work
mkdir -p "$W/site" || exit 1
touch "$RECORDS" "$TABLE"
REPORT_JSON=$OUT/termios-selftest-$RUN.json
REPORT_TEXT=$OUT/termios-selftest-$RUN.txt
TTY=$(tty 2>/dev/null)
case $TTY in /dev/*) ;; *) TTY= ;; esac
exec 3>&1

# --- Helpers -------------------------------------------------------------

now_ns() {
    t=$(date +%s%N 2>/dev/null)
    case $t in *N*|'') t=$(( $(date +%s) * 1000000000 )) ;; esac
    echo "$t"
}

# A JSON string literal for $1: control characters dropped, tabs as spaces.
json() {
    printf '"'
    printf '%s' "$1" | tr -d '\000-\010\013-\037' | tr '\t' ' ' |
        sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' | awk 'NR > 1 { printf "%s", "\\n" } { printf "%s", $0 }'
    printf '"'
}

one_line() {
    printf '%s' "$1" | tr '\t\n\r' '   ' | tr -d '\000-\010\013-\037' | cut -c1-200
}

# The value of "KEY": in a one-line JSON object on stdin (strings, numbers,
# booleans and flat arrays).
json_value() {
    sed -n -E "s/.*\"$1\":(\"[^\"]*\"|\[[^]]*\]|[^,}]*).*/\1/p" | head -n 1 | sed 's/^"\(.*\)"$/\1/'
}

say() { echo "$*" >&3; }

# Inside a check: the outcome. result STATUS DETAIL
result() { printf '%s\n%s\n' "$1" "$2" > "$W/status"; }
pass() { result PASS "$1"; }
fail() { result FAIL "$1"; }
skip() { result SKIP "$1"; }
info() { result INFO "$1"; }
warn() { result WARN "$1"; }

# Inside a check: raw JSON to attach as "data".
attach() { cat > "$W/data"; }

last_record() { grep "^{\"id\":\"$1\"," "$RECORDS" | tail -n 1; }

record() {  # id status seconds detail [data-file]
    data=
    if [ -n "$5" ] && [ -s "$5" ]; then data=",\"data\":$(cat "$5")"; fi
    printf '{"id":"%s","status":"%s","seconds":%s,"detail":%s%s}\n' "$1" "$2" "$3" "$(json "$4")" "$data" >> "$RECORDS"
    printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$(one_line "$4")" >> "$TABLE"
}

# check ID SECONDS FUNCTION [ARGUMENT...]: runs FUNCTION in its own process,
# stopped after SECONDS, and records the outcome it reports with result.
check() {
    id=$1 limit=$2 fn=$3
    shift 3
    if [ "$resume" = 1 ] && [ -n "$(last_record "$id")" ]; then
        return 0
    fi
    rm -f "$W/status" "$W/data" "$W/timedout"
    # Recorded first, so a check that stops the app shows up as unfinished.
    printf '{"id":"%s","status":"FAIL","seconds":0,"detail":"did not finish: the app stopped or the self-test was interrupted"}\n' "$id" >> "$RECORDS"
    printf '%s\tFAIL\t0\tdid not finish\n' "$id" >> "$TABLE"
    start=$(now_ns)
    ( "$fn" "$@" ) > "$W/out" 2> "$W/err" < /dev/null &
    pid=$!
    ( sleep "$limit"; : > "$W/timedout"; pkill -TERM -P "$pid" 2>/dev/null; kill -TERM "$pid" 2>/dev/null
      sleep 3; pkill -KILL -P "$pid" 2>/dev/null; kill -KILL "$pid" 2>/dev/null ) > /dev/null 2>&1 &
    watchdog=$!
    wait "$pid"
    code=$?
    kill "$watchdog" 2>/dev/null
    seconds=$(awk -v a="$start" -v b="$(now_ns)" 'BEGIN { printf "%.1f", (b - a) / 1e9 }')
    if [ -f "$W/timedout" ]; then
        status=FAIL detail="timed out after $limit s"
    elif [ -f "$W/status" ]; then
        status=$(sed -n 1p "$W/status") detail=$(sed -n 2p "$W/status")
    else
        status=FAIL detail="ended without a result (status $code): $(head -c 200 "$W/err")"
    fi
    record "$id" "$status" "$seconds" "$detail" "$W/data"
    printf '%-4s  %-30s %6ss  %s\n' "$status" "$id" "$seconds" "$(one_line "$detail" | cut -c1-60)" >&3
}

# expect STATUS COMMAND...: PASS when the command exits with STATUS.
expect() {
    want=$1
    shift
    "$@" > "$W/cmd.out" 2> "$W/cmd.err"
    got=$?
    if [ "$got" -eq "$want" ]; then
        pass "exit $got"
    else
        fail "exit $got, expected $want: $(head -c 200 "$W/cmd.err")"
    fi
}

# expect_text STATUS TEXT COMMAND...: also needs TEXT in the output.
expect_text() {
    want=$1 text=$2
    shift 2
    "$@" > "$W/cmd.out" 2> "$W/cmd.err"
    got=$?
    if [ "$got" -ne "$want" ]; then
        fail "exit $got, expected $want: $(head -c 200 "$W/cmd.err")"
    elif ! grep -q -- "$text" "$W/cmd.out"; then
        fail "output lacks $text: $(head -c 200 "$W/cmd.out")"
    else
        pass "exit $got, output has $text"
    fi
}

facts() { cat "$STATE/$RUN.facts.json" 2>/dev/null; }
have_probe() { command -v native-probe > /dev/null 2>&1; }

# The probe's --json lines as a JSON array.
probe_array() {
    grep '^{"check":' "$1" | awk 'BEGIN { printf "[" } NR > 1 { printf "," } { printf "%s", $0 } END { printf "]" }'
}

probe_result() { grep "^{\"check\":\"$2\"," "$1" | head -n 1 | sed 's/.*"result":"\(.*\)"}$/\1/'; }

write_report() {
    awk '{ if (match($0, /^\{"id":"[^"]*"/)) { id = substr($0, 8, RLENGTH - 8)
              if (!(id in seen)) { order[++n] = id; seen[id] = 1 } last[id] = $0 } }
         END { for (i = 1; i <= n; i++) print last[order[i]] }' "$RECORDS" > "$W/final.jsonl"
    awk -F '\t' '{ if (!($1 in seen)) { order[++n] = $1; seen[$1] = 1 } last[$1] = $0 }
         END { for (i = 1; i <= n; i++) print last[order[i]] }' "$TABLE" > "$W/final.tsv"
    counts=
    for s in PASS FAIL WARN SKIP INFO; do
        c=$(grep -c "\"status\":\"$s\"" "$W/final.jsonl")
        counts="$counts${counts:+,}\"$s\":$c"
        eval "count_$s=$c"
    done
    f=$(facts)
    [ -n "$f" ] || f=null
    {
        printf '{"format":"%s","run":"%s","generated":"%s","summary":{%s},"facts":%s,"checks":[' \
            "$FORMAT" "$RUN" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$counts" "$f"
        awk 'NR > 1 { printf "," } { printf "\n%s", $0 }' "$W/final.jsonl"
        printf '\n]}\n'
    } > "$REPORT_JSON.tmp" && mv "$REPORT_JSON.tmp" "$REPORT_JSON"
    {
        echo "Termios self-test report ($FORMAT)"
        echo "run       $RUN"
        echo "device    $(facts | json_value model), $(facts | json_value os)"
        echo "app       $(facts | json_value bundle_id) $(facts | json_value app_version) ($(facts | json_value app_build))"
        echo "summary   $count_PASS passed, $count_FAIL failed, $count_WARN warnings, $count_SKIP skipped, $count_INFO facts"
        echo
        awk -F '\t' '{ printf "%-4s  %-30s %7ss  %s\n", $2, $1, $3, $4 }' "$W/final.tsv"
        for p in "$STATE/$RUN".probe-*.jsonl; do
            [ -s "$p" ] || continue
            echo
            echo "native-probe ${p##*.probe-}" | sed 's/\.jsonl$//'
            grep '^{"check":' "$p" | sed 's/^{"check":"\(.*\)","result":"\(.*\)"}$/  \1: \2/'
        done
    } > "$REPORT_TEXT.tmp" && mv "$REPORT_TEXT.tmp" "$REPORT_TEXT"
}

serve_pid=
start_server() {
    cat > "$W/site/index.html" <<'HTML'
<!doctype html>
<meta name="viewport" content="width=device-width">
<title>Termios self-test page</title>
<h1>Self-test page</h1>
<form id="f"><input name="name" id="name"> <button id="go">Greet</button></form>
<p id="out"></p>
<script>
f.onsubmit = function (e) {
    e.preventDefault();
    out.textContent = 'Hello, ' + f.name.value;
    console.log('greeted', f.name.value);
};
</script>
HTML
    printf '<!doctype html><title>Second page</title><h1>Second</h1>\n' > "$W/site/second.html"
    for try in 0 1 2 3 4; do
        termios serve -p "$PORT" "$W/site" > "$W/serve.out" 2>&1 &
        serve_pid=$!
        for wait in 1 2 3 4 5 6 7 8 9 10; do
            grep -q '"url"' "$W/serve.out" 2>/dev/null && return 0
            kill -0 "$serve_pid" 2>/dev/null || break
            sleep 0.5 2>/dev/null || sleep 1
        done
        kill "$serve_pid" 2>/dev/null
        serve_pid=
        PORT=$((PORT + 1))
    done
    return 1
}

stop_server() {
    [ -n "$serve_pid" ] && kill -TERM "$serve_pid" 2>/dev/null
    serve_pid=
}

finish() {
    stop_server
    write_report
    echo >&3
    echo "Report: $REPORT_TEXT" >&3
    echo "        $REPORT_JSON" >&3
    echo "$count_PASS passed, $count_FAIL failed, $count_WARN warnings, $count_SKIP skipped" >&3
}
# Background jobs of a script ignore SIGINT, so checks and the server are
# stopped with SIGTERM, and a check still running is stopped here too.
trap 'kill "$pid" "$watchdog" 2>/dev/null; finish; exit 130' INT TERM

URL() { echo "http://127.0.0.1:$PORT/$1"; }

# --- Checks that need no person ---------------------------------------

c_facts() {
    termios facts > "$W/facts" 2> "$W/cmd.err" || { fail "termios facts failed: $(head -c 200 "$W/cmd.err")"; return; }
    case $(head -c 1 "$W/facts") in '{') ;; *) fail "not JSON"; return ;; esac
    cp "$W/facts" "$STATE/$RUN.facts.json"
    info "$(json_value model < "$W/facts"), $(json_value os < "$W/facts")"
}
c_fact() {  # KEY LABEL
    v=$(facts | json_value "$1")
    if [ -z "$v" ]; then skip "not reported"; else info "$2$v"; fi
}
c_signed() {
    case $(facts | json_value signed) in
    true) pass "code signature present, team $(facts | json_value team_id)" ;;
    false) fail "no code signature found" ;;
    *) skip "no facts" ;;
    esac
}
c_app_group() {
    groups=$(facts | json_value app_groups)
    resolves=$(facts | json_value resolves)
    if [ "$resolves" = true ] && [ "$groups" != "[]" ]; then
        pass "$groups resolves"
    elif simulator; then
        skip "in the simulator, app-group entitlements are not applied as on a device (groups $groups, container resolves: $resolves)"
    else
        fail "groups $groups, container resolves: $resolves"
    fi
}
# When the provisioning profile expires, a sideloaded build stops opening.
c_profile_expiry() {
    v=$(facts | json_value profile_expires)
    case $v in
    '') skip "not reported" ;;
    null) skip "no provisioning profile (simulator or App Store build), or its date could not be read" ;;
    *) info "provisioning profile expires $v" ;;
    esac
}
simulator() { [ "$(facts | json_value simulator)" = true ]; }
# termios sensor asks for the sensor permission once per session; a request
# nobody allowed is a warning, not a fault.
c_sensor() {
    termios sensor > "$W/cmd.out" 2> "$W/cmd.err"
    got=$?
    case $got in
    0) ;;
    3|4|5) warn "not allowed (exit $got): $(head -c 160 "$W/cmd.err")"; return ;;
    *) fail "exit $got: $(head -c 200 "$W/cmd.err")"; return ;;
    esac
    if grep -q '"device_motion_available": *false' "$W/cmd.out" && simulator; then
        skip "the simulator has no motion sensors (exit 0, device_motion_available false)"
    else
        pass "exit 0"
    fi
}
c_battery() {
    termux-battery-status > "$W/cmd.out" 2> "$W/cmd.err"
    got=$?
    if [ "$got" -ne 0 ]; then
        fail "exit $got: $(head -c 200 "$W/cmd.err")"
    elif grep -q '"percentage"' "$W/cmd.out"; then
        pass "exit 0, output has \"percentage\""
    elif simulator; then
        skip "the simulator has no battery: $(head -c 120 "$W/cmd.out")"
    else
        fail "output lacks \"percentage\": $(head -c 200 "$W/cmd.out")"
    fi
}
c_memory_entitlements() {
    info "increased-memory-limit $(facts | json_value increased_memory_limit), extended-virtual-addressing $(facts | json_value extended_virtual_addressing)"
}
c_memory() {
    f=$(facts)
    info "$(echo "$f" | json_value available | awk '{ printf "%d", $1 / 1048576 }') MiB available, footprint $(echo "$f" | json_value footprint | awk '{ printf "%d", $1 / 1048576 }') MiB, limit about $(echo "$f" | json_value limit_estimate | awk '{ printf "%d", $1 / 1048576 }') MiB of $(echo "$f" | json_value physical | awk '{ printf "%d", $1 / 1048576 }') MiB"
}
c_dev_links() {
    got=$(echo in | cat /dev/stdin 2>&1)
    [ "$got" = in ] || { fail "/dev/stdin: $got"; return; }
    got=$( (echo out > /dev/stdout) 2>&1)
    [ "$got" = out ] || { fail "/dev/stdout: $got"; return; }
    got=$( (echo err > /dev/stderr) 2>&1)
    [ "$got" = err ] || { fail "/dev/stderr: $got"; return; }
    got=$(cat /dev/fd/7 7< /proc/self/comm 2>&1)
    [ -n "$got" ] && [ -d /dev/fd ] || { fail "/dev/fd: $got"; return; }
    shared=/dev/shm/termios-selftest-$$
    if (: > "$shared") 2> /dev/null; then
        rm -f "$shared"
        pass "stdin, stdout, stderr, fd, and shm"
    else
        fail "/dev/shm: $(ls -ld /dev/shm 2>&1)"
    fi
}
c_protection() {
    roots=$(facts | sed -n 's/.*"roots":\(\[[^]]*\]\).*/\1/p')
    [ -n "$roots" ] || { skip "no root filesystem found"; return; }
    case $roots in
    *'"NSFileProtectionComplete"'*) fail "a root uses complete protection, so it is unreadable while locked: $roots" ;;
    *CompleteUnlessOpen*) warn "$roots" ;;
    *unknown*) warn "protection not reported: $roots" ;;
    *) pass "$roots" ;;
    esac
}
c_keepalive() {
    if termios keepalive status > "$W/cmd.out" 2>&1; then info "$(head -c 160 "$W/cmd.out")"
    else fail "exit $?: $(head -c 160 "$W/cmd.out")"; fi
}

c_help_format() {
    termios help > "$W/help" 2>&1 || { fail "termios help failed"; return; }
    lines=$(grep -c '^  [a-z][a-z0-9-]*  *[^ ]' "$W/help")
    if [ "$lines" -ge 30 ] && grep -q '^  selftest  ' "$W/help"; then
        pass "$lines entries in the two-space format"
    else
        fail "$lines entries; selftest listed: $(grep -c '^  selftest' "$W/help")"
    fi
}
# Developer mode is off in a self-test (docs/DEVELOPER_MODE.md): termios dev
# status says so, and its other actions exit 1 and change no file.
devmode_files() {
    ls -la /usr/local/share/termios /usr/local/bin 2>/dev/null
    cksum /etc/motd /usr/local/bin/termios /usr/local/bin/termios-setup /usr/local/share/termios/selftest.sh \
        2>/dev/null
}
c_devmode_off() {
    out=$(termios dev status 2> "$W/cmd.err")
    got=$?
    if [ "$got" -ne 0 ] || [ "$out" != 'developer mode: off' ]; then
        fail "termios dev status: exit $got, printed '$(one_line "$out")' $(head -c 120 "$W/cmd.err")"; return
    fi
    devmode_files > "$W/devmode.before"
    for action in reset frontend export; do
        case $action in
        reset) termios dev reset --all > "$W/cmd.out" 2>&1 ;;
        frontend) termios dev frontend init > "$W/cmd.out" 2>&1 ;;
        export) termios dev export "$W" > "$W/cmd.out" 2>&1 ;;
        esac
        got=$?
        if [ "$got" -ne 1 ]; then fail "termios dev $action: exit $got, expected 1: $(head -c 120 "$W/cmd.out")"; return; fi
    done
    devmode_files > "$W/devmode.after"
    if ! cmp -s "$W/devmode.before" "$W/devmode.after"; then
        fail "files changed while developer mode is off: $(diff "$W/devmode.before" "$W/devmode.after" | head -c 160)"
    elif [ -e /usr/local/share/termios/terminal ] || [ -e "$W/app" ]; then
        fail "termios dev wrote files while developer mode is off"
    else
        pass "status says off; reset, frontend init and export exit 1 and change nothing"
    fi
}
c_clipboard() {
    f=$(termios facts) || { fail "termios facts failed"; return; }
    has=$(echo "$f" | json_value has_text)
    items=$(echo "$f" | json_value items)
    if [ "$has" = true ]; then
        skip "the clipboard holds text, so reading it would ask; checked by --interactive"; return
    fi
    if [ "${items:-0}" != 0 ]; then
        skip "the clipboard holds non-text content; left untouched"; return
    fi
    clip_round_trip
}
clip_round_trip() {
    cat "$CLIPBOARD" > "$W/clip.saved" 2>/dev/null
    marker="termios selftest $RUN é"
    printf '%s' "$marker" > "$CLIPBOARD" || { fail "device write failed"; return; }
    back=$(cat "$CLIPBOARD")
    termios clipboard set -- "$marker command" 2> "$W/cmd.err"
    set_status=$?
    command_back=$(termios clipboard get 2>> "$W/cmd.err")
    cat "$W/clip.saved" > "$CLIPBOARD"
    if [ "$back" != "$marker" ]; then fail "the device read back '$back'"
    elif [ "$set_status" -ne 0 ] || [ "$command_back" != "$marker command" ]; then
        fail "termios clipboard: set exited $set_status, get printed '$command_back': $(head -c 120 "$W/cmd.err")"
    else pass "device and command round trips agree; previous contents restored"; fi
}

c_compat_installed() {
    missing=
    for name in termux-notification termux-open termux-share termux-dialog termux-battery-status \
            termux-location termux-sensor termux-camera-photo termux-fingerprint pkg; do
        command -v "$name" > /dev/null 2>&1 || missing="$missing $name"
    done
    if [ -z "$missing" ]; then pass "the Termux compatibility commands are on PATH"; else fail "missing:$missing"; fi
}

c_pipe_exact() {
    termios version > "$W/direct" 2>/dev/null
    termios version 2>/dev/null | cat > "$W/piped"
    if cmp -s "$W/direct" "$W/piped" && [ -s "$W/direct" ]; then
        pass "$(wc -c < "$W/direct" | tr -d ' ') bytes, identical through a pipe and a file"
    else
        fail "the output differs between a pipe and a file"
    fi
}
c_terminal() {
    [ -n "$TTY" ] || { skip "not run from a terminal"; return; }
    if termios version > "$TTY" 2>&1; then pass "exit 0 with the terminal as stdout"; else fail "exit $?"; fi
}
c_devnull() {
    if termios version < /dev/null > "$W/cmd.out" 2>&1 && [ -s "$W/cmd.out" ]; then pass "exit 0"; else fail "no output"; fi
}

c_probe() {  # MODE EXPECTED [ARGUMENT...]
    mode=$1 want=$2
    shift 2
    have_probe || { skip "native-probe is not installed (use Termios-probe.ipa)"; return; }
    file=$STATE/$RUN.probe-$mode.jsonl
    native-probe --json "$@" > "$file" 2> "$W/cmd.err" < /dev/null
    got=$?
    probe_array "$file" | attach
    failed=$(grep -c 'failed: errno' "$file")
    if [ "$got" -eq "$want" ]; then
        pass "exit $got, $(grep -c '^{"check":' "$file") lines, $failed calls failed"
    else
        fail "exit $got, expected $want"
    fi
}
c_probe_stdin() {  # KIND
    have_probe || { skip "native-probe is not installed"; return; }
    if [ "$1" = pipe ]; then
        printf 'hello' | native-probe --json --return > "$W/probe" 2>&1
    else
        native-probe --json --return < /dev/null > "$W/probe" 2>&1
    fi
    r=$(probe_result "$W/probe" stdin)
    case $1:$r in
    pipe:fifo,\ 5\ bytes*) pass "$r" ;;
    null:character\ device,\ 0\ bytes*|null:character\ device,\ -1\ bytes*) pass "$r" ;;
    *) fail "${r:-no stdin line}" ;;
    esac
}
c_probe_cancel() {
    have_probe || { skip "native-probe is not installed"; return; }
    native-probe --sleep 30 > /dev/null 2>&1 &
    p=$!
    sleep 2
    kill -TERM "$p"
    t0=$(now_ns)
    wait "$p"
    code=$?
    took=$(awk -v a="$t0" -v b="$(now_ns)" 'BEGIN { printf "%.1f", (b - a) / 1e9 }')
    if [ "$code" -eq 143 ]; then pass "SIGTERM: exit 143 after $took s"; else fail "exit $code after $took s, expected 143"; fi
}
c_cancel_command() {
    termios serve -p $((PORT + 20)) "$W/site" > /dev/null 2>&1 &
    p=$!
    sleep 2
    kill -TERM "$p"
    t0=$(now_ns)
    wait "$p"
    code=$?
    took=$(awk -v a="$t0" -v b="$(now_ns)" 'BEGIN { printf "%.1f", (b - a) / 1e9 }')
    awk -v t="$took" 'BEGIN { exit !(t < 2) }' && pass "stopped in $took s (exit $code)" || fail "took $took s (exit $code)"
}

c_server() {
    [ -n "$serve_pid" ] || { fail "termios serve did not start: $(head -c 200 "$W/serve.out")"; return; }
    if wget -q -O "$W/fetched" "$(URL index.html)" 2>/dev/null && cmp -s "$W/fetched" "$W/site/index.html"; then
        pass "serves $(URL '') byte for byte"
    else
        fail "listening on port $PORT, but wget could not fetch the page"
    fi
}
need_server() { [ -n "$serve_pid" ]; }
c_web() {  # EXPECTED TEXT web-arguments...
    need_server || { skip "no local server"; return; }
    want=$1 text=$2
    shift 2
    expect_text "$want" "$text" termios web --session selftest "$@"
}
c_web_open() {
    need_server || { skip "no local server"; return; }
    expect_text 0 "self-test page" termios web open --headless --session selftest "$(URL index.html)"
}
c_web_snapshot() {
    need_server || { skip "no local server"; return; }
    rm -f "$W/snap.png"
    termios web --session selftest snapshot "$W/snap.png" > "$W/cmd.out" 2>&1 || { fail "exit $?: $(head -c 200 "$W/cmd.out")"; return; }
    magic=$(head -c 8 "$W/snap.png" | od -An -tx1 | tr -d ' \n')
    if [ "$magic" = 89504e470d0a1a0a ]; then pass "PNG, $(wc -c < "$W/snap.png" | tr -d ' ') bytes"; else fail "not a PNG ($magic)"; fi
}
c_web_loopback_rule() {
    need_server || { skip "no local server"; return; }
    if ! termios web open --headless --session selftest-public https://example.com/ > "$W/cmd.out" 2>&1; then
        skip "no network for a public page: $(head -c 120 "$W/cmd.out")"; return
    fi
    # The page itself tries to reach the loopback server; an explicit goto by
    # the guest would be allowed.
    termios web --session selftest-public eval "location.href = '$(URL second.html)'; 1" > /dev/null 2>&1
    sleep 2
    termios web --session selftest-public eval 'location.href' > "$W/cmd.out" 2>&1
    termios web --session selftest-public close > /dev/null 2>&1
    if grep -q 'example.com' "$W/cmd.out"; then pass "a public page cannot navigate to the loopback page"
    else fail "the page moved: $(head -c 200 "$W/cmd.out")"; fi
}
c_preview() {
    need_server || { skip "no local server"; return; }
    rm -f "$W/preview.png"
    expect_text 0 "self-test page" termios preview -e document.title -s "$W/preview.png" "$(URL index.html)"
    [ -s "$W/preview.png" ] || fail "no snapshot written"
}

c_dns() {
    if nslookup example.com > "$W/cmd.out" 2>&1 || getent hosts example.com > "$W/cmd.out" 2>&1; then
        pass "example.com resolves"
    else
        warn "no answer: $(tail -n 2 "$W/cmd.out")"
    fi
}
c_https() {
    if wget -q -T 10 -O /dev/null https://example.com/ 2> "$W/cmd.err"; then pass "https://example.com/ fetched"
    else warn "failed: $(head -c 160 "$W/cmd.err")"; fi
}

elapsed() { awk -v a="$1" -v b="$(now_ns)" 'BEGIN { printf "%.2f", (b - a) / 1e9 }'; }
c_bench_cpu() {
    t0=$(now_ns)
    awk 'BEGIN { x = 1; for (i = 0; i < 2000000; i++) x = (x * 1103515245 + 12345) % 2147483648; print x }' > /dev/null
    s=$(elapsed "$t0")
    info "2,000,000 awk iterations in $s s ($(awk -v s="$s" 'BEGIN { printf "%.0f", 2000 / s }') k/s, emulated)"
}
c_bench_write() {
    t0=$(now_ns)
    dd if=/dev/zero of="$W/io.bin" bs=1048576 count=32 conv=fsync 2> /dev/null || { fail "dd failed"; return; }
    s=$(elapsed "$t0")
    info "32 MiB written and synced in $s s ($(awk -v s="$s" 'BEGIN { printf "%.1f", 32 / s }') MiB/s)"
}
c_bench_read() {
    [ -f "$W/io.bin" ] || { skip "no file from the write benchmark"; return; }
    t0=$(now_ns)
    dd if="$W/io.bin" of=/dev/null bs=1048576 2> /dev/null
    s=$(elapsed "$t0")
    rm -f "$W/io.bin"
    info "32 MiB read in $s s ($(awk -v s="$s" 'BEGIN { printf "%.1f", 32 / s }') MiB/s)"
}
c_bench_files() {
    mkdir -p "$W/many" && t0=$(now_ns)
    i=0
    while [ $i -lt 500 ]; do echo $i > "$W/many/f$i"; i=$((i + 1)); done
    rm -r "$W/many"
    s=$(elapsed "$t0")
    info "500 small files created and removed in $s s"
}

c_rename() {
    printf old > "$W/r.target"
    printf new > "$W/r.tmp"
    mv -f "$W/r.tmp" "$W/r.target" || { fail "rename failed"; return; }
    if [ "$(cat "$W/r.target")" = new ] && [ ! -e "$W/r.tmp" ]; then pass "rename over an existing file replaces it"
    else fail "contents $(cat "$W/r.target")"; fi
    rm -f "$W/r.target"
}
c_hardlink() {
    printf x > "$W/h1"
    ln "$W/h1" "$W/h2" 2> "$W/cmd.err" || { fail "ln: $(cat "$W/cmd.err")"; rm -f "$W/h1"; return; }
    printf y >> "$W/h2"
    n=$(stat -c %h "$W/h1" 2>/dev/null)
    if [ "$(cat "$W/h1")" = xy ]; then pass "shared contents, link count ${n:-?}"; else fail "contents not shared"; fi
    rm -f "$W/h1" "$W/h2"
}
c_symlink() {
    printf z > "$W/s.target"
    ln -s s.target "$W/s.link" || { fail "ln -s failed"; return; }
    if [ "$(readlink "$W/s.link")" = s.target ] && [ "$(cat "$W/s.link")" = z ]; then pass "relative symlink reads through"
    else fail "readlink $(readlink "$W/s.link")"; fi
    rm -f "$W/s.link" "$W/s.target"
}
c_sparse() {
    rm -f "$W/sparse"
    dd if=/dev/zero of="$W/sparse" bs=1 count=1 seek=67108863 2> /dev/null || { fail "dd failed"; return; }
    size=$(wc -c < "$W/sparse" | tr -d ' ')
    used=$(du -k "$W/sparse" | cut -f1)
    if [ "$size" = 67108864 ] && [ "$used" -lt 1024 ]; then info "64 MiB file with a hole uses $used KiB: sparse"
    elif [ "$size" = 67108864 ]; then info "64 MiB file with a hole uses $used KiB: not sparse"
    else fail "size $size"; fi
    rm -f "$W/sparse"
}
c_fsync() {
    if dd if=/dev/zero of="$W/fsync" bs=4096 count=1 conv=fsync 2> /dev/null && sync; then pass "fsync and sync succeed"
    else fail "fsync failed"; fi
    rm -f "$W/fsync"
}
c_inotify() {
    command -v inotifyd > /dev/null 2>&1 || { skip "inotifyd is not available to try"; return; }
    mkdir -p "$W/watch"
    inotifyd true "$W/watch:w" > "$W/cmd.out" 2>&1 &
    p=$!
    sleep 1
    if kill -0 "$p" 2>/dev/null; then kill "$p"; pass "inotify_init and a watch work"
    else fail "inotifyd stopped: $(head -c 160 "$W/cmd.out")"; fi
    rmdir "$W/watch" 2>/dev/null
}
c_case() {
    mkdir -p "$W/case" && printf a > "$W/case/name" && printf b > "$W/case/NAME"
    if [ "$(cat "$W/case/name")" = a ] && [ "$(ls "$W/case" | wc -l)" -eq 2 ]; then pass "case-sensitive"
    else info "case-insensitive"; fi
    rm -rf "$W/case"
}

# The bluetooth permission is off unless the user turned it on: then every
# termios ble action is refused once its arguments are read, before any
# Bluetooth use.
c_ble_off() {
    termios permissions > "$W/permissions" 2> "$W/cmd.err" || { fail "termios permissions failed: $(head -c 200 "$W/cmd.err")"; return; }
    if ! grep -q '"bluetooth":{[^}]*"level":"off"' "$W/permissions"; then
        skip "bluetooth is not off in Settings > Permissions; nothing tried"; return
    fi
    for action in "scan -d 1" "info name:x" "read name:x 2a19" "write name:x 2a19 --hex 01" \
            "notify name:x 2a19" "uart name:x"; do
        # shellcheck disable=SC2086
        termios ble $action > "$W/cmd.out" 2> "$W/cmd.err" < /dev/null
        got=$?
        [ "$got" -eq 5 ] || { fail "termios ble $action: exit $got, expected 5: $(head -c 160 "$W/cmd.err")"; return; }
    done
    pass "every action is denied while bluetooth is off"
}

# The simulator has no Bluetooth: with bluetooth at always, every termios ble
# action ends at once with status 8 and says so. A session grant cannot turn
# the permission on, and at session an action would show a prompt, so the
# check runs only when the user set always.
c_ble_simulator() {
    simulator || { skip "not the simulator"; return; }
    termios permissions > "$W/permissions" 2> "$W/cmd.err" || { fail "termios permissions failed: $(head -c 200 "$W/cmd.err")"; return; }
    if ! grep -q '"bluetooth":{[^}]*"level":"always"' "$W/permissions"; then
        skip "bluetooth is not at always in Settings > Permissions; nothing tried"; return
    fi
    for action in "scan -d 1" "info name:x" "read name:x 2a19" "write name:x 2a19 --hex 01" \
            "notify name:x 2a19" "uart name:x"; do
        # shellcheck disable=SC2086
        termios ble $action > "$W/cmd.out" 2> "$W/cmd.err" < /dev/null
        got=$?
        if [ "$got" -ne 8 ] || ! grep -q 'simulator has no Bluetooth' "$W/cmd.err"; then
            fail "termios ble $action: exit $got, expected 8: $(head -c 160 "$W/cmd.err")"; return
        fi
    done
    pass "every action ends with status 8: the simulator has no Bluetooth"
}

c_alloc() {  # MODE
    have_probe || { skip "native-probe is not installed"; return; }
    file=$STATE/$RUN.probe-$1.jsonl
    native-probe --json "--$1" 8192 > "$file" 2>&1 < /dev/null
    probe_array "$file" | attach
    reached=$(grep '"check":"'"$1"'"' "$file" | grep -o '[0-9]* MiB touched' | tail -n 1)
    stop=$(grep -o 'stopping at [0-9]* MiB[^"]*' "$file" | head -n 1)
    info "${reached:-nothing touched}${stop:+; $stop}"
}

automatic() {
    say "Termios self-test, run $RUN (Ctrl-C stops it; termios selftest --resume continues)"
    say ""
    check app.facts 30 c_facts
    check app.device 5 c_fact model "model "
    check app.os 5 c_fact os ""
    check app.version 15 expect_text 0 Termios termios version
    check app.bundle-id 5 c_fact bundle_id ""
    check signature.signed 5 c_signed
    check signature.team 5 c_fact team_id ""
    check signature.app-group 5 c_app_group
    check signature.memory-entitlements 5 c_memory_entitlements
    check signature.get-task-allow 5 c_fact get_task_allow ""
    check signature.keychain-groups 5 c_fact keychain_access_groups ""
    check signature.profile-expiry 5 c_profile_expiry
    check memory.now 5 c_memory
    check state.dev-links 15 c_dev_links
    check state.data-protection 5 c_protection
    check state.debugger 5 c_fact debugger_attached "attached: "
    check state.thermal 5 c_fact thermal_state "thermal state "
    check state.low-power 5 c_fact low_power_mode "low power mode: "
    check state.notifications 5 c_fact notifications ""
    check state.location 5 c_fact location ""
    check state.background-session 5 c_fact background_sessions ""
    check state.keepalive 15 c_keepalive

    check commands.help-format 15 c_help_format
    check commands.alias 15 expect 0 termios-version
    check commands.unknown 15 expect 2 termios no-such-subcommand
    check commands.info 30 expect_text 0 '"app_version"' termios info
    check commands.network 30 expect_text 0 '"path"' termios network
    check commands.audio 30 expect_text 0 '"outputs"' termios audio
    check commands.voices 30 expect_text 0 '"voices"' termios voices
    check commands.brightness 15 expect 0 termios brightness
    check commands.sensor 75 c_sensor
    check commands.clipboard 30 c_clipboard
    check commands.features 15 expect_text 0 '"features"' termios info
    check commands.dev-off 30 c_devmode_off

    check policy.open-needs-url 15 expect 2 termios open
    check policy.open-refuses-shortcuts 15 expect 2 termios open -a 'shortcuts://run-shortcut?name=x'
    check policy.open-refuses-file 15 expect 2 termios open -a 'file:///etc/passwd'
    check policy.open-refuses-mailto 15 expect 2 termios open 'mailto:someone@example.com'
    check policy.open-refuses-path 15 expect 2 termios open /not-a-url
    check policy.open-refuses-javascript 15 expect 2 termios open -a 'javascript:alert(1)'
    check policy.dialog-timeout 15 expect 2 termios dialog confirm -T 0 hello
    check policy.share-missing 15 expect 2 termios share no-such-file
    check policy.ocr-missing 15 expect 2 termios ocr no-such-image.png
    check policy.secret-name 15 expect 2 termios secret get 'bad name'
    check policy.say-empty 15 expect 2 termios say "   "
    check policy.say-pitch-range 15 expect 2 termios say -p 3 hello
    check policy.haptic-duration-range 15 expect 2 termios haptic -d 0
    check commands.location-help 15 expect_text 0 'altitude' termios location -h
    check policy.ble-usage 15 expect 2 termios ble
    check policy.ble-scan-duration 15 expect 2 termios ble scan -d 61
    check policy.ble-uuid 15 expect 2 termios ble read name:x 2a19x
    check policy.ble-write-data 15 expect 2 termios ble write name:x 2a19
    check policy.ble-off 60 c_ble_off
    check policy.ble-simulator 60 c_ble_simulator
    check commands.camera-list 15 expect_text 0 '"cameras"' termios camera --list
    check policy.preview-needs-url 15 expect 2 termios preview
    check policy.preview-refuses-file 15 expect 2 termios preview file:///etc/passwd
    check policy.web-no-session 15 expect 1 termios web --session no-such-session text
    check policy.serve-bad-port 15 expect 2 termios serve -p 0
    check policy.clipboard-usage 15 expect 2 termios clipboard paste
    check policy.no-offload 15 expect 127 env NO_OFFLOAD=1 termios version

    check compat.installed 15 c_compat_installed
    check compat.info 30 expect_text 0 'Termios' termux-info
    check compat.battery-status 30 c_battery
    check compat.tts-engines 15 expect_text 0 '"name"' termux-tts-engines
    check compat.dialog-list 15 expect_text 0 'confirm - ' termux-dialog -l
    check compat.sensor-list 15 expect_text 0 '"sensors"' termux-sensor -l
    check compat.reload-settings 15 expect 0 termux-reload-settings
    check compat.pkg-help 15 expect_text 0 'apk' pkg help
    check compat.impossible-stub 15 expect 1 termux-sms-list
    check compat.usage-error 15 expect 1 termux-torch maybe

    check io.pipe-exact 30 c_pipe_exact
    check io.terminal 15 c_terminal
    check io.stdin-devnull 15 c_devnull
    check io.cancel-command 15 c_cancel_command

    check probe.default 120 c_probe default 7
    check probe.return 120 c_probe return 3 --return
    check probe.exit 120 c_probe exit 5 --exit
    check probe.symbols 30 c_probe symbols 0 --symbols dlopen posix_spawn fork pthread_jit_write_protect_np \
        os_proc_available_memory BGContinuedProcessingTaskRequest
    check probe.stdin-pipe 60 c_probe_stdin pipe
    check probe.stdin-devnull 60 c_probe_stdin null
    check probe.cancel 30 c_probe_cancel

    start_server
    check web.serve 15 c_server
    check web.open 60 c_web_open
    check web.text 30 c_web 0 'Self-test page' text h1
    check web.query 30 c_web 0 '"ref"' query '#name'
    check web.fill 30 c_web 0 '' fill '#name' Ada
    check web.click 30 c_web 0 '' click --text Greet
    check web.wait 30 c_web 0 '' wait --text 'Hello, Ada' -T 10
    check web.console 30 c_web 0 greeted console
    check web.snapshot 60 c_web_snapshot
    check web.loopback-local 30 c_web 0 Second goto "$(URL second.html)"
    check web.missing-element 30 c_web 1 no-such-element click '#no-such-element'
    check web.close 30 c_web 0 '' close
    check web.loopback-rule 90 c_web_loopback_rule
    check web.preview 90 c_preview
    stop_server

    check net.dns 20 c_dns
    check net.https 30 c_https

    if [ "$benchmarks" = 1 ]; then
        check bench.cpu 120 c_bench_cpu
        check bench.native-cpu 60 c_probe bench 0 --bench 10
        check bench.write 120 c_bench_write
        check bench.read 120 c_bench_read
        check bench.small-files 120 c_bench_files
    fi

    check fs.rename 15 c_rename
    check fs.hardlink 15 c_hardlink
    check fs.symlink 15 c_symlink
    check fs.sparse 60 c_sparse
    check fs.fsync 15 c_fsync
    check fs.inotify 15 c_inotify
    check fs.case 15 c_case

    if [ "$memory" = 1 ]; then
        write_report
        check memory.ceiling-anonymous 300 c_alloc alloc
        check memory.ceiling-file 300 c_alloc alloc-file
    fi
}

# --- Checks that need a person ----------------------------------------

# ask QUESTION: Yes, No or Skip through a native dialog, as PASS, FAIL or SKIP.
ask() {
    tries=0
    while :; do
        answer=$(termios dialog choose -T 300 "$1" Yes No Skip 2> /dev/null)
        code=$?
        [ "$code" -ne 3 ] && break
        tries=$((tries + 1))
        [ "$tries" -ge 150 ] && break
        sleep 2
    done
    case $answer in
    Yes) pass "${2:-answered yes}" ;;
    No) fail "answered no${3:+: $3}" ;;
    *) skip "skipped" ;;
    esac
}
step() { say ""; say "$*"; }

i_dialog() {
    step "A dialog appears now. Answer it with Yes."
    ask "Self-test: does this dialog show the question in full and three buttons?"
}
i_notify() {
    step "The app may ask to send notifications. Allow it; a banner should follow."
    termios notify -t "Termios self-test" "If you can read this banner, the notification test passed." > "$W/cmd.out" 2>&1
    sleep 3
    ask "Did a Termios banner appear at the top of the screen?" "" "$(head -c 120 "$W/cmd.out")"
}
i_share() {
    step "A share sheet opens. Close it without choosing anything."
    echo "Termios self-test share file" > "$W/share.txt"
    termios share -T 120 "$W/share.txt" > "$W/cmd.out" 2>&1
    ask "Did the share sheet appear and close again?" "exit status $?"
}
i_open_in() {
    step "An 'open in another app' sheet opens. Close it without choosing anything."
    termios open-in -T 120 "$W/share.txt" > "$W/cmd.out" 2>&1
    ask "Did the open-in sheet appear and close again?"
}
i_pick() {
    step "The photo picker opens. Pick any photo, or cancel."
    termios pick -T 180 "$W" > "$W/cmd.out" 2>&1
    code=$?
    ask "Did the photo picker appear and return to the terminal? (exit status $code)"
}
i_camera() {
    step "The camera opens. Take a photo of anything, or cancel."
    termios camera -T 180 "$W/camera.jpg" > "$W/cmd.out" 2>&1
    code=$?
    ask "Did the camera appear and return? (exit status $code, photo saved: $([ -s "$W/camera.jpg" ] && echo yes || echo no))"
    rm -f "$W/camera.jpg"
}
i_contacts() {
    step "The contacts picker opens. Cancel it (nothing is recorded either way)."
    termios contacts -T 180 > /dev/null 2>&1
    code=$?
    ask "Did the contacts picker appear and return? (exit status $code)"
}
i_scan() {
    step "The document scanner opens. Scan any page, or cancel."
    termios scan -T 180 "$W/scan.pdf" > "$W/cmd.out" 2>&1
    code=$?
    ask "Did the scanner appear and return? (exit status $code)"
    rm -f "$W/scan.pdf"
}
i_speech() {
    step "Turn the volume up: the phone speaks a sentence."
    termios say "This is the Termios self test." > "$W/cmd.out" 2>&1
    ask "Did you hear the sentence?"
}
i_haptic() {
    step "Hold the phone: it taps three times, then vibrates for a second."
    termios haptic success; sleep 1; termios haptic heavy; sleep 1; termios haptic warning; sleep 1
    termios haptic -d 1000 heavy; sleep 1
    ask "Did you feel the taps and the vibration?"
}
i_torch() {
    step "The torch switches on for two seconds."
    termios torch on > "$W/cmd.out" 2>&1 || { skip "no torch: $(head -c 120 "$W/cmd.out")"; return; }
    sleep 2
    termios torch off > /dev/null 2>&1
    ask "Did the torch light up and switch off?"
}
i_auth() {
    step "Face ID, Touch ID or the passcode is requested. Authenticate."
    termios auth "Termios self-test" > "$W/cmd.out" 2>&1
    code=$?
    if [ "$code" -eq 0 ]; then pass "authenticated"; else fail "exit $code: $(head -c 120 "$W/cmd.out")"; fi
}
i_shortcut() {
    step "Shortcuts check. It needs a shortcut named 'Termios Self-Test': in the Shortcuts app tap +, add the action 'Text' containing ok, then the action 'Stop and Output' with that text, and name the shortcut Termios Self-Test."
    answer=$(termios dialog choose -T 300 "Is there a shortcut named 'Termios Self-Test'?" Yes "Not now" 2> /dev/null)
    [ "$answer" = Yes ] || { skip "no test shortcut"; return; }
    out=$(termios shortcut -i ping -w 120 "Termios Self-Test" 2> "$W/cmd.err")
    code=$?
    if [ "$code" -eq 0 ] && [ "$out" = ok ]; then pass "round trip returned ok"
    else fail "exit $code, output '$(one_line "$out")': $(head -c 120 "$W/cmd.err")"; fi
}
i_open_url() {
    step "Safari opens example.com. Come back to Termios afterwards (swipe right on the bottom bar or use the app switcher)."
    termios open https://example.com/ > "$W/cmd.out" 2>&1 || { fail "exit $?: $(head -c 120 "$W/cmd.out")"; return; }
    sleep 3
    ask "Did Safari open the page, and are you back in Termios?"
}
i_preview() {
    start_server || { skip "no local server"; return; }
    step "A web preview of a local page opens. Close it with Close; a second preview then shows its snapshot. Close that too."
    rm -f "$W/site/snapshot.png"
    termios preview -w 1 -s "$W/site/snapshot.png" -k "$(URL index.html)" > "$W/cmd.out" 2>&1
    if [ -s "$W/site/snapshot.png" ]; then
        termios preview "$(URL snapshot.png)" > /dev/null 2>&1
    fi
    stop_server
    ask "Did the page render, and did its snapshot show in the second preview?"
}
i_clipboard() {
    f=$(termios facts)
    if [ "$(echo "$f" | json_value has_text)" != true ]; then
        skip "the clipboard holds no text; the automatic check covers it"; return
    fi
    step "The clipboard is read and restored. If iOS asks whether Termios may paste, tap Allow Paste."
    cat "$CLIPBOARD" > "$W/clip.saved"
    if [ ! -s "$W/clip.saved" ]; then skip "pasting was not allowed; the clipboard was left alone"; return; fi
    clip_round_trip
}
i_keepalive() {
    step "Background test: keep-alive is switched on (if iOS asks for location access, allow it), then a heartbeat is written every second for 90 seconds. Lock the phone now and unlock it after about a minute. Then come back to Termios."
    termios keepalive on > "$W/cmd.out" 2>&1
    rm -f "$W/heartbeat" "$W/locked-io"
    if have_probe; then
        native-probe --json --locked-io "$HEARTBEAT" "$W/locked-io" > "$STATE/$RUN.probe-locked-io.jsonl" 2>&1 &
        locked=$!
    fi
    end=$(( $(date +%s) + HEARTBEAT ))
    while [ "$(date +%s)" -lt "$end" ]; do date +%s >> "$W/heartbeat"; sleep 1; done
    [ -n "$locked" ] && wait "$locked"
    gap=$(awk 'NR > 1 && $1 - p > g { g = $1 - p } { p = $1 } END { print g + 0 }' "$W/heartbeat")
    lines=$(wc -l < "$W/heartbeat" | tr -d ' ')
    termios keepalive off > /dev/null 2>&1
    locked_result=$(grep 'writes succeeded' "$STATE/$RUN.probe-locked-io.jsonl" 2>/dev/null | sed 's/.*"result":"\(.*\)"}$/\1/')
    detail="$lines heartbeats, largest gap $gap s${locked_result:+; locked file I/O: $locked_result}"
    if [ "$gap" -le 5 ]; then pass "$detail"; else fail "$detail"; fi
}
i_keyboard() {
    [ -n "$TTY" ] || { skip "not run from a terminal"; return; }
    answer=$(termios dialog choose -T 300 "Is a hardware keyboard attached?" Yes No 2> /dev/null)
    [ "$answer" = Yes ] || { skip "no hardware keyboard"; return; }
    say "On the hardware keyboard, type termios and press Return:"
    read -r line < "$TTY"
    if [ "$line" = termios ]; then pass "typed text arrived"; else fail "got '$(one_line "$line")'"; fi
}
i_keybar() {
    [ -n "$TTY" ] || { skip "not run from a terminal"; return; }
    say "On the key bar above the on-screen keyboard, tap Tab, then press Return:"
    read -r line < "$TTY"
    tab=$(printf '\t')
    if [ "$line" = "$tab" ]; then pass "Tab arrived"; else fail "got $(printf '%s' "$line" | od -An -c | tr -s ' ' | head -c 60)"; fi
}

guided() {
    say "Termios guided self-test, run $RUN. Each step says what to do and asks"
    say "Yes, No or Skip in a dialog. Ctrl-C stops; --interactive --resume continues."
    [ -s "$STATE/$RUN.facts.json" ] || check app.facts 30 c_facts
    check ask.dialog 330 i_dialog
    check ask.notify 360 i_notify
    check ask.share 450 i_share
    check ask.open-in 450 i_open_in
    check ask.photo-picker 500 i_pick
    check ask.camera 500 i_camera
    check ask.contacts 500 i_contacts
    check ask.scanner 500 i_scan
    check ask.speech 330 i_speech
    check ask.haptics 330 i_haptic
    check ask.torch 330 i_torch
    check ask.auth 120 i_auth
    check ask.shortcut 450 i_shortcut
    check ask.open-url 650 i_open_url
    check ask.web-preview 450 i_preview
    check ask.clipboard 60 i_clipboard
    check ask.keepalive 420 i_keepalive
    check ask.keyboard 330 i_keyboard
    check ask.key-bar 120 i_keybar
}

if [ "$interactive" = 1 ]; then
    guided
else
    automatic
fi
finish
trap - INT TERM
if [ "$interactive" = 1 ]; then
    answer=$(termios dialog choose -T 300 "Share the self-test report now?" Share "Not now" 2> /dev/null)
    [ "$answer" = Share ] && termios share -t "Termios self-test $RUN" "$REPORT_TEXT" "$REPORT_JSON"
fi
exit 0
