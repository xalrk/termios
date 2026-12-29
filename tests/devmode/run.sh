#!/usr/bin/env bash
# Builds and runs the developer mode decision tests (app/DevModeCore.h),
# with sanitizers when the compiler provides them, and checks the tables
# against this tree.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FLAGS=(-std=c11 -O1 -g -Wall -Wextra -Wno-missing-field-initializers -Werror -I"$PROJECT")
SANITIZE=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
if ! echo 'int main(void){return 0;}' | "$CC" "${SANITIZE[@]}" -x c - -o "$TMP/probe" 2>/dev/null; then
    SANITIZE=()
fi
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/devmode-core.c" -o "$TMP/devmode-core"
"$TMP/devmode-core" "$PROJECT"
