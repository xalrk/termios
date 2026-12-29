#!/usr/bin/env bash
# Link the object files built with the mini-SDK against the Xcode SDK on a
# macOS runner and compare the result with the mini-SDK executable: load
# commands, linked libraries, build version and imported symbols with the
# library each binds to. The executables linked here stay on the runner;
# only the comparison text is kept. Exits 1 when an import binds to a
# different library, which means a class or symbol sits in the wrong stub.
#
# Usage: sdk-compare.sh BUILDS_DIR OUT
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tool="$(dirname "$here")"
builds="$1"
out="$2"
samples="${SAMPLES:-Hello Lists Shapes Controls Game TodoWeb}"
work="$(mktemp -d)"
mkdir -p "$out"
status=0

for sample in $samples; do
    dir="$builds/$sample/device"
    mini="$dir/Payload/$sample.app/$sample"
    [ -f "$mini" ] || { echo "$sample: no mini-SDK build"; status=1; continue; }
    # Link the same libraries as the mini-SDK build.
    args=()
    while read -r path; do
        case "$path" in
            /System/Library/Frameworks/*) f="${path#/System/Library/Frameworks/}"; args+=(-framework "${f%%.framework*}") ;;
            /usr/lib/libc++.1.dylib) args+=(-lc++) ;;
            /usr/lib/libobjc.A.dylib) args+=(-lobjc) ;;
        esac
    done < <(otool -L "$mini" | tail -n +2 | awk '{print $1}')
    real="$work/$sample"
    report="$out/$sample-device.txt"
    {
        echo "# $sample device: A = mini-SDK (ld64.lld), B = Xcode SDK $(xcrun --sdk iphoneos --show-sdk-version) (ld)"
        if xcrun -sdk iphoneos clang -target arm64-apple-ios15.0 -o "$real" "$dir"/obj/*.o "${args[@]}" \
            -Wl,-headerpad_max_install_names -dead_strip 2>&1; then
            python3 -I "$tool/lib/macho_check.py" --compare "$mini" "$real"
            echo
            echo "## nm -m -u (A): imported symbols and their libraries"
            nm -m -u "$mini"
        else
            echo "link against the Xcode SDK failed"
        fi
    } > "$report" 2>&1
    cat "$report"
    if grep -q '^import \|^library only\|link against the Xcode SDK failed' "$report"; then
        status=1
    fi
done
rm -rf "$work"
exit "$status"
