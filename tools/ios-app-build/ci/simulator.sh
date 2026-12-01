#!/usr/bin/env bash
# Install and launch simulator builds on a booted iOS simulator (macOS runner)
# and check what each app did: the process is still running after a wait, a
# screenshot is taken, and Documents/launch.txt (written by the app) holds
# the expected lines.
#
# Usage: simulator.sh BUILDS_DIR ORIGIN OUT
#   BUILDS_DIR has SAMPLE/simulator/Payload/SAMPLE.app for each sample.
#   ORIGIN is a label (guest or native) used in file names.
# Environment: SIM_UDID (booted simulator), SAMPLES, LINKER_SIGNED_ONLY=1 to
# first try Hello with only the ld64.lld ad-hoc signature.
set -uo pipefail

builds="$1"
origin="$2"
out="$3"
udid="${SIM_UDID:?set SIM_UDID}"
samples="${SAMPLES:-Hello Lists Shapes Controls Game TodoWeb}"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$out"
results="$out/results.tsv"
work="$(mktemp -d)"
failed=0
bundle=
label=

record() { printf '%s\t%s\n' "$1" "$2" >> "$results"; [ "$3" = ok ] || failed=1; }

marker_file() {
    local container
    container="$(xcrun simctl get_app_container "$udid" "$bundle" data 2>/dev/null || true)"
    [ -n "$container" ] && echo "$container/Documents/launch.txt"
}

# launch LABEL WAIT [arguments...]: launch, then wait WAIT seconds.
launch() {
    label="$origin-$1"
    local wait="$2"
    shift 2
    xcrun simctl terminate "$udid" "$bundle" > /dev/null 2>&1 || true
    if ! xcrun simctl launch "$udid" "$bundle" "$@" > "$out/$label-launch.txt" 2>&1; then
        cat "$out/$label-launch.txt"
        record "$label" "launch failed" fail
        return 1
    fi
    sleep "$wait"
}

save_marker() {
    local file
    file="$(marker_file)"
    if [ -n "$file" ] && [ -f "$file" ]; then
        cp "$file" "$out/$label-launch-marker.txt"
    else
        : > "$out/$label-launch-marker.txt"
    fi
}

running() {
    xcrun simctl spawn "$udid" launchctl list | awk -v b="UIKitApplication:$bundle" \
        'index($3, b) == 1 && $1 ~ /^[0-9]+$/ { found = 1 } END { exit !found }'
}

# expect TEXT...: wait up to 40 seconds for every text to appear in the
# app's launch file, then record the result, check that the app is still
# running and take a screenshot (unless SHOT=0).
expect() {
    local text tries=0 missing
    while :; do
        save_marker
        missing=0
        for text in "$@"; do
            grep -qF -- "$text" "$out/$label-launch-marker.txt" || missing=1
        done
        [ "$missing" = 0 ] || [ "$tries" -ge 40 ] && break
        tries=$((tries + 1))
        sleep 1
    done
    echo "--- $label (after ${tries} s)"
    cat "$out/$label-launch-marker.txt"
    for text in "$@"; do
        if grep -qF -- "$text" "$out/$label-launch-marker.txt"; then
            record "$label" "marker: $text" ok
        else
            record "$label" "marker missing: $text" fail
        fi
    done
    if running; then
        record "$label" "running" ok
    else
        record "$label" "not running" fail
        xcrun simctl spawn "$udid" log show --last 2m --style compact \
            --predicate "process == \"${bundle##*.}\"" > "$out/$label-log.txt" 2>&1 || true
    fi
    [ "${SHOT:-1}" = 1 ] && xcrun simctl io "$udid" screenshot "$out/$label.png" > /dev/null 2>&1
    return 0
}

install_app() {
    local sample="$1" sign="$2"
    local src="$builds/$sample/simulator/Payload/$sample.app"
    [ -d "$src" ] || { record "$origin-$sample" "no build" fail; return 1; }
    rm -rf "$work/$sample.app"
    cp -R "$src" "$work/$sample.app"
    chmod +x "$work/$sample.app/$sample"
    [ "$sign" = sign ] && codesign --force --sign - --timestamp=none "$work/$sample.app"
    bundle="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$work/$sample.app/Info.plist")"
    xcrun simctl terminate "$udid" "$bundle" > /dev/null 2>&1 || true
    xcrun simctl uninstall "$udid" "$bundle" > /dev/null 2>&1 || true
    xcrun simctl install "$udid" "$work/$sample.app" || { record "$origin-$sample" "install failed" fail; return 1; }
}

