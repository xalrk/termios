# Guest self-test, run inside TermiOS by the app's self-test mode (app/SelfTest.m)
# from the workflow .github/workflows/sim-tests.yml. Runs under BusyBox ash.
#
# Every check prints one line:
#
#   CHECK PASS|FAIL|WARN|SKIP|INFO STAGE/NAME: DETAIL
#
# FAIL fails the workflow. WARN is a check whose result depends on the
# environment (network, permissions, location) and is reported without
# failing. INFO lines record a measurement.
# The output of each check is kept in $LOGS/NAME.out and printed after a FAIL
# or WARN. The script exits 1 if any check failed.
#
# The workflow takes a simulator screenshot for each file created in $SHOTS.

D=${SELFTEST_DIR:-/var/tmp/termios-selftest}
LOGS=$D/logs
SHOTS=$D/shots
WORK=$D/work
WWW=$D/www
rm -rf "$LOGS" "$SHOTS" "$WORK" "$WWW"
mkdir -p "$LOGS" "$SHOTS" "$WORK" "$WWW"
cd "$WORK" || exit 1

pass=0 fail=0 warn=0 skip=0 shots=0
STAGE=setup
NET=0
SERVER=

cleanup() {
    [ -n "$SERVER" ] && kill "$SERVER" 2>/dev/null
}
trap cleanup EXIT

now() { cut -d' ' -f1 /proc/uptime; }

stage() {
    STAGE=$1
    echo
    echo "=== stage $1: $2 (uptime $(now))"
}

result() {
    case $1 in
        PASS) pass=$((pass + 1)) ;;
        FAIL) fail=$((fail + 1)) ;;
        WARN) warn=$((warn + 1)) ;;
        SKIP) skip=$((skip + 1)) ;;
        INFO) ;;
    esac
    echo "CHECK $1 $STAGE/$2: $3"
}

# Prints the start of a check's output, indented.
show() {
    [ -s "$LOGS/$1.out" ] || return 0
    head -n "${2:-25}" "$LOGS/$1.out" | sed 's/^/    | /'
}

# run NAME SECONDS COMMAND... runs the command with stdin from /dev/null and
# its stdout and stderr in $LOGS/NAME.out. Sets rc. SECONDS 0 runs it without
# timeout, as the shell itself would (needed for scripts without "#!").
run() {
    _name=$1 _t=$2
    shift 2
    _start=$(now)
    if [ "$_t" = 0 ]; then
        "$@" </dev/null >"$LOGS/$_name.out" 2>&1
    else
        timeout "$_t" "$@" </dev/null >"$LOGS/$_name.out" 2>&1
    fi
    rc=$?
    elapsed=$(awk -v a="$_start" -v b="$(now)" 'BEGIN { printf "%.1f", b - a }')
}

# status_in RC "A B C"
status_in() {
    for _s in $2; do
        [ "$1" = "$_s" ] && return 0
    done
    return 1
}

# check NAME WANT SECONDS COMMAND...: FAIL unless the exit status is in WANT.
check() {
    _n=$1 _w=$2
    shift 2
    run "$_n" "$@"
    if status_in "$rc" "$_w"; then
        result PASS "$_n" "exit $rc in ${elapsed}s"
    else
        result FAIL "$_n" "exit $rc, expected $_w (${elapsed}s)"
        show "$_n"
    fi
}

# soft NAME WANT SECONDS COMMAND...: like check, but WARN instead of FAIL.
soft() {
    _n=$1 _w=$2
    shift 2
    run "$_n" "$@"
    if status_in "$rc" "$_w"; then
        result PASS "$_n" "exit $rc in ${elapsed}s"
        return 0
    fi
    result WARN "$_n" "exit $rc, expected $_w (${elapsed}s)"
    show "$_n"
    return 1
}

# expect NAME LOG PATTERN [DESCRIPTION]: FAIL unless the log of check LOG
# has a line matching the extended regular expression PATTERN.
expect() {
    if grep -Eq -- "$3" "$LOGS/$2.out" 2>/dev/null; then
        result PASS "$1" "${4:-matches /$3/}"
    else
        result FAIL "$1" "no line matching /$3/ in the output of $2"
        show "$2"
    fi
}

# assert NAME DETAIL COMMAND...: FAIL unless COMMAND succeeds.
assert() {
    _n=$1 _d=$2
    shift 2
    if "$@" >/dev/null 2>&1; then
        result PASS "$_n" "$_d"
    else
        result FAIL "$_n" "$_d: not true"
    fi
}

