#!/usr/bin/env bash
# A SIGBUS handler that extends the mapped file and returns resumes at the
# faulting instruction, which then runs exactly once
# (tests/arm64/memory/fault-resume.c): natively, then in the guest with the
# host's atomics and with exclusive pairs (ISH_HOST_ATOMICS=llsc).
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/fault-resume /tmp/fault-resume-file > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -static -no-pie -Wall -Wextra -Wno-missing-field-initializers -Werror \
    "$HERE/fault-resume.c" -o "$TMP/fault-resume" || exit 1
status=0
mkdir -p "$TMP/native"
echo "== native"
timeout -k 3 60 "$TMP/fault-resume" "$TMP/native" > "$TMP/native.log" 2>&1 || true
cat "$TMP/native.log"
grep -qx fault-resume-ok "$TMP/native.log" || { echo "fault-resume: fails natively"; status=1; }
tar -C "$TMP" -cf - fault-resume | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
for atomics in host llsc; do
    echo "== guest, $atomics atomics"
    rc=0
    ISH_HOST_ATOMICS=${atomics#host} \
        timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/fault-resume /tmp > "$TMP/guest-$atomics.log" 2>&1 < /dev/null || rc=$?
    cat "$TMP/guest-$atomics.log"
    if [ "$rc" != 0 ] || ! grep -qx fault-resume-ok "$TMP/guest-$atomics.log"; then
        echo "fault-resume: FAILED in the guest with $atomics atomics (exit $rc)"
        status=1
    fi
done
[ "$status" = 0 ] && echo fault-resume-gate-ok
exit "$status"
