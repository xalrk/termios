#!/usr/bin/env bash
# End-to-end checks for reaching the guest from the host: SSH servers, file
# transfer, port forwarding, shared terminal sessions, mosh, web and file
# servers. Runs on an AArch64 Linux host with a built CLI and an Alpine fakefs.
#
# Environment:
#   ISH       path to the ish binary (default build-arm64-linux/ish)
#   FAKEFS    Alpine fakefs directory (default alpine-arm64-fakefs)
#   WORK      scratch directory (default a new temporary directory)
#   ONLY      space-separated phase names to run (default all)
#
# Every check is recorded as works, fails or skipped in $WORK/results.tsv with
# the last lines of its log; check-expected.sh compares them with the list
# of checks that must work.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
REPO=$(cd "$KIT/../.." && pwd)
ISH=${ISH:-$REPO/build-arm64-linux/ish}
FAKEFS=${FAKEFS:-$REPO/alpine-arm64-fakefs}
WORK=${WORK:-$(mktemp -d)}
ONLY=${ONLY:-}
ISH=$(realpath "$ISH")
FAKEFS=$(realpath "$FAKEFS")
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
        detail=$(tail -n 6 "$detail" | tr -d '\r' | sed 's/\x1b\[[0-9;?]*[A-Za-z]//g' | tr '\n' ' ' | cut -c1-400)
    fi
    detail=$(printf '%s' "$detail" | tr '\t\n|' '  /')
    printf '%s\t%s\t%s\n' "$name" "$result" "$detail" >> "$RESULTS"
    log "check $name: $result"
}

