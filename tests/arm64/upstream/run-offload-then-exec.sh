#!/usr/bin/env bash
# Builds the actual native offload dispatcher under the Linux adapter with
# offload-then-exec.c and runs it (the run-as step of sudo). SRC names
# another tree whose dispatcher is tested, with BUILD_DIR built from it.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
: "${BUILD_DIR:?set BUILD_DIR to a matching candidate build}"
SRC=${SRC:-$PROJECT}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/bin"
DEFS=(-D_GNU_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -DISH_NATIVE_OFFLOAD_TEST_HANDLERS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then DEFS+=(-DISH_JIT=1); fi
"${CC:-clang}" -O2 -Wall -Wextra -Werror -Wno-unused-function "${DEFS[@]}" \
    -I"$SRC" -I"$BUILD_DIR" -pthread "$HERE/offload-then-exec.c" "$SRC/kernel/native_offload.c" \
    -Wl,--wrap=do_exit -Wl,--wrap=do_execve -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" \
    "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/offload-then-exec"
timeout -k 3 30 "$TMP/offload-then-exec" "$TMP/root"
