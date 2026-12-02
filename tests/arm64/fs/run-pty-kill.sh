#!/usr/bin/env bash
# A session leader on a pseudo-terminal killed while the master is open
# (tests/arm64/fs/pty-kill.c), natively and then in the guest, one guest per
# case. A host crash prints the emulator's frames with addr2line when it is
# there.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/pty-kill > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -pthread -Wall -Wextra -Werror "$HERE/pty-kill.c" -o "$TMP/pty-kill" -lutil || exit 1
tar -C "$TMP" -cf - pty-kill | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
for mode in fg bg master-first concurrent shell; do
    if [ "$mode" != shell ] || [ -x /bin/bash ]; then
        timeout -k 3 30 setsid "$TMP/pty-kill" "$mode" > "$TMP/native-$mode.log" 2>&1 < /dev/null
        grep -qx pty-kill-ok "$TMP/native-$mode.log" || { cat "$TMP/native-$mode.log"; echo "pty-kill $mode: fails natively"; status=1; }
    fi
    rc=0
    timeout -k 3 60 "$ISH_BIN" -f "$ROOTFS" /tmp/pty-kill "$mode" > "$TMP/$mode.log" 2>&1 < /dev/null || rc=$?
    cat "$TMP/$mode.log"
    if [ "$rc" != 0 ] || ! grep -qx pty-kill-ok "$TMP/$mode.log"; then
        echo "pty-kill $mode: FAILED in the guest (exit $rc)"
        if grep -q "HOST CRASH" "$TMP/$mode.log" && command -v addr2line > /dev/null; then
            grep -o 'ish(+0x[0-9a-f]*)' "$TMP/$mode.log" | sed 's/ish(+\(0x[0-9a-f]*\))/\1/' |
                xargs addr2line -f -C -i -e "$ISH_BIN" | paste - - | sed 's/^/    /'
        fi
        status=1
    fi
done
[ "$status" = 0 ] && echo pty-kill-gate-ok
exit "$status"
