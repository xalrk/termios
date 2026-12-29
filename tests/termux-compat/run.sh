#!/bin/sh
# Checks the Termux:API compatibility commands (app/termux-compat.sh) against
# the stub termios in tests/selftest-script/bin: for each command, the exact
# termios invocation it makes and its exit status. JSON output is saved to
# OUT/json/NAME.json for check_json.py.
#
#   sh tests/termux-compat/run.sh OUT

OUT=${1:?usage: run.sh OUT}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
COMPAT=$ROOT/app/termux-compat.sh
export PATH="$ROOT/tests/selftest-script/bin:$PATH"
export STUB_STATE=${TMPDIR:-/tmp}/termux-stub
export HOME=${TMPDIR:-/tmp}/termux-home
rm -rf "$STUB_STATE" "$HOME"
mkdir -p "$STUB_STATE" "$HOME" "$OUT/json"
cd "$HOME" || exit 1
passed=0
failed=0

# t NAME STATUS EXPECTED-CALL COMMAND [ARGUMENT...]: runs termux-COMMAND and
# compares its exit status and the last termios call ("-" for none).
t() {
    label=$1 want=$2 call=$3
    shift 3
    : > "$STUB_STATE/calls"
    sh "$COMPAT" "$@" > "$OUT/json/$label.out" 2> "$OUT/json/$label.err" < "${STDIN:-/dev/null}"
    got=$?
    last=$(tail -n 1 "$STUB_STATE/calls")
    [ -n "$last" ] || last=-
    # An expected call ending in "*]" matches by prefix.
    case $call in
    *'*]') prefix=${call%\*]}; [ "${last#"$prefix"}" != "$last" ] && call=$last ;;
    esac
    if [ "$got" -ne "$want" ]; then
        echo "FAIL $label: status $got, expected $want ($(head -c 200 "$OUT/json/$label.err"))"
        failed=$((failed + 1))
    elif [ "$last" != "$call" ]; then
        echo "FAIL $label: called '$last', expected '$call'"
        failed=$((failed + 1))
    else
        echo "PASS $label"
        passed=$((passed + 1))
    fi
}

t notification 0 'termios [notify] [-t] [Build] [--] [done]' notification -t Build -c done --priority high -i 7
STDIN=$HOME/content
echo 'from stdin' > "$STDIN"
t notification-stdin 0 'termios [notify] [--] [from stdin]' notification
STDIN=
t notification-remove 1 'termios [info]' notification-remove 7
export STUB_NOTIFY_V2=1
t notification-v2 0 'termios [notify] [--sound] [none] [-t] [Build] [--id] [7] [--level] [passive] [--] [done]' \
    notification -t Build -c done -i 7 --priority low --ongoing
t notification-remove-v2 0 'termios [notify] [--remove] [7]' notification-remove 7
t notification-odd-id 0 'termios [notify] [--sound] [none] [--id] [build_1] [--] [x]' notification -c x -i 'build 1'
t notification-remove-odd-id 0 'termios [notify] [--remove] [build_1]' notification-remove 'build 1' 
t notification-buttons 0 'termios [*]' notification -c 'Deploy?' --button1 Yes --button1-action "touch $HOME/pressed" \
    --button2 No
