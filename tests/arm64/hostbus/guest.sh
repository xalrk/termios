#!/bin/sh
# Runs inside the emulator (test build with fake providers). Prints PASS or
# FAIL per check and a final HOSTBUS_SH_PASS or HOSTBUS_SH_FAIL line.
#   guest.sh cli | agent [SSH-PORT SSH-USER HOST-KEY] | agent-denied
# With a port and user, agent also logs in to an sshd on the host that trusts
# the provider's public keys. (The CLI gives the guest a fixed environment,
# so these come as arguments.)
export HOME=/root PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
W=/tmp/hostbus-guest
rm -rf "$W"
mkdir -p "$W" "$HOME"
failed=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1${2:+ ($2)}"; failed=$((failed + 1)); }
expect_status() { # NAME EXPECTED COMMAND...
    name=$1 want=$2
    shift 2
    "$@" >"$W/out" 2>"$W/err"
    got=$?
    if [ "$got" -eq "$want" ]; then pass "$name"; else fail "$name" "status $got, expected $want: $(head -c 200 "$W/err")"; fi
}
expect_failure() { # NAME COMMAND...
    name=$1
    shift
    "$@" >"$W/out" 2>"$W/err"
    got=$?
    if [ "$got" -ne 0 ]; then pass "$name"; else fail "$name" "succeeded"; fi
}

cli() {
    expect_status "list" 0 termios-bus list
    grep -q '"name":"test.echo"' "$W/out" && pass "list names test.echo" || fail "list names test.echo"
    expect_status "call" 0 termios-bus call test.echo ping '{"a":1}'
    [ "$(cat "$W/out")" = '{"a":1}' ] && pass "call reply" || fail "call reply" "$(cat "$W/out")"
    expect_status "unknown service" 69 termios-bus call no.such x
    expect_status "bad name" 2 termios-bus call 'bad name' x
    expect_status "usage" 2 termios-bus frobnicate
    expect_status "timeout" 124 termios-bus -t 1 call test.echo hang
    expect_status "sleep call" 0 termios-bus call test.echo sleep '{"ms":50}'
    printf 'hello\n' | termios-bus stream test.echo stream >"$W/out" 2>"$W/err"
    [ $? -eq 0 ] && [ "$(cat "$W/out")" = hello ] && pass "stream echo" || fail "stream echo" "$(cat "$W/err")"
    head -c 300000 /dev/urandom >"$W/in"
    termios-bus stream test.echo stream <"$W/in" >"$W/echo" 2>"$W/err"
    [ $? -eq 0 ] && cmp -s "$W/in" "$W/echo" && pass "stream 300 KB" || fail "stream 300 KB" "$(cat "$W/err")"
    expect_status "listen count" 0 termios-bus listen -n 3 test.echo tick '{"interval_ms":5,"count":100}'
    [ "$(wc -l <"$W/out")" -eq 3 ] && pass "listen prints one line per event" || fail "listen lines" "$(wc -l <"$W/out")"
    expect_status "listen to the end" 0 termios-bus listen test.echo tick '{"interval_ms":5,"count":4}'
    [ "$(wc -l <"$W/out")" -eq 4 ] && pass "listen ends with the channel" || fail "listen end"
    expect_status "listen timeout" 124 termios-bus -t 1 listen test.echo tick '{"interval_ms":50,"count":1000}'
    printf 'raw\000bytes' | termios-bus call -b test.echo ping >"$W/out"
    [ "$(od -An -c "$W/out" | tr -d ' \n')" = 'raw\0bytes' ] && pass "binary call" || fail "binary call" "$(od -An -c "$W/out")"
    # SIGINT cancels a pending call.
    termios-bus call test.echo hang >/dev/null 2>&1 &
    pid=$!
    sleep 1
    kill -INT "$pid"
    wait "$pid"
    st=$?
    [ "$st" -eq 130 ] && pass "interrupt" || fail "interrupt" "status $st"
    # Pure-shell fallback.
    expect_status "shell list" 0 sh /usr/local/share/termios-bus/termios-bus.sh list
    grep -q '"name":"bus"' "$W/out" && pass "shell list output" || fail "shell list output"
    expect_status "shell call" 0 sh /usr/local/share/termios-bus/termios-bus.sh call test.echo ping '{"s":"x y"}'
    [ "$(cat "$W/out")" = '{"s":"x y"}' ] && pass "shell call reply" || fail "shell call reply" "$(cat "$W/out")"
    expect_status "shell unknown" 69 sh /usr/local/share/termios-bus/termios-bus.sh call no.such x
    # The overlay's dispatcher without a compiled client or a compiler.
    lib=/usr/local/libexec/termios-bus
    mv "$lib" "$lib.aside"
    expect_status "dispatcher falls back for call" 0 termios-bus call test.echo ping '{"d":1}'
    [ "$(cat "$W/out")" = '{"d":1}' ] && pass "fallback reply" || fail "fallback reply" "$(cat "$W/out")"
    expect_status "dispatcher needs the client for stream" 69 termios-bus stream test.echo stream
    grep -q 'termios bus-build' "$W/err" && pass "dispatcher names the build" || fail "build hint"
    expect_status "agent needs the build" 69 termios-ssh-agent
    mv "$lib.aside" "$lib"
    # A build from other sources (a Termios update changed them) is not run:
    # without a compiler the dispatchers say how to rebuild.
    [ -s "$lib/sources.sha256" ] && pass "the build recorded its sources" || fail "no sources.sha256"
    cp "$lib/sources.sha256" "$W/stamp"
    echo stale >"$lib/sources.sha256"
    expect_status "stale client refused" 69 termios-bus stream test.echo stream
    grep -q 'older than the sources' "$W/err" && grep -q 'termios bus-build' "$W/err" &&
        pass "stale build named" || fail "stale hint" "$(cat "$W/err")"
    expect_status "stale agent refused" 69 termios-ssh-agent
    expect_status "shell client still answers" 0 termios-bus call test.echo ping '{"s":1}'
    cp "$W/stamp" "$lib/sources.sha256"
    expect_status "current client runs" 0 termios-bus list
}

