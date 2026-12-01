#!/usr/bin/env bash
# End-to-end checks for reaching the guest from the host: SSH servers set up
# with termios-sshd, file transfer, port forwarding, shared terminal sessions
# with termios-session, mosh, web and file servers. Runs on an AArch64 Linux
# host with a built CLI and an Alpine fakefs.
#
# Environment:
#   ISH       path to the ish binary (default build-arm64-linux/ish)
#   FAKEFS    Alpine fakefs directory (default alpine-arm64-fakefs); packages
#             are installed into it, so use a copy
#   WORK      scratch directory (default a new temporary directory)
#   ONLY      space-separated phase names to run (default all): setup
#             sessions dropbear openssh lan servers netlink
#
# Every check is recorded as works, fails or skipped in $WORK/results.tsv with
# the last lines of its log; check-expected.sh compares them with the list
# of checks that must work. The console instance runs without the
# route-netlink switch, as the app does; the netlink phase repeats the
# servers that need interface addresses with ISH_NETLINK_STUB=1.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
REPO=$(cd "$KIT/../.." && pwd)
ISH=${ISH:-$REPO/build-arm64-linux/ish}
FAKEFS=${FAKEFS:-$REPO/alpine-arm64-fakefs}
WORK=${WORK:-$(mktemp -d)}
ONLY=${ONLY:-}
ISH=$(realpath -e "$ISH") || exit 2
FAKEFS=$(realpath -e "$FAKEFS") || exit 2
mkdir -p "$WORK"
WORK=$(realpath "$WORK")
CTL=$WORK/ctl
LOGS=$WORK/logs
RESULTS=$WORK/results.tsv
mkdir -p "$CTL" "$LOGS"
: > "$RESULTS"
export LANG=C.UTF-8 LC_ALL=C.UTF-8 TERM=xterm-256color

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*" >&2; }