sleep 1
if [ -f "$HOME/pressed" ]; then echo "PASS notification button runs its action"; passed=$((passed + 1))
else echo "FAIL notification button runs its action"; failed=$((failed + 1)); fi
# --action: a question answered by a tap (--tap), which the stub answers; the
# action itself never reaches termios.
t notification-action 0 'termios [*]' notification -c Hi -i 9 --action "touch $HOME/tapped"
sleep 1
if grep -qxF 'termios [notify] [--ask] [Hi] [--sound] [none] [--id] [9] [--tap] [--wait] [86400]' "$STUB_STATE/calls"
then echo "PASS notification --action asks with --tap"; passed=$((passed + 1))
else echo "FAIL notification --action asks with --tap: $(tail -n 1 "$STUB_STATE/calls")"; failed=$((failed + 1)); fi
if [ -f "$HOME/tapped" ]; then echo "PASS notification tap runs its action"; passed=$((passed + 1))
else echo "FAIL notification tap runs its action"; failed=$((failed + 1)); fi
if ! grep -q tapped "$STUB_STATE/calls"; then echo "PASS the action stays in the shell"; passed=$((passed + 1))
else echo "FAIL the action stays in the shell"; failed=$((failed + 1)); fi
t notification-image 0 'termios [notify] [--sound] [none] [--image] [pic.png] [--] [x]' notification -c x --image-path pic.png
unset STUB_NOTIFY_V2
t wake-lock 0 'termios [keepalive] [on]' wake-lock
t wake-unlock 0 'termios [keepalive] [off]' wake-unlock
mkdir -p "$HOME/wake-bin"
printf '#!/bin/sh\necho termios-wake-lock >> "%s/calls"\n' "$STUB_STATE" > "$HOME/wake-bin/termios-wake-lock"
chmod +x "$HOME/wake-bin/termios-wake-lock"
PATH="$HOME/wake-bin:$PATH" t wake-lock-shipped 0 'termios-wake-lock' wake-lock
t toast 0 'termios [toast] [-g] [top] [--] [hello]' toast -g top hello
t toast-options 0 'termios [toast] [-g] [middle] [-s] [-b] [#80ff0000] [-c] [white] [--] [hi there]' \
    toast -s -b '#80ff0000' -c white -g sideways hi there
STUB_BACKGROUND=1 t toast-background 0 'termios [toast] [-g] [middle] [--] [later]' toast later
if [ "$(cat "$OUT/json/toast-background.err")" = later ]; then echo "PASS toast in the background is a line on stderr"
    passed=$((passed + 1))
else echo "FAIL toast in the background is a line on stderr: $(head -c 200 "$OUT/json/toast-background.err")"
    failed=$((failed + 1)); fi
t open-url 0 'termios [open] [--] [https://example.com/]' open-url https://example.com/
t open-scheme 0 'termios [open] [-a] [--] [mailto:a@example.com]' open mailto:a@example.com
echo hi > "$HOME/note.txt"
t open-file 0 'termios [open-in] [--] [note.txt]' open note.txt
t open-send 0 'termios [share] [--] [note.txt]' open --send note.txt
t open-missing 1 - open no-such-file
t share 0 'termios [open-in] [--] [note.txt]' share -t Title note.txt
t share-send 0 'termios [share] [-t] [Title] [--] [note.txt]' share -a send -t Title note.txt
STDIN=$HOME/content
t share-stdin 0 'termios [share] [--]' share
STDIN=
t share-view 0 'termios [open-in] [--] [note.txt]' share -a view note.txt
t dialog-list 0 - dialog -l
t dialog-confirm 0 'termios [dialog] [confirm] [--] [Proceed?]' dialog confirm -t Proceed?
t dialog-text 0 'termios [dialog] [input] [--] [Name]' dialog -t Name
STUB_ANSWER=b t dialog-radio 0 'termios [dialog] [choose] [--] [Pick] [a] [b] [c]' dialog radio -t Pick -v a,b,c
t dialog-date 0 'termios [dialog] [date] [--] [When]' dialog date -t When
t dialog-date-format 0 'termios [dialog] [date] [--] [When]' dialog date -t When -d "dd/MM/yyyy EEEE"
t dialog-time 0 'termios [dialog] [time] [--] [Alarm]' dialog time -t Alarm
t dialog-counter 0 'termios [dialog] [counter] [-r] [1,10] [-d] [3] [--] [How many]' dialog counter -t 'How many' -r 1,10,3
t dialog-counter-default 0 'termios [dialog] [counter] [--] [Input]' dialog counter
t dialog-counter-bad 1 - dialog counter -r 1,2
STUB_ANSWER="$(printf 'a\nc')" t dialog-checkbox 0 'termios [dialog] [checkbox] [--] [Pick] [a] [b] [c]' \
    dialog checkbox -t Pick -v a,b,c