want() { [ -z "$ONLY" ] || case " $ONLY " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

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

GX_N=0
# gx [-t SECONDS] SCRIPT: run SCRIPT in the live guest; print its output and
# return its status (124 when the agent did not answer in time).
gx() {
    local t=120
    if [ "$1" = -t ]; then t=$2; shift 2; fi
    local n=$GX_N
    GX_N=$((GX_N + 1))
    printf '# timeout=%s\nexport PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root\n%s\n' "$t" "$1" > "$CTL/req.$n.tmp"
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

# One-shot guest run with piped stdio, for setup before the console starts.
guest_once() {
    local t=$1; shift
    ISH_BIND_MOUNTS=$BINDS timeout -k 10 "$t" "$ISH" -f "$FAKEFS" /bin/sh -c \
        "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root; $1"
}

console_start() {
    rm -f "$CTL/stop" "$CTL"/req.* "$CTL"/res.*
    GX_N=0
    rm -f "$CONSOLE_IN"
    mkfifo "$CONSOLE_IN"
    : > "$CONSOLE_LOG"
    ISH_BIND_MOUNTS=$BINDS python3 -I "$HERE/ptyrun.py" "$CONSOLE_IN" "$CONSOLE_LOG" -- \
        "$ISH" -f "$FAKEFS" /bin/sh -c 'sh /mnt/ctl/agent.sh </dev/null >/mnt/ctl/agent.log 2>&1 & cd /root; exec /bin/sh -l' &
    CONSOLE_PID=$!
    if ! gx -t 60 'echo agent-ready' | grep -q agent-ready; then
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
    local file=$1 pattern=$2 t=${3:-30} end=$((SECONDS + ${3:-30}))
    while [ "$SECONDS" -lt "$end" ]; do
        tr -d '\r' < "$file" 2>/dev/null | grep -Eq -- "$pattern" && return 0
        sleep 0.5
    done
    return 1
}

cleanup() {
    jobs -p | xargs -r kill 2>/dev/null
    console_stop
    for m in "$WORK"/mnt-*; do [ -d "$m" ] && fusermount -u "$m" 2>/dev/null; done
}
trap cleanup EXIT

# ---------------------------------------------------------------------------
# Setup: DNS, repositories and the packages under test, one at a time so a
# missing package is reported on its own.

PACKAGES="openssh-keygen openssh-client-default dropbear dropbear-scp openssh-server openssh-sftp-server
rsync tmux screen dtach abduco mosh-server python3 busybox-extras rclone dufs samba-server samba-client
gcompat ncurses-terminfo-base"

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
    guest_once 60 "cat /etc/alpine-release; apk info -v 2>/dev/null | grep -E '^(dropbear|openssh-server|tmux|screen|mosh|rsync|rclone|dufs|samba|gcompat|python3)-[0-9]' | sort" \
        > "$LOGS/setup-versions.log" 2>&1
}

# ---------------------------------------------------------------------------
# Client side: throwaway keys and an ssh_config that every client tool reads.

SSHCFG=$WORK/ssh_config
host_keys() {
    rm -f "$WORK/id_ed25519" "$WORK/id_ed25519.pub" "$WORK/known_hosts"
    ssh-keygen -q -t ed25519 -N '' -C inbound-test -f "$WORK/id_ed25519"
    cp "$WORK/id_ed25519.pub" "$CTL/client.pub"
}

# write_sshcfg PORT [ADDRESS]
write_sshcfg() {
    cat > "$SSHCFG" <<EOF
Host guest
    HostName ${2:-127.0.0.1}
    Port $1
    User root
    IdentityFile $WORK/id_ed25519
    IdentitiesOnly yes
    UserKnownHostsFile $WORK/known_hosts
    StrictHostKeyChecking accept-new
    HostKeyAlias inbound-guest
    BatchMode yes
    ConnectTimeout 90
    ServerAliveInterval 15
    LogLevel ERROR
EOF
}

S() { timeout -k 5 "${T:-120}" ssh -F "$SSHCFG" "$@"; }

# Raw server start-up, independent of termios-sshd: what the emulator can run.
start_dropbear() {
    gx -t 180 "
set -x
mkdir -p /root/.ssh /etc/dropbear && chmod 700 /root/.ssh
cp /mnt/ctl/client.pub /root/.ssh/authorized_keys && chmod 600 /root/.ssh/authorized_keys
[ -f /etc/dropbear/dropbear_ed25519_host_key ] || dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key
dropbear -F -E -s -p 127.0.0.1:$1 -r /etc/dropbear/dropbear_ed25519_host_key -P /tmp/dropbear.pid > /mnt/ctl/dropbear.log 2>&1 &
sleep 3; cat /mnt/ctl/dropbear.log; kill -0 \$(cat /tmp/dropbear.pid)"
}

start_openssh() {
    gx -t 180 "
set -x
mkdir -p /root/.ssh && chmod 700 /root/.ssh
cp /mnt/ctl/client.pub /root/.ssh/authorized_keys && chmod 600 /root/.ssh/authorized_keys
id sshd; ls -ld /var/empty
[ -f /etc/ssh/ssh_host_ed25519_key ] || ssh-keygen -q -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
cat > /tmp/sshd_config <<CFG
Port $1
ListenAddress 127.0.0.1
HostKey /etc/ssh/ssh_host_ed25519_key
PasswordAuthentication no
KbdInteractiveAuthentication no
PermitRootLogin prohibit-password
AllowTcpForwarding yes
PidFile /tmp/sshd.pid
Subsystem sftp internal-sftp
CFG
/usr/sbin/sshd -t -f /tmp/sshd_config
/usr/sbin/sshd -D -e -f /tmp/sshd_config > /mnt/ctl/sshd.log 2>&1 &
sleep 4; cat /mnt/ctl/sshd.log; kill -0 \$(cat /tmp/sshd.pid)"
}

# ---------------------------------------------------------------------------
# Client battery against whichever server listens on the configured port.

ssh_battery() {
    local s=$1 l=$LOGS/$1
    mkdir -p "$l"

    T=180 S guest 'echo exec-ok; id -un; echo "$0"' > "$l/exec.log" 2>&1
    if grep -q exec-ok "$l/exec.log"; then record "ssh.$s.exec" works "$l/exec.log"
    else record "ssh.$s.exec" fails "$l/exec.log"; return; fi

    T=60 S -tt guest 'tty; stty size; echo pty-ok' < /dev/null > "$l/pty.log" 2>&1
    if grep -q '/dev/pts/' "$l/pty.log" && grep -q pty-ok "$l/pty.log"; then record "ssh.$s.pty" works "$l/pty.log"
    else record "ssh.$s.pty" fails "$l/pty.log"; fi

    # An interactive login shell typed into through a terminal.
    local in=$WORK/$s-login.in
    rm -f "$in"; mkfifo "$in"
    : > "$l/login.log"
    python3 -I "$HERE/ptyrun.py" "$in" "$l/login.log" -- ssh -F "$SSHCFG" -t guest &
    local p=$!
    sleep 1
    if wait_for "$l/login.log" '[#$] $|[#$] ' 90; then
        feed "$in" 'echo login-$((6*7))\r'
        if wait_for "$l/login.log" 'login-42' 30; then record "ssh.$s.login" works "$l/login.log"
        else record "ssh.$s.login" fails "$l/login.log"; fi
        feed "$in" 'exit\r'
    else
        record "ssh.$s.login" fails "$l/login.log"
    fi
    sleep 2; kill "$p" 2>/dev/null; wait "$p" 2>/dev/null

    # Password authentication must not be offered.
    T=60 ssh -F "$SSHCFG" -o BatchMode=yes -o PreferredAuthentications=password,keyboard-interactive \
        -o PubkeyAuthentication=no guest true > "$l/nopass.log" 2>&1
    if grep -q 'Permission denied (publickey)' "$l/nopass.log"; then record "ssh.$s.key-only" works "$l/nopass.log"
    else record "ssh.$s.key-only" fails "$l/nopass.log"; fi

    # Files.
    local data=$WORK/data-$s
    rm -rf "$data"; mkdir -p "$data/tree/sub"
    head -c 300000 /dev/urandom > "$data/blob"
    echo one > "$data/tree/a"; echo two > "$data/tree/sub/b"
    T=60 S guest 'rm -rf /tmp/xfer; mkdir -p /tmp/xfer' >/dev/null 2>&1

    T=180 timeout 180 scp -F "$SSHCFG" "$data/blob" guest:/tmp/xfer/blob-scp > "$l/scp.log" 2>&1 &&
        T=180 timeout 180 scp -F "$SSHCFG" guest:/tmp/xfer/blob-scp "$data/blob-scp.back" >> "$l/scp.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-scp.back" >> "$l/scp.log" 2>&1
    record "ssh.$s.scp" "$([ $? = 0 ] && echo works || echo fails)" "$l/scp.log"

    timeout 180 scp -O -F "$SSHCFG" "$data/blob" guest:/tmp/xfer/blob-scpO > "$l/scp-legacy.log" 2>&1 &&
        timeout 180 scp -O -F "$SSHCFG" guest:/tmp/xfer/blob-scpO "$data/blob-scpO.back" >> "$l/scp-legacy.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-scpO.back" >> "$l/scp-legacy.log" 2>&1
    record "ssh.$s.scp-legacy" "$([ $? = 0 ] && echo works || echo fails)" "$l/scp-legacy.log"

    printf 'put %s /tmp/xfer/blob-sftp\nget /tmp/xfer/blob-sftp %s\nls -l /tmp/xfer\n' "$data/blob" "$data/blob-sftp.back" > "$data/batch"
    timeout 180 sftp -F "$SSHCFG" -b "$data/batch" guest > "$l/sftp.log" 2>&1 &&
        cmp "$data/blob" "$data/blob-sftp.back" >> "$l/sftp.log" 2>&1
    record "ssh.$s.sftp" "$([ $? = 0 ] && echo works || echo fails)" "$l/sftp.log"

    timeout 300 rsync -a -e "ssh -F $SSHCFG" "$data/tree/" guest:/tmp/xfer/rsync/ > "$l/rsync.log" 2>&1 &&
        echo changed > "$data/tree/a" &&
        timeout 300 rsync -av -e "ssh -F $SSHCFG" "$data/tree/" guest:/tmp/xfer/rsync/ >> "$l/rsync.log" 2>&1 &&
        timeout 300 rsync -a -e "ssh -F $SSHCFG" guest:/tmp/xfer/rsync/ "$data/tree-back/" >> "$l/rsync.log" 2>&1 &&
        diff -r "$data/tree" "$data/tree-back" >> "$l/rsync.log" 2>&1
    record "ssh.$s.rsync" "$([ $? = 0 ] && echo works || echo fails)" "$l/rsync.log"

    # sshfs: mount the guest's /tmp/xfer, read and write through it.
    local mnt=$WORK/mnt-$s
    mkdir -p "$mnt"
    if command -v sshfs >/dev/null; then
        timeout 120 sshfs -F "$SSHCFG" -o reconnect guest:/tmp/xfer "$mnt" > "$l/sshfs.log" 2>&1 &&
            cmp "$data/blob" "$mnt/blob-sftp" >> "$l/sshfs.log" 2>&1 &&
            echo via-sshfs > "$mnt/from-sshfs" &&
            T=60 S guest 'cat /tmp/xfer/from-sshfs' 2>&1 | tee -a "$l/sshfs.log" | grep -q via-sshfs
        record "ssh.$s.sshfs" "$([ $? = 0 ] && echo works || echo fails)" "$l/sshfs.log"
        fusermount -u "$mnt" 2>/dev/null
    else
        record "ssh.$s.sshfs" skipped "sshfs not installed on the host"
    fi

    # Remote editor prerequisites: exec channels through sh -c, a POSIX
    # shell, environment and architecture probes the editors run first.
    T=60 S guest "sh -c 'echo \$((1+1)); uname -sm; command -v sh; ls /lib/ld-musl-aarch64.so.1; test -d /lib/ld-linux-aarch64.so.1 || ls -l /lib/ld-linux-aarch64.so.1 2>&1; getconf GNU_LIBC_VERSION 2>&1; ldd --version 2>&1 | head -1'" > "$l/editor-probe.log" 2>&1
    grep -q '^2$' "$l/editor-probe.log" && grep -q 'Linux aarch64' "$l/editor-probe.log"
    record "ssh.$s.exec-sh-c" "$([ $? = 0 ] && echo works || echo fails)" "$l/editor-probe.log"

    # Port forwarding. The guest web server serves a marker file.
    gx -t 60 "mkdir -p /srv/www && echo marker-$s > /srv/www/marker.txt
(cd /srv/www && python3 -m http.server 18080 --bind 127.0.0.1 > /tmp/http-$s.log 2>&1 &)
sleep 4; wget -qO- http://127.0.0.1:18080/marker.txt" > "$l/http-guest.log" 2>&1

    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -L 28080:127.0.0.1:18080 guest > "$l/fwd-L.log" 2>&1 &
    local f=$!
    local ok=1
    for _ in $(seq 60); do curl -fsS http://127.0.0.1:28080/marker.txt >> "$l/fwd-L.log" 2>&1 && { ok=0; break; }; sleep 1; done
    kill "$f" 2>/dev/null; wait "$f" 2>/dev/null
    grep -q "marker-$s" "$l/fwd-L.log" || ok=1
    record "ssh.$s.forward-L" "$([ $ok = 0 ] && echo works || echo fails)" "$l/fwd-L.log"

    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -D 21080 guest > "$l/fwd-D.log" 2>&1 &
    f=$!; ok=1
    for _ in $(seq 60); do curl -fsS --socks5-hostname 127.0.0.1:21080 http://127.0.0.1:18080/marker.txt >> "$l/fwd-D.log" 2>&1 && { ok=0; break; }; sleep 1; done
    kill "$f" 2>/dev/null; wait "$f" 2>/dev/null
    grep -q "marker-$s" "$l/fwd-D.log" || ok=1
    record "ssh.$s.forward-D" "$([ $ok = 0 ] && echo works || echo fails)" "$l/fwd-D.log"

    mkdir -p "$WORK/hostweb"; echo "host-marker-$s" > "$WORK/hostweb/m.txt"
    (cd "$WORK/hostweb" && exec python3 -m http.server 29090 --bind 127.0.0.1) > /dev/null 2>&1 &
    local hw=$!
    ssh -F "$SSHCFG" -N -o ExitOnForwardFailure=yes -R 39090:127.0.0.1:29090 guest > "$l/fwd-R.log" 2>&1 &
    f=$!
    sleep 8
    gx -t 90 'for i in $(seq 30); do wget -qO- http://127.0.0.1:39090/m.txt && exit 0; sleep 2; done; exit 1' >> "$l/fwd-R.log" 2>&1
    grep -q "host-marker-$s" "$l/fwd-R.log"
    record "ssh.$s.forward-R" "$([ $? = 0 ] && echo works || echo fails)" "$l/fwd-R.log"
    kill "$f" "$hw" 2>/dev/null; wait "$f" "$hw" 2>/dev/null

    gx -t 30 "pkill -f 'http.server 18080'" >/dev/null 2>&1
}

# ---------------------------------------------------------------------------
# Shared terminal sessions.

# Start an ssh -tt connection fed from a FIFO; sets SP (pid) and SIN (fifo).
ssh_term() {
    local name=$1 cmd=$2
    SIN=$WORK/$name.in
    rm -f "$SIN"; mkfifo "$SIN"
    : > "$LOGS/$name.log"
    python3 -I "$HERE/ptyrun.py" "$SIN" "$LOGS/$name.log" -- ssh -F "$SSHCFG" -tt guest "$cmd" &
    SP=$!
}

sessions_noterm() {
    # Each multiplexer started with no terminal at all.
    gx -t 90 'export TERM=xterm-256color; tmux new-session -d -s probe "sh -c \"echo inside-tmux; sleep 600\"" ; echo rc=$?; sleep 2; tmux ls; tmux capture-pane -p -t probe; tmux kill-session -t probe' > "$LOGS/tmux-detached.log" 2>&1
    grep -q inside-tmux "$LOGS/tmux-detached.log"
    record session.tmux.detached "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/tmux-detached.log"

    gx -t 90 'export TERM=xterm-256color; screen -dmS probe sh -c "echo inside-screen > /tmp/screen-probe; sleep 600"; echo rc=$?; sleep 3; screen -ls; cat /tmp/screen-probe; screen -S probe -X quit' > "$LOGS/screen-detached.log" 2>&1
    grep -q inside-screen "$LOGS/screen-detached.log"
    record session.screen.detached "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/screen-detached.log"

    gx -t 90 'dtach -n /tmp/dtach-probe.sock sh -c "echo inside-dtach > /tmp/dtach-probe; sleep 600"; echo rc=$?; sleep 2; cat /tmp/dtach-probe; ls -l /tmp/dtach-probe.sock' > "$LOGS/dtach-detached.log" 2>&1
    grep -q inside-dtach "$LOGS/dtach-detached.log"
    record session.dtach.detached "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/dtach-detached.log"

    gx -t 90 'abduco -n probe sh -c "echo inside-abduco > /tmp/abduco-probe; sleep 600"; echo rc=$?; sleep 2; cat /tmp/abduco-probe; abduco' > "$LOGS/abduco-detached.log" 2>&1
    grep -q inside-abduco "$LOGS/abduco-detached.log"
    record session.abduco.detached "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/abduco-detached.log"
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
    kill "$pa" "$pb" 2>/dev/null; wait "$pa" "$pb" 2>/dev/null
}

sessions_shared() {
    shared_check tmux 'TERM=xterm-256color tmux new-session -s shared' 'TERM=xterm-256color tmux attach -t shared' '\002d'
    gx -t 30 'tmux kill-server' >/dev/null 2>&1
    shared_check screen 'TERM=xterm-256color screen -S shared' 'TERM=xterm-256color screen -x shared' '\001d'
    gx -t 30 'screen -S shared -X quit' >/dev/null 2>&1
    shared_check dtach 'dtach -c /tmp/shared.dtach -z sh' 'dtach -a /tmp/shared.dtach -z' '\034'
    shared_check abduco 'abduco -c shared sh' 'abduco -a shared' '\034'

    # The console (the app's terminal) creates a tmux session; SSH attaches.
    console_type 'TERM=xterm-256color tmux new-session -s console\r'
    sleep 15
    gx -t 30 'tmux ls' > "$LOGS/console-tmux-ls.log" 2>&1
    ssh_term console-tmux-B 'TERM=xterm-256color tmux attach -t console'; local pb=$SP inb=$SIN
    sleep 15
    feed "$inb" 'echo from-ssh-$((50+5))\r'
    if wait_for "$CONSOLE_LOG" 'from-ssh-55' 60; then record session.tmux.console-and-ssh works "$LOGS/console-tmux-ls.log"
    else
        { cat "$LOGS/console-tmux-ls.log"; echo '--- console'; tail -c 2000 "$CONSOLE_LOG"; echo '--- ssh'; tail -c 2000 "$LOGS/console-tmux-B.log"; } > "$LOGS/console-tmux.log"
        record session.tmux.console-and-ssh fails "$LOGS/console-tmux.log"
    fi
    feed "$inb" '\002d'; sleep 2; kill "$pb" 2>/dev/null; wait "$pb" 2>/dev/null
    gx -t 30 'tmux kill-server' >/dev/null 2>&1
    console_type '\r'
}

# ---------------------------------------------------------------------------
# mosh: the server starts over SSH and the client talks UDP to it.

phase_mosh() {
    if ! command -v mosh >/dev/null; then record mosh skipped "mosh not installed on the host"; return; fi
    local in=$WORK/mosh.in
    rm -f "$in"; mkfifo "$in"
    : > "$LOGS/mosh.log"
    python3 -I "$HERE/ptyrun.py" "$in" "$LOGS/mosh.log" -- \
        mosh --ssh="ssh -F $SSHCFG" --server='LANG=C.UTF-8 mosh-server' guest -- sh -c 'echo mosh-$((30+3)); sleep 20' &
    local p=$!
    wait_for "$LOGS/mosh.log" 'mosh-33' 120
    record mosh "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/mosh.log"
    kill "$p" 2>/dev/null; wait "$p" 2>/dev/null
    gx -t 30 'pkill mosh-server' > /dev/null 2>&1
}

# ---------------------------------------------------------------------------
# Web and file servers in the guest, reached from the host.

lan_address() { ip -4 -o route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p'; }

phase_servers() {
    local lan
    lan=$(lan_address)
    gx -t 60 'mkdir -p /srv/www && echo lan-marker > /srv/www/lan.txt
(cd /srv/www && python3 -m http.server 18081 --bind 0.0.0.0 > /tmp/http-lan.log 2>&1 &)
busybox httpd -p 127.0.0.1:18082 -h /srv/www; echo httpd-rc=$?
sleep 4' > "$LOGS/web-start.log" 2>&1
    curl -fsS --max-time 30 http://127.0.0.1:18081/lan.txt > "$LOGS/web-loopback.log" 2>&1
    grep -q lan-marker "$LOGS/web-loopback.log"
    record web.python-http.loopback "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/web-loopback.log"
    if [ -n "$lan" ]; then
        curl -fsS --max-time 30 "http://$lan:18081/lan.txt" > "$LOGS/web-lan.log" 2>&1
        grep -q lan-marker "$LOGS/web-lan.log"
        record web.python-http.lan "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/web-lan.log"
    else
        record web.python-http.lan skipped "no LAN address on the host"
    fi
    curl -fsS --max-time 30 http://127.0.0.1:18082/lan.txt > "$LOGS/web-httpd.log" 2>&1
    grep -q lan-marker "$LOGS/web-httpd.log"
    record web.busybox-httpd "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/web-httpd.log"

    # WebDAV with rclone: authenticated read and write.
    gx -t 120 'mkdir -p /root/share && echo dav-file > /root/share/hello.txt
rclone serve webdav /root/share --addr 127.0.0.1:18090 --user dav --pass davpass > /tmp/rclone.log 2>&1 &
sleep 20; cat /tmp/rclone.log' > "$LOGS/webdav-rclone.log" 2>&1
    {
        curl -sS --max-time 60 -o /dev/null -w 'anonymous:%{http_code}\n' http://127.0.0.1:18090/hello.txt
        curl -fsS --max-time 60 -u dav:davpass http://127.0.0.1:18090/hello.txt
        echo put-ok | curl -fsS --max-time 60 -u dav:davpass -T - http://127.0.0.1:18090/put.txt && echo put-done
        curl -fsS --max-time 60 -u dav:davpass -X PROPFIND -H 'Depth: 1' http://127.0.0.1:18090/ | head -c 300; echo
    } >> "$LOGS/webdav-rclone.log" 2>&1
    grep -q 'anonymous:401' "$LOGS/webdav-rclone.log" && grep -q dav-file "$LOGS/webdav-rclone.log" && grep -q put-done "$LOGS/webdav-rclone.log"
    record files.webdav-rclone "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/webdav-rclone.log"
    gx -t 30 'pkill rclone' >/dev/null 2>&1

    # WebDAV with dufs.
    gx -t 120 'mkdir -p /root/share
dufs --auth "dav:davpass@/:rw" --allow-upload --bind 127.0.0.1 --port 18091 /root/share > /tmp/dufs.log 2>&1 &
sleep 10; cat /tmp/dufs.log' > "$LOGS/webdav-dufs.log" 2>&1
    {
        curl -sS --max-time 60 -o /dev/null -w 'anonymous:%{http_code}\n' http://127.0.0.1:18091/hello.txt
        curl -fsS --max-time 60 -u dav:davpass http://127.0.0.1:18091/hello.txt
        echo put-ok | curl -fsS --max-time 60 -u dav:davpass -T - http://127.0.0.1:18091/put2.txt && echo put-done
        curl -fsS --max-time 60 -u dav:davpass -X PROPFIND -H 'Depth: 1' http://127.0.0.1:18091/ | head -c 300; echo
    } >> "$LOGS/webdav-dufs.log" 2>&1
    grep -q 'anonymous:401' "$LOGS/webdav-dufs.log" && grep -q dav-file "$LOGS/webdav-dufs.log" && grep -q put-done "$LOGS/webdav-dufs.log"
    record files.webdav-dufs "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/webdav-dufs.log"
    gx -t 30 'pkill dufs' >/dev/null 2>&1

    # Samba as an ordinary process on an unprivileged port.
    gx -t 300 'mkdir -p /root/share /tmp/smb/private /tmp/smb/lock /tmp/smb/state /tmp/smb/cache /tmp/smb/log
cat > /tmp/smb/smb.conf <<CFG
[global]
  server role = standalone server
  smb ports = 14450
  interfaces = 127.0.0.1
  bind interfaces only = yes
  map to guest = never
  passdb backend = tdbsam:/tmp/smb/private/passdb.tdb
  private dir = /tmp/smb/private
  lock directory = /tmp/smb/lock
  state directory = /tmp/smb/state
  cache directory = /tmp/smb/cache
  pid directory = /tmp/smb
  log file = /tmp/smb/log/%m.log
  server min protocol = SMB2_10
  disable netbios = yes
  load printers = no
[share]
  path = /root/share
  read only = no
  valid users = root
CFG
printf "smbpass\nsmbpass\n" | smbpasswd -c /tmp/smb/smb.conf -s -a root; echo smbpasswd-rc=$?
smbd -s /tmp/smb/smb.conf --foreground --no-process-group --debug-stdout > /tmp/smb/smbd.out 2>&1 &
sleep 30; tail -20 /tmp/smb/smbd.out' > "$LOGS/smb.log" 2>&1
    if command -v smbclient >/dev/null; then
        timeout 120 smbclient //127.0.0.1/share -p 14450 -U 'root%smbpass' -m SMB3 -c 'ls; get hello.txt /dev/stdout' >> "$LOGS/smb.log" 2>&1
        grep -q dav-file "$LOGS/smb.log"
        record files.smb-samba "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/smb.log"
    else
        record files.smb-samba skipped "smbclient not installed on the host"
    fi
    gx -t 30 'pkill smbd' >/dev/null 2>&1

    # glibc programs through gcompat.
    if command -v gcc >/dev/null; then
        printf '#include <stdio.h>\n#include <gnu/libc-version.h>\nint main(void){printf("glibc-hello %%s\\n", gnu_get_libc_version());return 0;}\n' > "$WORK/hello.c"
        gcc -O1 -o "$CTL/glibc-hello" "$WORK/hello.c"
        gx -t 60 'ls -l /lib/ld-linux-aarch64.so.1 /lib/libc.so.6 2>&1; /mnt/ctl/glibc-hello' > "$LOGS/gcompat.log" 2>&1
        grep -q glibc-hello "$LOGS/gcompat.log"
        record gcompat.glibc-binary "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/gcompat.log"
    fi
}

# ---------------------------------------------------------------------------

summary() {
    {
        echo '| Check | Result | Detail |'
        echo '|---|---|---|'
        awk -F'\t' '{printf "| `%s` | %s | %s |\n", $1, ($2 == "works" ? "works" : ($2 == "fails" ? "**fails**" : $2)), $3}' "$RESULTS"
    } > "$WORK/summary.md"
    cat "$WORK/summary.md"
}

main() {
    want setup && phase_setup
    host_keys
    console_start || { record console.start fails "$CONSOLE_LOG"; summary; return 1; }
    record console.start works "agent answered"

    if want sessions; then sessions_noterm; fi

    if want dropbear; then
        start_dropbear 2222 > "$LOGS/dropbear-start.log" 2>&1
        record sshd.dropbear.start "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/dropbear-start.log"
        write_sshcfg 2222
        ssh_battery dropbear
        if want sessions; then sessions_shared; fi
        if want mosh; then phase_mosh; fi
        gx -t 30 'kill $(cat /tmp/dropbear.pid)' >/dev/null 2>&1
    fi
    if want openssh; then
        start_openssh 2223 > "$LOGS/openssh-start.log" 2>&1
        record sshd.openssh.start "$([ $? = 0 ] && echo works || echo fails)" "$LOGS/openssh-start.log"
        write_sshcfg 2223
        ssh_battery openssh
        gx -t 30 'kill $(cat /tmp/sshd.pid)' >/dev/null 2>&1
    fi
    want servers && phase_servers
    console_stop
    summary
}

main "$@"
