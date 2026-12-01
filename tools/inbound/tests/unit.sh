#!/bin/sh
# Unit tests for termios-sshd and termios-session argument handling. POSIX sh,
# no dependencies beyond ssh-keygen (key tests are skipped without it).
#
#   sh tools/inbound/tests/unit.sh [SHELL]
#
# SHELL (default sh) runs the scripts under test, for example dash or
# "busybox sh". Servers and tmux are replaced by stubs; nothing listens.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KIT=$(cd "$HERE/.." && pwd)
RUN_SHELL=${1:-sh}
# The scripts run with a reduced PATH, so name the shell by its full path.
set -- $RUN_SHELL
first=$(command -v "$1") || { echo "no shell: $1" >&2; exit 2; }
shift
RUN_SHELL="$first $*"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
PASS=0
FAIL=0

# ---------------------------------------------------------------------------
# Stubs on PATH.

mkdir -p "$TMP/bin"
cat > "$TMP/bin/apk" <<'EOF'
#!/bin/sh
echo "apk $*" >> "$STUB_LOG"
EOF
cat > "$TMP/bin/dropbearkey" <<'EOF'
#!/bin/sh
# -t TYPE -f FILE creates a key; -y -f FILE prints its public half.
echo "dropbearkey $*" >> "$STUB_LOG"
case "$1" in
    -t) printf 'stub-private-key-material\n' > "$4" ;;
    -y) echo 'Public key portion is:'
        cat "$STUB_HOSTPUB"
        echo 'Fingerprint: sha1!! 00:11' ;;
esac
EOF
cat > "$TMP/bin/dropbear" <<'EOF'
#!/bin/sh
echo "dropbear $*" >> "$STUB_LOG"
if [ -n "${STUB_DROPBEAR_RUN:-}" ]; then
    trap 'echo dropbear-got-term >> "$STUB_LOG"; exit 0' TERM
    while :; do sleep 1; done
fi
EOF
cat > "$TMP/bin/ip" <<'EOF'
#!/bin/sh
# Interface listing as `ip -o -4 addr show` prints it, from $STUB_IP.
[ -n "${STUB_IP:-}" ] || exit 1
case " $* " in
    *" dev "*) dev=$(printf '%s\n' "$*" | sed 's/.* dev \([^ ]*\).*/\1/')
               printf '%s\n' "$STUB_IP" | awk -v d="$dev" '$2 == d' ;;
    *) printf '%s\n' "$STUB_IP" ;;
esac
EOF
cat > "$TMP/bin/fetch" <<'EOF'
#!/bin/sh
echo "fetch $*" >> "$STUB_LOG"
cat "$STUB_FETCH_BODY"
EOF
cat > "$TMP/bin/tmux" <<'EOF'
#!/bin/sh
echo "tmux $*" >> "$STUB_LOG"
case "$1" in
    has-session) [ "$3" = "=$STUB_TMUX_EXISTS" ] ;;
    list-sessions) [ -n "$STUB_TMUX_EXISTS" ] && printf '%s|1|1|now\n' "$STUB_TMUX_EXISTS" ;;
    *) exit 0 ;;