STUB_ANSWER='' t dialog-checkbox-none 0 'termios [dialog] [checkbox] [--] [Pick] [a] [b]' dialog checkbox -t Pick -v a,b
t dialog-speech 0 'termios [listen]' dialog speech
t battery-status 0 'termios [info]' battery-status
t brightness 0 'termios [brightness] [0.502]' brightness 128
t brightness-auto 1 - brightness auto
t vibrate 0 'termios [haptic] [-d] [500] [heavy]' vibrate -d 500 -f
t vibrate-default 0 'termios [haptic] [-d] [1000] [heavy]' vibrate
t vibrate-long 0 'termios [haptic] [-d] [5000] [heavy]' vibrate -d 60000
t vibrate-bad 1 - vibrate -d soon
t torch 0 'termios [torch] [on]' torch on
t torch-bad 1 - torch maybe
t tts-engines 0 - tts-engines
t tts-speak 0 'termios [say] [-r] [0.75] [-p] [1.00] [-l] [en-GB] [--] [hello there]' tts-speak -l en -n GB -r 1.5 hello there
t tts-speak-pitch 0 'termios [say] [-r] [0.50] [-p] [2.00] [--] [hi]' tts-speak -p 3 -e x -v y -s z hi
t speech-to-text 0 'termios [listen] [--partial]' speech-to-text
t location 0 'termios [location]' location -p gps
t location-last 0 'termios [location] [--last]' location -r last
t location-updates 0 'termios [location] [--watch]' location -r updates
t location-bad-request 1 - location -r sometimes
t sensor-list 0 - sensor -l
t sensor 0 'termios [sensor]' sensor -s Accelerometer,Gyroscope,Proximity -n 1
t sensor-new 0 'termios [sensor] [-s]' sensor -s 'gravity,linear,ROTATION,step' -n 1
t sensor-shortest 0 'termios [sensor]' sensor -s acc -n 1
t sensor-all 0 'termios [sensor] [-p] [-s]' sensor -a -n 1
t sensor-bad-count 1 - sensor -s acc -n x
t camera-photo 0 'termios [camera] [--] [shot.jpg]' camera-photo -c 0 shot.jpg
t camera-photo-front 0 'termios [camera] [-f] [--] [selfie.jpg]' camera-photo -c 1 selfie.jpg
t camera-photo-other 0 'termios [camera] [--] [shot.jpg]' camera-photo -c 2 shot.jpg
STUB_CAPTURE=session t camera-photo-capture 0 'termios [camera] [--capture] [--device] [b0] [--] [shot.jpg]' \
    camera-photo shot.jpg
STUB_CAPTURE=always t camera-photo-capture-front 0 'termios [camera] [--capture] [--device] [f0] [--] [selfie.jpg]' \
    camera-photo -c 1 selfie.jpg
STUB_CAPTURE=always t camera-photo-capture-third 0 'termios [camera] [--capture] [--device] [b2] [--] [wide.jpg]' \
    camera-photo -c 2 wide.jpg
STUB_CAPTURE=always t camera-photo-capture-none 1 'termios [camera] [--list]' camera-photo -c 3 none.jpg
t camera-photo-bad-id 1 - camera-photo -c back shot.jpg
t camera-info 0 'termios [camera] [--list]' camera-info
printf 'echo hi\n' > "$HOME/job.sh"
t job-periodic 0 "termios [job] [schedule] [add] [termux-job-7] [--every] [900] [--replace] [--] [/bin/sh] [$HOME/job.sh]" \
    job-scheduler -s "$HOME/job.sh" --job-id 7 --period-ms 900000 --network any --charging false
t job-periodic-short 0 "termios [job] [schedule] [add] [termux-job-0] [--every] [60] [--replace] [--] [/bin/sh] [$HOME/job.sh]" \
    job-scheduler --script "$HOME/job.sh" --period-ms 1500
