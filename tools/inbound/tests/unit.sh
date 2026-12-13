#!/bin/sh
# Unit tests for termios sshd and termios session (tools/inbound): argument
# handling, configuration and keys, with stubs. POSIX sh and ssh-keygen.
#
#   sh tools/inbound/tests/unit.sh [SHELL]
#
# SHELL (default sh) runs the scripts under test, for example dash or
# "busybox sh". The server, apk and tmux are stubs; nothing listens.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
RUN_SHELL=${1:-sh}
# The scripts run with a reduced PATH, so name the shell by its full path.
set -- $RUN_SHELL
first=$(command -v "$1") || { echo "no shell: $1" >&2; exit 2; }
shift
RUN_SHELL="$first $*"
TMP=$(mktemp -d) || exit 2
trap 'stop_stub; rm -rf "${TMP:?}"' EXIT
PASS=0
FAIL=0
if ! command -v ssh-keygen >/dev/null 2>&1; then
    echo "unit tests need ssh-keygen" >&2
    exit 2
fi

# ---------------------------------------------------------------------------
# Stubs on PATH. The sshd stub is a shell loop that the nc stub reports as
# answering while its marker file exists; id reports root.

mkdir -p "$TMP/bin"
cat > "$TMP/bin/apk" <<'EOF'
#!/bin/sh
echo "apk $*" >> "$STUB_LOG"
EOF
cat > "$TMP/bin/id" <<'EOF'
#!/bin/sh
case ${1-} in -u) echo "${STUB_ID_U:-0}" ;; -un) echo root ;; *) echo 'uid=0(root) gid=0(root)' ;; esac
EOF
cat > "$TMP/bin/sshd" <<'EOF'
#!/bin/sh
echo "sshd $*" >> "$STUB_LOG"
cfg=; prev=
for a; do [ "$prev" = -f ] && cfg=$a; prev=$a; done
case " $* " in
    *" -t "*) exit 0 ;;
    *" -D "*) trap 'echo sshd-got-term >> "$STUB_LOG"; rm -f "$STUB_RUN"; exit 0' TERM
              : > "$STUB_RUN"
              while :; do sleep 1; done ;;
esac
pidfile=$(sed -n 's/^PidFile //p' "$cfg")
(trap 'rm -f "$STUB_RUN"; exit 0' TERM; : > "$STUB_RUN"; while :; do sleep 1; done) < /dev/null > /dev/null 2>&1 &
echo $! > "$pidfile"
EOF
cat > "$TMP/bin/chown" <<'EOF'
#!/bin/sh
echo "chown $*" >> "$STUB_LOG"
EOF
cat > "$TMP/bin/nc" <<'EOF'
#!/bin/sh
[ -e "$STUB_RUN" ] && echo 'SSH-2.0-OpenSSH_stub'
EOF
cat > "$TMP/bin/termios-network" <<'EOF'
#!/bin/sh
[ -n "${STUB_NETWORK:-}" ] && printf '%s\n' "$STUB_NETWORK"
EOF
cat > "$TMP/bin/termios-clipboard" <<'EOF'
#!/bin/sh
[ "$1" = get ] && cat "$STUB_CLIPBOARD"
EOF
# su -s SHELL -c SCRIPT -- USER ARGS...: logs the user and runs SCRIPT as
# this one (the tests do not run as root).
cat > "$TMP/bin/su" <<'EOF'
#!/bin/sh
script=
while [ $# -gt 0 ]; do
    case $1 in -s) shift 2 ;; -c) script=$2; shift 2 ;; --) shift; break ;; *) break ;; esac
done
echo "su $1" >> "$STUB_LOG"
shift
exec sh -c "$script" "$@"
EOF
cat > "$TMP/bin/tmux" <<'EOF'
#!/bin/sh
echo "tmux $*" >> "$STUB_LOG"
case "$1" in
    has-session) [ "$3" = "=$STUB_TMUX_EXISTS" ] ;;
    list-sessions) [ -n "$STUB_TMUX_EXISTS" ] && printf '%s|1|1|now\n' "$STUB_TMUX_EXISTS" ;;
    display-message) printf '%s\n' "${STUB_PANE_PID:-1}" ;;
    *) exit 0 ;;
