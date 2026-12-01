#!/usr/bin/env bash
# Link the object files built with the mini-SDK against the Xcode SDK on a
# macOS runner and compare the result with the mini-SDK executable: load
# commands, linked libraries, build version and imported symbols with the
# library each binds to. The executables linked here stay on the runner;
# only the comparison text is kept.
#
# Usage: sdk-compare.sh BUILDS_DIR OUT
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tool="$(dirname "$here")"
builds="$1"
out="$2"
samples="${SAMPLES:-Hello Lists Shapes}"
work="$(mktemp -d)"
mkdir -p "$out"
status=0

conf() { sed -n "s/^$2[[:space:]]*=[[:space:]]*//p" "$tool/samples/$1/app.conf" | tail -n 1; }

for sample in $samples; do
    frameworks="$(conf "$sample" FRAMEWORKS)"
    libs="$(conf "$sample" LIBS)"
    args=(-lobjc)
    for f in ${frameworks:-CoreFoundation Foundation UIKit}; do args+=(-framework "$f"); done
    for l in $libs; do args+=("-l$l"); done
    for variant in device simulator; do
        dir="$builds/$sample/$variant"
        mini="$dir/Payload/$sample.app/$sample"
        [ -f "$mini" ] || { echo "$sample $variant: no mini-SDK build"; status=1; continue; }
        if [ "$variant" = device ]; then
            sdk=iphoneos target=arm64-apple-ios15.0
        else
            sdk=iphonesimulator target=arm64-apple-ios15.0-simulator
        fi
        real="$work/$sample-$variant"
        report="$out/$sample-$variant.txt"
        {
            echo "# $sample $variant: A = mini-SDK (ld64.lld), B = Xcode SDK $(xcrun --sdk "$sdk" --show-sdk-version) (ld)"
            if xcrun -sdk "$sdk" clang -target "$target" -o "$real" "$dir"/obj/*.o "${args[@]}" \
                -Wl,-headerpad_max_install_names -dead_strip 2>&1; then
                python3 -I "$tool/lib/macho_check.py" --compare "$mini" "$real"
                echo
                echo "## otool -L (A)"
                otool -L "$mini"
                echo "## vtool -show-build (A)"
                xcrun vtool -show-build "$mini"
                echo "## nm -m -u (A): imported symbols and their libraries"
                nm -m -u "$mini"
                echo "## codesign -dv (A)"
                codesign -dv "$mini" 2>&1
            else
                echo "link against the Xcode SDK failed"
                status=1
            fi
        } > "$report" 2>&1
        cat "$report"
    done
done
rm -rf "$work"
exit "$status"