run_Hello() {
    launch Hello 2 && expect "label=Hello from Termios"
}

run_Lists() {
    launch Lists 2 && expect "launches=1" "rows=3"
    # NSUserDefaults must show two launches; the navigation controller opens
    # the second row, where the button sends its action twice.
    launch Lists-detail 2 -open-row 1 -tap 2 && expect "launches=2" "detail=2 badge=160x160" "taps=2"
}

run_Shapes() {
    launch Shapes 2 && expect "status=0" "report=3 shapes, total area 19.57, largest circle, rejected hexagon, static init 42"
}

run_Controls() {
    launch Controls 3 && expect "text=hello" \
        "controls=switch:1 slider:0.75 segment:2 stepper:3 picker:2 date:31536000" "timer=3" "animation=done" \
        "available16=yes symbol=ok" "style=light" "dynamic-type=ok"
    # Background the app: the lifecycle notification must arrive.
    xcrun simctl launch "$udid" com.apple.Preferences > /dev/null 2>&1 || true
    SHOT=0 expect "lifecycle=background"
    # Feed from a local server, then from the saved copy with the server gone.
    local feed="$work/feed"
    mkdir -p "$feed"
    printf '{"items": [%s, %s, %s]}\n' '{"title": "Built in the guest", "detail": "clang and ld64.lld"}' \
        '{"title": "Loaded with NSURLSession", "detail": "parsed by NSJSONSerialization"}' \
        '{"title": "Saved to Documents", "detail": "read back offline"}' > "$feed/feed.json"
    python3 -m http.server 8765 --bind 127.0.0.1 --directory "$feed" > "$work/http.log" 2>&1 &
    local server=$!
    sleep 1
    launch Controls-feed 2 -tab 1 -feed-url http://127.0.0.1:8765/feed.json && expect "feed=network items=3 saved=1"
    kill "$server" 2> /dev/null || true
    launch Controls-offline 2 -tab 1 && expect "feed=cache items=3"
    xcrun simctl ui "$udid" appearance dark > /dev/null 2>&1 || true
    launch Controls-alert-dark 2 -alert && expect "alert=shown" "style=dark"
    xcrun simctl ui "$udid" appearance light > /dev/null 2>&1 || true
}

run_Game() {
    launch Game 2 || return
    expect "frames="
    local frames
    frames="$(sed -n 's/^frames=\([0-9]*\).*/\1/p' "$out/$label-launch-marker.txt")"
    if [ -n "$frames" ] && [ "$frames" -ge 60 ]; then
        record "$label" "display link frames in 3 s: $frames" ok
    else
        record "$label" "display link frames in 3 s: ${frames:-none}" fail
    fi
}

run_TodoWeb() {
    launch TodoWeb 2 -webapp-test && expect "launches=1" "route=/about About" "modules=ok" "fetch=2" \
        "remote=blocked" "bridge=haptic light" "todos=3 title=Todo (3)"
    # Local storage must survive a relaunch.
    launch TodoWeb-relaunch 2 -webapp-test && expect "launches=2" "todos=4 title=Todo (4)"
}

: > "$results"
if [ "${LINKER_SIGNED_ONLY:-0}" = 1 ] && install_app Hello nosign; then
    echo "::group::$origin Hello with the linker signature only"
    codesign -dv "$work/Hello.app/Hello" 2>&1 || true
    launch Hello-linker-signed 2 && expect "label=Hello from Termios"
    echo "::endgroup::"
fi
for sample in $samples; do
    echo "::group::$origin $sample"
    install_app "$sample" sign && "run_$sample"
    xcrun simctl terminate "$udid" "$bundle" > /dev/null 2>&1 || true
    echo "::endgroup::"
done
for name in $samples; do
    cp "$HOME"/Library/Logs/DiagnosticReports/"$name"[-_.]*.ips "$out/" 2>/dev/null || true
done
cat "$results"
rm -rf "$work"
exit "$failed"
