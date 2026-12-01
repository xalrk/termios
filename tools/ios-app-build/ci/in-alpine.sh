#!/bin/sh
# CI helper run inside Alpine Linux: in a native container or in the Termios
# guest. Both use the same paths, so their outputs can be compared byte for byte.
#
# Usage:
#   in-alpine.sh install OUT                  apk add the toolchain, record time and versions
#   in-alpine.sh stage SRC                    copy the tool directory to /work/ios-app-build
#   in-alpine.sh build SAMPLE VARIANT OUT [clean|edit|j1]   build one sample
#   in-alpine.sh header-cost OUT              time clang with and without the SDK headers
#   in-alpine.sh cli-tests                    run ci/cli-tests.sh against the staged copy
set -eu

# coreutils provides a date command with sub-second resolution for the step times.
packages="clang lld llvm python3 coreutils"
work=/work/ios-app-build

now() {
    t=$(date +%s.%N 2>/dev/null || true)
    case $t in
        '' | *[!0-9.]*) date +%s ;;
        *) printf '%s\n' "$t" ;;
    esac
}
elapsed() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.2f", b - a }'; }

case ${1:-} in
install)
    out=$2
    mkdir -p "$out"
    transport=https
    start=$(now)
    # shellcheck disable=SC2086
    if ! apk add --no-cache $packages > "$out/apk-add.log" 2>&1; then
        # Packages are still checked against the signed index over plain HTTP.
        cat "$out/apk-add.log"
        echo "apk over HTTPS failed; retrying over HTTP"
        transport=http
        sed -i 's|https://|http://|g' /etc/apk/repositories
        start=$(now)
        # shellcheck disable=SC2086
        apk add --no-cache $packages > "$out/apk-add.log" 2>&1 || { cat "$out/apk-add.log"; exit 1; }
    fi
    end=$(now)
    cat "$out/apk-add.log"
    {
        echo "apk_add_seconds=$(elapsed "$start" "$end")"
        echo "transport=$transport"
        echo "alpine=$(cat /etc/alpine-release)"
        echo "clang=$(clang --version | head -n 1)"
        echo "lld=$(ld64.lld --version | head -n 1)"
    } > "$out/apk.txt"
    apk info -v 2>/dev/null | LC_ALL=C sort > "$out/packages.txt"
    cat "$out/apk.txt"
    ;;
stage)
    rm -rf "$work"
    mkdir -p "$(dirname "$work")"
    cp -R "$2" "$work"
    rm -rf "$work"/samples/*/build "$work"/samples/*/app
    ;;
build)
    # MODE: clean (default) builds from scratch and keeps the outputs; edit
    # changes one source file of the previous build, rebuilds and restores it;
    # j1 is a clean build with one compile job.
    sample=$2 variant=$3 out=$4 mode=${5:-clean}
    flags=
    [ "$variant" = simulator ] && flags=-s
    sample_dir=$work/samples/$sample
    case $mode in
        clean | j1) flags="$flags --clean" ;;
    esac
    [ "$mode" = j1 ] && flags="$flags -j 1"
    if [ -f "$sample_dir/app.conf" ]; then
        project=$sample_dir
        command="build $flags $project"
    else
        # A web app: wrap www/ with the webapp command.
        project=$sample_dir/app
        lower=$(printf '%s' "$sample" | tr 'A-Z' 'a-z')
        command="webapp $sample_dir/www --name $sample --bundle-id dev.termios.sample.$lower --icon $sample_dir/icon.png --allow-host api.example.com --out $project $flags"
    fi
    edited=
    if [ "$mode" = edit ]; then
        if [ -d "$sample_dir/src" ]; then
            edited=$(find "$sample_dir/src" -type f \( -name '*.m' -o -name '*.c' -o -name '*.cpp' \) | LC_ALL=C sort | head -n 1)
            echo "/* edited for the incremental build */" >> "$edited"
        else
            edited=$sample_dir/www/js/app.js
            echo "// edited for the incremental build" >> "$edited"
        fi
    fi
    log=$out/logs/$sample-$variant-$mode.log
    mkdir -p "$out/logs"
    status=0
    start=$(now)
    # shellcheck disable=SC2086
    sh "$work/ios-app-build" $command > "$log" 2>&1 || status=$?
    end=$(now)
    [ -n "$edited" ] && sed -i '$d' "$edited"
    cat "$log"
    t=$project/build/$variant/times.txt
    get() { sed -n "s/^$1=//p" "$t" 2>/dev/null | head -n 1; }
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$sample" "$variant" "$mode" "$status" \
        "$(elapsed "$start" "$end")" "$(get compile_seconds)" "$(get link_seconds)" "$(get package_seconds)" \
        "$(get compiled)" "$(get cached)" "$(get jobs)" "$(get sources)" >> "$out/times.tsv"
    if [ "$mode" = clean ] && [ -d "$project/build/$variant/Payload" ]; then
        dest=$out/$sample/$variant
        rm -rf "$dest"
        mkdir -p "$dest/obj"
        cp -R "$project/build/$variant/Payload" "$dest/"
        cp "$project/build/$variant/obj/"*.o "$dest/obj/"
        cp "$project"/build/*.ipa "$dest/" 2>/dev/null || true
    fi
    exit "$status"
    ;;
header-cost)
    # Time clang on an empty file and on one that imports every mini-SDK
    # header, to see whether a precompiled header could help.
    out=$2
    dir=$(mktemp -d)
    printf '' > "$dir/empty.m"
    printf '#import <WebKit/WebKit.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n' > "$dir/headers.m"
    for f in empty headers empty headers empty headers; do
        start=$(now)
        clang -target arm64-apple-ios15.0 -isysroot "$work/sdk" -nostdlibinc -isystem "$work/sdk/include" \
            -fobjc-arc -fno-modules -fsyntax-only "$dir/$f.m"
        printf '%s\t%s\n' "$f" "$(elapsed "$start" "$(now)")" >> "$out/header-cost.tsv"
    done
    cat "$out/header-cost.tsv"
    rm -rf "$dir"
    ;;
cli-tests)
    sh "$work/ci/cli-tests.sh" "$work"
    ;;
*)
    echo "usage: in-alpine.sh install OUT | stage SRC | build SAMPLE VARIANT OUT [MODE] | header-cost OUT | cli-tests" >&2
    exit 2
    ;;
esac
