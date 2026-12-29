#!/bin/sh
# Guest-side checks for the termios command, run inside Termios (for example
# by a simulator job). Covers the commands that need no user interaction and
# the web driver against a local server. Prints PASS, FAIL or SKIP per check
# and exits 1 when anything failed.
#
#   sh tests/guest-commands/run.sh [WORK-DIRECTORY]

WORK=${1:-/tmp/termios-guest-tests}
PORT=${TERMIOS_TEST_PORT:-8765}
passed=0
failed=0
skipped=0

pass() { echo "PASS $1"; passed=$((passed + 1)); }
fail() { echo "FAIL $1${2:+ ($2)}"; failed=$((failed + 1)); }
skip() { echo "SKIP $1${2:+ ($2)}"; skipped=$((skipped + 1)); }

# check NAME EXPECTED-STATUS COMMAND...: the command's exit status.
check() {
    name=$1 expected=$2
    shift 2
    "$@" >"$WORK/out" 2>"$WORK/err"
    status=$?
    if [ "$status" -eq "$expected" ]; then pass "$name"; else fail "$name" "status $status, expected $expected"; fi
}

# contains NAME TEXT: the last command's stdout contains TEXT.
contains() {
    if grep -q -- "$2" "$WORK/out"; then pass "$1"; else fail "$1" "missing $2"; fi
}

mkdir -p "$WORK" || exit 1
cd "$WORK" || exit 1

if ! command -v termios >/dev/null 2>&1; then
    echo "FAIL termios is not on PATH"
    exit 1
fi

# --- Dispatcher and plain commands ---
check "help exits 0" 0 termios help
contains "help lists web" "web"
check "version exits 0" 0 termios version
contains "version names Termios" "Termios"
check "hyphenated alias" 0 termios-version
check "unknown subcommand exits 2" 2 termios no-such-subcommand
check "info exits 0" 0 termios info
contains "info has app_version" '"app_version"'
contains "info has command versions" '"commands"'
check "network exits 0" 0 termios network
contains "network has path" '"path"'
check "audio exits 0" 0 termios audio
contains "audio has outputs" '"outputs"'
check "voices exits 0" 0 termios voices
contains "voices lists voices" '"voices"'
check "brightness reads" 0 termios brightness

