#!/usr/bin/env bash
# The standard descriptors of an app terminal session hold the pty itself
# (tests/arm64/fs/session-stdio.c), on a small fakefs root with /dev/tty.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
: "${BUILD_DIR:?set BUILD_DIR to a matching candidate build}"
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
if [[ -z ${EVIDENCE_DIR:-} ]]; then trap 'rm -rf "$TMP"' EXIT; fi
# Device nodes in a tar need no privileges to write.
python3 -I - "$TMP/root.tar" <<'PY'
import io, sys, tarfile
with tarfile.open(sys.argv[1], "w") as tar:
    for name in ("dev", "dev/pts", "proc", "tmp"):
        info = tarfile.TarInfo(name)
        info.type = tarfile.DIRTYPE
        info.mode = 0o755
        tar.addfile(info)
    for name, major, minor in (("dev/tty", 5, 0), ("dev/ptmx", 5, 2), ("dev/null", 1, 3)):
        info = tarfile.TarInfo(name)
        info.type = tarfile.CHRTYPE
        info.mode = 0o666
        info.devmajor, info.devminor = major, minor
        tar.addfile(info)
PY
"$BUILD_DIR/tools/fakefsify" "$TMP/root.tar" "$TMP/fake"
DEFS=(-D_GNU_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1)
if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then DEFS+=(-DISH_JIT=1); fi
SRC=$(cd "$BUILD_DIR/.." && pwd)
"${CC:-clang}" -O2 -Wall -Wextra -Werror "${DEFS[@]}" -I"$SRC" -I"$BUILD_DIR" -pthread "$HERE/session-stdio.c" \
    -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a" -Wl,--end-group \
    -lrt -lm -ldl -lsqlite3 -o "$TMP/session-stdio"
status=0
timeout -k 3 30 "$TMP/session-stdio" "$TMP/fake/data" > "$TMP/run.log" 2>&1 || status=$?
cat "$TMP/run.log"
grep -qx session-stdio-ok "$TMP/run.log" || status=1
[ "$status" = 0 ] && echo session-stdio-gate-ok
exit "$status"
