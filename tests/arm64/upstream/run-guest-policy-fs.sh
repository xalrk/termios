#!/usr/bin/env bash
# Builds guest-policy-fs.c against the candidate archives and runs it on a
# scratch realfs root with an allowed and a denied host directory.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
: "${BUILD_DIR:?set BUILD_DIR to matching candidate build}"
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [[ -z ${EVIDENCE_DIR:-} ]]; then trap 'rm -rf "$TMP"' EXIT; fi
WORK="$TMP/work"
rm -rf "$WORK"
mkdir -p "$WORK/root/mnt/a" "$WORK/root/mnt/b" "$WORK/root/mnt/t" "$WORK/root/proc" "$WORK/allowed/inner" "$WORK/denied"
printf allowed > "$WORK/allowed/inner/value"
printf secret > "$WORK/denied/secret"
ln -s ../denied "$WORK/allowed/escape"
DEFS=(-DGUEST_ARM64=1 -DENGINE_ASBESTOS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then DEFS+=(-DISH_JIT=1); fi
"${CC:-clang}" -O2 -Wall -Wextra -Werror "${DEFS[@]}" -I"$PROJECT" -I"$BUILD_DIR" -pthread \
    "$HERE/guest-policy-fs.c" -Wl,--start-group "$BUILD_DIR/libish.a" \
    "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lrt -lm -ldl -lsqlite3 \
    -o "$TMP/guest-policy-fs"
timeout -k 3 60 "$TMP/guest-policy-fs" "$WORK" > "$TMP/guest-policy-fs.log" 2>&1 || {
    cat "$TMP/guest-policy-fs.log"
    if command -v gdb > /dev/null; then
        timeout -k 3 120 gdb -q -batch -ex run -ex bt --args "$TMP/guest-policy-fs" "$WORK" 2>&1 | tail -40
    fi
    exit 1; }
grep -q '^guest-policy-fs-ok ' "$TMP/guest-policy-fs.log" || { cat "$TMP/guest-policy-fs.log"; exit 1; }
cat "$TMP/guest-policy-fs.log"