# --- Argument handling and policy, refused before any UI ---
check "open without URL exits 2" 2 termios open
check "open refuses shortcuts even with -a" 2 termios open -a 'shortcuts://run-shortcut?name=x'
check "open refuses file URLs" 2 termios open -a 'file:///etc/passwd'
check "open refuses other schemes without -a" 2 termios open 'mailto:someone@example.com'
check "dialog rejects -T 0" 2 termios dialog confirm -T 0 hello
check "dialog date rejects a bad date" 2 termios dialog date -d 2026-13-01 when
check "dialog time rejects a bad time" 2 termios dialog time -d 7:30 when
check "dialog counter rejects a start outside the range" 2 termios dialog counter -r 0,5 -d 9 how many
check "dialog -r is for counter only" 2 termios dialog checkbox -r 0,5 pick a b
check "dialog -d is not for checkbox" 2 termios dialog checkbox -d a pick a b
check "share of a missing file exits 2" 2 termios share no-such-file
check "ocr of a missing file exits 2" 2 termios ocr no-such-image.png
check "ocr of stdin that is not an image exits 2" 2 sh -c 'echo not an image | termios ocr -'
check "ocr rejects an unknown option" 2 termios ocr --frobnicate x.png
check "secret rejects a bad name" 2 termios secret get 'bad name'
check "midi needs an action" 2 termios midi
check "midi send refuses half a byte" 2 termios midi send 0 9
check "midi send refuses an incomplete message" 2 termios midi send 0 90 3c
check "midi send refuses a sysex without f7" 2 termios midi send 0 f0 01 02
check "midi send --note refuses note 128" 2 termios midi send 0 --note 128
check "midi monitor refuses two sources" 2 termios midi monitor a b
check "ble needs an action" 2 termios ble
check "ble scan refuses -d 0" 2 termios ble scan -d 0
check "ble scan refuses -d 61" 2 termios ble scan -d 61
check "ble scan refuses a bad service UUID" 2 termios ble scan --service 180
check "ble info refuses a device that is not an identifier" 2 termios ble info my-device
check "ble read refuses a bad characteristic UUID" 2 termios ble read name:x 2a19x
check "ble write refuses bad hex" 2 termios ble write name:x 2a19 --hex 0g
check "ble write needs the bytes" 2 termios ble write name:x 2a19
check "ble write takes the bytes once" 2 termios ble write name:x 2a19 --hex 01 --text a
check "ble notify refuses --count 0" 2 termios ble notify name:x 2a19 --count 0
check "ble uart needs --service, --rx and --tx together" 2 termios ble uart name:x --rx 2a19
check "ble uart refuses -d 0" 2 termios ble uart name:x -d 0
check "ble uart refuses -d 86401" 2 termios ble uart name:x -d 86401
# The bluetooth permission is off by default: an allowed command asks nothing.
check "ble scan is denied while bluetooth is off" 5 termios ble scan -d 1
check "media needs an action" 2 termios media
check "media play needs a file" 2 termios media play
check "media play of a missing file exits 2" 2 termios media play no-such-file.mp3
check "media info" 0 termios media info
contains "media info has a state" '"state"'
check "say rejects empty text" 2 termios say "   "
check "say refuses a pitch out of range" 2 termios say -p 3 hello
check "say refuses an unknown voice" 2 termios say -v no-such-voice-anywhere hello
check "say --stop takes nothing else" 2 termios say --stop hello
check "say --stop" 0 termios say --stop
check "haptic -d refuses 0 ms" 2 termios haptic -d 0
check "haptic -d refuses more than 5000 ms" 2 termios haptic --duration 5001
check "haptic -d refuses a notification pattern" 2 termios haptic -d 100 success
check "haptic help names --duration" 0 termios haptic -h
contains "haptic help has --duration" "--duration"
check "listen help names --partial" 0 termios listen -h
contains "listen help has --partial" "--partial"
check "camera --list" 0 termios camera --list
contains "camera --list prints cameras" '"cameras"'
if grep -q '"id"' "$WORK/out"; then
    contains "camera --list names the photo sizes" '"photo_sizes"'
else
    skip "camera --list names the photo sizes" "no camera here"
fi
check "camera --list takes nothing else" 2 termios camera --list -f
# camera.capture and contacts.list are off by default: a usage error is 2,
# a valid request is refused (5) before any camera, contact or iOS dialog.
check "camera --capture needs a file" 2 termios camera --capture
check "camera --capture takes -f or --device, not both" 2 termios camera --capture -f --device x photo.jpg
check "camera --capture is refused while camera.capture is off" 5 termios camera --capture photo.jpg
check "contacts --all takes nothing else" 2 termios contacts --all -m
check "contacts --all is refused while contacts.list is off" 5 termios contacts --all
# termios sms: the numbers are checked first; sms links are off unless
# listed in open.scheme.
check "sms needs -n" 2 termios sms hello
check "sms refuses a service code" 2 termios sms -n '*21#' hello
check "sms refuses more than ten numbers" 2 termios sms -n 1,2,3,4,5,6,7,8,9,10,11 hello
check "sms is refused while sms links are off" 5 termios sms -n 5550100 hello
# termios record: --status and --stop need no permission.
check "record --status" 0 termios record --status
contains "record --status says nothing records" '"recording":false'
check "record --stop with nothing recording" 0 termios record --stop
contains "record --stop says nothing stopped" '"stopped":false'
check "record --status takes nothing else" 2 termios record --status x.m4a
check "record refuses a rate out of range" 2 termios record --rate 100 x.m4a
check "record refuses a bitrate for WAV" 2 termios record --bitrate 64 x.wav
check "record refuses three channels" 2 termios record --channels 3 x.m4a
check "toast help names -g" 0 termios toast -h
contains "toast help has -g" "-g WHERE"
check "notify help names --tap and --image" 0 termios notify -h
contains "notify help has --tap" "--tap"
contains "notify help has --image" "--image FILE"
check "location help" 0 termios location -h
contains "location help names the fields" 'altitude'
# The location permission is off by default: refused (5) before the
# arguments are read; where it is on, a usage error is 2.
termios location --last --watch > "$WORK/out" 2> "$WORK/err"
status=$?
case $status in
5) pass "location is refused while its permission is off" ;;
2) pass "location refuses --last with --watch" ;;
*) fail "location refuses --last with --watch" "status $status" ;;
esac
check "preview needs a URL" 2 termios preview
check "web without a session" 1 termios web --session no-such-session text
check "open refuses a path" 2 termios open /not-a-url
check "serve rejects port 0" 2 termios serve -p 0
check "clipboard needs get or set" 2 termios clipboard
check "files rejects an unknown option" 2 termios files --no-such-option
check "mounts remove needs a name" 2 termios mounts remove
check "export needs a file" 2 termios export
check "quicklook needs a file" 2 termios quicklook
check "info lists features" 0 termios info
contains "info features name clipboard" '"clipboard":\["get"'
check "facts exits 0" 0 termios facts
contains "facts has the signature" '"signature"'
check "selftest help reaches the script" 0 termios selftest -h
contains "selftest help names the report" 'termios-selftest-RUN.json' 
NO_OFFLOAD=1 termios version >/dev/null 2>&1
if [ $? -eq 127 ]; then pass "NO_OFFLOAD=1 reaches the placeholder"; else fail "NO_OFFLOAD=1 reaches the placeholder"; fi

