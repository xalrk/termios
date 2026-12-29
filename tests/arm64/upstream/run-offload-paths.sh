#!/usr/bin/env bash
# Guest paths handed to a native program stay inside the guest's tree and its
# mounted folders (tests/arm64/upstream/offload-paths.c), with the portable
# offload source on Linux, never through a read-only mount, and what it writes
# gets the name the guest finds it by: the program runs in the guest's working directory
# (its thread's), never the process's. The pure rules are in offload-policy.c.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
: "${BUILD_DIR:?set BUILD_DIR to a matching candidate build}"
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [[ -z ${EVIDENCE_DIR:-} ]]; then trap 'rm -rf "$TMP"' EXIT; fi
mkdir -p "$TMP/root"/{a,h,mnt/outside,bin} "$TMP/folder" "$TMP/outside"
printf alpha > "$TMP/root/a/item"
printf eta > "$TMP/root/h/item"
printf guest-own > "$TMP/root/mnt/outside/secret"
ln -s item "$TMP/root/a/sl"
printf file > "$TMP/folder/file"
mkdir -p "$TMP/folder/sub"
printf x > "$TMP/folder/sub/x"
printf secret > "$TMP/outside/secret"
ln -s "$TMP/outside/secret" "$TMP/folder/L"
ln -s "$TMP/outside" "$TMP/folder/D"
# Relative: from the folder it leads to the host's $TMP/outside, in the guest
# to /mnt/outside, which the guest has.
ln -s ../outside "$TMP/folder/X"
tar -C "$TMP/root" -czf "$TMP/root.tar.gz" .
"$BUILD_DIR/tools/fakefsify" "$TMP/root.tar.gz" "$TMP/fake"
# A file the host has and the guest does not (not in the database), where
# no case makes the app record new files.
printf host > "$TMP/fake/data/h/host-only"
DEFS=(-D_GNU_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -DISH_NATIVE_OFFLOAD_TEST_HANDLERS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then DEFS+=(-DISH_JIT=1); fi
# The offload source and headers of the tree the build came from, so that a
# build of another commit is tested with its own code.
SRC=$(cd "$BUILD_DIR/.." && pwd)
"${CC:-clang}" -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-missing-field-initializers "${DEFS[@]}" \
    -I"$SRC" -I"$BUILD_DIR" -pthread "$HERE/offload-paths.c" "$SRC/kernel/native_offload.c" \
    -Wl,--wrap=do_exit -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" \
    "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lrt -lm -ldl -lsqlite3 -o "$TMP/offload-paths"
status=0
# The app's own working directory: a name there must not reach the program.
mkdir -p "$TMP/app"
printf app > "$TMP/app/app-only"
for c in abs-inside abs-new abs-dotdot abs-guest-link abs-link abs-through-link abs-escape \
    word-file word-new word-value word-link word-app-cwd rel-new rel-up rel-missing-dir rel-filter-slash rel-new-in-dir \
    rel-host-link-guest-dir rel-through-link-missing movie-up concat-abs subtitles-abs \
    opt-short opt-short-rel-up opt-short-dotdot opt-long opt-long-word opt-escape opt-short-link opt-value opt-flag \
    url-file url-file-link url-file-host url-http strict-ratio \
    decl-ratio decl-scale decl-input-word decl-long decl-last-new decl-input-up decl-movie-up decl-text-abs \
    decl-text-concat decl-glued-up decl-text-link decl-last-link decl-url decl-movie-link decl-concat-link \
    decl-subfile-link decl-response-link decl-glob-link decl-text-sub decl-text-app-cwd decl-url-device \
    url-loopback url-vpn lock-other-thread lock-no-descriptor \
    rg-pattern-abs rg-pattern-url rg-e-paths rg-glob rg-dir-slash rg-files rg-file-option rg-dashdash \
    rg-path-link rg-path-through-link rg-decline rg-decline-bundle rg-decline-long rg-decline-env \
    rg-other-env rg-unshowable dir-types mounts; do
    if ! (cd "$TMP/app" && timeout -k 3 30 "$TMP/offload-paths" "$c" "$TMP/fake/data" "$TMP/folder") > "$TMP/$c.log" 2>&1 ||
            ! grep -q "^offload-paths-ok $c\$" "$TMP/$c.log"; then
        status=1
    fi
    cat "$TMP/$c.log"
done
[ "$status" = 0 ] && echo offload-paths-gate-ok
exit "$status"
