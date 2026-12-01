#!/bin/sh
# Command-line checks for ios-app-build, run in Alpine with the toolchain
# installed: doctor, new with every template, --json and the object cache,
# the availability check, error hints and the installer hand-off fallback.
# Usage: cli-tests.sh TOOL_DIR
set -u

tool=$1
iab="sh $tool/ios-app-build"
tmp=$(mktemp -d)
failures=0

pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; failures=$((failures + 1)); }
expect() {  # expect NAME STATUS PATTERN LOGFILE
    if [ "$2" = ok ] && grep -qF -- "$3" "$4"; then pass "$1"; else fail "$1"; sed 's/^/    /' "$4"; fi
}

# doctor
if $iab doctor > "$tmp/doctor.log" 2>&1; then expect "doctor" ok "ok       clang" "$tmp/doctor.log"; else fail "doctor"; cat "$tmp/doctor.log"; fi

# new + --json + cache
for template in app list game webapp; do
    if $iab new "Demo$template" --template "$template" --dir "$tmp" > "$tmp/new.log" 2>&1 &&
        $iab --json "$tmp/Demo$template" > "$tmp/$template.json" 2> "$tmp/$template.log"; then
        if python3 -I -c 'import json,os,sys; d=json.load(open(sys.argv[1])); assert os.path.isfile(d["ipa"]) and d["linked"]==1, d' "$tmp/$template.json"; then
            pass "new --template $template and --json build"
        else
            fail "new --template $template: JSON"; cat "$tmp/$template.json"
        fi
    else
        fail "new --template $template"; cat "$tmp/new.log" "$tmp/$template.log"
    fi
done
if $iab --json "$tmp/Demolist" > "$tmp/again.json" 2> /dev/null &&
    python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["compiled"]==0 and d["linked"]==0 and d["cached"]>0, d' "$tmp/again.json"; then
    pass "unchanged rebuild compiles and links nothing"
else
    fail "unchanged rebuild"; cat "$tmp/again.json"
fi

# A small project for the error cases.
project() {
    rm -rf "$tmp/$1"
    mkdir -p "$tmp/$1/src"
    printf 'NAME=%s\nBUNDLE_ID=dev.example.%s\nMIN_IOS=%s\n' "$1" "$(echo "$1" | tr 'A-Z' 'a-z')" "${3:-15.0}" > "$tmp/$1/app.conf"
    {
        echo '#import <UIKit/UIKit.h>'
        printf '%s\n' "$2"
        echo 'int main(int argc, char *argv[]) { return 0; }'
    } > "$tmp/$1/src/main.m"
}

project Newer 'void f(void) { (void)[UIImage systemImageNamed:@"x" variableValue:0.5 withConfiguration:nil]; }'
$iab "$tmp/Newer" > "$tmp/newer.log" 2>&1
st=$?
[ $st -ne 0 ] && expect "API newer than MIN_IOS is refused" ok "only available on iOS 16.0" "$tmp/newer.log" || fail "API newer than MIN_IOS is refused"
expect "hint for a newer API" ok "raise MIN_IOS" "$tmp/newer.log"

project Guarded 'void f(void) { if (@available(iOS 16.0, *)) { (void)[UIImage systemImageNamed:@"x" variableValue:0.5 withConfiguration:nil]; } }'
if $iab "$tmp/Guarded" > "$tmp/guarded.log" 2>&1; then pass "API guarded by @available builds"; else fail "guarded API"; cat "$tmp/guarded.log"; fi

project Newer16 'void f(void) { (void)[UIImage systemImageNamed:@"x" variableValue:0.5 withConfiguration:nil]; }' 16.0
if $iab "$tmp/Newer16" > "$tmp/newer16.log" 2>&1; then pass "API builds when MIN_IOS allows it"; else fail "MIN_IOS 16"; cat "$tmp/newer16.log"; fi

project Selector 'void f(UILabel *label) { [label setFrobnicate:1]; }'
$iab "$tmp/Selector" > "$tmp/selector.log" 2>&1 && fail "unknown selector" ||
    expect "hint for an undeclared method" ok "declare the method 'setFrobnicate:' of UILabel in sdk/include/UIKit/UIKit.h" "$tmp/selector.log"

project Missing '@interface UIGadget : UIView
@end
void f(void) { (void)[[UIGadget alloc] init]; }'
$iab "$tmp/Missing" > "$tmp/missing.log" 2>&1 && fail "undeclared class" ||
    expect "hint for a class missing from the stubs" ok "class UIGadget is used but not declared" "$tmp/missing.log"

# run outside TermiOS: no hand-off, a clear message and status 3.
$iab run "$tmp/Demoapp" > "$tmp/run.log" 2>&1
st=$?
[ $st -eq 3 ] && expect "run without installer hand-off" ok "no installer hand-off is available here" "$tmp/run.log" || { fail "run status $st"; cat "$tmp/run.log"; }

# webapp argument checks
$iab webapp "$tmp/Demowebapp/www" --allow-host 'bad host/' > "$tmp/host.log" 2>&1
[ $? -eq 2 ] && pass "webapp rejects an invalid host" || fail "webapp host check"

if python3 -I "$tool/lib/minisdk.py" check "$tool/sdk" > "$tmp/sdk.log" 2>&1; then pass "mini-SDK stubs match the headers"; else fail "minisdk check"; cat "$tmp/sdk.log"; fi

rm -rf "$tmp"
echo "cli-tests: $failures failures"
[ "$failures" -eq 0 ]
