#!/bin/sh
# CI helper run inside Alpine Linux: in a native container or in the TermiOS
# guest. Both use the same paths, so their outputs can be compared byte for byte.
#
# Usage:
#   in-alpine.sh install OUT                  apk add the toolchain, record time and versions
#   in-alpine.sh stage SRC                    copy the tool directory to /work/ios-app-build
#   in-alpine.sh build SAMPLE VARIANT OUT     build one sample (VARIANT: device or simulator)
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
    rm -rf "$work"/samples/*/build
    ;;
build)
    sample=$2 variant=$3 out=$4
    flag=
    [ "$variant" = simulator ] && flag=-s
    project=$work/samples/$sample
    dest=$out/$sample/$variant
    rm -rf "$dest"
    mkdir -p "$dest"
    status=0
    start=$(now)
    # shellcheck disable=SC2086
    sh "$work/ios-app-build" $flag "$project" > "$dest/build.log" 2>&1 || status=$?
    end=$(now)
    cat "$dest/build.log"
    compile=- link=- package=- sources=-
    if [ -f "$project/build/$variant/times.txt" ]; then
        compile=$(sed -n 's/^compile_seconds=//p' "$project/build/$variant/times.txt")
        link=$(sed -n 's/^link_seconds=//p' "$project/build/$variant/times.txt")
        package=$(sed -n 's/^package_seconds=//p' "$project/build/$variant/times.txt")
        sources=$(sed -n 's/^sources=//p' "$project/build/$variant/times.txt")
    fi
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$sample" "$variant" "$status" \
        "$(elapsed "$start" "$end")" "$compile" "$link" "$package" "$sources" >> "$out/times.tsv"
    if [ -d "$project/build/$variant" ]; then
        cp -R "$project/build/$variant/." "$dest/"
        cp "$project"/build/*.ipa "$dest/" 2>/dev/null || true
    fi
    exit "$status"
    ;;
*)
    echo "usage: in-alpine.sh install OUT | stage SRC | build SAMPLE VARIANT OUT" >&2
    exit 2
    ;;
esac
