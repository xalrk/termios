#!/usr/bin/env bash
# Install and launch simulator builds on a booted iOS simulator (macOS runner).
# Each app is signed ad hoc with the system codesign, launched, photographed
# and checked: the process must still be running after the wait and the
# Documents/launch.txt file the app writes must hold the expected text.
#
# Usage: simulator.sh BUILDS_DIR ORIGIN OUT
#   BUILDS_DIR has SAMPLE/simulator/Payload/SAMPLE.app for each sample.
#   ORIGIN is a label (native or guest) used in file names.
# Environment: SIM_UDID (booted simulator), SAMPLES, LINKER_SIGNED_ONLY=1 to
# also try the first sample with only the ld64.lld ad-hoc signature.
set -uo pipefail

builds="$1"
origin="$2"
out="$3"
udid="${SIM_UDID:?set SIM_UDID}"
samples="${SAMPLES:-Hello Lists Shapes}"
mkdir -p "$out"
results="$out/results.tsv"
work="$(mktemp -d)"
failed=0

expect_for() {
    case "$1" in
        Hello) echo 'label=Hello from TermiOS' ;;
        Lists) echo 'launches=1|rows=3' ;;
        Lists-detail) echo 'launches=2|detail=2 badge=160x160|taps=2' ;;
        Shapes) echo 'status=0|report=3 shapes, total area 19.57, largest circle, rejected hexagon, static init 42' ;;
    esac
}

# check LABEL SAMPLE BUNDLE_ID EXPECT [launch arguments...]
check() {
    local label="$1" sample="$2" bundle="$3" expect="$4"
    shift 4
    local alive=no marker=no pattern
    if ! xcrun simctl launch "$udid" "$bundle" "$@" > "$out/$label-launch.txt" 2>&1; then
        cat "$out/$label-launch.txt"
        printf '%s\tlaunch failed\t-\t-\n' "$label" >> "$results"
        failed=1
        return 1
    fi
    cat "$out/$label-launch.txt"
    sleep 12
    xcrun simctl io "$udid" screenshot "$out/$label.png" > /dev/null 2>&1 || true
    if xcrun simctl spawn "$udid" launchctl list | awk -v b="UIKitApplication:$bundle" \
        'index($3, b) == 1 && $1 ~ /^[0-9]+$/ { found = 1 } END { exit !found }'; then
        alive=yes
    fi
    local container
    container="$(xcrun simctl get_app_container "$udid" "$bundle" data 2>/dev/null || true)"
    if [ -n "$container" ] && [ -f "$container/Documents/launch.txt" ]; then
        cp "$container/Documents/launch.txt" "$out/$label-launch-marker.txt"
        marker=yes
        local IFS='|'
        for pattern in $expect; do
            grep -qF -- "$pattern" "$out/$label-launch-marker.txt" || marker="missing: $pattern"
        done
        unset IFS
        echo "--- $label marker"
        cat "$out/$label-launch-marker.txt"
    else
        marker="no file"
    fi
    xcrun simctl spawn "$udid" log show --last 1m --style compact \
        --predicate "process == \"$sample\"" > "$out/$label-log.txt" 2>&1 || true
    xcrun simctl terminate "$udid" "$bundle" > /dev/null 2>&1 || true
    printf '%s\trunning=%s\tmarker=%s\n' "$label" "$alive" "$marker" >> "$results"
    if [ "$alive" != yes ] || [ "$marker" != yes ]; then
        failed=1
    fi
}

install_app() {
    local app="$1" bundle="$2"
    xcrun simctl terminate "$udid" "$bundle" > /dev/null 2>&1 || true
    xcrun simctl uninstall "$udid" "$bundle" > /dev/null 2>&1 || true
    xcrun simctl install "$udid" "$app"
}

first=yes
for sample in $samples; do
    src="$builds/$sample/simulator/Payload/$sample.app"
    if [ ! -d "$src" ]; then
        printf '%s-%s\tno build\t-\t-\n' "$origin" "$sample" >> "$results"
        failed=1
        continue
    fi
    rm -rf "$work/$sample.app"
    cp -R "$src" "$work/$sample.app"
    app="$work/$sample.app"
    chmod +x "$app/$sample"
    bundle="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$app/Info.plist")"

    if [ "$first" = yes ] && [ "${LINKER_SIGNED_ONLY:-0}" = 1 ]; then
        echo "::group::$origin $sample with the linker signature only"
        codesign -dv "$app/$sample" 2>&1 || true
        saved="$failed"
        if install_app "$app" "$bundle"; then
            check "$origin-$sample-linker-signed" "$sample" "$bundle" "$(expect_for "$sample")" || true
        else
            printf '%s\tinstall failed\t-\t-\n' "$origin-$sample-linker-signed" >> "$results"
        fi
        failed="$saved"  # informational only
        echo "::endgroup::"
    fi
    first=no

    echo "::group::$origin $sample"
    codesign --force --sign - --timestamp=none "$app"
    codesign -dv "$app" 2>&1 || true
    if ! install_app "$app" "$bundle"; then
        printf '%s\tinstall failed\t-\t-\n' "$origin-$sample" >> "$results"
        failed=1
        echo "::endgroup::"
        continue
    fi
    check "$origin-$sample" "$sample" "$bundle" "$(expect_for "$sample")"
    if [ "$sample" = Lists ]; then
        # Second launch: NSUserDefaults must show two launches, and the
        # navigation controller opens the second row's detail screen, where
        # the button sends its touch-up action twice.
        check "$origin-$sample-detail" "$sample" "$bundle" "$(expect_for Lists-detail)" -open-row 1 -tap 2
    fi
    echo "::endgroup::"
done

for name in $samples; do
    cp "$HOME"/Library/Logs/DiagnosticReports/"$name"[-_.]*.ips "$out/" 2>/dev/null || true
done
cat "$results"
rm -rf "$work"
exit "$failed"
