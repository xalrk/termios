#!/usr/bin/env bash
# Start Alpine's packaged tailscaled in the guest in userspace-networking mode
# (no TUN device, no VPN configuration on the host), logged out, and check
# that its local API, SOCKS5 proxy and HTTP proxy answer. Then use the SOCKS5
# proxy as an OpenSSH ProxyCommand. No account, auth key or login is used;
# the daemon never authenticates.
#
# Environment:
#   ISH     ish binary (default build-arm64-linux/ish)
#   FAKEFS  Alpine fakefs; packages are installed into it (use a copy)
#   OUT     directory for logs and results.tsv (default a temporary directory)
#
# Runs twice: with ISH_NETLINK_STUB=1 (interface snapshots, see
# docs/NETLINK_TAILSCALE.md) and without. Each check is recorded in
# $OUT/results.tsv as works or fails; failing runs keep an ISH_SYSTRACE
# summary of the system calls that returned errors. Exit status 1 when the
# daemon does not reach the logged-out state with the stub enabled.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
ISH=$(realpath "${ISH:-$REPO/build-arm64-linux/ish}")
FAKEFS=$(realpath "${FAKEFS:-$REPO/alpine-arm64-fakefs}")
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"
OUT=$(realpath "$OUT")
RESULTS=$OUT/results.tsv
: > "$RESULTS"

record() {
    local detail=${3:-}
    [ -f "$detail" ] && detail=$(tail -n 5 "$detail" | tr '\t\n|' '  /' | cut -c1-400)
    printf '%s\t%s\t%s\n' "$1" "$2" "$detail" >> "$RESULTS"
    echo "check $1: $2"
}

guest() {
    timeout -k 10 "$1" "$ISH" -f "$FAKEFS" /bin/sh -c \
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root; $2"
}

guest "${INSTALL_TIMEOUT:-900}" 'grep -q nameserver /etc/resolv.conf 2>/dev/null || echo "nameserver 1.1.1.1" > /etc/resolv.conf
apk add --no-progress tailscale netcat-openbsd dropbear openssh-client-default openssh-keygen && tailscaled --version | head -1' \
    > "$OUT/install.log" 2>&1
if [ $? = 0 ]; then record tailscale.install works "$OUT/install.log"
else record tailscale.install fails "$OUT/install.log"; exit 1; fi

# The guest side of one run. Ports are fixed; the daemon's WireGuard port is
# chosen by the system (--port=0). State goes to a guest directory.
read -r -d '' PROBE <<'EOF'
set -u
st=/var/lib/tailscale-userspace-test
rm -rf "$st"; mkdir -p "$st" /run
sock=/run/tailscale-userspace-test.sock
tailscaled --tun=userspace-networking --statedir="$st" --socket="$sock" --port=0 \
    --socks5-server=127.0.0.1:11055 --outbound-http-proxy-listen=127.0.0.1:11056 \
    > /tmp/tailscaled.log 2>&1 &
daemon=$!
state=
i=0
while [ $i -lt 90 ]; do
    state=$(tailscale --socket="$sock" status --json 2>/dev/null | sed -n 's/.*"BackendState": *"\([A-Za-z]*\)".*/\1/p' | head -n 1)
    [ -n "$state" ] && break
    kill -0 "$daemon" 2>/dev/null || break
    sleep 2; i=$((i + 1))