# Asks the workflow for a screenshot, then gives it time to take one.
shot() {
    shots=$((shots + 1))
    _f=$(printf '%02d-%s' "$shots" "$1")
    : >"$SHOTS/$_f"
    echo "screenshot requested: $_f"
    sleep "${2:-3}"
}

json_ok() {
    if command -v jq >/dev/null 2>&1; then
        jq -e . "$1" >/dev/null 2>&1
    elif command -v python3 >/dev/null 2>&1; then
        python3 -c 'import json, sys; json.load(open(sys.argv[1]))' "$1" 2>/dev/null
    else
        [ "$(head -c 1 "$1")" = "{" ] && tail -n 1 "$1" | grep -q '}$'
    fi
}

# Prints the value of a top-level key of the JSON object in FILE.
json_get() {
    if command -v jq >/dev/null 2>&1; then
        jq -r --arg k "$2" '.[$k] | if type == "string" then . else tojson end' "$1" 2>/dev/null
    else
        grep -F "\"$2\"" "$1" | tail -n 1 |
            sed -n "s/.*\"$2\" *: *\"\\([^\"]*\\)\".*/\\1/p; t; s/.*\"$2\" *: *\\([^,}]*\\).*/\\1/p"
    fi
}

is_png() {
    [ "$(head -c 8 "$1" | od -An -tx1 | tr -d ' \n')" = 89504e470d0a1a0a ]
}

echo "TermiOS guest self-test"
echo "uptime $(now) s, tty $(tty), pid $$"

# ---------------------------------------------------------------------------
stage boot "the guest boots and a shell runs"

check uname 0 20 uname -a
expect uname-aarch64 uname 'aarch64' "machine is aarch64"
check alpine-release 0 20 cat /etc/alpine-release
expect alpine-version alpine-release '^3\.[0-9]+' "Alpine $(cat /etc/alpine-release 2>/dev/null)"
check echo 0 20 echo hello from the guest
expect echo-output echo '^hello from the guest$'
check id 0 20 id
expect id-root id 'uid=0\(root\)'
# The script's stdin is the session's terminal; stdout and stderr are a pipe.
if [ -t 0 ]; then
    result PASS stdin-isatty "stdin is a terminal"
else
    result FAIL stdin-isatty "stdin of the session is not a terminal"