esac
EOF
chmod +x "$TMP/bin"/*
# A reduced PATH: the stubs, then the tools the scripts use.
mkdir -p "$TMP/tools"
for c in sh awk sed grep cat tr cut head tail mktemp chmod mkdir mv rm ls wc sort printf env sleep \
         ssh-keygen dirname basename setsid timeout kill touch date pwd; do
    p=$(command -v "$c" 2>/dev/null) && case $p in /*) ln -sf "$p" "$TMP/tools/$c" ;; esac
done
PATH_UNDER_TEST=$TMP/bin:$TMP/tools
export STUB_LOG="$TMP/stub.log" STUB_RUN="$TMP/sshd.running" STUB_NETWORK= STUB_TMUX_EXISTS= \
    STUB_CLIPBOARD="$TMP/clipboard" STUB_PANE_PID= STUB_ID_U=
MY_UID=$(id -u)

# ---------------------------------------------------------------------------
# Harness.

# run SCRIPT ARGS...: run with stdin from /dev/null (or $STDIN) and no
# controlling terminal; sets OUT, ERR and RC.
run() {
    local script=$1
    shift
    : > "$STUB_LOG"
    env PATH="$PATH_UNDER_TEST" HOME="$TMP/home" TERMIOS_SSHD_DIR="$TMP/state" TERMIOS_SSHD_BIN="$TMP/bin/sshd" \
        TERMIOS_SSHD_PASSWD="$TMP/passwd" TERMIOS_SSHD_SHADOW="$TMP/shadow" TERM=xterm \
        setsid $RUN_SHELL "$KIT/$script" "$@" < "${STDIN:-/dev/null}" > "$TMP/out" 2> "$TMP/err"
    RC=$?
    OUT=$(cat "$TMP/out")
    ERR=$(cat "$TMP/err")
}

ok() { PASS=$((PASS + 1)); }
no() {
    FAIL=$((FAIL + 1))
    printf 'FAIL: %s\n  status: %s\n  stdout: %s\n  stderr: %s\n' "$CASE" "$RC" "$OUT" "$ERR"
}
case_() { CASE=$*; }
expect_rc() { [ "$RC" = "$1" ] && ok || no; }
expect_out() { case $OUT in *"$1"*) ok ;; *) no ;; esac; }
expect_err() { case $ERR in *"$1"*) ok ;; *) no ;; esac; }
expect_no() { case "$OUT$ERR" in *"$1"*) no ;; *) ok ;; esac; }
expect_file() { grep -Fq -- "$2" "$1" 2>/dev/null && ok || no; }
expect_nofile() { grep -Fq -- "$2" "$1" 2>/dev/null && no || ok; }

stop_stub() {
    [ -f "$TMP/state/server.pid" ] && kill "$(cat "$TMP/state/server.pid")" 2>/dev/null
    rm -f "$STUB_RUN"
}

reset_state() {
    stop_stub
    rm -rf "${TMP:?}/state" "${TMP:?}/home" "${TMP:?}/devhome"
    mkdir -p "$TMP/home" "$TMP/devhome"
    chmod 755 "$TMP/home" "$TMP/devhome"
    printf 'root:x:0:0:root:%s:/bin/sh\ndev:x:1000:1000::%s:/bin/sh\n' "$TMP/home" "$TMP/devhome" > "$TMP/passwd"
    printf 'root:*::0:::::\ndev:!:20000:0:99999:7:::\n' > "$TMP/shadow"
}

ssh-keygen -q -t ed25519 -N '' -C laptop -f "$TMP/k1"
ssh-keygen -q -t ed25519 -N '' -C desktop -f "$TMP/k2"
ssh-keygen -q -t ed25519 -N '' -C phone -f "$TMP/k3"
NETWORK='{"interfaces":{"lo0":{"up":true,"addresses":[{"family":"ipv4","address":"127.0.0.1"}]},
 "en0":{"up":true,"loopback":false,"addresses":[{"family":"ipv6","address":"fe80::1"},{"family":"ipv4","address":"192.168.1.5"}]},
 "utun4":{"addresses":[{"address":"100.101.102.103","family":"ipv4"}],"up":true},
 "utun7":{"addresses":[{"address":"10.7.0.1","family":"ipv4"}],"up":true}},"path":{"status":"satisfied"}}'

# ---------------------------------------------------------------------------
# termios sshd: commands and usage errors.

reset_state
case_ 'sshd: no arguments is a usage error'; run termios-sshd; expect_rc 2; expect_err Usage
case_ 'sshd: help'; run termios-sshd help; expect_rc 0; expect_out 'add-key'; expect_out 'termios sshd'
case_ 'sshd: -h'; run termios-sshd -h; expect_rc 0
case_ 'sshd: unknown command'; run termios-sshd frobnicate; expect_rc 2; expect_err 'unknown command'
case_ 'sshd: start before setup'; run termios-sshd start; expect_rc 1; expect_err 'not set up'
case_ 'sshd: status before setup'; run termios-sshd status; expect_rc 4; expect_out 'Not set up'
case_ 'sshd: start takes only --foreground'; run termios-sshd start now; expect_rc 2

for opt in --password --password-auth --allow-password --kbd-interactive --permit-root-login; do
    case_ "sshd: setup refuses $opt"; run termios-sshd setup "$opt"; expect_rc 2; expect_err 'cannot be turned on'
done
case_ 'sshd: setup unknown option'; run termios-sshd setup --bogus; expect_rc 2
for port in 22 1024 65536 99999 abc '' 8022x -1 0123456; do
    case_ "sshd: setup refuses port '$port'"; run termios-sshd setup --no-install --port "$port"; expect_rc 2; expect_err 'port'
done
case_ 'sshd: setup --port without value'; run termios-sshd setup --port; expect_rc 2
for listen in 'eth0;rm' '999.1.1.1' '1.2.3' '-x' 'a b' '../x' en0 lan; do
    case_ "sshd: setup refuses listen '$listen'"; run termios-sshd setup --no-install --listen "$listen"; expect_rc 2; expect_err 'listen'
done
for user in 'Root' 'a b' '-x' '../x'; do
    case_ "sshd: setup refuses user '$user'"; run termios-sshd setup --no-install --user "$user"; expect_rc 2
done
case_ 'sshd: setup for an account that does not exist'; run termios-sshd setup --no-install --user nobody2; expect_rc 1

# Listening beyond loopback asks first; without a terminal or -y it stops.
STUB_NETWORK=$NETWORK
for listen in all wifi vpn 192.0.2.7; do
    reset_state
    case_ "sshd: $listen without confirmation"; run termios-sshd setup --no-install --listen $listen
    expect_rc 1; expect_err 'pass -y'
    [ ! -f "$TMP/state/config" ] && ok || no
done
STUB_NETWORK=

# Setup on loopback: a key-only configuration, nothing started.
reset_state
case_ 'sshd: setup on loopback'; run termios-sshd setup
expect_rc 0; expect_out 'The server is not running'; expect_out 'this phone only'; expect_out 'No authorized keys yet'
expect_nofile "$STUB_LOG" 'apk add'
expect_file "$TMP/state/config" 'LISTEN=loopback'
expect_file "$TMP/state/config" 'PORT=8022'
for line in 'PasswordAuthentication no' 'KbdInteractiveAuthentication no' 'AuthenticationMethods publickey' \
            'PermitRootLogin prohibit-password' 'AllowUsers root' 'ListenAddress 127.0.0.1:8022' \
            'Subsystem sftp internal-sftp' 'SetEnv PATH=/usr/local/sbin:/usr/local/bin:'; do
    expect_file "$TMP/state/sshd_config" "$line"
done
expect_nofile "$STUB_LOG" 'sshd -f'
[ ! -e "$STUB_RUN" ] && ok || no
expect_no 'PRIVATE KEY'
case_ 'sshd: host key is private'
case $(ls -l "$TMP/state/ssh_host_ed25519_key" | cut -c1-10) in -rw-------) ok ;; *) no ;; esac
fp=$(ssh-keygen -l -f "$TMP/state/ssh_host_ed25519_key.pub")
case_ 'sshd: setup again keeps the host key and the choices'; run termios-sshd setup --no-install --port 2222
expect_rc 0; [ "$(ssh-keygen -l -f "$TMP/state/ssh_host_ed25519_key.pub")" = "$fp" ] && ok || no
expect_file "$TMP/state/config" 'PORT=2222'
expect_file "$TMP/state/config" 'LISTEN=loopback'
case_ 'sshd: status, stopped'; run termios-sshd status
expect_rc 3; expect_out 'Reachable: nobody (stopped)'; expect_out 'ssh -p 2222 root@127.0.0.1'; expect_out 'SHA256:'
expect_out 'termios ssh-ed25519 '; expect_no 'PRIVATE KEY'

# Keys: a file, standard input, the clipboard; never a URL or a private key.
case_ 'sshd: add-key from a file'; run termios-sshd add-key -y "$TMP/k1.pub"
expect_rc 0; expect_out 'Added 1 key'; expect_out 'SHA256:'
expect_file "$TMP/home/.ssh/authorized_keys" "$(cut -d' ' -f2 "$TMP/k1.pub")"
case_ 'sshd: authorized_keys is private'
case $(ls -l "$TMP/home/.ssh/authorized_keys" | cut -c1-10) in -rw-------) ok ;; *) no ;; esac
case_ 'sshd: add-key skips a duplicate'; run termios-sshd add-key -y "$TMP/k1.pub"
expect_rc 0; expect_out 'already authorized'
[ "$(grep -c ssh-ed25519 "$TMP/home/.ssh/authorized_keys")" = 1 ] && ok || no
case_ 'sshd: add-key asks without -y'; run termios-sshd add-key "$TMP/k2.pub"
expect_rc 1; expect_err 'pass -y'; expect_nofile "$TMP/home/.ssh/authorized_keys" desktop
case_ 'sshd: add-key from stdin'; STDIN=$TMP/k2.pub run termios-sshd add-key -y -
expect_rc 0; expect_file "$TMP/home/.ssh/authorized_keys" desktop
cp "$TMP/k3.pub" "$STUB_CLIPBOARD"
case_ 'sshd: add-key from the clipboard'; run termios-sshd add-key -y --clipboard
expect_rc 0; expect_file "$TMP/home/.ssh/authorized_keys" phone
case_ 'sshd: add-key refuses a private key'; run termios-sshd add-key -y "$TMP/k1"
expect_rc 1; expect_err 'private key'; expect_no "$(sed -n 2p "$TMP/k1")"
cp "$TMP/k1" "$STUB_CLIPBOARD"
case_ 'sshd: add-key refuses a private key on the clipboard'; run termios-sshd add-key -y --clipboard
expect_rc 1; expect_err 'private key'
for url in https://github.com/me.keys http://example.com/k ftp://x/y; do
    case_ "sshd: add-key refuses $url"; run termios-sshd add-key -y "$url"; expect_rc 2; expect_err 'not fetched'
done
case_ 'sshd: add-key refuses --github'; run termios-sshd add-key --github octo; expect_rc 2; expect_err 'not fetched'
case_ 'sshd: add-key with nothing usable'; printf 'not a key\nssh-ed25519 !!!\n' > "$TMP/junk"
run termios-sshd add-key -y "$TMP/junk"; expect_rc 1; expect_err 'line 1'; expect_err 'no public keys'
case_ 'sshd: add-key with a missing file'; run termios-sshd add-key -y "$TMP/nope.pub"; expect_rc 1
case_ 'sshd: add-key two files'; run termios-sshd add-key a b; expect_rc 2
case_ 'sshd: add-key file and clipboard'; run termios-sshd add-key --clipboard a; expect_rc 2
case_ 'sshd: add-key unknown option'; run termios-sshd add-key --all; expect_rc 2

case_ 'sshd: list-keys'; run termios-sshd list-keys
expect_rc 0; expect_out 'laptop'; expect_out 'desktop'; expect_out 'phone'
case_ 'sshd: remove-key needs a selector'; run termios-sshd remove-key; expect_rc 2
case_ 'sshd: remove-key without a match'; run termios-sshd remove-key -y nobody; expect_rc 1
case_ 'sshd: remove-key asks without -y'; run termios-sshd remove-key desktop; expect_rc 1
expect_file "$TMP/home/.ssh/authorized_keys" desktop
case_ 'sshd: remove-key by comment'; run termios-sshd remove-key -y desktop
expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" desktop; expect_file "$TMP/home/.ssh/authorized_keys" laptop
fp3=$(ssh-keygen -l -E sha256 -f "$TMP/k3.pub" | awk '{print $2}')
case_ 'sshd: remove-key by fingerprint'; run termios-sshd remove-key -y "$fp3"
expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" phone
case_ 'sshd: remove-key by number'; run termios-sshd remove-key -y 1
expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" laptop
run termios-sshd add-key -y "$TMP/k1.pub"

# Start, status and stop with the stub server.
case_ 'sshd: start'; run termios-sshd start
expect_rc 0; expect_out 'listening on 127.0.0.1 port 2222 (SSH-2.0-OpenSSH_stub)'; expect_out 'Reachable from: this phone only'
expect_file "$STUB_LOG" "sshd -t -f $TMP/state/sshd_config"
case_ 'sshd: start twice'; run termios-sshd start; expect_rc 0; expect_out 'already running'
case_ 'sshd: status, running'; run termios-sshd status
expect_rc 0; expect_out 'running (pid'; expect_out 'Reachable: this phone only'; expect_out 'Answers:   SSH-2.0'
case_ 'sshd: stop'; run termios-sshd stop; expect_rc 0; expect_out 'Stopped sshd'
run termios-sshd status; expect_rc 3

# A configuration edited to allow passwords is reported.
for bad in 'PasswordAuthentication yes' 'PermitRootLogin yes' 'Include /etc/ssh/sshd_config.d/*' 'KbdInteractiveAuthentication yes'; do
    case_ "sshd: doctor flags '$bad'"
    cp "$TMP/state/sshd_config" "$TMP/sshd_config.good"
    echo "$bad" >> "$TMP/state/sshd_config"
    run termios-sshd doctor; expect_rc 1; expect_out 'allows passwords'
    cp "$TMP/sshd_config.good" "$TMP/state/sshd_config"
done

# Listen choices, with the phone's interfaces from termios network.
STUB_NETWORK=$NETWORK
case_ 'sshd: listen wifi'; run termios-sshd setup --no-install --listen wifi -y
expect_rc 0; expect_err 'devices on the same Wi-Fi network (192.168.1.5)'; expect_file "$TMP/state/sshd_config" 'ListenAddress 192.168.1.5:2222'
run termios-sshd status; expect_out 'ssh -p 2222 root@192.168.1.5'; expect_out 'when started: devices on the same Wi-Fi'
case_ 'sshd: listen vpn picks the 100.64.0.0/10 address'; run termios-sshd setup --no-install --listen vpn -y
expect_rc 0; expect_file "$TMP/state/sshd_config" 'ListenAddress 100.101.102.103:2222'
case_ 'sshd: listen all lists every address'; run termios-sshd setup --no-install --listen all -y
expect_rc 0; expect_err 'every network'; run termios-sshd status
expect_out '@192.168.1.5'; expect_out '@100.101.102.103'; expect_no '@127.0.0.1'
case_ 'sshd: start with the VPN gone'; run termios-sshd setup --no-install --listen vpn -y
STUB_NETWORK='{"interfaces":{"en0":{"addresses":[{"family":"ipv4","address":"192.168.1.5"}]}}}'
run termios-sshd start; expect_rc 1; expect_err 'no vpn address now'
[ ! -e "$STUB_RUN" ] && ok || no
STUB_NETWORK=
case_ 'sshd: setup for vpn with no VPN warns and still sets up'; run termios-sshd setup --no-install --listen vpn -y
expect_rc 0; expect_err 'start looks for it again'

# In the app, listening beyond loopback needs the net.listen permission, as
# termios permissions reports it; -y does not skip it. The command-line
# runtime has no termios-permissions (the cases above).
mkdir -p "$TMP/appbin"
cat > "$TMP/appbin/termios-permissions" <<'EOF'
#!/bin/sh
[ "$1" = show ] || exit 2
[ "$STUB_NET_LISTEN" = fail ] && exit 1
printf '{"capabilities":{"net.device-services":{"level":"always","setting":"always"},\n'
printf '  "net.listen":{"level":"%s","levels":["off","always"],"setting":"%s","title":"Allow servers"}}}\n' \
    "$STUB_NET_LISTEN" "$STUB_NET_LISTEN"
EOF
chmod +x "$TMP/appbin/termios-permissions"
SAVED_PATH=$PATH_UNDER_TEST
PATH_UNDER_TEST=$TMP/appbin:$PATH_UNDER_TEST
STUB_NETWORK=$NETWORK
export STUB_NET_LISTEN=off
for listen in wifi vpn all 192.168.1.5; do
    reset_state
    case_ "sshd: $listen -y with net.listen off"; run termios-sshd setup --no-install --listen $listen -y
    expect_rc 1; expect_err 'needs Allow servers on the local network (net.listen)'; expect_err 'termios permissions open'
    [ ! -f "$TMP/state/config" ] && ok || no
done
reset_state
case_ 'sshd: loopback with net.listen off'; run termios-sshd setup --no-install --listen loopback
expect_rc 0; expect_file "$TMP/state/config" 'LISTEN=loopback'
case_ 'sshd: 127.0.0.2 with net.listen off'; run termios-sshd setup --no-install --listen 127.0.0.2 -y
expect_rc 0
STUB_NET_LISTEN=fail
case_ 'sshd: termios permissions failing counts as off'; run termios-sshd setup --no-install --listen wifi -y
expect_rc 1; expect_err 'net.listen'
STUB_NET_LISTEN=always
reset_state
case_ 'sshd: wifi with net.listen on'; run termios-sshd setup --no-install --listen wifi -y
expect_rc 0; expect_file "$TMP/state/config" 'LISTEN=wifi'
run termios-sshd add-key -y "$TMP/k1.pub"
STUB_NET_LISTEN=off
case_ 'sshd: start on wifi after net.listen was turned off'; run termios-sshd start
expect_rc 1; expect_err 'net.listen'
[ ! -e "$STUB_RUN" ] && ok || no
case_ 'sshd: status says this phone only'; run termios-sshd status
expect_rc 3; expect_out 'this phone only: Allow servers on the local network (net.listen) is off'
case_ 'sshd: doctor names the permission'; run termios-sshd doctor
expect_rc 1; expect_out 'needs Allow servers on the local network'
STUB_NET_LISTEN=always
case_ 'sshd: start on wifi with net.listen on'; run termios-sshd start
expect_rc 0; expect_out 'listening on 192.168.1.5 port 8022'
run termios-sshd stop
PATH_UNDER_TEST=$SAVED_PATH
STUB_NETWORK=
reset_state

# Foreground mode for a supervisor: TERM reaches the server and the pid file
# goes away.
run termios-sshd setup --no-install --listen loopback
case_ 'sshd: start --foreground stops cleanly on TERM'
: > "$STUB_LOG"
env PATH="$PATH_UNDER_TEST" HOME="$TMP/home" TERMIOS_SSHD_DIR="$TMP/state" TERMIOS_SSHD_BIN="$TMP/bin/sshd" \
    TERMIOS_SSHD_PASSWD="$TMP/passwd" TERMIOS_SSHD_SHADOW="$TMP/shadow" \
    $RUN_SHELL "$KIT/termios-sshd" start --foreground > "$TMP/fg.out" 2>&1 < /dev/null &
fg=$!
while ! [ -e "$STUB_RUN" ] && kill -0 $fg 2>/dev/null; do sleep 0.1; done
[ -s "$TMP/state/server.pid" ] && ok || no
kill -TERM $fg
wait $fg
RC=$? OUT=$(cat "$TMP/fg.out") ERR=
expect_rc 0; expect_out 'running in the foreground'
expect_file "$STUB_LOG" sshd-got-term
[ ! -e "$TMP/state/server.pid" ] && ok || no

# A login account other than root.
reset_state
case_ 'sshd: setup --user dev'; run termios-sshd setup --no-install --user dev
expect_rc 0; expect_out 'for dev'; expect_out 'password field changed'
expect_file "$TMP/shadow" 'dev:*:'; expect_file "$TMP/shadow" 'root:*:'
expect_file "$TMP/state/sshd_config" 'AllowUsers dev'; expect_file "$TMP/state/sshd_config" 'PermitRootLogin no'
[ -d "$TMP/devhome/.ssh" ] && ok || no
case_ 'sshd: add-key goes to that account'; run termios-sshd add-key -y "$TMP/k1.pub"
expect_rc 0; expect_file "$STUB_LOG" "su dev"; expect_file "$TMP/devhome/.ssh/authorized_keys" laptop; [ ! -e "$TMP/home/.ssh/authorized_keys" ] && ok || no
stop_stub

# ---------------------------------------------------------------------------
# termios session.

case_ 'session: help'; run termios-session help; expect_rc 0; expect_out 'watch NAME'
case_ 'session: unknown option'; run termios-session --bogus; expect_rc 2
for name in 'a.b' 'a:b' 'a b' '-x' "$(printf 'n%.0s' $(seq 70))" 'a/b'; do
    case_ "session: refuses name '$name'"; run termios-session attach "$name"; expect_rc 2; expect_err 'invalid session name'
done
case_ 'session: attach needs a name'; run termios-session attach; expect_rc 2
case_ 'session: attach to a missing session'; run termios-session attach work; expect_rc 1; expect_err 'no session named work'
case_ 'session: attach needs a terminal'; STUB_TMUX_EXISTS=work run termios-session attach work
expect_rc 1; expect_err 'ssh -t'
case_ 'session: default needs a terminal'; run termios-session; expect_rc 1; expect_err 'needs a terminal'
case_ 'session: new without a terminal starts detached'; run termios-session new agent -- sh -c 'echo hi'
expect_rc 0; expect_out 'Created agent'; expect_file "$STUB_LOG" 'new-session -d -s agent -x 120 -y 40 sh -c echo hi'
case_ 'session: new refuses an existing name'; STUB_TMUX_EXISTS=agent run termios-session new agent; expect_rc 1
case_ 'session: new needs -- before the command'; run termios-session new agent sh; expect_rc 2
case_ 'session: new with -- and no command'; run termios-session new agent --; expect_rc 2
case_ 'session: new -d'; run termios-session new -d w2; expect_rc 0; expect_file "$STUB_LOG" 'new-session -d -s w2'
case_ 'session: list with none'; run termios-session list; expect_rc 0
case_ 'session: list'; STUB_TMUX_EXISTS=agent run termios-session list; expect_out 'agent                1         1        now'
# The pane's program is this shell, which runs as the caller.
case_ 'session: send'; STUB_TMUX_EXISTS=agent STUB_PANE_PID=$$ STUB_ID_U=$MY_UID run termios-session send agent echo hello
expect_rc 0; expect_file "$STUB_LOG" 'set-buffer -b termios-send-'; expect_file "$STUB_LOG" ' -- echo hello'
expect_file "$STUB_LOG" 'paste-buffer -d -b termios-send-'; expect_file "$STUB_LOG" ' -t =agent:'
# The caller is another user than this shell's.
case_ 'session: send refuses a pane whose program runs as another user'
STUB_TMUX_EXISTS=agent STUB_PANE_PID=$$ STUB_ID_U=$((MY_UID + 1)) run termios-session send agent echo hello
expect_rc 1; expect_err 'runs as another user'
if grep -q 'paste-buffer' "$STUB_LOG"; then no "text was sent"; else ok; fi
case_ 'session: send refuses a pane it cannot check'
STUB_TMUX_EXISTS=agent STUB_PANE_PID=999999999 run termios-session send agent echo hello
expect_rc 1; expect_err 'runs as another user'
case_ 'session: send needs text'; run termios-session send agent; expect_rc 2
case_ 'session: detach a named session'; STUB_TMUX_EXISTS=agent run termios-session detach agent
expect_rc 0; expect_file "$STUB_LOG" 'detach-client -s =agent'
case_ 'session: detach outside a session'; run termios-session detach; expect_rc 2
case_ 'session: log'; STUB_TMUX_EXISTS=agent run termios-session log agent "$TMP/agent's.log"
expect_rc 0; expect_file "$STUB_LOG" "pipe-pane -o -t =agent: cat >> '$TMP/agent'\\''s.log'"
case_ 'session: kill'; STUB_TMUX_EXISTS=agent run termios-session kill agent; expect_rc 0
case_ 'session: watch a missing session'; run termios-session watch agent; expect_rc 1

echo "unit tests ($RUN_SHELL): $PASS passed, $FAIL failed"
[ $FAIL = 0 ]
