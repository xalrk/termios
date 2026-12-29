#!/usr/bin/env bash
# The guest network policy (fs/net_policy.h): the classifier alone, natively,
# then the socket layer in the guest; bounded socket sends (net-sends.c),
# with the emulator's peak memory checked; the net.listen rule (net-listen.c)
# under ISH_NET_LISTEN=0, the app's default, and without it, the command-line
# runtime's; and, with password-less sudo, a socket connected before a host
# address in 10.7.0.0/24 appears.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
ISH_BIN=${ISH_BIN:-$PROJECT/build-arm64-linux/ish}
ROOTFS=${ROOTFS:-$PROJECT/alpine-arm64-fakefs}
TMP=${EVIDENCE_DIR:-$(mktemp -d)}
mkdir -p "$TMP"
cleanup() {
    timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/rm -f /tmp/net-policy /tmp/net-sends /tmp/net-listen > /dev/null 2>&1 || true
    if [ -n "${REMOTE_PID:-}" ]; then kill "$REMOTE_PID" 2> /dev/null || true; fi
    if [ -n "${DUMMY:-}" ]; then sudo -n ip link del "$DUMMY" 2> /dev/null || true; fi
    if [ -z "${EVIDENCE_DIR:-}" ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT
"${CC:-clang}" -O2 -Wall -Wextra -Werror -I"$PROJECT" "$HERE/net-policy-unit.c" -o "$TMP/net-policy-unit"
"$TMP/net-policy-unit"
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/net-policy.c" -o "$TMP/net-policy"
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/net-sends.c" -o "$TMP/net-sends"
"${CC:-clang}" -O2 -static -Wall -Wextra -Werror "$HERE/net-listen.c" -o "$TMP/net-listen"
tar -C "$TMP" -cf - net-policy net-sends net-listen | timeout -k 3 20 "$ISH_BIN" -f "$ROOTFS" /bin/tar -xf - -C /tmp
status=0
timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/net-policy > "$TMP/guest.log" 2>&1 || status=$?
cat "$TMP/guest.log"
failed=0
if [ "$status" != 0 ] || ! grep -qx net-policy-ok "$TMP/guest.log"; then
    echo "net-policy: FAILED in the guest (exit $status)"
    failed=1
fi

# Sends: the emulator's peak resident memory must stay far below the 4 GiB
# the old code allocated for one message.
python3 -I - "$ISH_BIN" "$ROOTFS" > "$TMP/sends.log" 2>&1 <<'PY' || { cat "$TMP/sends.log"; echo "net-sends: FAILED"; failed=1; }
import resource, subprocess, sys
r = subprocess.run(["timeout", "-k", "3", "300", sys.argv[1], "-f", sys.argv[2], "/tmp/net-sends"],
                   capture_output=True, text=True)
print(r.stdout, end="")
peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024
print(f"peak resident memory: {peak} MiB")
sys.exit(0 if r.returncode == 0 and "net-sends-ok" in r.stdout and peak < 1024 else 1)
PY
cat "$TMP/sends.log"

# net.listen: one of the host's network addresses, and a host listener on it
# for the outgoing checks.
LAN=$(python3 -I -c 'import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.connect(("192.0.2.1", 9))
print(s.getsockname()[0])' 2> /dev/null) || LAN=-
case $LAN in 127.*|'') LAN=- ;; esac
REMOTE_PORT=0
if [ "$LAN" != - ]; then
    python3 -I -c 'import socket, sys, time
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind((sys.argv[1], 0))
s.listen(64)
print(s.getsockname()[1], flush=True)
time.sleep(300)' "$LAN" > "$TMP/remote-port" &
    REMOTE_PID=$!
    for _ in $(seq 50); do [ -s "$TMP/remote-port" ] && break; sleep 0.1; done
    REMOTE_PORT=$(cat "$TMP/remote-port")
fi
for mode in off on; do
    status=0
    if [ "$mode" = off ]; then
        ISH_NET_LISTEN=0 timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/net-listen off "$LAN" "$REMOTE_PORT" \
            > "$TMP/listen-$mode.log" 2>&1 || status=$?
    else
        timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/net-listen on "$LAN" "$REMOTE_PORT" \
            > "$TMP/listen-$mode.log" 2>&1 || status=$?
    fi
    cat "$TMP/listen-$mode.log"
    if [ "$status" != 0 ] || ! grep -qx net-listen-ok "$TMP/listen-$mode.log"; then
        echo "net-listen $mode: FAILED (exit $status)"
        failed=1
    fi
done

if sudo -n true 2> /dev/null && command -v ip > /dev/null; then
    DUMMY=tvpn$$
    coproc GUEST { timeout -k 3 120 "$ISH_BIN" -f "$ROOTFS" /tmp/net-policy vpn 2>&1; }
    exec {to_guest}>&"${GUEST[1]}"
    while IFS= read -r line <&"${GUEST[0]}"; do
        echo "$line"
        [ "$line" = connected ] && break
    done
    sudo -n ip link add "$DUMMY" type dummy && sudo -n ip addr add 10.7.0.0/24 dev "$DUMMY" &&
        sudo -n ip link set "$DUMMY" up
    echo go >&"$to_guest"
    out=$(cat <&"${GUEST[0]}")
    echo "$out"
    grep -qx net-policy-ok <<< "$out" || { echo "net-policy: connected socket after the VPN came up FAILED"; failed=1; }
else
    echo "note: no password-less sudo; the loopback VPN case was skipped"
fi
exit "$failed"