# --- Web driver against a local server ---
cat > "$WORK/index.html" <<'HTML'
<!doctype html>
<title>Termios test page</title>
<h1>Test page</h1>
<form id="f"><input name="name" id="name"> <select id="color"><option>red</option><option>blue</option></select>
<button id="go">Greet</button></form>
<p id="out"></p>
<script>
f.onsubmit = function (e) {
    e.preventDefault();
    out.textContent = 'Hello, ' + f.name.value + ' in ' + color.value;
    console.log('greeted', f.name.value);
    fetch('/index.html').then(function (r) { console.log('fetched', r.status); });
};
</script>
HTML

server=""
cleanup() {
    termios web --session t close > /dev/null 2>&1
    termios web --session p close > /dev/null 2>&1
    [ -n "$server" ] && kill "$server" 2>/dev/null
}
trap 'cleanup; exit 130' INT TERM

# Polls until the server answers (up to 10 s), since a slow start would
# otherwise fail every web check.
wait_for_server() {
    tries=0
    while [ $tries -lt 20 ]; do
        if command -v wget > /dev/null 2>&1; then
            wget -q -O /dev/null "http://127.0.0.1:$PORT/index.html" 2>/dev/null && return 0
        elif grep -q '"url"' "$WORK/serve.out" 2>/dev/null; then
            return 0
        fi
        sleep 0.5 2>/dev/null || sleep 1
        tries=$((tries + 1))
    done
    return 1
}

termios serve -p "$PORT" "$WORK" > "$WORK/serve.out" 2>&1 &
server=$!
if ! wait_for_server; then
    kill "$server" 2>/dev/null
    server=""
fi
if [ -n "$server" ]; then
    pass "termios serve listens"
elif command -v python3 >/dev/null 2>&1; then
    python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1 &
    server=$!
elif busybox httpd --help >/dev/null 2>&1; then
    busybox httpd -f -p "127.0.0.1:$PORT" -h "$WORK" &
    server=$!
fi

if [ -z "$server" ]; then
    skip "web driver" "no server for the test page"
