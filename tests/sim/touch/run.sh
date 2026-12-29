#!/bin/bash
# tests/sim/touch/run.sh UDID BUNDLE_ID OUT
#
# Builds TerminalTouchTests.m into a UI test bundle with its runner app, made
# from the XCTRunner.app the iOS Simulator platform ships (as Xcode does for
# a UI test target), and runs it with xcodebuild test-without-building on the
# booted simulator UDID against the installed app BUNDLE_ID. The app is
# launched by the test, with guest.sh as its first session. Screenshots and
# results.txt go to OUT; the exit status is xcodebuild's.
set -euo pipefail
udid=$1 bundle=$2 out=$3
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
out=$(cd "$out" && pwd)
work=$out/build
rm -rf "$work"
mkdir -p "$work"

platform=$(xcrun --sdk iphonesimulator --show-sdk-platform-path)
frameworks=$platform/Developer/Library/Frameworks
private=$platform/Developer/Library/PrivateFrameworks
libs=$platform/Developer/usr/lib
name=TerminalTouchTests
runner_id=$bundle.touchtests.xctrunner

# The test bundle.
runner=$work/$name-Runner.app
cp -R "$platform/Developer/Library/Xcode/Agents/XCTRunner.app" "$runner"
xctest=$runner/PlugIns/$name.xctest
mkdir -p "$xctest"
link=(-framework XCTest)
[ -d "$frameworks/XCUIAutomation.framework" ] && link+=(-framework XCUIAutomation)
xcrun --sdk iphonesimulator clang -target arm64-apple-ios15.0-simulator \
    -fobjc-arc -fmodules -bundle -Wall \
    -F "$frameworks" "${link[@]}" -framework UIKit -framework CoreGraphics \
    -o "$xctest/$name" "$here/$name.m" "$here/TermiosSetupScreenTests.m"
cat > "$xctest/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key><string>$bundle.touchtests</string>
    <key>CFBundleExecutable</key><string>$name</string>
    <key>CFBundleName</key><string>$name</string>
    <key>CFBundlePackageType</key><string>BNDL</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleSupportedPlatforms</key><array><string>iPhoneSimulator</string></array>
    <key>MinimumOSVersion</key><string>15.0</string>
</dict>
</plist>
EOF

# The runner: XCTRunner.app's Info.plist names the product with placeholders.
plutil -convert xml1 "$runner/Info.plist"
echo "--- XCTRunner.app"
ls -la "$runner"
[ -f "$runner/XCTRunner" ] || { echo "no XCTRunner executable in the template"; exit 1; }
mv "$runner/XCTRunner" "$runner/$name-Runner"
python3 -I - "$runner/Info.plist" "$name" "$runner_id" <<'EOF'
import plistlib, re, sys
path, name, runner_id = sys.argv[1:]
with open(path, 'rb') as f:
    info = plistlib.load(f)
print('template:', {k: v for k, v in info.items() if isinstance(v, str)})
def fill(value):
    if isinstance(value, str):
        value = value.replace('WRAPPEDPRODUCTBUNDLEIDENTIFIER', runner_id).replace('WRAPPEDPRODUCTNAME', name)
        return re.sub(r'\$\((\w+)\)', r'\1', value)
    if isinstance(value, list):
        return [fill(v) for v in value]
    if isinstance(value, dict):
        return {k: fill(v) for k, v in value.items()}
    return value
info = fill(info)
info['CFBundleExecutable'] = name + '-Runner'
info['CFBundleName'] = name + '-Runner'
info['CFBundleIdentifier'] = runner_id
with open(path, 'wb') as f:
    plistlib.dump(info, f)
print('runner:', {k: v for k, v in info.items() if isinstance(v, str)})
EOF
mkdir -p "$runner/Frameworks"
for fw in XCTest XCTestCore XCUIAutomation XCTAutomationSupport XCUnit XCTestSupport Testing; do
    for dir in "$frameworks" "$private"; do
        if [ -d "$dir/$fw.framework" ]; then
            cp -R "$dir/$fw.framework" "$runner/Frameworks/"
            break
        fi
    done
