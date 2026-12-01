#!/usr/bin/env bash
# Builds the inotify core with the dispatch-source backend (app/FsnotifyBackend.m)
# on macOS and runs tests/arm64/fsnotify/macos-backend.c against it.
#   run-macos.sh events | wakeups | unit
# unit runs queue.c and host-core.c (fake backend) on the Darwin build of the
# core.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"
cd "$PROJECT"
defs=(-D_XOPEN_SOURCE=700 -D_DARWIN_C_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1 -I"$PROJECT")
# The unit tests run under AddressSanitizer: use-after-free in the core fails them.
if [ "${1:-events}" = unit ]; then defs+=(-fsanitize=address -fno-omit-frame-pointer); fi
for src in kernel/fsnotify.c util/sync.c tests/arm64/fsnotify/harness-stubs.c tests/arm64/fsnotify/macos-backend.c; do
    clang -std=gnu11 -O1 -g -Wall -Wno-unused-parameter "${defs[@]}" -c "$src" -o "$OUT/$(basename "$src").o"
done
if [ "${1:-events}" = unit ]; then
    for t in queue host-core; do
        clang -std=gnu11 -O1 -g -Wall -Wno-unused-parameter "${defs[@]}" -c "$HERE/$t.c" -o "$OUT/$t.test.o"
        clang -fsanitize=address "$OUT/fsnotify.c.o" "$OUT/sync.c.o" "$OUT/harness-stubs.c.o" "$OUT/$t.test.o" -o "$OUT/$t"
        "$OUT/$t"
    done
    exit 0
fi
clang -fobjc-arc -O1 -g -Wall "${defs[@]}" -c app/FsnotifyBackend.m -o "$OUT/FsnotifyBackend.o"
clang -fobjc-arc -O1 -g -Wall -c "$HERE/macos-coordinate.m" -o "$OUT/macos-coordinate.o"
clang "$OUT/fsnotify.c.o" "$OUT/sync.c.o" "$OUT/harness-stubs.c.o" "$OUT/macos-backend.c.o" \
    "$OUT/FsnotifyBackend.o" "$OUT/macos-coordinate.o" -framework Foundation -o "$OUT/macos-backend"
"$OUT/macos-backend" "${1:-events}"