else
    wait_for_server || sleep 2
    URL="http://127.0.0.1:$PORT/index.html"
    check "web open" 0 termios web open --headless --session t "$URL"
    contains "web open reports the title" "Termios test page"
    check "web text of h1" 0 termios web --session t text h1
    contains "web text matches" "Test page"
    check "web query finds the input" 0 termios web --session t query '#name'
    contains "web query reports a reference" '"ref"'
    check "web fill" 0 termios web --session t fill '#name' Ada
    check "web select" 0 termios web --session t select '#color' blue
    check "web click by text" 0 termios web --session t click --text Greet
    check "web wait for text" 0 termios web --session t wait --text 'Hello, Ada in blue' -T 5
    check "web eval awaits" 0 termios web --session t eval 'Promise.resolve(6 * 7)'
    contains "web eval result" '"result":42'
    check "web missing element" 1 termios web --session t click '#no-such-element'
    contains "web missing element code" 'no-such-element'
    check "web snapshot" 0 termios web --session t snapshot page.png
    if [ -s page.png ]; then pass "web snapshot file exists"; else fail "web snapshot file exists"; fi
    check "web full-page snapshot" 0 termios web --session t snapshot full.png --full-page
    # A page taller than the largest surface: the snapshot must come back
    # scaled to at most 16,384 pixels high, and the view restored.
    termios web --session t eval 'document.body.style.height = "20000px"; 1' > /dev/null 2>&1
    check "web tall full-page snapshot" 0 termios web --session t snapshot tall.png --full-page
    height=$(sed -n 's/.*"height":\([0-9]*\).*/\1/p' "$WORK/out")
    if [ -n "$height" ] && [ "$height" -le 16384 ]; then pass "web tall snapshot is bounded ($height px)"
    else fail "web tall snapshot is bounded" "height ${height:-missing}"; fi
    check "web view restored after the snapshot" 0 termios web --session t eval 'innerHeight < 5000'
    contains "web view height is back" '"result":true'
    termios web --session t eval 'document.body.style.height = ""; 1' > /dev/null 2>&1
    check "web same-document goto finishes" 0 termios web --session t goto "$URL#part" -T 5
    termios web --session t eval 'history.pushState({}, "", "/pushed"); 1' > /dev/null 2>&1
    check "web back across pushState finishes" 0 termios web --session t back -T 5
    check "web query for a reference" 0 termios web --session t query h1
    ref=$(sed -n 's/.*"ref":\([0-9]*\).*/\1/p' "$WORK/out" | head -n 1)
    termios web --session t reload > /dev/null 2>&1
    check "web stale reference refused" 1 termios web --session t click "@$ref"
    contains "web stale reference code" 'stale-reference'
    check "web type" 0 termios web --session t type '#name' Bo
    check "web html" 0 termios web --session t html h1
    contains "web html has the heading" '<h1>'
    termios web --session t eval 'document.getElementById("name").addEventListener("keydown", e => e.preventDefault()); document.getElementById("name").focus(); 1' > /dev/null 2>&1
    check "web press Enter respects a cancelled keydown" 0 termios web --session t press Enter
    contains "web press reports the cancel" '"submitted":false'
    check "web eval of a dash expression" 0 termios web --session t eval '-1+2'
    contains "web dash expression result" '"result":1'
    check "web eval keeps strict mode" 1 termios web --session t eval '"use strict"; undeclaredName = 1;'
    check "web eval keeps the last value" 0 termios web --session t eval 'var last = 5; last'
    contains "web eval last value" '"result":5'
    check "web confirm behind the terminal" 0 termios web --session t eval 'confirm("Go on?")'
    contains "web confirm is answered with yes" '"result":true'
    check "web prompt behind the terminal" 0 termios web --session t eval 'prompt("Name?", "Ada")'
    contains "web prompt is answered with its default text" '"result":"Ada"'
    check "web alert behind the terminal" 0 termios web --session t eval 'alert("Done"); 7'
    contains "web alert is dismissed" '"result":7'
    check "web eval runs once" 1 termios web --session t eval '(window.n = (window.n || 0) + 1, JSON.parse("{"))'
    check "web eval counter" 0 termios web --session t eval 'window.n'
    contains "web eval ran the script once" '"result":1'
    check "web console since" 0 termios web --session t console --since 1
    check "web viewport" 0 termios web --session t viewport 800x600
    check "web viewport too large refused" 2 termios web --session t viewport 4096x4096
    check "web bad session name refused" 2 termios web --session 'bad name' text
    check "web wait idle" 0 termios web --session t wait --idle -T 10
    # The logs are those of the page shown now, which was reloaded above.
    termios web --session t click --text Greet > /dev/null 2>&1
    termios web --session t wait --idle -T 10 > /dev/null 2>&1
    check "web console" 0 termios web --session t console
    contains "web console has the log" 'greeted'
    check "web network" 0 termios web --session t network
    contains "web network has the fetch" '"fetch"'
    check "web storage" 0 termios web --session t storage
    termios web --session t eval 'document.cookie = "kept=1"; 1' > /dev/null 2>&1
    check "web cookies" 0 termios web --session t cookies
    contains "web cookies lists the page's own" '"kept"'
    # The same server under another name is another host.
    if termios web --session t goto "http://localhost:$PORT/index.html" > /dev/null 2>&1; then
        check "web cookies of another host" 0 termios web --session t cookies
        if grep -q '"kept"' "$WORK/out"; then fail "web cookies are the shown page's"; else pass "web cookies are the shown page's"; fi
        check "web network of another host" 0 termios web --session t network
        if grep -q '127\.0\.0\.1' "$WORK/out"; then fail "web network is the shown page's"; else pass "web network is the shown page's"; fi
        termios web --session t goto "$URL" > /dev/null 2>&1
    else
        skip "web cookies and network of another host" "no page at localhost"
    fi
    check "web cookies clear" 0 termios web --session t cookies --clear
    if grep -q '"kept"' "$WORK/out"; then fail "web cookies cleared"; else pass "web cookies cleared"; fi
    check "web reload" 0 termios web --session t reload
    check "web sessions" 0 termios web sessions
    contains "web sessions lists t" '"t"'
    check "web http error" 1 termios web --session t goto "http://127.0.0.1:$PORT/no-such-page"
    contains "web http error code" 'http-error'
    check "web open a second session" 0 termios web open --headless --session u "$URL"
    check "web close --all without a default session" 0 termios web --session t close --all
    contains "web close --all closed them" '"count":2' 
    check "preview with script and snapshot" 0 termios preview -e 'document.title' -s preview.png "$URL"
    contains "preview result" 'Termios test page'
    termios ocr page.png > "$WORK/out" 2> "$WORK/err"
    status=$?
    if [ "$status" -ne 0 ] && grep -qi 'vision\|request\|not available' "$WORK/err"; then
        skip "termios ocr on the snapshot" "recognition unavailable here"
    elif [ "$status" -eq 0 ]; then
        pass "termios ocr on the snapshot"
        contains "ocr reads the heading" 'Test page'
        if grep -q '^{' "$WORK/out"; then fail "ocr prints plain text by default"; else pass "ocr prints plain text by default"; fi
        check "ocr --json" 0 termios ocr --json page.png
        contains "ocr --json has lines with boxes" '"box"'
        contains "ocr --json has confidence" '"confidence"'
        termios ocr - < page.png > "$WORK/out" 2> "$WORK/err"
        status=$?
        if [ "$status" -eq 0 ]; then pass "ocr reads stdin"; else fail "ocr reads stdin" "status $status"; fi
        contains "ocr from stdin reads the heading" 'Test page'
        check "ocr --fast --lang en-US" 0 termios ocr --fast --lang en-US page.png
        contains "ocr --fast reads the heading" 'Test'
        check "ocr refuses an unknown language" 2 termios ocr --lang xx-NOTALANGUAGE page.png
    else
        fail "termios ocr on the snapshot" "status $status"
    fi
    check "download from the local server" 0 termios download -o downloaded.html "$URL"
    if cmp -s downloaded.html index.html; then pass "download is byte-identical"; else fail "download is byte-identical"; fi
    check "download keeps an existing file" 2 termios download "$URL"
    printf 'not a zip' > broken.ipa
    check "install-ipa refuses a malformed package" 2 termios install-ipa broken.ipa
    kill "$server" 2>/dev/null
    server=""
fi

echo "$passed passed, $failed failed, $skipped skipped"
[ "$failed" -eq 0 ]