chmod +x "$HOME/job.sh"
t job-once 0 "termios [job] [add] [--id] [termux-job-2-*]" job-scheduler -s "$HOME/job.sh" --job-id 2
t job-missing 1 - job-scheduler -s "$HOME/no-such.sh"
t job-bad-id 1 - job-scheduler -s "$HOME/job.sh" --job-id x
t job-empty-id 1 - job-scheduler -s "$HOME/job.sh" --job-id ''
t job-zero-id 0 "termios [job] [add] [--id] [termux-job-8-*]" job-scheduler -s "$HOME/job.sh" --job-id 008
t job-zero-period 0 "termios [job] [schedule] [add] [termux-job-8] [--every] [90] [--replace] [--] [$HOME/job.sh]" \
    job-scheduler -s "$HOME/job.sh" --job-id 8 --period-ms 090000
t job-pending 0 'termios [job] [schedule] [list]' job-scheduler --pending
t job-cancel 0 'termios [job] [list] [--state] [submitted,queued,waiting]' job-scheduler --cancel --job-id 7
t job-cancel-none 1 'termios [job] [list] [--state] [submitted,queued,waiting]' job-scheduler --cancel --job-id 9
t job-cancel-all 0 'termios [job] [cancel] [termux-job-3-1765000000]' job-scheduler --cancel-all
t camera-info-args 1 - camera-info extra
t camera-photo-name 0 'termios [camera] [--] [shot]' camera-photo shot
t microphone-record 0 'termios [record] [--status]' microphone-record -f memo.m4a -l 5 -b 128 -r 48000 -c 2
if grep -qxF 'termios [record] [--banner] [-d] [5] [--bitrate] [128] [--rate] [48000] [--channels] [2] [--] [memo.m4a]' \
        "$STUB_STATE/calls" && grep -qxF 'Recording started: memo.m4a' "$OUT/json/microphone-record.out"
then echo "PASS microphone-record starts termios record with a banner"; passed=$((passed + 1))
else echo "FAIL microphone-record starts termios record with a banner: $(head -c 200 "$OUT/json/microphone-record.out")"
    failed=$((failed + 1)); fi