fi
name=$(tty 2>&1)
case $name in
    /dev/pts/*) result PASS ttyname "tty prints $name" ;;
    *) result FAIL ttyname "tty prints '$name'" ;;
esac
size=$(stty size 2>&1)
case $size in
    [1-9]*' '[1-9]*) result PASS stty-size "rows cols: $size" ;;
    *) result FAIL stty-size "stty size gave '$size'" ;;
esac
echo "terminal details:"
{
    echo "readlink /proc/self/fd/0: $(readlink /proc/self/fd/0 2>&1)"
    echo "stat -L fd 0 (dev ino major minor): $(stat -L -c '%d %i %t %T' /proc/self/fd/0 2>&1)"
    echo "stat of that path: $(stat -c '%d %i %t %T' "$(readlink /proc/self/fd/0)" 2>&1)"
    echo "stty -a: $(stty -a 2>&1 | head -n 1)"
    ls -l /dev/pts 2>&1
} | sed 's/^/    | /'
# The same requests on the terminal opened by name rather than inherited.
pts=/dev/pts/$(ls /dev/pts | head -n 1)
name=$(tty <"$pts" 2>&1)
case $name in
    /dev/pts/*) result PASS ttyname-reopened "tty <$pts prints $name" ;;
    *) result FAIL ttyname-reopened "tty <$pts prints '$name'" ;;
esac
size=$(stty size <"$pts" 2>&1)
case $size in
    [1-9]*' '[1-9]*) result PASS stty-size-reopened "stty size <$pts: $size" ;;
    *) result FAIL stty-size-reopened "stty size <$pts gave '$size'" ;;
esac
check proc-version 0 20 cat /proc/version
check meminfo 0 20 head -n 3 /proc/meminfo
check ps 0 20 ps
shot boot 2

# ---------------------------------------------------------------------------
stage fs "files, pipes and processes"

check dd-urandom 0 60 dd if=/dev/urandom of="$WORK/random.bin" bs=1024 count=1024
assert file-size "1 MiB written" test "$(wc -c <"$WORK/random.bin")" -eq 1048576
check copy 0 60 cp "$WORK/random.bin" "$WORK/copy.bin"
check compare 0 60 cmp "$WORK/random.bin" "$WORK/copy.bin"
check sha256 0 60 sh -c "sha256sum '$WORK/random.bin' '$WORK/copy.bin' | awk '{print \$1}' | uniq | wc -l | grep -qx 1"
check mkdir-tree 0 20 mkdir -p "$WORK/a/b/c/d"
check find 0 20 sh -c "touch '$WORK/a/b/c/d/leaf' && find '$WORK/a' -name leaf | grep -q leaf"
check symlink 0 20 sh -c "ln -s random.bin '$WORK/link' && cmp '$WORK/link' '$WORK/random.bin'"
check hardlink 0 20 sh -c "ln '$WORK/copy.bin' '$WORK/hard' && test \$(stat -c %h '$WORK/copy.bin') = 2"
check rename 0 20 sh -c "mv '$WORK/hard' '$WORK/hard2' && test -f '$WORK/hard2' && ! test -e '$WORK/hard'"
check chmod 0 20 sh -c "chmod 0640 '$WORK/copy.bin' && test \$(stat -c %a '$WORK/copy.bin') = 640"
check unlink 0 20 sh -c "rm '$WORK/copy.bin' && ! test -e '$WORK/copy.bin'"
check pipe-sum 0 60 sh -c "seq 1 1000 | awk '{ s += \$1 } END { print s }' | grep -qx 500500"
check long-pipe 0 60 sh -c "seq 1 100000 | cat | cat | tail -n 1 | grep -qx 100000"
check tar-gzip 0 120 sh -c "tar -czf '$WORK/etc.tgz' -C / etc && mkdir '$WORK/x' && tar -xzf '$WORK/etc.tgz' -C '$WORK/x' && cmp /etc/passwd '$WORK/x/etc/passwd' && cmp /etc/alpine-release '$WORK/x/etc/alpine-release'"
check subshell-loop 0 120 sh -c 'i=0; while [ $i -lt 50 ]; do (i=$((i + 1))); i=$((i + 1)); done; [ $i = 50 ]'
result INFO subshell-loop-time "50 subshells in ${elapsed}s"
check exec-loop 0 120 sh -c 'i=0; while [ $i -lt 50 ]; do /bin/true || exit 1; i=$((i + 1)); done'
result INFO exec-loop-time "50 fork and exec in ${elapsed}s"
check background-kill 0 30 sh -c 'sleep 30 & p=$!; kill $p; wait $p; [ $? = 143 ]'
check signal-trap 0 30 sh -c 'trap "echo caught; exit 0" USR1; kill -USR1 $$; sleep 5; exit 1'
expect signal-trap-output signal-trap '^caught$'
check sleep-1 0 30 sleep 1
case $elapsed in
    1.*|2.0*) result PASS sleep-duration "sleep 1 took ${elapsed}s" ;;
    *) result WARN sleep-duration "sleep 1 took ${elapsed}s" ;;
esac
check proc-stat-cat 0 10 cat /proc/self/stat
show proc-stat-cat 2
check proc-stat-bytewise 0 15 sh -c 'n=$(dd if=/proc/self/stat bs=1 count=100000 2>/dev/null | wc -c); echo "$n bytes"; [ "$n" -lt 100000 ]'
show proc-stat-bytewise 2
check proc-version-read 0 10 sh -c 'read a < /proc/version && echo "$a"'
check regular-file-read 0 10 sh -c 'read a < /etc/alpine-release && echo "$a"'
check proc-self-stat 0 10 sh -c 'read pid rest < /proc/self/stat && [ "$pid" -gt 1 ]'
if [ -e /proc/self/status ]; then
    result INFO proc-self-status "/proc/self/status exists"
else
    result INFO proc-self-status "/proc/self/status is not provided by the kernel"
fi

# ---------------------------------------------------------------------------
stage net "network from the guest (results do not fail the run)"

soft nslookup 0 30 nslookup dl-cdn.alpinelinux.org
soft wget-http 0 60 wget -q -O "$WORK/index.html" http://dl-cdn.alpinelinux.org/alpine/
soft wget-https 0 60 wget -q -O "$WORK/index2.html" https://dl-cdn.alpinelinux.org/alpine/
if soft apk-update 0 300 apk update; then
    NET=1
    soft apk-add-tools 0 300 apk add jq busybox-extras
    soft apk-add-python3 0 900 apk add python3
else
    result SKIP apk-add "no package index"
fi

if command -v python3 >/dev/null 2>&1; then
    # Raw window size of the session terminal: busybox stty treats 0 rows or
    # columns as an error.
    ws=$(python3 -c 'import fcntl, struct, termios; print("rows %d cols %d" % struct.unpack("HHHH", fcntl.ioctl(0, termios.TIOCGWINSZ, bytes(8)))[:2])' 2>&1)
    result INFO winsize "TIOCGWINSZ on the session terminal: $ws"
    attrs=$(python3 -c 'import termios; a = termios.tcgetattr(0); print("iflag %#o oflag %#o cflag %#o lflag %#o ispeed %d ospeed %d" % tuple(a[:6]))' 2>&1)
    result INFO tcgetattr "TCGETS on the session terminal: $attrs"
fi

# ---------------------------------------------------------------------------
stage cmd "guest commands"

for c in termios termios-info termios-open xdg-open termios-notify termios-keepalive termios-share \
        termios-open-in termios-dialog termios-say termios-haptic termios-shortcut termios-preview \
        termios-install-ipa termios-version; do
    if [ -f "/usr/local/bin/$c" ]; then
        check "help-$c" 0 20 "$c" -h
        [ -s "$LOGS/help-$c.out" ] || result FAIL "help-$c-output" "-h printed nothing"
    else
        result FAIL "present-$c" "/usr/local/bin/$c is missing"
    fi
done

check info 0 30 termios-info
if json_ok "$LOGS/info.out"; then
    result PASS info-json "one JSON object"
else
    result FAIL info-json "not valid JSON"
    show info
fi
for key in model system_name system_version app_version app_build physical_memory available_memory \
        processor_count thermal_state low_power_mode battery_level battery_state disk_free disk_total keepalive \
        commands; do
    grep -q "\"$key\"" "$LOGS/info.out" || result FAIL "info-key-$key" "key missing"
done
result INFO info-summary "model=$(json_get "$LOGS/info.out" model) system=$(json_get "$LOGS/info.out" system_version) app=$(json_get "$LOGS/info.out" app_version)"
check info-subcommand 0 30 termios info
check info-to-pipe 0 30 sh -c 'termios info | cat > info-pipe.json && test -s info-pipe.json'
json_ok "$WORK/info-pipe.json" && result PASS info-pipe-json "valid" || result FAIL info-pipe-json "not valid JSON"
check info-to-file 0 30 sh -c 'termios-info > info-file.json && test -s info-file.json'
json_ok "$WORK/info-file.json" && result PASS info-file-json "valid" || result FAIL info-file-json "not valid JSON"
check info-no-offload 127 0 sh -c "NO_OFFLOAD=1 /usr/local/bin/termios-info"

check termios-version 0 20 termios version
expect termios-version-output termios-version '^TermiOS [0-9]'
check termios-version-hyphen 0 20 termios-version
expect termios-version-hyphen-output termios-version-hyphen '^TermiOS [0-9]'
check termios-help 0 20 termios help
expect termios-help-lists termios-help 'preview'
check termios-unknown 2 20 termios no-such-subcommand
check termios-bare 2 20 termios

check keepalive-status 0 30 termios-keepalive status
expect keepalive-status-output keepalive-status '^keep-alive: (on|off)'
check keepalive-usage 2 30 termios-keepalive sideways

check haptic 0 20 termios-haptic
check haptic-success 0 20 termios haptic success
check haptic-usage 2 20 termios-haptic thud

token="selftest-$$-$(date +%s)"
check clipboard-write 0 20 sh -c "printf '%s' '$token' > /dev/clipboard"
check clipboard-read 0 20 cat /dev/clipboard
expect clipboard-roundtrip clipboard-read "^$token\$" "read back what was written"

check open-unsupported-scheme 2 20 termios-open foo:bar
check open-javascript 2 20 termios-open -a 'javascript:alert(1)'
check open-file-url 2 20 termios-open -a file:///etc/passwd
check open-path 2 20 termios-open /etc/passwd
check xdg-open-unsupported 2 20 xdg-open foo:bar
check open-subcommand-unsupported 2 20 termios open foo:bar
check open-shortcuts-refused 2 20 termios open -a shortcuts://run-shortcut?name=x
check open-settings-refused 2 20 termios open -a prefs:root=General

check dialog-usage 2 20 termios-dialog frobnicate
timeout 30 termios-dialog confirm -T 6 "TermiOS self-test: this alert closes itself" </dev/null >"$LOGS/dialog-timeout.out" 2>&1 &
dialog=$!
sleep 2
shot dialog 2
wait $dialog
rc=$?
if [ $rc = 4 ]; then
    result PASS dialog-timeout "confirm -T 6 exited 4"
else
    result FAIL dialog-timeout "confirm -T 6 exited $rc, expected 4"
    show dialog-timeout
fi
timeout 3 termios dialog confirm "TermiOS self-test: cancelled by SIGTERM" </dev/null >"$LOGS/dialog-cancel.out" 2>&1
rc=$?
status_in $rc "143 124" && result PASS dialog-cancel "SIGTERM after 3 s gave $rc" ||
    { result FAIL dialog-cancel "exit $rc, expected 143 (128 + SIGTERM)"; show dialog-cancel; }
shot after-dialog 1

# Starting audio can take tens of seconds on a simulator without sound output.
soft say 0 60 termios-say -n "TermiOS self-test"
check say-language 0 90 termios-say -n -l en-US "TermiOS"
check say-usage 2 90 termios-say -l xx-NOTALANGUAGE "hello"
check say-empty 2 30 termios say -n ""

check shortcut-usage 2 20 termios-shortcut
check share-missing 2 20 termios-share "$WORK/does-not-exist"
check open-in-missing 2 20 termios-open-in "$WORK/does-not-exist"
check install-ipa-missing 2 20 termios-install-ipa "$WORK/does-not-exist.ipa"
check install-ipa-not-zip 2 20 termios install-ipa "$WORK/random.bin"
check preview-bad-scheme 2 20 termios-preview ftp://127.0.0.1/

soft location 0 20 head -n 1 /dev/location
if soft keepalive-on 0 30 termios-keepalive on; then
    check keepalive-status-on 0 30 termios-keepalive status
    expect keepalive-reports-on keepalive-status-on '^keep-alive: on'
    check keepalive-off 0 30 termios-keepalive off
fi

# termios-preview against a server in the guest.
cat >"$WWW/index.html" <<'EOF'
<!doctype html>
<html><head><title>TermiOS self-test</title></head>
<body style="font: 32px sans-serif; background: #d8f0d8">
<h1>Served from the guest</h1>
<p><a href="a">a</a> <a href="b">b</a></p>
<script>console.log("hello from the page"); console.error("an error from the page");</script>
</body></html>
EOF
if command -v python3 >/dev/null 2>&1; then
    (cd "$WWW" && exec python3 -m http.server 8000 --bind 127.0.0.1) >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=python3
elif command -v busybox-extras >/dev/null 2>&1; then
    busybox-extras httpd -f -p 127.0.0.1:8000 -h "$WWW" >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=busybox-extras
elif busybox --list | grep -qx httpd; then
    busybox httpd -f -p 127.0.0.1:8000 -h "$WWW" >"$LOGS/server.out" 2>&1 &
    SERVER=$! server=busybox
else
    server=
fi
if [ -z "$server" ]; then
    result FAIL preview-server "no HTTP server available (no network for python3 or busybox-extras)"
else
    up=0
    i=0
    while [ $i -lt 90 ]; do
        if wget -q -O "$WORK/served.html" http://127.0.0.1:8000/ 2>/dev/null; then
            up=1
            break
        fi
        sleep 1
        i=$((i + 1))
    done
    if [ $up = 1 ]; then
        result PASS preview-server "$server serving on 127.0.0.1:8000 after ${i}s"
        # The first two runs separate the options, in case one of them
        # stops the load from finishing.
        check preview-script 0 90 termios-preview http://127.0.0.1:8000/ -e 'document.title' -T 30
        expect preview-script-result preview-script '"result" *: *"TermiOS self-test"' "-e result is document.title"
        show preview-script 3
        check preview-console-only 0 90 termios-preview http://127.0.0.1:8000/ -c -T 30
        expect preview-console-only-log preview-console-only '"message" *: *"hello from the page"' "console.log captured"
        show preview-console-only 5
        timeout 90 termios-preview http://127.0.0.1:8000/ -s "$WORK/page.png" -e 'document.title' -c -w 4 -T 30 \
            </dev/null >"$LOGS/preview.out" 2>&1 &
        preview=$!
        sleep 3
        shot preview 2
        wait $preview
        rc=$?
        if [ $rc = 0 ]; then
            result PASS preview "exit 0"
        else
            result FAIL preview "exit $rc, expected 0"
        fi
        echo "--- termios-preview output"
        cat "$LOGS/preview.out"
        echo "---"
        expect preview-summary preview '"final_url"' "JSON summary printed"
        expect preview-title preview '"title" *: *"TermiOS self-test"' "title reported"
        expect preview-result preview '"result" *: *"TermiOS self-test"' "-e result is document.title"
        expect preview-console preview '"message" *: *"hello from the page"' "console.log captured"
        expect preview-console-error preview '"console" *: *"error"' "console.error captured"
        expect preview-snapshot-key preview '"snapshot" *: *"[^"]+"' "snapshot path reported"
        if [ -f "$WORK/page.png" ] && is_png "$WORK/page.png"; then
            result PASS preview-png "$WORK/page.png is a PNG of $(wc -c <"$WORK/page.png") bytes, visible to the guest"
        else
            result FAIL preview-png "$WORK/page.png missing or not a PNG"
            ls -la "$WORK" | sed 's/^/    | /'
        fi
        check preview-relative 0 90 termios preview http://127.0.0.1:8000/ -s rel.png -e '6 * 7' -T 30
        expect preview-relative-result preview-relative '"result" *: *42' "-e result is 42"
        if [ -f "$WORK/rel.png" ] && is_png "$WORK/rel.png"; then
            result PASS preview-relative-png "relative -s path written in the working directory"
        else
            result FAIL preview-relative-png "$WORK/rel.png missing or not a PNG"
        fi
        check preview-404 1 90 termios-preview http://127.0.0.1:8000/missing -e '1' -T 30
        expect preview-404-status preview-404 '"status" *: *404' "status 404 reported"
    else
        result FAIL preview-server "$server did not answer within 90 s"
        show server
    fi
    kill "$SERVER" 2>/dev/null
    SERVER=
fi

# ---------------------------------------------------------------------------
stage suite "tests/guest-commands/run.sh, the command checks kept with the commands"

if [ -f "$D/files/guest-commands.sh" ]; then
    timeout 900 sh "$D/files/guest-commands.sh" "$WORK/guest-commands" </dev/null >"$LOGS/suite.out" 2>&1
    rc=$?
    while IFS= read -r line; do
        case $line in
            PASS\ *|FAIL\ *|SKIP\ *)
                verdict=${line%% *}
                text=${line#* }
                result "$verdict" "$(printf '%s' "${text%% (*}" | tr ' /' '--')" "$text" ;;
        esac
    done <"$LOGS/suite.out"
    if [ $rc = 0 ]; then
        result PASS suite-exit "exit 0: $(tail -n 1 "$LOGS/suite.out")"
    else
        result FAIL suite-exit "exit $rc: $(tail -n 1 "$LOGS/suite.out")"
    fi
else
    result SKIP suite "files/guest-commands.sh was not supplied"
fi

# ---------------------------------------------------------------------------
stage probe "native program NativeProbe.framework"

if [ ! -f /usr/local/bin/native-probe ]; then
    result FAIL probe-present "/usr/local/bin/native-probe is missing: the framework was not found or not registered"
else
    check probe-default 7 180 native-probe
    echo "--- native-probe output"
    cat "$LOGS/probe-default.out"
    echo "---"
    expect probe-rebind probe-default '^native-probe: rebind ok' "verbose rebinding line on stderr"
    expect probe-start probe-default '^native-probe +start$'
    expect probe-argc probe-default '^argc +1$'
    expect probe-env probe-default '^LK_PROBE +1$' "LKNativeEnvironment applied"
    expect probe-environ probe-default '^_NSGetEnviron LK_PROBE +present$'
    expect probe-pipe probe-default '^pipe .* ok$'
    expect probe-socketpair probe-default '^socketpair .* ok$'
    expect probe-marker probe-default '^getsectiondata marker +ok$'
    expect probe-image probe-default '^_dyld_get_image_header\(0\) +is this image'
    expect probe-cwd-file probe-default '^file in cwd .* ok unlink=0$'
    expect probe-threads probe-default '^pthread create/join +ok$'
    expect probe-exit probe-default '^exit +calling exit\(7\) from a secondary thread$'
    if grep -q 'exit(7) returned' "$LOGS/probe-default.out"; then
        result FAIL probe-exit-returned "exit(7) returned to the caller"
    fi

    check probe-return 3 180 native-probe --return
    expect probe-return-line probe-return '^return +returning 3 from main$'
    check probe-exit-main 5 180 native-probe --exit
    check probe-again 7 180 native-probe
    check probe-usage 2 30 native-probe --bogus
    check probe-symbols 0 30 native-probe --symbols exit _exit malloc posix_spawn not_a_real_symbol_xyz
    expect probe-symbol-found probe-symbols '^symbol +malloc: found'
    expect probe-symbol-missing probe-symbols '^symbol +not_a_real_symbol_xyz: not found$'
    show probe-symbols 10
    check probe-heartbeat 0 60 native-probe --heartbeat 5 hb.txt
    expect probe-heartbeat-gap probe-heartbeat '^heartbeat .*largest gap'
    show probe-heartbeat 5
    if [ -f "$WORK/hb.txt" ]; then
        result PASS probe-heartbeat-file "hb.txt visible to the guest with $(wc -l <"$WORK/hb.txt") lines"
    else
        result FAIL probe-heartbeat-file "hb.txt written by the program is not visible in the guest"
    fi
    check probe-no-offload 127 0 sh -c "NO_OFFLOAD=1 /usr/local/bin/native-probe"
fi

# ---------------------------------------------------------------------------
stage doctor "termios selftest --quick, the app's own device self-test"

if termios help 2>/dev/null | grep -q selftest; then
    rm -f /root/termios-selftest-*.txt
    run doctor 900 termios selftest --quick
    report=$(ls -t /root/termios-selftest-*.txt 2>/dev/null | head -n 1)
    if [ -n "$report" ]; then
        result INFO doctor-exit "exit $rc in ${elapsed}s; $(grep '^summary' "$report")"
        awk '$1 ~ /^(PASS|FAIL|WARN|SKIP|INFO)$/ { s = $1; id = $2; $1 = ""; $2 = ""; sub(/^ +/, ""); print s "\t" id "\t" $0 }' \
            "$report" >"$LOGS/doctor-checks.tsv"
        while IFS='	' read -r verdict id detail; do
            result "$verdict" "$id" "$detail"
        done <"$LOGS/doctor-checks.tsv"
        echo "--- $report"
        cat "$report"
        echo "---"
    else
        result FAIL doctor "exit $rc after ${elapsed}s and no report in /root"
        show doctor 40
    fi
else
    result SKIP doctor "this build has no termios selftest"
fi

# ---------------------------------------------------------------------------
stage cancel "cancelling a native program (it is then refused until restart)"

if [ -f /usr/local/bin/native-probe ]; then
    # The doctor stage may already have cancelled the probe once.
    check probe-sigterm "143 124 125" 4 native-probe --sleep 20
    if [ $rc = 125 ]; then
        result INFO probe-sigterm-refused "already refused: an earlier stage cancelled the probe"
    else
        case $elapsed in
            [3-5].*) result PASS probe-sigterm-time "returned ${elapsed}s after start (timeout 4 s)" ;;
            *) result FAIL probe-sigterm-time "returned ${elapsed}s after start (timeout 4 s)" ;;
        esac
    fi
    show probe-sigterm 8
    check probe-refused-after-cancel 125 30 native-probe --return
fi

shot terminal-before-notify 3

# ---------------------------------------------------------------------------
stage notify "notifications (permission cannot be granted from the command line)"

timeout 25 termios-notify -t "TermiOS self-test" "hello from the guest" </dev/null >"$LOGS/notify.out" 2>&1 &
notify=$!
sleep 2
shot notify 2
wait $notify
rc=$?
case $rc in
    0) result PASS notify "scheduled" ;;
    1) result WARN notify "exit 1: not allowed (expected without a granted permission)" ;;
    143|124) result WARN notify "still waiting after 25 s (permission alert unanswered), cancelled" ;;
    *) result FAIL notify "exit $rc" ;;
esac
show notify
shot after-notify 1

# ---------------------------------------------------------------------------
echo
echo "SUMMARY pass=$pass fail=$fail warn=$warn skip=$skip"
[ $fail = 0 ]
