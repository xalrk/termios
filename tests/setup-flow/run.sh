#!/usr/bin/env bash
# Builds and runs the tests of the first-launch setup and sudo: the C core
# (user names, password hash, sudo arguments), then the guest scripts.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FLAGS=(-std=c11 -O1 -g -Wall -Wextra -Werror -I"$PROJECT")
SANITIZE=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
if ! echo 'int main(void){return 0;}' | "$CC" "${SANITIZE[@]}" -x c - -o "$TMP/probe" 2>/dev/null; then
    SANITIZE=()
fi
if [[ $(uname) == Linux ]]; then FLAGS+=(-D_DEFAULT_SOURCE); fi
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" "$HERE/core.c" "$PROJECT/app/LinuxUserCore.c" -o "$TMP/core"
"$TMP/core"
for script in "$HERE"/scripts-*.sh; do
    [ -e "$script" ] || continue
    sh "$script"
done
if [[ $(uname) == Linux ]]; then python3 -I "$HERE/install.py"; fi
