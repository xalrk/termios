#!/usr/bin/env bash
# Guest paths handed to a native program stay inside the guest's tree and its
# mounted folders (tests/arm64/upstream/offload-paths.c), with the portable
# offload source on Linux. The pure rules are in offload-policy.c.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
: "${BUILD_DIR:?set BUILD_DIR to a matching candidate build}"
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [[ -z ${EVIDENCE_DIR:-} ]]; then trap 'rm -rf "$TMP"' EXIT; fi
mkdir -p "$TMP/root"/{a,mnt,bin} "$TMP/folder" "$TMP/outside"
printf alpha > "$TMP/root/a/item"
printf file > "$TMP/folder/file"
printf secret > "$TMP/outside/secret"
ln -s "$TMP/outside/secret" "$TMP/folder/L"
ln -s "$TMP/outside" "$TMP/folder/D"
tar -C "$TMP/root" -czf "$TMP/root.tar.gz" .
"$BUILD_DIR/tools/fakefsify" "$TMP/root.tar.gz" "$TMP/fake"
DEFS=(-D_GNU_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -DISH_NATIVE_OFFLOAD_TEST_HANDLERS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then DEFS+=(-DISH_JIT=1); fi
"${CC:-clang}" -O2 -Wall -Wextra -Werror -Wno-unused-function "${DEFS[@]}" \
    -I"$PROJECT" -I"$BUILD_DIR" -pthread "$HERE/offload-paths.c" "$PROJECT/kernel/native_offload.c" \
    -Wl,--wrap=do_exit -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" \
    "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/offload-paths"
status=0
for c in abs-inside abs-new abs-dotdot abs-link abs-through-link abs-escape \
    rel-file rel-new rel-link rel-up rel-missing-dir option; do
    if ! timeout -k 3 30 "$TMP/offload-paths" "$c" "$TMP/fake/data" "$TMP/folder" > "$TMP/$c.log" 2>&1 ||
            ! grep -q "^offload-paths-ok $c\$" "$TMP/$c.log"; then
        status=1
    fi
    cat "$TMP/$c.log"
done
[ "$status" = 0 ] && echo offload-paths-gate-ok
exit "$status"