# record NAME works|fails|skipped LOGFILE-or-text
record() {
    local name=$1 result=$2 detail=${3:-}
    if [ -f "$detail" ]; then
        detail=$(tail -n 6 "$detail" | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g; s/\x1b[()][A-Z0-9]//g' | tr '\n' ' ' | cut -c1-400)
    fi
    detail=$(printf '%s' "$detail" | tr '\t\n|' '  /')
    printf '%s\t%s\t%s\n' "$name" "$result" "$detail" >> "$RESULTS"
    log "check $name: $result"
}

# check NAME LOG COMMAND...: record works when COMMAND succeeds.
check() {
    local name=$1 logf=$2
    shift 2
    if "$@"; then record "$name" works "$logf"; else record "$name" fails "$logf"; fi
}

want() { [ -z "$ONLY" ] || case " $ONLY " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

has() { tr -d '\r' < "$1" 2>/dev/null | grep -Eq -- "$2"; }

# ---------------------------------------------------------------------------
# Guest control. The console instance runs a small agent that executes
# request files from the bind-mounted control directory, so the host can run
# guest commands while the same guest serves SSH and owns the console.

cat > "$CTL/agent.sh" <<'EOF'
#!/bin/sh
# Runs /mnt/ctl/req.N in order, writing res.N.out and then res.N.rc.
n=0
while [ ! -e /mnt/ctl/stop ]; do
    if [ -e "/mnt/ctl/req.$n" ]; then
        t=$(sed -n '1s/^# timeout=//p' "/mnt/ctl/req.$n")
        timeout -s KILL "${t:-120}" sh "/mnt/ctl/req.$n" > "/mnt/ctl/res.$n.out" 2>&1 < /dev/null
        echo $? > "/mnt/ctl/res.$n.tmp"
        mv "/mnt/ctl/res.$n.tmp" "/mnt/ctl/res.$n.rc"
        n=$((n + 1))
    else
        sleep 0.2
    fi
done
EOF

# gx [-t SECONDS] SCRIPT: run SCRIPT in the live guest; print its output and
# return its status (124 when the agent did not answer in time). The request
# counter is a file, so gx also works inside pipelines and subshells.
gx() {
    local t=120
    if [ "$1" = -t ]; then t=$2; shift 2; fi
    local n
    n=$(cat "$CTL/next" 2>/dev/null || echo 0)
    echo $((n + 1)) > "$CTL/next"
    printf '# timeout=%s\nexport PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TERM=xterm-256color\n%s\n' "$t" "$1" > "$CTL/req.$n.tmp"
    mv "$CTL/req.$n.tmp" "$CTL/req.$n"
    local deadline=$((SECONDS + t + 30))
    while [ ! -e "$CTL/res.$n.rc" ]; do
        if [ "$SECONDS" -ge "$deadline" ]; then
            cat "$CTL/res.$n.out" 2>/dev/null
            echo "gx: no answer from the guest agent in ${t}s"
            return 124
        fi
        sleep 0.2
    done
    cat "$CTL/res.$n.out"
    return "$(cat "$CTL/res.$n.rc")"
}

BINDS="/mnt/ctl=$CTL:rw,/mnt/kit=$KIT:ro"
CONSOLE_PID=
CONSOLE_IN=$WORK/console.in
CONSOLE_LOG=$LOGS/console.log

# guest_once SECONDS SCRIPT: a separate guest run with piped stdio. Only while
# the console instance is stopped: two instances must not share the fakefs.
guest_once() {
    local t=$1; shift
    ISH_BIND_MOUNTS=$BINDS timeout -k 10 "$t" "$ISH" -f "$FAKEFS" /bin/sh -c \
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root; $1"
}

console_start() {
    rm -f "$CTL/stop" "$CTL"/req.* "$CTL"/res.* "$CTL/next"
    rm -f "$CONSOLE_IN"
    mkfifo "$CONSOLE_IN"
    : > "$CONSOLE_LOG"
    ISH_BIND_MOUNTS=$BINDS python3 -I "$HERE/ptyrun.py" "$CONSOLE_IN" "$CONSOLE_LOG" -- \
        "$ISH" -f "$FAKEFS" /bin/sh -c 'sh /mnt/ctl/agent.sh </dev/null >/mnt/ctl/agent.log 2>&1 & cd /root; exec /bin/sh -l' &
    CONSOLE_PID=$!
    gx -t 60 'echo agent-ready' > "$LOGS/agent-start.log" 2>&1
    if ! grep -q agent-ready "$LOGS/agent-start.log"; then
        log "guest agent did not start"
        cat "$CONSOLE_LOG" "$CTL/agent.log" >&2 2>/dev/null
        return 1
    fi
}

console_stop() {
    [ -n "$CONSOLE_PID" ] || return 0
    touch "$CTL/stop"
    kill "$CONSOLE_PID" 2>/dev/null
    pkill -f "$ISH -f $FAKEFS" 2>/dev/null
    sleep 2
    pkill -9 -f "$ISH -f $FAKEFS" 2>/dev/null
    wait "$CONSOLE_PID" 2>/dev/null
    CONSOLE_PID=
}

# feed FIFO FORMAT [ARG...]: type into a terminal's input FIFO. Opening a
# FIFO whose reader has exited blocks for ever, so give up after 10 seconds.
feed() {
    local f=$1
    shift
    timeout 10 bash -c 'f=$1; shift; printf "$@" > "$f"' feed "$f" "$@" ||
        log "feed: nobody reads $f"
}

# Type into the console (\r ends a line, as a terminal does).
console_type() { feed "$CONSOLE_IN" '%b' "$1"; }

# wait_for FILE PATTERN SECONDS: wait until FILE contains PATTERN (ERE).
wait_for() {
    local file=$1 pattern=$2 end=$((SECONDS + ${3:-30}))
    while [ "$SECONDS" -lt "$end" ]; do
        has "$file" "$pattern" && return 0
        sleep 0.5
    done
    return 1
}

cleanup() {
    jobs -p | xargs -r kill 2>/dev/null
    console_stop
    for m in "$WORK"/mnt-*; do [ -d "$m" ] && fusermount -uz "$m" 2>/dev/null; done
}
trap cleanup EXIT

lan_address() { ip -4 -o route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p'; }
LAN=$(lan_address)

# ---------------------------------------------------------------------------
# Setup: DNS, repositories, the packages under test and the kit's scripts.

PACKAGES="openssh-keygen openssh-client-default dropbear openssh-server openssh-sftp-server
rsync tmux screen dtach abduco mosh-server python3 busybox-extras rclone dufs samba-server
samba-common-tools samba-client gcompat ncurses-terminfo-base apache2-utils"

phase_setup() {
    log "guest setup"
    local ns
    ns=$(awk '/^nameserver/ {print $2; exit}' /run/systemd/resolve/resolv.conf 2>/dev/null)
    guest_once 300 "echo 'nameserver ${ns:-1.1.1.1}' > /etc/resolv.conf; cat /etc/apk/repositories; apk update" \
        > "$LOGS/setup-apk-update.log" 2>&1
    local rc=$?
    record setup.apk-update "$([ $rc = 0 ] && echo works || echo fails)" "$LOGS/setup-apk-update.log"
    # One transaction for everything; if it fails, package by package so
    # each missing one is reported on its own.
    log "apk add (all packages)"
    if guest_once 1200 "apk add --no-progress $(echo $PACKAGES)" > "$LOGS/pkg-all.log" 2>&1; then
        for p in $PACKAGES; do record "pkg.$p" works "installed with the others"; done
    else
        for p in $PACKAGES; do
            log "apk add $p"
            guest_once 300 "apk add --no-progress $p" > "$LOGS/pkg-$p.log" 2>&1
            record "pkg.$p" "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/pkg-$p.log"
        done
    fi
    guest_once 60 "cat /etc/alpine-release; apk info -v 2>/dev/null | grep -E '^(dropbear|openssh-server|tmux|screen|dtach|abduco|mosh-server|rsync|rclone|dufs|samba-server|gcompat|python3)-[0-9]' | sort" \
        > "$LOGS/setup-versions.log" 2>&1
}

install_kit() {
    guest_once 60 'install -m 755 /mnt/kit/termios-sshd /mnt/kit/termios-session /usr/local/bin/ && termios-sshd help | head -n 1' \
        > "$LOGS/kit-install.log" 2>&1
    check kit.install "$LOGS/kit-install.log" has "$LOGS/kit-install.log" '^Usage: termios-sshd'
}

# ---------------------------------------------------------------------------
# Client side: throwaway keys and an ssh_config that every client tool reads.

SSHCFG=$WORK/ssh_config
host_keys() {
    rm -f "$WORK/id_ed25519" "$WORK/id_ed25519.pub" "$WORK"/known_hosts*
    ssh-keygen -q -t ed25519 -N '' -C inbound-test -f "$WORK/id_ed25519"
    cp "$WORK/id_ed25519.pub" "$CTL/client.pub"
}

# write_sshcfg PORT [ADDRESS]: each port has its own known_hosts file, since
# each server has its own host key under the same alias.
write_sshcfg() {
    cat > "$SSHCFG" <<EOF
Host guest
    HostName ${2:-127.0.0.1}
    Port $1
    User root
    IdentityFile $WORK/id_ed25519
    IdentitiesOnly yes
    UserKnownHostsFile $WORK/known_hosts-$1
    StrictHostKeyChecking accept-new
    HostKeyAlias inbound-guest
    BatchMode yes
    ConnectTimeout 90
    ServerAliveInterval 15
    LogLevel ERROR
EOF
}

S() { timeout -k 5 "${T:-120}" ssh -F "$SSHCFG" "$@"; }

# Start an ssh -tt connection on a terminal fed from a FIFO; sets SP (pid)
# and SIN (fifo). The output goes to $LOGS/NAME.log.
ssh_term() {
    local name=$1 cmd=$2
    SIN=$WORK/$name.in
    rm -f "$SIN"; mkfifo "$SIN"
    : > "$LOGS/$name.log"
    python3 -I "$HERE/ptyrun.py" "$SIN" "$LOGS/$name.log" -- ssh -F "$SSHCFG" -tt guest "$cmd" &
    SP=$!
}

end_term() { kill "$1" 2>/dev/null; wait "$1" 2>/dev/null; }

# ---------------------------------------------------------------------------
# Emulator facts that explain failures below.

phase_kernel() {
    # screen opens a pty pair, closes the slave, then sets packet mode on the
    # master. Linux allows that; the emulator hangs the master up when the
    # slave closes and fails every later ioctl on it with EIO.
    gx -t 60 'python3 -I -c "
import os, pty, fcntl, termios, struct
m, s = pty.openpty()
name = os.ttyname(s)
os.close(s)
try:
    fcntl.ioctl(m, termios.TIOCPKT, struct.pack(\"i\", 1))
    print(\"ioctl-after-slave-close-ok\")
except OSError as e:
    print(\"ioctl-after-slave-close-failed\", e)
s = os.open(name, os.O_RDWR | os.O_NOCTTY)
os.write(s, b\"x\\n\")
try:
    print(\"master-read-after-reopen\", os.read(m, 16))
except OSError as e:
    print(\"master-read-after-reopen-failed\", e)
"' > "$LOGS/kernel-pty.log" 2>&1
    check kernel.pty-master-after-slave-close "$LOGS/kernel-pty.log" \
        has "$LOGS/kernel-pty.log" 'ioctl-after-slave-close-ok'
    check kernel.pty-master-read-after-slave-reopen "$LOGS/kernel-pty.log" \
        has "$LOGS/kernel-pty.log" "master-read-after-reopen b'x"
    # Output a program wrote just before its terminal closed must still reach
    # the master (Linux delivers it, then EIO). ssh -t with a short command
    # and mosh's start-up line depend on this.
    gx -t 60 'python3 -I -c "
import os, pty
m, s = pty.openpty()
os.write(s, b\"last-words\\n\")
os.close(s)
try:
    print(\"master-read-after-slave-close\", os.read(m, 64))
except OSError as e:
    print(\"master-read-after-slave-close-failed\", e)
"' > "$LOGS/kernel-pty-drain.log" 2>&1
    check kernel.pty-output-kept-after-slave-close "$LOGS/kernel-pty-drain.log" \
        has "$LOGS/kernel-pty-drain.log" "master-read-after-slave-close b'last-words"
    # OpenSSH's sftp-server and sshd make themselves undumpable and exit when
    # prctl(PR_SET_DUMPABLE) fails.
    gx -t 60 'python3 -I -c "
import ctypes
libc = ctypes.CDLL(None, use_errno=True)
print(\"set-0\", libc.prctl(4, 0, 0, 0, 0))
print(\"get\", libc.prctl(3, 0, 0, 0, 0))
print(\"set-1\", libc.prctl(4, 1, 0, 0, 0))
print(\"get\", libc.prctl(3, 0, 0, 0, 0))
print(\"set-7\", libc.prctl(4, 7, 0, 0, 0), ctypes.get_errno())
"' > "$LOGS/kernel-prctl.log" 2>&1
    check kernel.prctl-dumpable "$LOGS/kernel-prctl.log" eval \
        "[ \"\$(tr '\n' ' ' < '$LOGS/kernel-prctl.log')\" = 'set-0 0 get 0 set-1 0 get 1 set-7 -1 22 ' ]"
    # Interface enumeration (getifaddrs) without the route-netlink switch.
    gx -t 60 'python3 -I -c "
import socket
try:
    print(\"interfaces\", socket.if_nameindex())
except OSError as e:
    print(\"if_nameindex-failed\", e)
"; ip -o -4 addr 2>&1 | head -n 3' > "$LOGS/kernel-ifaddrs.log" 2>&1
    check kernel.interface-list-without-netlink "$LOGS/kernel-ifaddrs.log" \
        has "$LOGS/kernel-ifaddrs.log" '^interfaces \['
}

# ---------------------------------------------------------------------------
# termios-sshd and the client battery.

# kit_server NAME SERVER PORT [LISTEN]: set up, add the client key and start.
kit_server() {
    local name=$1 server=$2 port=$3 listen=${4:-loopback}
    gx -t 240 "termios-sshd setup --server $server --port $port --listen $listen --no-install -y &&
termios-sshd add-key -y /mnt/ctl/client.pub &&
termios-sshd start" > "$LOGS/kit-$name-start.log" 2>&1
    check "kit.sshd.$name.start" "$LOGS/kit-$name-start.log" has "$LOGS/kit-$name-start.log" "listening on .* port $port \(SSH-2.0"
}

kit_status() {
    local s=$1 port=$2
    gx -t 60 'termios-sshd status; echo status-rc=$?' > "$LOGS/kit-$s-status.log" 2>&1
    check "kit.sshd.$s.status" "$LOGS/kit-$s-status.log" eval \
        "has '$LOGS/kit-$s-status.log' 'running \\(pid' && has '$LOGS/kit-$s-status.log' 'ssh -p $port root@127.0.0.1' &&
         has '$LOGS/kit-$s-status.log' 'SHA256:' && has '$LOGS/kit-$s-status.log' '^status-rc=0' &&
         ! has '$LOGS/kit-$s-status.log' 'PRIVATE KEY'"
    gx -t 90 'termios-sshd doctor; echo doctor-rc=$?' > "$LOGS/kit-$s-doctor.log" 2>&1
    check "kit.sshd.$s.doctor" "$LOGS/kit-$s-doctor.log" has "$LOGS/kit-$s-doctor.log" '^doctor-rc=0'
}

kit_stop() {
    local s=$1 port=$2
    gx -t 60 "termios-sshd stop; termios-sshd status > /dev/null; echo status-rc=\$?; nc -w 3 127.0.0.1 $port < /dev/null; echo nc-rc=\$?" \
        > "$LOGS/kit-$s-stop.log" 2>&1
    check "kit.sshd.$s.stop" "$LOGS/kit-$s-stop.log" eval \
        "has '$LOGS/kit-$s-stop.log' '^Stopped' && has '$LOGS/kit-$s-stop.log' '^status-rc=3' && ! has '$LOGS/kit-$s-stop.log' SSH-2.0"
}

ssh_battery() {
    local s=$1 l=$LOGS/$1
    mkdir -p "$l"

    T=180 S guest 'echo exec-ok; id -un; echo "$0"' > "$l/exec.log" 2>&1
    if grep -q exec-ok "$l/exec.log"; then record "ssh.$s.exec" works "$l/exec.log"
    else record "ssh.$s.exec" fails "$l/exec.log"; return; fi
    # Commands run without a login shell get the server's PATH.
    T=60 S guest 'echo "PATH=$PATH"; command -v termios-session || echo not-found' > "$l/exec-path.log" 2>&1
    check "ssh.$s.exec-path-has-usr-local" "$l/exec-path.log" has "$l/exec-path.log" '^/usr/local/bin/termios-session'

    # An interactive login on a terminal: pty allocation, prompt, echo.
    local in=$WORK/$s-login.in
    rm -f "$in"; mkfifo "$in"
    : > "$l/login.log"
    python3 -I "$HERE/ptyrun.py" "$in" "$l/login.log" -- ssh -F "$SSHCFG" -t guest &
    local p=$!
    if wait_for "$l/login.log" '[#$] ' 90; then
        feed "$in" 'echo login-$((6*7)); tty; stty size\r'
        wait_for "$l/login.log" 'login-42' 30
        check "ssh.$s.login" "$l/login.log" has "$l/login.log" '^login-42'
        check "ssh.$s.pty" "$l/login.log" eval "has '$l/login.log' '^/dev/pts/[0-9]+' && has '$l/login.log' '^40 120'"
        feed "$in" 'exit\r'
    else
        record "ssh.$s.login" fails "$l/login.log"
        record "ssh.$s.pty" fails "$l/login.log"
    fi
    sleep 2; end_term "$p"

    # Password authentication must not be offered.
    T=60 ssh -F "$SSHCFG" -o BatchMode=yes -o PreferredAuthentications=password,keyboard-interactive \
        -o PubkeyAuthentication=no guest true > "$l/nopass.log" 2>&1
    check "ssh.$s.key-only" "$l/nopass.log" has "$l/nopass.log" 'Permission denied \(publickey\)'

    # Files.
    local data=$WORK/data-$s
    rm -rf "$data"; mkdir -p "$data/tree/sub"
    head -c 300000 /dev/urandom > "$data/blob"
    echo one > "$data/tree/a"; echo two > "$data/tree/sub/b"
    T=60 S guest 'rm -rf /tmp/xfer; mkdir -p /tmp/xfer' >/dev/null 2>&1

    T=60 S guest 'ls -l /usr/lib/ssh/sftp-server /usr/libexec/sftp-server 2>&1; for b in /usr/sbin/dropbear /usr/sbin/sshd; do [ -f $b ] && grep -ao "/usr/[a-z/]*sftp-server" $b | sort -u | sed "s|^|$b: |"; done' \
        > "$l/sftp-paths.log" 2>&1

    timeout 180 scp -F "$SSHCFG" "$data/blob" guest:/tmp/xfer/blob-scp > "$l/scp.log" 2>&1 &&
        timeout 180 scp -F "$SSHCFG" guest:/tmp/xfer/blob-scp "$data/blob-scp.back" >> "$l/scp.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-scp.back" >> "$l/scp.log" 2>&1
    record "ssh.$s.scp" "$([ $? = 0 ] && echo works || echo fails)" "$l/scp.log"

    timeout 180 scp -O -F "$SSHCFG" "$data/blob" guest:/tmp/xfer/blob-scpO > "$l/scp-legacy.log" 2>&1 &&
        timeout 180 scp -O -F "$SSHCFG" guest:/tmp/xfer/blob-scpO "$data/blob-scpO.back" >> "$l/scp-legacy.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-scpO.back" >> "$l/scp-legacy.log" 2>&1
    record "ssh.$s.scp-legacy" "$([ $? = 0 ] && echo works || echo fails)" "$l/scp-legacy.log"

    printf 'put %s /tmp/xfer/blob-sftp\nget /tmp/xfer/blob-sftp %s\nls -l /tmp/xfer\n' "$data/blob" "$data/blob-sftp.back" > "$data/batch"
    timeout 180 sftp -F "$SSHCFG" -b "$data/batch" guest > "$l/sftp.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-sftp.back" >> "$l/sftp.log" 2>&1
    local rc=$?
    [ $rc = 0 ] || cat "$l/sftp-paths.log" >> "$l/sftp.log"
    record "ssh.$s.sftp" "$([ $rc = 0 ] && echo works || echo fails)" "$l/sftp.log"

    # The SFTP server run directly in the guest with an INIT request
    # (version 3): a working server answers with a VERSION packet (type 2).
    gx -t 60 'printf "\000\000\000\005\001\000\000\000\003" | /usr/lib/ssh/sftp-server -e -l DEBUG3 > /tmp/sftp-reply 2> /tmp/sftp-err; echo rc=$?; od -An -tx1 /tmp/sftp-reply | head -n 2; tail -n 5 /tmp/sftp-err' \
        > "$l/sftp-direct.log" 2>&1
    check "ssh.$s.sftp-server-direct" "$l/sftp-direct.log" has "$l/sftp-direct.log" '^ *00 00 00 [0-9a-f]{2} 02 00 00 00 03'

    # The same SFTP server started as a program over an exec channel.
    rm -f "$data/blob-sftpx.back"
    printf 'get /tmp/xfer/blob-scpO %s\n' "$data/blob-sftpx.back" > "$data/batchx"
    timeout 180 sftp -F "$SSHCFG" -s /usr/lib/ssh/sftp-server -b "$data/batchx" guest > "$l/sftp-exec.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-sftpx.back" >> "$l/sftp-exec.log" 2>&1
    record "ssh.$s.sftp-server-exec" "$([ $? = 0 ] && echo works || echo fails)" "$l/sftp-exec.log"

    timeout 300 rsync -a -e "ssh -F $SSHCFG" "$data/tree/" guest:/tmp/xfer/rsync/ > "$l/rsync.log" 2>&1 &&
        echo changed > "$data/tree/a" &&
        timeout 300 rsync -av -e "ssh -F $SSHCFG" "$data/tree/" guest:/tmp/xfer/rsync/ >> "$l/rsync.log" 2>&1 &&
        timeout 300 rsync -a -e "ssh -F $SSHCFG" guest:/tmp/xfer/rsync/ "$data/tree-back/" >> "$l/rsync.log" 2>&1 &&
        diff -r "$data/tree" "$data/tree-back" >> "$l/rsync.log" 2>&1
    record "ssh.$s.rsync" "$([ $? = 0 ] && echo works || echo fails)" "$l/rsync.log"

    # sshfs: mount the guest's /tmp/xfer, read and write through it. A
    # stalled mount would block these for ever; each is bounded.
    local mnt=$WORK/mnt-$s
    mkdir -p "$mnt"
    if command -v sshfs >/dev/null; then
        timeout 120 sshfs -F "$SSHCFG" -o reconnect guest:/tmp/xfer "$mnt" > "$l/sshfs.log" 2>&1 &&
            timeout 120 cmp "$data/blob" "$mnt/blob-scpO" >> "$l/sshfs.log" 2>&1 &&
            timeout 60 sh -c 'echo via-sshfs > "$1/from-sshfs"' sh "$mnt" >> "$l/sshfs.log" 2>&1 &&
            T=60 S guest 'cat /tmp/xfer/from-sshfs' 2>&1 | tee -a "$l/sshfs.log" | grep -q via-sshfs
        record "ssh.$s.sshfs" "$([ $? = 0 ] && echo works || echo fails)" "$l/sshfs.log"
        fusermount -uz "$mnt" 2>/dev/null
    else
        record "ssh.$s.sshfs" skipped "sshfs not installed on the host"
    fi

    # Remote editor prerequisites: exec channels through sh -c, a POSIX
    # shell, and the architecture and C library probes editors run first.
    T=60 S guest "sh -c 'echo \$((1+1)); uname -sm; command -v sh; ls /lib/ld-musl-aarch64.so.1; ldd --version 2>&1 | head -1'" > "$l/editor-probe.log" 2>&1
    check "ssh.$s.exec-sh-c" "$l/editor-probe.log" eval "has '$l/editor-probe.log' '^2$' && has '$l/editor-probe.log' 'Linux aarch64'"

    # Port forwarding. The guest web server serves a marker file.
    gx -t 60 "mkdir -p /srv/www && echo marker-$s > /srv/www/marker.txt
(cd /srv/www && python3 -m http.server 18080 --bind 127.0.0.1 > /tmp/http-$s.log 2>&1 &)
sleep 4; wget -qO- http://127.0.0.1:18080/marker.txt" > "$l/http-guest.log" 2>&1

    local f ok
    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -L 28080:127.0.0.1:18080 guest > "$l/fwd-L.log" 2>&1 &
    f=$!; ok=1
    for _ in $(seq 60); do curl -fsS --max-time 10 http://127.0.0.1:28080/marker.txt >> "$l/fwd-L.log" 2>/dev/null && { ok=0; break; }; sleep 1; done
    end_term "$f"
    has "$l/fwd-L.log" "marker-$s" || ok=1
    record "ssh.$s.forward-L" "$([ $ok = 0 ] && echo works || echo fails)" "$l/fwd-L.log"

    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -D 21080 guest > "$l/fwd-D.log" 2>&1 &
    f=$!; ok=1
    for _ in $(seq 60); do curl -fsS --max-time 10 --socks5-hostname 127.0.0.1:21080 http://127.0.0.1:18080/marker.txt >> "$l/fwd-D.log" 2>/dev/null && { ok=0; break; }; sleep 1; done
    end_term "$f"
    has "$l/fwd-D.log" "marker-$s" || ok=1
    record "ssh.$s.forward-D" "$([ $ok = 0 ] && echo works || echo fails)" "$l/fwd-D.log"

    mkdir -p "$WORK/hostweb"; echo "host-marker-$s" > "$WORK/hostweb/m.txt"
    (cd "$WORK/hostweb" && exec python3 -m http.server 29090 --bind 127.0.0.1) > /dev/null 2>&1 &
    local hw=$!
    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -R 39090:127.0.0.1:29090 guest > "$l/fwd-R.log" 2>&1 &
    f=$!
    sleep 8
    gx -t 90 'for i in $(seq 30); do wget -qO- http://127.0.0.1:39090/m.txt && exit 0; sleep 2; done; exit 1' >> "$l/fwd-R.log" 2>&1
    check "ssh.$s.forward-R" "$l/fwd-R.log" has "$l/fwd-R.log" "host-marker-$s"
    end_term "$f"; end_term "$hw"

    gx -t 30 "pkill -f 'http.server 18080'" >/dev/null 2>&1
}

# ---------------------------------------------------------------------------
# Terminal multiplexers.

sessions_noterm() {
    gx -t 90 'tmux new-session -d -s probe "sh -c \"echo inside-tmux; sleep 600\""; echo rc=$?; sleep 2; tmux ls; tmux capture-pane -p -t probe; tmux kill-session -t probe' > "$LOGS/tmux-detached.log" 2>&1
    check session.tmux.detached "$LOGS/tmux-detached.log" has "$LOGS/tmux-detached.log" '^inside-tmux'

    gx -t 90 'screen -dmS probe sh -c "echo inside-screen > /tmp/screen-probe; sleep 600"; echo rc=$?; sleep 3; screen -ls; cat /tmp/screen-probe; screen -S probe -X quit' > "$LOGS/screen-detached.log" 2>&1
    check session.screen.detached "$LOGS/screen-detached.log" has "$LOGS/screen-detached.log" '^inside-screen'

    gx -t 90 'dtach -n /tmp/dtach-probe.sock sh -c "echo inside-dtach > /tmp/dtach-probe; sleep 600"; echo rc=$?; sleep 2; cat /tmp/dtach-probe' > "$LOGS/dtach-detached.log" 2>&1
    check session.dtach.detached "$LOGS/dtach-detached.log" has "$LOGS/dtach-detached.log" '^inside-dtach'

    gx -t 90 'abduco -n probe sh -c "echo inside-abduco > /tmp/abduco-probe; sleep 600"; echo rc=$?; sleep 2; cat /tmp/abduco-probe; abduco' > "$LOGS/abduco-detached.log" 2>&1
    check session.abduco.detached "$LOGS/abduco-detached.log" has "$LOGS/abduco-detached.log" '^inside-abduco'
    gx -t 30 'pkill -f "sleep 600"' >/dev/null 2>&1
}

# shared_check NAME CREATE ATTACH DETACH-KEYS: two SSH terminals; A creates,
# B attaches; text typed in A must show in B; B detaches.
shared_check() {
    local name=$1 create=$2 attach=$3 detach=$4
    ssh_term "$name-A" "$create"; local pa=$SP ina=$SIN
    sleep 15
    ssh_term "$name-B" "$attach"; local pb=$SP inb=$SIN
    sleep 15
    feed "$ina" 'echo shared-$((40+2))-%s\r' "$name"
    if wait_for "$LOGS/$name-B.log" "shared-42-$name" 60; then
        feed "$inb" '%b' "$detach"
        record "session.$name.two-ssh" works "$LOGS/$name-B.log"
    else
        { echo '--- A'; tail -c 2000 "$LOGS/$name-A.log"; echo '--- B'; tail -c 2000 "$LOGS/$name-B.log"; } > "$LOGS/$name-two.log"
        record "session.$name.two-ssh" fails "$LOGS/$name-two.log"
    fi
    sleep 3
    feed "$ina" 'exit\r'
    sleep 3
    end_term "$pa"; end_term "$pb"
}

sessions_shared() {
    shared_check tmux 'tmux new-session -s shared' 'tmux attach -t shared' '\002d'
    gx -t 30 'tmux kill-server' >/dev/null 2>&1
    shared_check screen 'screen -S shared' 'screen -x shared' '\001d'
    gx -t 30 'screen -S shared -X quit' >/dev/null 2>&1
    shared_check dtach 'dtach -c /tmp/shared.dtach -z sh' 'dtach -a /tmp/shared.dtach -z' '\034'
    shared_check abduco 'abduco -c shared sh' 'abduco -a shared' '\034'
}

# termios-session: the console (the app's terminal) and SSH clients share
# sessions; an agent-style program is watched read-only.
kit_sessions() {
    console_type 'termios-session main\r'
    sleep 15
    ssh_term kit-session-B '/usr/local/bin/termios-session attach main'; local pb=$SP inb=$SIN
    sleep 15
    feed "$inb" 'echo from-ssh-$((50+5))\r'
    wait_for "$CONSOLE_LOG" 'from-ssh-55' 60
    check kit.session.console-and-ssh "$LOGS/kit-session-B.log" has "$CONSOLE_LOG" 'from-ssh-55'
    console_type 'echo from-console-$((60+6))\r'
    wait_for "$LOGS/kit-session-B.log" 'from-console-66' 60
    check kit.session.ssh-sees-console "$LOGS/kit-session-B.log" has "$LOGS/kit-session-B.log" 'from-console-66'
    T=60 S guest '/usr/local/bin/termios-session detach main' > "$LOGS/kit-session-detach.log" 2>&1
    wait_for "$LOGS/kit-session-B.log" 'detached' 30
    check kit.session.detach "$LOGS/kit-session-B.log" has "$LOGS/kit-session-B.log" 'detached'
    end_term "$pb"

    T=60 S guest '/usr/local/bin/termios-session new agent -- sh -c "i=0; while :; do i=\$((i+1)); echo tick-\$i; sleep 1; done"; /usr/local/bin/termios-session new -d work; /usr/local/bin/termios-session list' \
        > "$LOGS/kit-session-new.log" 2>&1
    check kit.session.new-and-list "$LOGS/kit-session-new.log" eval \
        "has '$LOGS/kit-session-new.log' '^Created agent' && has '$LOGS/kit-session-new.log' '^agent ' && has '$LOGS/kit-session-new.log' '^work '"

    ssh_term kit-session-watch '/usr/local/bin/termios-session watch agent'; local pw=$SP inw=$SIN
    wait_for "$LOGS/kit-session-watch.log" 'tick-[0-9]+' 60
    feed "$inw" 'echo typed-while-watching\r'
    sleep 5
    gx -t 30 'tmux capture-pane -p -t agent' > "$LOGS/kit-session-watch-pane.log" 2>&1
    check kit.session.watch-read-only "$LOGS/kit-session-watch.log" eval \
        "has '$LOGS/kit-session-watch.log' 'tick-[0-9]+' && ! has '$LOGS/kit-session-watch-pane.log' typed-while-watching"
    end_term "$pw"

    T=60 S guest '/usr/local/bin/termios-session log work /tmp/work.log && /usr/local/bin/termios-session send work "echo sent-\$((2+3))" && sleep 3 && tmux capture-pane -p -t work && cat /tmp/work.log' \
        > "$LOGS/kit-session-send.log" 2>&1
    check kit.session.send-and-log "$LOGS/kit-session-send.log" eval \
        "[ \"\$(grep -c '^sent-5' '$LOGS/kit-session-send.log')\" -ge 2 ]"
    T=60 S guest '/usr/local/bin/termios-session kill agent; /usr/local/bin/termios-session kill work; /usr/local/bin/termios-session kill main; /usr/local/bin/termios-session list' \
        > "$LOGS/kit-session-kill.log" 2>&1
    check kit.session.kill "$LOGS/kit-session-kill.log" has "$LOGS/kit-session-kill.log" 'No sessions'
}

# ---------------------------------------------------------------------------
# mosh: the server starts over SSH and the client talks UDP to it.

phase_mosh() {
    T=60 S guest 'LANG=C.UTF-8 mosh-server new -i 127.0.0.1 -p 60001 -- /bin/sleep 5; echo rc=$?' > "$LOGS/mosh-server.log" 2>&1
    check mosh.server-starts "$LOGS/mosh-server.log" has "$LOGS/mosh-server.log" 'MOSH CONNECT 60001'
    if ! command -v mosh >/dev/null; then record mosh.session skipped "mosh not installed on the host"; return; fi
    local in=$WORK/mosh.in
    rm -f "$in"; mkfifo "$in"
    : > "$LOGS/mosh.log"
    python3 -I "$HERE/ptyrun.py" "$in" "$LOGS/mosh.log" -- \
        mosh --ssh="ssh -F $SSHCFG" --server='LANG=C.UTF-8 mosh-server' guest -- sh -c 'echo mosh-$((30+3)); sleep 20' &
    local p=$!
    wait_for "$LOGS/mosh.log" 'mosh-33' 120
    check mosh.session "$LOGS/mosh.log" has "$LOGS/mosh.log" 'mosh-33'
    end_term "$p"
    gx -t 30 'pkill mosh-server' > /dev/null 2>&1
    # Without a terminal for the start-up exchange, mosh-server's first line
    # does not depend on pty output surviving its exit.
    : > "$LOGS/mosh-nopty.log"
    python3 -I "$HERE/ptyrun.py" "$in" "$LOGS/mosh-nopty.log" -- \
        mosh --no-ssh-pty --ssh="ssh -F $SSHCFG" --server='LANG=C.UTF-8 mosh-server' guest -- sh -c 'echo mosh-$((40+4)); sleep 20' &
    p=$!
    wait_for "$LOGS/mosh-nopty.log" 'mosh-44' 120
    check mosh.session-no-ssh-pty "$LOGS/mosh-nopty.log" has "$LOGS/mosh-nopty.log" 'mosh-44'
    end_term "$p"
    gx -t 30 'pkill mosh-server' > /dev/null 2>&1
}

# ---------------------------------------------------------------------------
# Listen addresses: all interfaces, one address, loopback only.

phase_lan() {
    [ -n "$LAN" ] || { record kit.sshd.listen-lan skipped "no LAN address on the host"; return; }
    kit_server lan dropbear 2224 lan
    write_sshcfg 2224 "$LAN"
    T=120 S guest 'echo lan-ok' > "$LOGS/kit-lan-exec.log" 2>&1
    check kit.sshd.listen-lan "$LOGS/kit-lan-exec.log" has "$LOGS/kit-lan-exec.log" '^lan-ok'
    gx -t 60 'termios-sshd status' > "$LOGS/kit-lan-status.log" 2>&1
    check kit.sshd.lan-warning "$LOGS/kit-lan-status.log" has "$LOGS/kit-lan-status.log" 'WARNING: listening on 0.0.0.0'
    kit_stop lan 2224

    kit_server address dropbear 2225 "$LAN"
    write_sshcfg 2225 "$LAN"
    T=120 S guest 'echo address-ok' > "$LOGS/kit-address-exec.log" 2>&1
    check kit.sshd.listen-address "$LOGS/kit-address-exec.log" has "$LOGS/kit-address-exec.log" '^address-ok'
    kit_stop address 2225

    # Loopback only: answers on 127.0.0.1, refuses the LAN address.
    kit_server loopback dropbear 2226 loopback
    { timeout 10 bash -c "exec 3<>/dev/tcp/$LAN/2226" && echo lan-connect-accepted || echo lan-connect-refused; } > "$LOGS/kit-loopback-lan.log" 2>&1
    check kit.sshd.loopback-not-on-lan "$LOGS/kit-loopback-lan.log" has "$LOGS/kit-loopback-lan.log" 'lan-connect-refused'
    kit_stop loopback 2226

    # Under a supervisor: foreground, TERM, pid file removed.
    gx -t 120 'termios-sshd start --foreground > /tmp/fg.log 2>&1 & echo $! > /tmp/fg.pid
i=0; while [ $i -lt 30 ] && ! (sleep 2) | nc 127.0.0.1 2226 2>/dev/null | grep -q SSH-2.0; do sleep 1; i=$((i+1)); done
echo answered-after=$i; termios-sshd status > /dev/null; echo running-rc=$?
kill -TERM $(cat /tmp/fg.pid); sleep 3
kill -0 $(cat /tmp/fg.pid) 2>/dev/null && echo still-running || echo exited
termios-sshd status > /dev/null; echo after-rc=$?
ls /etc/termios-sshd/server.pid 2>&1; cat /tmp/fg.log' > "$LOGS/kit-foreground.log" 2>&1
    check kit.sshd.foreground "$LOGS/kit-foreground.log" eval \
        "has '$LOGS/kit-foreground.log' '^running-rc=0' && has '$LOGS/kit-foreground.log' '^exited' &&
         has '$LOGS/kit-foreground.log' '^after-rc=3' && has '$LOGS/kit-foreground.log' 'No such file'"
}

# ---------------------------------------------------------------------------
# Web and file servers in the guest, reached from the host.

phase_servers() {
    gx -t 60 'mkdir -p /srv/www && echo lan-marker > /srv/www/lan.txt
(cd /srv/www && python3 -m http.server 18081 --bind 0.0.0.0 > /tmp/http-lan.log 2>&1 &)
busybox-extras httpd -p 127.0.0.1:18082 -h /srv/www; echo httpd-rc=$?
sleep 4' > "$LOGS/web-start.log" 2>&1
    curl -fsS --max-time 30 http://127.0.0.1:18081/lan.txt > "$LOGS/web-loopback.log" 2>&1
    check web.python-http.loopback "$LOGS/web-loopback.log" has "$LOGS/web-loopback.log" lan-marker
    if [ -n "$LAN" ]; then
        curl -fsS --max-time 30 "http://$LAN:18081/lan.txt" > "$LOGS/web-lan.log" 2>&1
        check web.python-http.lan "$LOGS/web-lan.log" has "$LOGS/web-lan.log" lan-marker
    else
        record web.python-http.lan skipped "no LAN address on the host"
    fi
    { cat "$LOGS/web-start.log"; curl -fsS --max-time 30 http://127.0.0.1:18082/lan.txt; } > "$LOGS/web-httpd.log" 2>&1
    check web.busybox-httpd "$LOGS/web-httpd.log" has "$LOGS/web-httpd.log" '^lan-marker'

    # WebDAV with rclone: authenticated read and write.
    gx -t 120 'mkdir -p /root/share && echo dav-file > /root/share/hello.txt
rclone serve webdav /root/share --addr 127.0.0.1:18090 --user dav --pass davpass > /tmp/rclone.log 2>&1 &
sleep 20; cat /tmp/rclone.log' > "$LOGS/webdav-rclone.log" 2>&1
    dav_check files.webdav-rclone 18090 "$LOGS/webdav-rclone.log"
    # An outbound TCP connection from a Go program (rclone's HTTP client), to
    # the guest's own web server and to the host's LAN address.
    gx -t 120 "timeout 60 rclone lsf :http: --http-url http://127.0.0.1:18081/ 2>&1 | head -n 3; echo loopback-rc=\$?
timeout 60 rclone lsf :http: --http-url http://${LAN:-127.0.0.1}:18081/ 2>&1 | head -n 3" > "$LOGS/go-outbound.log" 2>&1
    check kernel.go-outbound-connect "$LOGS/go-outbound.log" has "$LOGS/go-outbound.log" '^lan.txt'

    gx -t 30 'pkill rclone' >/dev/null 2>&1
    # The documented form: a bcrypt htpasswd file instead of a password on
    # the command line.
    gx -t 120 'mkdir -p /root/.config/rclone && htpasswd -B -b -c /root/.config/rclone/htpasswd dav davpass 2>&1
rclone serve webdav /root/share --addr 127.0.0.1:18092 --htpasswd /root/.config/rclone/htpasswd > /tmp/rclone-ht.log 2>&1 &
sleep 20; cat /tmp/rclone-ht.log' > "$LOGS/webdav-rclone-htpasswd.log" 2>&1
    dav_check files.webdav-rclone-htpasswd 18092 "$LOGS/webdav-rclone-htpasswd.log"
    gx -t 30 'pkill rclone' >/dev/null 2>&1

    # dufs needs interface addresses; see the netlink phase.
    gx -t 120 'dufs --auth "dav:davpass@/:rw" --allow-upload --bind 127.0.0.1 --port 18091 /root/share > /tmp/dufs.log 2>&1 &
sleep 10; cat /tmp/dufs.log' > "$LOGS/webdav-dufs.log" 2>&1
    dav_check files.webdav-dufs 18091 "$LOGS/webdav-dufs.log"
    gx -t 30 'pkill dufs' >/dev/null 2>&1

    gx -t 300 "$(smb_script)" > "$LOGS/smb.log" 2>&1
    smb_check files.smb-samba "$LOGS/smb.log"
    gx -t 30 'pkill smbd' >/dev/null 2>&1

    # glibc programs through gcompat; copied in, since the bind mount is not
    # executable.
    if command -v gcc >/dev/null; then
        printf '#include <stdio.h>\n#include <gnu/libc-version.h>\nint main(void){printf("glibc-hello %%s\\n", gnu_get_libc_version());return 0;}\n' > "$WORK/hello.c"
        gcc -O1 -o "$CTL/glibc-hello" "$WORK/hello.c"
        gx -t 60 'ls -l /lib/ld-linux-aarch64.so.1 /lib/libc.so.6 2>&1; cp /mnt/ctl/glibc-hello /tmp/glibc-hello && chmod 755 /tmp/glibc-hello && /tmp/glibc-hello' > "$LOGS/gcompat.log" 2>&1
        check gcompat.glibc-binary "$LOGS/gcompat.log" has "$LOGS/gcompat.log" '^glibc-hello'
    fi
}

# dav_check NAME PORT LOG: anonymous access refused, authenticated read,
# write and listing.
dav_check() {
    local name=$1 port=$2 logf=$3
    {
        curl -sS --max-time 60 -o /dev/null -w 'anonymous:%{http_code}\n' "http://127.0.0.1:$port/hello.txt"
        curl -fsS --max-time 60 -u dav:davpass "http://127.0.0.1:$port/hello.txt"
        echo put-ok | curl -fsS --max-time 60 -u dav:davpass -T - "http://127.0.0.1:$port/put-$port.txt" && echo && echo put-done
        curl -fsS --max-time 60 -u dav:davpass -X PROPFIND -H 'Depth: 1' "http://127.0.0.1:$port/" | head -c 300; echo
    } >> "$logf" 2>&1
    check "$name" "$logf" eval "has '$logf' 'anonymous:401' && has '$logf' '^dav-file' && has '$logf' '^put-done'"
}

smb_script() {
    cat <<'EOF'
mkdir -p /root/share /tmp/smb/private /tmp/smb/lock /tmp/smb/state /tmp/smb/cache /tmp/smb/log
echo dav-file > /root/share/hello.txt
cat > /tmp/smb/smb.conf <<CFG
[global]
  server role = standalone server
  smb ports = 14450
  bind interfaces only = no
  map to guest = never
  passdb backend = tdbsam:/tmp/smb/private/passdb.tdb
  private dir = /tmp/smb/private
  lock directory = /tmp/smb/lock
  state directory = /tmp/smb/state
  cache directory = /tmp/smb/cache
  pid directory = /tmp/smb
  log file = /tmp/smb/log/%m.log
  log level = 2
  server min protocol = SMB2_10
  disable netbios = yes
  load printers = no
  change notify = no
  kernel change notify = no
[share]
  path = /root/share
  read only = no
  valid users = root
CFG
printf "smbpass\nsmbpass\n" | smbpasswd -c /tmp/smb/smb.conf -s -a root; echo smbpasswd-rc=$?
smbd -s /tmp/smb/smb.conf --foreground --no-process-group --debug-stdout > /tmp/smb/smbd.out 2>&1 &
sleep 30; tail -20 /tmp/smb/smbd.out; tail -n 30 /tmp/smb/log/*.log 2>/dev/null
EOF
}

smb_check() {
    local name=$1 logf=$2
    if ! command -v smbclient >/dev/null; then record "$name" skipped "smbclient not installed on the host"; return; fi
    timeout 120 smbclient //127.0.0.1/share -p 14450 -U 'root%smbpass' -m SMB3 -c 'ls; get hello.txt /dev/stdout' >> "$logf" 2>&1
    check "$name" "$logf" has "$logf" '^dav-file'
}

# The servers that list interfaces, again with ISH_NETLINK_STUB=1. Separate
# guest runs: the console instance must be stopped first.
phase_netlink() {
    ISH_NETLINK_STUB=1 guest_once 150 'dufs --auth "dav:davpass@/:rw" --allow-upload --bind 127.0.0.1 --port 18093 /root/share > /tmp/dufs-nl.log 2>&1 &
sleep 120; cat /tmp/dufs-nl.log' > "$LOGS/webdav-dufs-netlink.log" 2>&1 &
    local g=$!
    local i=0
    while [ $i -lt 60 ] && ! curl -s -o /dev/null --max-time 5 http://127.0.0.1:18093/; do sleep 2; i=$((i + 1)); done
    dav_check files.webdav-dufs.netlink-stub 18093 "$LOGS/webdav-dufs-netlink-client.log"
    cat "$LOGS/webdav-dufs-netlink-client.log" >> "$LOGS/webdav-dufs-netlink.log"
    wait "$g"

    ISH_NETLINK_STUB=1 guest_once 200 "$(smb_script | sed 's/sleep 30; tail -20/sleep 150; tail -20/')" > "$LOGS/smb-netlink.log" 2>&1 &
    g=$!
    i=0
    while [ $i -lt 60 ] && ! timeout 3 bash -c 'exec 3<>/dev/tcp/127.0.0.1/14450' 2>/dev/null; do sleep 2; i=$((i + 1)); done
    smb_check files.smb-samba.netlink-stub "$LOGS/smb-netlink-client.log"
    wait "$g"
    cat "$LOGS/smb-netlink-client.log" >> "$LOGS/smb-netlink.log"
}

# ---------------------------------------------------------------------------

summary() {
    {
        echo '| Check | Result | Detail |'
        echo '|---|---|---|'
        awk -F'\t' '{printf "| `%s` | %s | %s |\n", $1, ($2 == "fails" ? "**fails**" : $2), $3}' "$RESULTS"
    } > "$WORK/summary.md"
}

main() {
    if want setup; then phase_setup; install_kit; fi
    host_keys
    console_start || { record console.start fails "$CONSOLE_LOG"; summary; return 1; }
    record console.start works "agent answered"
    phase_kernel

    if want sessions; then sessions_noterm; fi

    if want dropbear; then
        log "dropbear"
        kit_server dropbear dropbear 2222
        write_sshcfg 2222
        kit_status dropbear 2222
        ssh_battery dropbear
        if want sessions; then sessions_shared; kit_sessions; fi
        phase_mosh
        kit_stop dropbear 2222
    fi
    if want openssh; then
        log "openssh"
        kit_server openssh openssh 2223
        write_sshcfg 2223
        kit_status openssh 2223
        ssh_battery openssh
        kit_stop openssh 2223
    fi
    want lan && phase_lan
    want servers && phase_servers
    console_stop
    want netlink && phase_netlink
    summary
}

main "$@"