done
echo "backend-state=${state:-none}"
tailscale --socket="$sock" status 2>&1 | head -n 3
# SOCKS5 greeting: version 5, one method, no authentication -> 05 00.
printf '\005\001\000' | nc -w 5 127.0.0.1 11055 | od -An -tx1 | tr -d ' \n' | sed 's/^/socks5-reply=/'; echo
# HTTP proxy: a CONNECT to a closed local port must get an HTTP status line.
printf 'CONNECT 127.0.0.1:9 HTTP/1.1\r\nHost: 127.0.0.1:9\r\n\r\n' | nc -w 10 127.0.0.1 11056 | head -n 1 | tr -d '\r' | sed 's/^/http-proxy-reply=/'
# An SSH login through the SOCKS5 proxy with OpenSSH's ProxyCommand, to a
# dropbear server on this guest, by loopback and by the host's LAN address.
mkdir -p /root/.ssh /tmp/tsd-ssh && chmod 700 /root/.ssh
[ -f /tmp/tsd-ssh/id ] || ssh-keygen -q -t ed25519 -N '' -f /tmp/tsd-ssh/id
[ -f /tmp/tsd-ssh/host ] || dropbearkey -t ed25519 -f /tmp/tsd-ssh/host > /dev/null 2>&1
cp /tmp/tsd-ssh/id.pub /root/.ssh/authorized_keys && chmod 600 /root/.ssh/authorized_keys
dropbear -F -E -s -p 18022 -r /tmp/tsd-ssh/host -P /tmp/tsd-ssh/pid > /tmp/tsd-ssh/dropbear.log 2>&1 &
sleep 3
for target in 127.0.0.1 __LAN__; do
    [ -n "$target" ] || continue
    timeout 90 ssh -v -F /dev/null -i /tmp/tsd-ssh/id -o BatchMode=yes -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null -o ConnectTimeout=60 \
        -o 'ProxyCommand=nc -X 5 -x 127.0.0.1:11055 %h %p' -p 18022 "root@$target" "echo via-socks5-ok-$target" \
        > /tmp/tsd-ssh/client.log 2>&1
    echo "proxycommand-$target-rc=$?"
    grep -E "via-socks5-ok|debug1: (Connecting|Executing proxy|Remote protocol|Authenticated)|Connection|timed out|refused" /tmp/tsd-ssh/client.log | head -n 8
done
kill "$(cat /tmp/tsd-ssh/pid)" 2>/dev/null
kill "$daemon" 2>/dev/null; sleep 2; kill -9 "$daemon" 2>/dev/null
echo '--- tailscaled log'
tail -n 40 /tmp/tailscaled.log
EOF

LAN=$(ip -4 -o route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
PROBE=${PROBE//__LAN__/$LAN}

run_mode() {
    local mode=$1 stub=$2 log=$OUT/$1.log
    ISH_NETLINK_STUB=$stub guest 600 "$PROBE" > "$log" 2>&1
    if ! grep -Eq '^backend-state=(NeedsLogin|Stopped)$' "$log"; then
        # Again with every system call traced, keeping only the failures.
        ISH_NETLINK_STUB=$stub ISH_SYSTRACE=1 guest 900 "$PROBE" 2>&1 >/dev/null |
            python3 -I "$REPO/tools/inbound/tests/systrace-errors.py" - > "$OUT/$mode.errors" 2>&1
    fi
    grep -E '^(backend-state|socks5-reply|http-proxy-reply|proxycommand-.*-rc)=|^via-socks5' "$log" > "$OUT/$mode.short"
    # Logged out and waiting for a login is the expected state without an account.
    if grep -Eq '^backend-state=(NeedsLogin|Stopped)$' "$log"; then
        record "tailscale.$mode.daemon" works "$OUT/$mode.short"
    else
        cat "$OUT/$mode.errors" >> "$OUT/$mode.short" 2>/dev/null
        record "tailscale.$mode.daemon" fails "$OUT/$mode.short"
    fi
    grep -q '^socks5-reply=0500' "$log" && record "tailscale.$mode.socks5" works "$OUT/$mode.short" ||
        record "tailscale.$mode.socks5" fails "$OUT/$mode.short"
    grep -q '^http-proxy-reply=HTTP/' "$log" && record "tailscale.$mode.http-proxy" works "$OUT/$mode.short" ||
        record "tailscale.$mode.http-proxy" fails "$OUT/$mode.short"
    grep -q '^via-socks5-ok-127.0.0.1' "$log" && record "tailscale.$mode.ssh-proxycommand-loopback" works "$OUT/$mode.short" ||
        record "tailscale.$mode.ssh-proxycommand-loopback" fails "$OUT/$mode.short"
    grep -q "^via-socks5-ok-$LAN" "$log" && record "tailscale.$mode.ssh-proxycommand-lan" works "$OUT/$mode.short" ||
        record "tailscale.$mode.ssh-proxycommand-lan" fails "$OUT/$mode.short"
}

run_mode netlink-stub 1
run_mode no-netlink-stub 0
grep -q $'^tailscale.netlink-stub.daemon\tworks' "$RESULTS"