done
for lib in libXCTestSwiftSupport.dylib libXCTestBundleInject.dylib; do
    [ -f "$libs/$lib" ] && cp "$libs/$lib" "$runner/Frameworks/"
done
codesign --force --sign - --timestamp=none "$xctest"
codesign --force --sign - --timestamp=none "$runner"

# Compressed: the app takes a launch command of at most 4096 bytes.
payload=$(gzip -9n < "$here/guest.sh" | base64 | tr -d '\n')
[ ${#payload} -le 3900 ] || { echo "guest.sh is too long for a launch command: ${#payload} bytes"; exit 1; }
plat='__PLATFORMS__/iPhoneSimulator.platform/Developer'
cat > "$work/touch.xctestrun" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>$name</key>
    <dict>
        <key>TestHostPath</key><string>__TESTROOT__/$name-Runner.app</string>
        <key>TestHostBundleIdentifier</key><string>$runner_id</string>
        <key>TestBundlePath</key><string>__TESTHOST__/PlugIns/$name.xctest</string>
        <key>IsUITestBundle</key><true/>
        <key>IsXCTRunnerHostedTestBundle</key><true/>
        <key>UseUITargetAppProvidedByTests</key><true/>
        <key>TestingEnvironmentVariables</key>
        <dict>
            <key>DYLD_FRAMEWORK_PATH</key><string>__TESTROOT__:$plat/Library/Frameworks:$plat/Library/PrivateFrameworks</string>
            <key>DYLD_LIBRARY_PATH</key><string>__TESTROOT__:$plat/usr/lib</string>
            <key>TOUCH_OUT</key><string>$out</string>
            <key>TOUCH_BUNDLE_ID</key><string>$bundle</string>
            <key>TOUCH_GUEST_PAYLOAD</key><string>$payload</string>
        </dict>
    </dict>
    <key>__xctestrun_metadata__</key>
    <dict><key>FormatVersion</key><integer>1</integer></dict>
</dict>
</plist>
EOF
plutil -lint "$work/touch.xctestrun"

rm -f "$out"/during-*.png "$out/capture" "$out/results.txt" "$out/app-hang-sample.txt"
# If the app stops answering (XCUITest gives up waiting for it to go idle),
# a stack sample of it, taken on the host, for the record.
(
    while sleep 5; do
        grep -q 'App event loop idle notification not received' "$out/xcodebuild-test.log" 2>/dev/null || continue
        pid=$(xcrun simctl spawn "$udid" launchctl list 2>/dev/null | awk -v id="$bundle" 'index($3, id) {print $1; exit}')
        if [ -n "$pid" ] && [ "$pid" != - ]; then
            sample "$pid" 5 -file "$out/app-hang-sample.txt" > /dev/null 2>&1 || true
        fi
        break
    done
) &
watcher=$!
# Pictures from the middle of a gesture, which XCUITest cannot take: while the
# test keeps the file "capture" there, during-NN.png are taken from the host.
(
    n=0
    while sleep 0.2; do
        [ -f "$out/capture" ] || continue
        n=$((n + 1))
        xcrun simctl io "$udid" screenshot "$out/$(printf 'during-%02d' "$n").png" > /dev/null 2>&1 || true
    done
) &
camera=$!
status=0
xcodebuild test-without-building -xctestrun "$work/touch.xctestrun" -destination "id=$udid" \
    -resultBundlePath "$out/touch.xcresult" > "$out/xcodebuild-test.log" 2>&1 || status=$?
kill "$watcher" "$camera" 2>/dev/null || true
rm -f "$out/capture"
[ -f "$out/app-hang-sample.txt" ] && { echo "the app stopped answering; its main thread:"; grep -A40 'Thread_[0-9]*.*DispatchQueue_1\|com.apple.main-thread' "$out/app-hang-sample.txt" | head -n 60; }
grep -E '^(CHECK|SUMMARY)|Test Case|error|failed|passed|Executed' "$out/xcodebuild-test.log" | head -n 120 || true
[ -f "$out/results.txt" ] || { echo "no results.txt: last lines of the test log"; tail -n 60 "$out/xcodebuild-test.log"; }
exit $status