t microphone-info 0 'termios [record] [--status]' microphone-record -i
t microphone-again 0 'termios [record] [--status]' microphone-record -d
t microphone-quit 0 'termios [record] [--stop]' microphone-record -q
t microphone-quit-none 0 'termios [record] [--status]' microphone-record -q
t microphone-info-none 0 'termios [record] [--status]' microphone-record -i
t microphone-opus 1 'termios [record] [--status]' microphone-record -f x.opus -e opus
t microphone-usage 1 - microphone-record
for check in "microphone-info:{\"isRecording\":true,\"outputFile\":\"memo.m4a\"}" \
        "microphone-again:Recording already in progress!" "microphone-quit:Recording finished: memo.m4a" \
        "microphone-quit-none:No recording to stop" "microphone-info-none:{\"isRecording\":false}"; do
    label=${check%%:*} text=${check#*:}
    if [ "$(cat "$OUT/json/$label.out")" = "$text" ]; then echo "PASS $label prints $text"; passed=$((passed + 1))
    else echo "FAIL $label prints $text: $(head -c 200 "$OUT/json/$label.out")"; failed=$((failed + 1)); fi
done
t download 0 'termios [download] [-o] [./file.tar.gz] [--] [https://example.com/file.tar.gz?x=1]' \
    download https://example.com/file.tar.gz?x=1
t download-path 0 'termios [download] [-o] [/tmp/f.bin] [--] [https://example.com/x]' download -p /tmp/f.bin https://example.com/x
t fingerprint 0 'termios [auth] [-b] [--] [Unlock]' fingerprint -t Unlock
t storage-get 0 "termios [files] [--to] [${TMPDIR:-/tmp}/termux-storage.*]" storage-get picked.pdf
t storage-get-dash 0 "termios [files] [--to] [${TMPDIR:-/tmp}/termux-storage.*]" storage-get -picked.pdf
mkdir -p "$HOME/folder"
t storage-get-directory 1 - storage-get "$HOME/folder"
t setup-storage 1 'termios [help]' setup-storage
t info 0 'termios [info]' info
t reload-settings 0 - reload-settings
t change-repo 0 - change-repo
t api-start 0 - api-start
t api-stop 0 - api-stop
t audio-info 0 'termios [audio]' audio-info
t volume 0 'termios [audio]' volume
t volume-set 1 - volume music 5
for stub in wifi-connectioninfo wifi-scaninfo telephony-call telephony-cellinfo telephony-deviceinfo sms-list \
        sms-send call-log nfc usb wallpaper notification-channel notification-list keystore media-scan; do
    t "$stub" 1 - "$stub"
done
t sms-send-text 0 'termios [sms] [-n] [+1 555-123-4567,555 0100] [--] [hello there]' \
    sms-send -n '+1 555-123-4567,555 0100' -s 1 hello there
STDIN=$HOME/content
t sms-send-stdin 0 'termios [sms] [-n] [5550100] [--] [from stdin]' sms-send -n 5550100
STDIN=
t contact-list 0 'termios [contacts] [--all]' contact-list
t contact-list-args 1 - contact-list -x
t telephony-call-number 0 'termios [open] [-a] [--] [tel:+15551234567]' telephony-call '+1 555-123-4567'
t telephony-call-codes 1 - telephony-call '*21#'
if [ "$(cat "$OUT/json/telephony-call-codes.err")" = 'termux-telephony-call: iOS does not dial service codes from a link' ]
then echo "PASS telephony-call-codes says why"; passed=$((passed + 1))
else echo "FAIL telephony-call-codes says why: $(head -c 200 "$OUT/json/telephony-call-codes.err")"; failed=$((failed + 1)); fi
t telephony-call-text 1 - telephony-call '555; reboot'
t telephony-call-inner-plus 1 - telephony-call '12+3'
t telephony-call-no-digits 1 - telephony-call '+ -'
t telephony-call-long 1 - telephony-call 123456789012345678901234567890123
# termux-saf-*: paths under the folder the stub reports as mounted, never
# outside it through a symbolic link or '..'.
export STUB_MOUNT="$HOME/mnt/Docs"
mkdir -p "$STUB_MOUNT/sub" "$HOME/outside"
printf 'hello' > "$STUB_MOUNT/note.txt"
printf 'secret' > "$HOME/outside/secret.txt"
ln -s "$HOME/outside" "$STUB_MOUNT/escape"
ln -s note.txt "$STUB_MOUNT/link.txt"
mounts='termios [mounts] [list]'
t saf-dirs 0 "$mounts" saf-dirs
t saf-ls 0 "$mounts" saf-ls "$STUB_MOUNT"
t saf-stat 0 "$mounts" saf-stat "$STUB_MOUNT/sub/../note.txt"
t saf-read 0 "$mounts" saf-read "$STUB_MOUNT/link.txt"
t saf-read-link-out 1 "$mounts" saf-read "$STUB_MOUNT/escape/secret.txt"
t saf-read-dotdot 1 "$mounts" saf-read "$STUB_MOUNT/../../outside/secret.txt"
t saf-read-uri 1 "$mounts" saf-read content://com.android.externalstorage.documents/document/x
t saf-read-folder 1 "$mounts" saf-read "$STUB_MOUNT/sub"
STDIN=$HOME/content
t saf-write 0 "$mounts" saf-write "$STUB_MOUNT/note.txt"
t saf-write-missing 1 "$mounts" saf-write "$STUB_MOUNT/new.txt"
t saf-write-out 1 "$mounts" saf-write "$STUB_MOUNT/escape/secret.txt"
STDIN=
t saf-create 0 "$mounts" saf-create -t text/plain "$STUB_MOUNT" new.txt
t saf-create-again 0 "$mounts" saf-create "$STUB_MOUNT" new.txt
t saf-create-bad-name 1 "$mounts" saf-create "$STUB_MOUNT" ../new.txt
t saf-create-out 1 "$mounts" saf-create "$STUB_MOUNT/escape" new.txt
t saf-mkdir 0 "$mounts" saf-mkdir "$STUB_MOUNT/sub" inner
t saf-rm 0 "$mounts" saf-rm "$STUB_MOUNT/new (1).txt"
t saf-rm-missing 2 "$mounts" saf-rm "$STUB_MOUNT/no-such-file"
t saf-rm-out 2 "$mounts" saf-rm "$STUB_MOUNT/escape/secret.txt"
t saf-rm-mount 1 "$mounts" saf-rm "$STUB_MOUNT"
t saf-managedir 1 - saf-managedir
# termux-saf-rm removes a symbolic link as a link, never what it points to,
# and no mounted folder, also one mounted inside another.
mkdir -p "$STUB_MOUNT/keep/inside" "$STUB_MOUNT/keep/inner"
printf 'kept' > "$STUB_MOUNT/keep/inside/file.txt"
printf 'inner' > "$STUB_MOUNT/keep/inner/file.txt"
ln -s note.txt "$STUB_MOUNT/file-link"
ln -s keep "$STUB_MOUNT/folder-link"
ln -s "$STUB_MOUNT" "$STUB_MOUNT/sub/root-link"
t saf-rm-file-link 0 "$mounts" saf-rm "$STUB_MOUNT/file-link"
t saf-rm-folder-link 0 "$mounts" saf-rm "$STUB_MOUNT/folder-link"
t saf-rm-root-link 0 "$mounts" saf-rm "$STUB_MOUNT/sub/root-link/"
t saf-rm-dot 1 "$mounts" saf-rm "$STUB_MOUNT/sub/."
t saf-rm-dotdot 1 "$mounts" saf-rm "$STUB_MOUNT/sub/.."
export STUB_INNER_MOUNT="$STUB_MOUNT/keep/inner"
t saf-rm-inner-mount 1 "$mounts" saf-rm "$STUB_INNER_MOUNT"
t saf-rm-inner-mount-dotted 1 "$mounts" saf-rm "$STUB_MOUNT/sub/../keep/inner"
unset STUB_INNER_MOUNT
if [ ! -e "$STUB_MOUNT/file-link" ] && [ ! -L "$STUB_MOUNT/file-link" ] && [ -f "$STUB_MOUNT/note.txt" ]
then echo "PASS saf-rm on a link to a file leaves the file"; passed=$((passed + 1))
else echo "FAIL saf-rm on a link to a file leaves the file"; failed=$((failed + 1)); fi
if [ ! -L "$STUB_MOUNT/folder-link" ] && [ "$(cat "$STUB_MOUNT/keep/inside/file.txt")" = kept ]
then echo "PASS saf-rm on a link to a folder leaves the folder and its contents"; passed=$((passed + 1))
else echo "FAIL saf-rm on a link to a folder leaves the folder and its contents"; failed=$((failed + 1)); fi
if [ ! -L "$STUB_MOUNT/sub/root-link" ] && [ -d "$STUB_MOUNT/sub" ] && [ -f "$STUB_MOUNT/note.txt" ]
then echo "PASS saf-rm on a link to a mounted folder removes the link"; passed=$((passed + 1))
else echo "FAIL saf-rm on a link to a mounted folder removes the link"; failed=$((failed + 1)); fi
if [ "$(cat "$STUB_MOUNT/keep/inner/file.txt")" = inner ]
then echo "PASS saf-rm leaves a folder mounted inside another"; passed=$((passed + 1))
else echo "FAIL saf-rm leaves a folder mounted inside another"; failed=$((failed + 1)); fi
# Names with control characters are listed with \u escapes, never raw; a name
# taken by a FIFO or a link is never opened by termux-saf-create.
mkdir -p "$STUB_MOUNT/odd" "$STUB_MOUNT/made"
printf 'x' > "$STUB_MOUNT/odd/$(printf 'a\033[31mb\001c')"
t saf-ls-control 0 "$mounts" saf-ls "$STUB_MOUNT/odd"
if grep -qF '\u001b[31mb\u0001c' "$OUT/json/saf-ls-control.out" && ! grep -q "$(printf '\033')" "$OUT/json/saf-ls-control.out"
then echo "PASS saf-ls escapes control characters"; passed=$((passed + 1))
else echo "FAIL saf-ls escapes control characters: $(head -c 200 "$OUT/json/saf-ls-control.out")"; failed=$((failed + 1)); fi
ln -s "$HOME/outside/made.txt" "$STUB_MOUNT/made/link.txt"
t saf-create-link 0 "$mounts" saf-create "$STUB_MOUNT/made" link.txt
mkfifo "$STUB_MOUNT/made/pipe.txt"
rm -f "$HOME/fifo-status"
{ sh "$COMPAT" saf-create "$STUB_MOUNT/made" pipe.txt > "$OUT/json/saf-create-fifo.out" 2>&1 < /dev/null
  echo $? > "$HOME/fifo-status"; } &
waited=0
while [ ! -s "$HOME/fifo-status" ] && [ "$waited" -lt 10 ]; do sleep 1; waited=$((waited + 1)); done
# A writer blocked on the FIFO goes on once it is opened for reading.
[ -s "$HOME/fifo-status" ] || : <> "$STUB_MOUNT/made/pipe.txt"
wait $!
if [ "$(cat "$HOME/fifo-status")" = 0 ] && [ "$(cat "$OUT/json/saf-create-fifo.out")" = "$STUB_MOUNT/made/pipe (1).txt" ] &&
        [ "$waited" -lt 10 ] && [ -p "$STUB_MOUNT/made/pipe.txt" ] && [ -f "$STUB_MOUNT/made/pipe (1).txt" ]
then echo "PASS saf-create on a name taken by a FIFO"; passed=$((passed + 1))
else echo "FAIL saf-create on a name taken by a FIFO: $(head -c 200 "$OUT/json/saf-create-fifo.out")"; failed=$((failed + 1)); fi
if [ "$(cat "$OUT/json/saf-create-link.out")" = "$STUB_MOUNT/made/link (1).txt" ] && [ ! -e "$HOME/outside/made.txt" ]
then echo "PASS saf-create on a name taken by a link"; passed=$((passed + 1))
else echo "FAIL saf-create on a name taken by a link: $(head -c 200 "$OUT/json/saf-create-link.out")"; failed=$((failed + 1)); fi
unset STUB_MOUNT
for check in "saf-read:hello" "saf-create:$HOME/mnt/Docs/new.txt" "saf-create-again:$HOME/mnt/Docs/new (1).txt" \
        "saf-mkdir:$HOME/mnt/Docs/sub/inner"; do
    label=${check%%:*} text=${check#*:}
    if [ "$(cat "$OUT/json/$label.out")" = "$text" ]; then echo "PASS $label prints $text"; passed=$((passed + 1))
    else echo "FAIL $label prints $text: $(head -c 200 "$OUT/json/$label.out")"; failed=$((failed + 1)); fi
done
if [ "$(cat "$HOME/mnt/Docs/note.txt")" = 'from stdin' ] && [ "$(cat "$HOME/outside/secret.txt")" = secret ] &&
        [ -d "$HOME/mnt/Docs/sub/inner" ] && [ ! -e "$HOME/mnt/Docs/new (1).txt" ] && [ -f "$HOME/mnt/Docs/new.txt" ]
then echo "PASS termux-saf-* change only what they name inside the mount"; passed=$((passed + 1))
else echo "FAIL termux-saf-* change only what they name inside the mount"; failed=$((failed + 1)); fi
printf 'ID3' > "$HOME/song.mp3"
t media-info-none 0 'termios [media] [info]' media-player info
t media-pause-none 0 'termios [media] [info]' media-player pause
t media-play 0 "termios [media] [play] [$HOME/song.mp3]" media-player play "$HOME/song.mp3"
t media-info 0 'termios [media] [info]' media-player info
t media-pause 0 'termios [media] [pause]' media-player pause
t media-play-resumes 0 'termios [media] [resume]' media-player play
t media-pause-again 0 'termios [media] [pause]' media-player pause
t media-resume 0 'termios [media] [resume]' media-player resume
t media-stop 0 'termios [media] [stop]' media-player stop
t media-play-missing 2 'termios [media] [play] [no-such.mp3]' media-player play no-such.mp3
t media-unknown 1 'termios [media] [info]' media-player shuffle
t media-help 0 - media-player
t pkg-help 0 - pkg help
t pkg-bad 1 - pkg frobnicate

# Every command of Termux:API's script set (termux-api-scripts.txt) has a
# launcher, as app/GuestCommands.m lists them, and run without arguments it
# exits 0, 1 or 2, never 127 (not found). check_json.py compares what each
# prints with its status in docs/TERMUX_COMPAT.md.
launchers() {  # ARRAY: the names in app/GuestCommands.m's "ARRAY[] = {...};"
    awk -v array="$1[] = {" 'index($0, array) { on = 1; next } on && /^};/ { exit } on' "$ROOT/app/GuestCommands.m" |
        tr ',' '\n' | sed -n 's/^ *"\([^"]*\)".*/\1/p'
}
compat=$(launchers termux_commands)
clipboard=$(launchers clipboard_commands)
mkdir -p "$OUT/all"
printf 'copied' > "$STUB_STATE/clipboard"
while read -r command _; do
    case $command in ''|'#'*) continue ;; esac
    if printf '%s\n' "$compat" | grep -qxF "${command#termux-}"; then
        set -- sh "$COMPAT" "${command#termux-}"
    elif printf '%s\n' "$clipboard" | grep -qxF "$command"; then
        set -- sh "$ROOT/app/termios-clipboard.sh" "$command"
    else
        echo "FAIL $command: no launcher in app/GuestCommands.m"; failed=$((failed + 1))
        continue
    fi
    "$@" > "$OUT/all/$command.out" 2> "$OUT/all/$command.err" < /dev/null
    status=$?
    echo "$status" > "$OUT/all/$command.status"
    case $status in
    0|1|2) echo "PASS $command answers (status $status)"; passed=$((passed + 1)) ;;
    *) echo "FAIL $command: status $status ($(head -c 200 "$OUT/all/$command.err"))"; failed=$((failed + 1)) ;;
    esac