esac
EOF
chmod +x "$TMP/bin"/*
# python3 is hidden so address discovery uses the ip stub only.
mkdir -p "$TMP/nopy"
for c in sh awk sed grep cat tr cut head tail mktemp chmod mkdir rm ls id wc sort printf env sleep \
         ssh-keygen dirname basename setsid timeout nc kill touch date pwd; do
    p=$(command -v "$c" 2>/dev/null) && case $p in /*) ln -sf "$p" "$TMP/nopy/$c" ;; esac
done
PATH_UNDER_TEST=$TMP/bin:$TMP/nopy
export STUB_LOG=$TMP/stub.log STUB_HOSTPUB=$TMP/hostpub STUB_FETCH_BODY=$TMP/fetched STUB_IP= STUB_TMUX_EXISTS=

# ---------------------------------------------------------------------------
# Harness.

# run SCRIPT ARGS...: run with stdin from /dev/null and no controlling
# terminal; sets OUT, ERR and RC.
run() {
    local script=$1
    shift
    : > "$STUB_LOG"
    env PATH="$PATH_UNDER_TEST" HOME="$TMP/home" TERMIOS_SSHD_DIR="$TMP/state" \
        TERMIOS_SSHD_FETCH=fetch TERM=xterm \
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

reset_state() {
    rm -rf "$TMP/state" "$TMP/home"
    mkdir -p "$TMP/home"
    chmod 755 "$TMP/home"
}

HAVE_KEYGEN=0
command -v ssh-keygen >/dev/null 2>&1 && HAVE_KEYGEN=1
if [ $HAVE_KEYGEN = 1 ]; then
    ssh-keygen -q -t ed25519 -N '' -C laptop -f "$TMP/k1"
    ssh-keygen -q -t ed25519 -N '' -C desktop -f "$TMP/k2"
    ssh-keygen -q -t ed25519 -N '' -C host -f "$TMP/hostk"
    cp "$TMP/hostk.pub" "$STUB_HOSTPUB"
else
    echo 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl host' > "$STUB_HOSTPUB"
fi

# ---------------------------------------------------------------------------
# termios-sshd: commands and usage errors.

reset_state
case_ 'sshd: no arguments is a usage error'; run termios-sshd; expect_rc 2; expect_err Usage
case_ 'sshd: help'; run termios-sshd help; expect_rc 0; expect_out 'add-key'
case_ 'sshd: -h'; run termios-sshd -h; expect_rc 0
case_ 'sshd: unknown command'; run termios-sshd frobnicate; expect_rc 2; expect_err 'unknown command'
case_ 'sshd: start before setup'; run termios-sshd start; expect_rc 1; expect_err 'not set up'
case_ 'sshd: status before setup'; run termios-sshd status; expect_rc 4; expect_out 'Not set up'
case_ 'sshd: start takes only --foreground'; run termios-sshd start now; expect_rc 2

# Password authentication can never be switched on.
for opt in --password --password-auth --allow-password --kbd-interactive --permit-root-login; do
    case_ "sshd: setup refuses $opt"; run termios-sshd setup "$opt"; expect_rc 2; expect_err 'cannot be enabled'
done
case_ 'sshd: setup unknown option'; run termios-sshd setup --bogus; expect_rc 2

for port in 22 1024 65536 99999 abc '' 8022x -1 0123456; do
    case_ "sshd: setup refuses port '$port'"; run termios-sshd setup --no-install --port "$port"; expect_rc 2; expect_err 'port'
done
case_ 'sshd: setup --port without value'; run termios-sshd setup --port; expect_rc 2
case_ 'sshd: setup refuses an unknown server'; run termios-sshd setup --server telnetd; expect_rc 2; expect_err 'dropbear or openssh'
for listen in 'eth0;rm' '999.1.1.1' '1.2.3' '-x' 'a b' '../x'; do
    case_ "sshd: setup refuses listen '$listen'"; run termios-sshd setup --no-install --listen "$listen"; expect_rc 2; expect_err 'listen'
done
case_ 'sshd: setup with a missing interface'; STUB_IP='2: en0    inet 192.168.1.5/24 brd x'
run termios-sshd setup --no-install --listen en9 -y; expect_rc 1; expect_err 'no IPv4 address'
STUB_IP=

# Listening beyond loopback asks first; without a terminal or -y it stops.
reset_state
case_ 'sshd: lan without confirmation'; run termios-sshd setup --no-install --listen lan
expect_rc 1; expect_err 'WARNING'; expect_err 'pass -y'
[ ! -f "$TMP/state/config" ] && ok || no

# Dropbear setup with stubs.
reset_state
case_ 'sshd: dropbear setup on loopback'; run termios-sshd setup --server dropbear --no-install
expect_rc 0; expect_out 'Set up dropbear on 127.0.0.1 port 8022'; expect_out 'No authorized keys yet'
expect_file "$TMP/state/config" 'SERVER=dropbear'
expect_file "$TMP/state/config" 'LISTEN=loopback'
expect_no 'stub-private-key-material'
case_ 'sshd: setup keeps an existing host key'; run termios-sshd setup --server dropbear --no-install --port 2222
expect_rc 0; expect_nofile "$STUB_LOG" 'dropbearkey -t'
expect_file "$TMP/state/config" 'PORT=2222'
# Foreground mode for a supervisor: TERM reaches the server and the pid file
# goes away.
case_ 'sshd: start --foreground stops cleanly on TERM'
: > "$STUB_LOG"
env PATH="$PATH_UNDER_TEST" HOME="$TMP/home" TERMIOS_SSHD_DIR="$TMP/state" STUB_DROPBEAR_RUN=1 \
    $RUN_SHELL "$KIT/termios-sshd" start --foreground > "$TMP/fg.out" 2>&1 < /dev/null &
fg=$!
i=0
while ! grep -q 'dropbear -F -E -s -p 127.0.0.1:2222' "$STUB_LOG" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -s "$TMP/state/server.pid" ] && ok || no
kill -TERM $fg
wait $fg
RC=$? OUT=$(cat "$TMP/fg.out") ERR=
expect_rc 0; expect_out 'running in the foreground'
expect_file "$STUB_LOG" dropbear-got-term
[ ! -e "$TMP/state/server.pid" ] && ok || no
case_ 'sshd: start refuses unknown options'; run termios-sshd start --daemon; expect_rc 2

case_ 'sshd: setup with missing packages'; run termios-sshd setup --server dropbear --port 2222
if [ "$(id -u)" = 0 ]; then expect_rc 0; expect_file "$STUB_LOG" 'apk add'
else expect_rc 1; expect_err 'install them as root with: apk add'; fi

if [ $HAVE_KEYGEN = 1 ]; then
    # OpenSSH setup writes a key-only sshd_config.
    reset_state
    case_ 'sshd: openssh setup'; run termios-sshd setup --no-install --server openssh --listen 192.0.2.7 --port 2200 -y
    expect_rc 0; expect_err 'WARNING'; expect_out '192.0.2.7 port 2200'
    for line in 'PasswordAuthentication no' 'KbdInteractiveAuthentication no' 'PermitEmptyPasswords no' \
                'PermitRootLogin prohibit-password' 'ListenAddress 192.0.2.7:2200' 'Subsystem sftp internal-sftp' \
                'SetEnv PATH=/usr/local/sbin:/usr/local/bin:'; do
        expect_file "$TMP/state/sshd_config" "$line"
    done
    expect_no 'PRIVATE KEY'

    # A hand-edited config that allows passwords is refused.
    for bad in 'PasswordAuthentication yes' 'PermitRootLogin yes' 'Include /etc/ssh/sshd_config.d/*' 'KbdInteractiveAuthentication yes'; do
        cp "$TMP/state/sshd_config" "$TMP/sshd_config.good"
        echo "$bad" >> "$TMP/state/sshd_config"
        case_ "sshd: start refuses '$bad'"; run termios-sshd start; expect_rc 1; expect_err 'refusing'
        cp "$TMP/sshd_config.good" "$TMP/state/sshd_config"
    done

    case_ 'sshd: status for a fixed address, stopped'; run termios-sshd status
    expect_rc 3; expect_out 'ssh -p 2200 '; expect_out '@192.0.2.7'; expect_out 'HostKeyAlias termios'
    expect_out 'SHA256:'; expect_out 'termios ssh-ed25519 '; expect_no 'PRIVATE KEY'

    # Every address listed when listening on all interfaces.
    reset_state
    STUB_IP='2: en0    inet 192.168.1.5/24 brd 192.168.1.255
3: utun4    inet 100.101.102.103/32'
    case_ 'sshd: status lists each address'; run termios-sshd setup --no-install --listen lan -y; expect_rc 0
    run termios-sshd status; expect_out '@192.168.1.5'; expect_out '@100.101.102.103'; expect_err 'every network'
    case_ 'sshd: listen on an interface'; run termios-sshd setup --no-install --listen utun4 -y
    expect_rc 0; expect_out '100.101.102.103'; expect_file "$TMP/state/config" 'LISTEN=utun4'
    STUB_IP=
    case_ 'sshd: no addresses known'; run termios-sshd setup --no-install --listen lan -y
    run termios-sshd status; expect_out 'PHONE-ADDRESS'

    # Keys, with the default server.
    reset_state
    case_ 'sshd: OpenSSH is the default server'; run termios-sshd setup --no-install
    expect_rc 0; expect_file "$TMP/state/config" 'SERVER=openssh'; expect_file "$TMP/state/sshd_config" 'PasswordAuthentication no'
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
    case_ 'sshd: add-key refuses a private key'; run termios-sshd add-key -y "$TMP/k1"
    expect_rc 1; expect_err 'private key'
    expect_no "$(sed -n 2p "$TMP/k1")"
    case_ 'sshd: add-key with nothing usable'; printf 'not a key\nssh-ed25519 !!!\n' > "$TMP/junk"
    run termios-sshd add-key -y "$TMP/junk"; expect_rc 1; expect_err 'line 1'; expect_err 'no public keys'
    case_ 'sshd: add-key with a missing file'; run termios-sshd add-key -y "$TMP/nope.pub"; expect_rc 1
    case_ 'sshd: add-key two files'; run termios-sshd add-key a b; expect_rc 2
    case_ 'sshd: add-key unknown option'; run termios-sshd add-key --all; expect_rc 2
    for user in 'bad/user' '-lead' 'a..b/c' 'x y' "$(printf 'a%.0s' $(seq 40))"; do
        case_ "sshd: add-key refuses GitHub user '$user'"; run termios-sshd add-key --github "$user"; expect_rc 2
    done
    case_ 'sshd: add-key file and --github together'; run termios-sshd add-key --github octo "$TMP/k1.pub"; expect_rc 2
    cut -d' ' -f1,2 "$TMP/k1.pub" > "$STUB_FETCH_BODY"
    ssh-keygen -q -t ed25519 -N '' -f "$TMP/k3"; cut -d' ' -f1,2 "$TMP/k3.pub" >> "$STUB_FETCH_BODY"
    case_ 'sshd: add-key --github'; run termios-sshd add-key -y --github Octo-Cat
    expect_rc 0; expect_file "$STUB_LOG" 'fetch https://github.com/Octo-Cat.keys'
    expect_out 'already authorized'; expect_out 'Added 1 key'
    expect_file "$TMP/home/.ssh/authorized_keys" 'github:Octo-Cat'

    case_ 'sshd: list-keys'; run termios-sshd list-keys
    expect_rc 0; expect_out 'laptop'; expect_out 'desktop'; expect_out 'github:Octo-Cat'
    case_ 'sshd: remove-key needs a selector'; run termios-sshd remove-key; expect_rc 2
    case_ 'sshd: remove-key without a match'; run termios-sshd remove-key -y nobody; expect_rc 1
    case_ 'sshd: remove-key asks without -y'; run termios-sshd remove-key desktop; expect_rc 1
    expect_file "$TMP/home/.ssh/authorized_keys" desktop
    case_ 'sshd: remove-key by comment'; run termios-sshd remove-key -y desktop
    expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" desktop; expect_file "$TMP/home/.ssh/authorized_keys" laptop
    fp=$(ssh-keygen -l -E sha256 -f "$TMP/k3.pub" | awk '{print $2}')
    case_ 'sshd: remove-key by fingerprint'; run termios-sshd remove-key -y "$fp"
    expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" 'github:Octo-Cat'
    case_ 'sshd: remove-key by number'; run termios-sshd remove-key -y 1
    expect_rc 0; expect_nofile "$TMP/home/.ssh/authorized_keys" laptop
fi

# ---------------------------------------------------------------------------
# termios-session.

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
case_ 'session: send'; STUB_TMUX_EXISTS=agent run termios-session send agent echo hello
expect_rc 0; expect_file "$STUB_LOG" 'send-keys -t =agent: -l -- echo hello'; expect_file "$STUB_LOG" 'send-keys -t =agent: Enter'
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
