#!/usr/bin/env bash
# Builds tests/overlay/regular-file.c and app-writes.c against the libraries of a Linux build
# (make build-arm64-linux) and runs it on a fakefs and on a realfs root.
# Usage: BUILD_DIR=build-arm64-linux CC=clang bash tests/overlay/run.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../.." && pwd)
BUILD_DIR=${BUILD_DIR:-$PROJECT/build-arm64-linux}
CC=${CC:-clang}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

defs=(-DGUEST_ARM64=1 -DENGINE_ASBESTOS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then defs+=(-DISH_JIT=1); fi
"$CC" -O2 -Wall "${defs[@]}" -I"$PROJECT" -I"$BUILD_DIR" -pthread "$HERE/regular-file.c" \
    -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a" \
    -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/regular-file"

"$CC" -O2 -Wall "${defs[@]}" -I"$PROJECT" -I"$BUILD_DIR" -pthread "$HERE/app-writes.c" \
    -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a" \
    -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/app-writes"

status=0
if ! timeout -k 5 60 "$TMP/app-writes"; then
    echo "app-writes: failed or hung"
    status=1
fi
for fs in fakefs realfs; do
    if ! timeout -k 5 60 "$TMP/regular-file" "$fs"; then
        echo "regular-file ($fs): failed or hung"
        status=1
    fi
done
exit "$status"