done < "$HERE/termux-api-scripts.txt"

# storage-get moves the picked file into place, also to a name that starts
# with '-', and never into a directory.
if [ "$(cat "$HOME/picked.pdf" 2>/dev/null)" = picked ]; then echo "PASS storage-get wrote the file"; passed=$((passed + 1))
else echo "FAIL storage-get wrote the file"; failed=$((failed + 1)); fi
if [ "$(cat "$HOME/-picked.pdf" 2>/dev/null)" = picked ]; then echo "PASS storage-get to -NAME"; passed=$((passed + 1))
else echo "FAIL storage-get to -NAME"; failed=$((failed + 1)); fi
if [ -z "$(ls -A "$HOME/folder")" ]; then echo "PASS storage-get leaves a directory alone"; passed=$((passed + 1))
else echo "FAIL storage-get leaves a directory alone"; failed=$((failed + 1)); fi
# Two one-off jobs in the same second get different ids.
one=$(sh "$COMPAT" job-scheduler -s "$HOME/job.sh" --job-id 5 2>&1)
two=$(sh "$COMPAT" job-scheduler -s "$HOME/job.sh" --job-id 5 2>&1)
if [ "$one" != "$two" ]; then echo "PASS one-off job ids differ"; passed=$((passed + 1))
else echo "FAIL one-off job ids differ: $one"; failed=$((failed + 1)); fi
# termux-media-player answers in Termux's words.
for check in "media-info-none:No track currently!" "media-pause-none:No track to pause" \
        "media-play:Now Playing: song.mp3" "media-info:Status: Playing" "media-info:Current Position: 01:05 / 03:20" \
        "media-pause:Paused playback" "media-play-resumes:Resumed playback" "media-resume:Resumed playback" \
        "media-stop:Stopped playback" \
        "media-help:Usage: termux-media-player cmd [args]"; do
    label=${check%%:*} text=${check#*:}
    if grep -qF "$text" "$OUT/json/$label.out"; then echo "PASS $label says $text"; passed=$((passed + 1))
    else echo "FAIL $label says $text: $(head -c 200 "$OUT/json/$label.out")"; failed=$((failed + 1)); fi
done
# Impossible commands explain themselves on stderr.
if grep -q 'not possible on iOS' "$OUT/json/sms-list.err" && grep -q 'not provided in Termios' "$OUT/json/keystore.err"
then echo "PASS stubs explain"; passed=$((passed + 1))
else echo "FAIL stubs explain"; failed=$((failed + 1)); fi

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
