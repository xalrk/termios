#!/usr/bin/env bash
# The simulator self-test's past-eof-gadget program (tests/sim/selftest.sh),
# taken from that script and run natively and in the guest (with the host's
# atomics and with exclusive pairs), so that its hand-encoded instructions
# and its expectations are checked on Linux too.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/past-eof-gadget.py /tmp/past-eof-gadget-file > /dev/null 2>&1 || true
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
awk '/^    past=\$\(python3 - "\$WORK\/past-eof-gadget" <<.PY. 2>&1$/ { take = 1; next }
     take && /^PY$/ { exit }
     take' "$PROJECT/tests/sim/selftest.sh" > "$TMP/past-eof-gadget.py"
[ -s "$TMP/past-eof-gadget.py" ] || { echo "sim-past-eof: program not found in tests/sim/selftest.sh"; exit 1; }
status=0
echo "== native"
out=$(timeout -k 3 60 python3 -I "$TMP/past-eof-gadget.py" "$TMP/native-file" 2>&1)
echo "$out"
case $out in ok:*) ;; *) echo "sim-past-eof: fails natively"; status=1 ;; esac
tar -C "$TMP" -cf - past-eof-gadget.py | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
for atomics in host llsc; do
    echo "== guest, $atomics atomics"
    rc=0
    out=$(ISH_HOST_ATOMICS=${atomics#host} timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" \
        /usr/bin/python3 -I /tmp/past-eof-gadget.py /tmp/past-eof-gadget-file 2>&1 < /dev/null) || rc=$?
    echo "$out"
    case $out in ok:*) [ "$rc" = 0 ] || status=1 ;; *) echo "sim-past-eof: FAILED in the guest (exit $rc)"; status=1 ;; esac
done
[ "$status" = 0 ] && echo sim-past-eof-gate-ok
exit "$status"
