#!/bin/sh
# Guest-side checks for the termios command, run inside TermiOS (for example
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
contains "version names TermiOS" "TermiOS"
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
check "share of a missing file exits 2" 2 termios share no-such-file
check "ocr of a missing file exits 2" 2 termios ocr no-such-image.png
check "secret rejects a bad name" 2 termios secret get 'bad name'
check "say rejects empty text" 2 termios say "   "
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
NO_OFFLOAD=1 termios help >/dev/null 2>&1
if [ $? -eq 127 ]; then pass "NO_OFFLOAD=1 reaches the placeholder"; else fail "NO_OFFLOAD=1 reaches the placeholder"; fi

# --- Web driver against a local server ---
cat > "$WORK/index.html" <<'HTML'
<!doctype html>
<title>TermiOS test page</title>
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
termios serve -p "$PORT" "$WORK" > "$WORK/serve.out" 2>&1 &
server=$!
sleep 1
if ! grep -q '"url"' "$WORK/serve.out"; then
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
    sleep 1
    URL="http://127.0.0.1:$PORT/index.html"
    check "web open" 0 termios web open --headless --session t "$URL"
    contains "web open reports the title" "TermiOS test page"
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
    check "web wait idle" 0 termios web --session t wait --idle -T 10
    check "web console" 0 termios web --session t console
    contains "web console has the log" 'greeted'
    check "web network" 0 termios web --session t network
    contains "web network has the fetch" '"fetch"'
    check "web storage" 0 termios web --session t storage
    check "web cookies" 0 termios web --session t cookies
    check "web reload" 0 termios web --session t reload
    check "web sessions" 0 termios web sessions
    contains "web sessions lists t" '"t"'
    check "web http error" 1 termios web --session t goto "http://127.0.0.1:$PORT/no-such-page"
    contains "web http error code" 'http-error'
    check "web close" 0 termios web --session t close
    check "preview with script and snapshot" 0 termios preview -e 'document.title' -s preview.png "$URL"
    contains "preview result" 'TermiOS test page'
    check "termios ocr on the snapshot" 0 termios ocr page.png
    contains "ocr reads the heading" 'Test page'
    kill "$server" 2>/dev/null
fi

echo "$passed passed, $failed failed, $skipped skipped"
[ "$failed" -eq 0 ]