agent_start() {
    termios-ssh-agent >"$W/agent.env" 2>"$W/agent.err" || { fail "agent start" "$(cat "$W/agent.err")"; return 1; }
    . "$W/agent.env" >/dev/null
    [ -S "$SSH_AUTH_SOCK" ] && pass "agent socket" || { fail "agent socket"; return 1; }
    # Only the user who started the agent can reach it.
    [ "$(stat -c %a "$SSH_AUTH_SOCK")" = 600 ] && pass "socket 0600" || fail "socket mode $(stat -c %a "$SSH_AUTH_SOCK")"
    [ "$(stat -c %a "$(dirname "$SSH_AUTH_SOCK")")" = 700 ] && pass "socket directory 0700" ||
        fail "directory mode $(stat -c %a "$(dirname "$SSH_AUTH_SOCK")")"
}

agent() {
    agent_start || return
    expect_status "ssh-add -l" 0 ssh-add -l
    grep -q 'termios-test-p256 (ECDSA)' "$W/out" && pass "lists the P-256 key" || fail "P-256 key" "$(cat "$W/out")"
    grep -q 'termios-test-ed25519 (ED25519)' "$W/out" && pass "lists the Ed25519 key" || fail "Ed25519 key"
    ssh-add -L >"$W/keys.pub"
    grep ecdsa "$W/keys.pub" >"$W/p256.pub"
    grep ed25519 "$W/keys.pub" >"$W/ed.pub"
    echo "signed payload $(date)" >"$W/data"
    for k in p256 ed; do
        rm -f "$W/data.sig"
        expect_status "sign with $k" 0 ssh-keygen -Y sign -f "$W/$k.pub" -n file "$W/data"
        printf 'tester %s\n' "$(cut -d' ' -f1,2 "$W/$k.pub")" >"$W/allowed"
        expect_status "verify $k" 0 sh -c "ssh-keygen -Y verify -f '$W/allowed' -I tester -n file -s '$W/data.sig' < '$W/data'"
    done
    # The private keys are not in the guest filesystem.
    if grep -rlsI -e 'PRIVATE KEY' /root /tmp /home /etc/ssh 2>/dev/null | grep -q .; then
        fail "no private key in the guest"
    else
        pass "no private key in the guest"
    fi
    if [ -n "$ssh_port" ]; then
        # Strict host checking; the shim also names the host from this file.
        mkdir -p "$HOME/.ssh"
        printf '[127.0.0.1]:%s %s\n' "$ssh_port" "$ssh_host_key" >"$HOME/.ssh/known_hosts"
        expect_status "ssh login" 0 ssh -p "$ssh_port" -o BatchMode=yes \
            -o StrictHostKeyChecking=yes -o UserKnownHostsFile="$HOME/.ssh/known_hosts" -o LogLevel=ERROR \
            "$ssh_user@127.0.0.1" echo hostbus-login-ok
        grep -q hostbus-login-ok "$W/out" && pass "login ran the command" || fail "login output" "$(cat "$W/err")"
    fi
    kill "$SSH_AGENT_PID"
}

agent_denied() {
    agent_start || return
    expect_status "list still allowed" 0 ssh-add -l
    ssh-add -L | grep ed25519 >"$W/ed.pub"
    echo data >"$W/data"
    expect_failure "sign refused by policy" ssh-keygen -Y sign -f "$W/ed.pub" -n file "$W/data"
    [ ! -e "$W/data.sig" ] && pass "no signature written" || fail "signature written"
    kill "$SSH_AGENT_PID"
}

case "${1:-cli}" in
    cli) cli ;;
    agent) ssh_port=${2:-} ssh_user=${3:-} ssh_host_key=${4:-}; agent ;;
    agent-denied) agent_denied ;;
    *) echo "usage: guest.sh cli|agent|agent-denied" >&2; exit 2 ;;
esac
if [ "$failed" -eq 0 ]; then echo "HOSTBUS_SH_PASS"; else echo "HOSTBUS_SH_FAIL $failed"; fi
[ "$failed" -eq 0 ]
