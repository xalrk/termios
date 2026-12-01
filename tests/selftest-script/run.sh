#!/bin/sh
# Runs app/termios-selftest.sh against the stub commands in bin/, the way a
# device run would go: an automatic run that the app "crashes" in the middle
# of (the stub probe kills the script), a --resume that finishes it, and a
# guided --interactive run whose dialogs the stub answers. Copies the report
# and the run's records to OUT for check_report.py.
#
#   sh tests/selftest-script/run.sh OUT

OUT=${1:?usage: run.sh OUT}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SCRIPT=$ROOT/app/termios-selftest.sh
export PATH="$HERE/bin:$PATH"
# Launchers for the Termux compatibility commands, as the app installs them.
COMPAT_BIN=${TMPDIR:-/tmp}/compat-bin
rm -rf "$COMPAT_BIN"
mkdir -p "$COMPAT_BIN"
for name in notification open share dialog battery-status location sensor camera-photo fingerprint info \
        tts-engines reload-settings sms-send torch pkg; do
    target=$COMPAT_BIN/termux-$name
    [ "$name" = pkg ] && target=$COMPAT_BIN/pkg
    printf '#!/bin/sh\nexec /bin/sh %s %s "$@"\n' "$ROOT/app/termux-compat.sh" "$name" > "$target"
    chmod +x "$target"
done
export PATH="$COMPAT_BIN:$PATH"
export HOME=${TMPDIR:-/tmp}/selftest-home
export STUB_STATE=${TMPDIR:-/tmp}/termios-stub
rm -rf "$HOME" "$STUB_STATE"
mkdir -p "$HOME" "$STUB_STATE" "$OUT"
# The stub's clipboard doubles as the clipboard device.
export TERMIOS_SELFTEST_CLIPBOARD=$STUB_STATE/clipboard
: > "$TERMIOS_SELFTEST_CLIPBOARD"
export TERMIOS_SELFTEST_HEARTBEAT=3
cd "$HOME" || exit 1

echo "== automatic run, ended by the stub probe"
STUB_CRASH=1 sh "$SCRIPT" > "$OUT/crash.log" 2>&1
echo "status $?" | tee "$OUT/crash.status"

echo "== --resume"
sh "$SCRIPT" --resume > "$OUT/resume.log" 2>&1
echo "status $?" | tee "$OUT/resume.status"

echo "== --interactive"
sh "$SCRIPT" --interactive > "$OUT/interactive.log" 2>&1
echo "status $?" | tee "$OUT/interactive.status"

run=$(cat "$HOME/.termios-selftest/latest")
cp "$HOME/termios-selftest-$run.json" "$OUT/report.json"
cp "$HOME/termios-selftest-$run.txt" "$OUT/report.txt"
cp "$HOME/.termios-selftest/$run.jsonl" "$OUT/records.jsonl"
cat "$OUT/report.txt"
