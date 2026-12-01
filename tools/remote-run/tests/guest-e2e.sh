#!/bin/sh
# Run termios-remote inside the TermiOS guest (the AArch64 interpreter built
# for Linux) against the sshd started by start-sshd.sh, then compare a real
# compile in the guest with the same compile sent to the build host.
#
#   guest-e2e.sh WORKDIR
#
# Expects, relative to the repository root: build-arm64-linux/ish, an Alpine
# fakefs in alpine-arm64-fakefs, and WORKDIR/sshd from start-sshd.sh (remote
# user trremote, port 2222). Optional: TRR_GUEST_IMAGE, a container image on
# the build host whose toolchain produces aarch64 musl binaries.
# Results go to WORKDIR/guest-report.md.
set -u

repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
work=$(cd "$1" && pwd -P)
ish=${ISH_BIN:-$repo/build-arm64-linux/ish}
rootfs=${ROOTFS:-$repo/alpine-arm64-fakefs}
share=$work/share
report=$work/guest-report.md
timeout_s=${TRR_GUEST_TIMEOUT:-3600}
lua_url=https://www.lua.org/ftp/lua-5.4.7.tar.gz
lua_sha=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
failures=0

mkdir -p "$share"
cp "$repo/tools/remote-run/termios-remote" "$repo/tools/remote-run/remote-helper.sh" "$share/"
cp -R "$repo/tools/remote-run/tests" "$share/tests"
cp "$work/sshd/client_key" "$share/client_key"
cp "$work/sshd/known_hosts" "$share/known_hosts"
if [ ! -f "$work/lua.tar.gz" ]; then
    curl -fsSL -o "$work/lua.tar.gz" "$lua_url"
fi
echo "$lua_sha  $work/lua.tar.gz" | sha256sum -c - || exit 1
cp "$work/lua.tar.gz" "$share/lua.tar.gz"

nameserver=$(awk '/^nameserver/ { print $2; exit }' /run/systemd/resolve/resolv.conf 2>/dev/null)
[ -n "$nameserver" ] || nameserver=1.1.1.1

# Guest-side steps, one shell function per step.
cat >"$share/steps.sh" <<'EOF'
set -u
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/root
export TERMIOS_REMOTE_TIMINGS=1
now() { date +%s.%N 2>/dev/null || date +%s; }
elapsed() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.2f", b - a }'; }

step_packages() {
    printf 'nameserver %s\n' "$1" >/etc/resolv.conf
    apk update || { sed -i 's|https://|http://|g' /etc/apk/repositories; apk update; } || return 1
    apk add --no-cache openssh-client rsync python3 make gcc musl-dev
}

step_install() {
    mkdir -p /usr/local/lib/termios-remote /root/.ssh
    cp /mnt/share/termios-remote /mnt/share/remote-helper.sh /usr/local/lib/termios-remote/
    chmod 755 /usr/local/lib/termios-remote/termios-remote
    ln -sf /usr/local/lib/termios-remote/termios-remote /usr/local/bin/termios-remote
    cp /mnt/share/client_key /root/.ssh/trr_key
    cp /mnt/share/known_hosts /root/.ssh/trr_known_hosts
    chmod 700 /root/.ssh
    chmod 600 /root/.ssh/trr_key
    cat >/root/.ssh/trr_config <<CFG
Host trr-test
    HostName 127.0.0.1
    Port 2222
    User trremote
    IdentityFile /root/.ssh/trr_key
    IdentitiesOnly yes
    UserKnownHostsFile /root/.ssh/trr_known_hosts
    StrictHostKeyChecking yes
CFG
    ssh -V
    rsync --version | head -1
    python3 --version
    t0=$(now); python3 -c pass; t1=$(now)
    echo "python startup: $(elapsed "$t0" "$t1") s"
    t0=$(now); termios-remote --version; t1=$(now)
    echo "termios-remote --version: $(elapsed "$t0" "$t1") s"
}

step_ssh() {
    t0=$(now)
    ssh -F /root/.ssh/trr_config -o BatchMode=yes trr-test 'echo ssh-ok; uname -m'
    rc=$?
    t1=$(now)
    echo "plain ssh round trip: $(elapsed "$t0" "$t1") s"
    return $rc
}

step_setup() {
    termios-remote setup trr-test --ssh-config /root/.ssh/trr_config --base .trr-guest
}

step_smoke() {
    mkdir -p /root/smoke/src
    cd /root/smoke || return 1
    : >.termios-remote.toml
    printf 'hello from the guest\n' >src/in.txt
    out=$(termios-remote run -q -- sh -c 'uname -m; cat src/in.txt') || return 1
    echo "$out"
    printf '%s\n' "$out" | grep -q 'hello from the guest' || return 1
    termios-remote run -q -- sh -c 'exit 42'
    [ $? -eq 42 ] || { echo "exit status not propagated"; return 1; }
    head -c 300000 /dev/urandom >/tmp/blob
    termios-remote run -q -- cat </tmp/blob >/tmp/blob.out || return 1
    cmp /tmp/blob /tmp/blob.out || { echo "binary stdin/stdout mismatch"; return 1; }
    echo "binary stdin/stdout: ok"
    termios-remote run -q -- sh -c 'printf "%s|" "$@"' sh 'a b' "c'd" '$(touch PWNED)' '*' >/tmp/args.out
    [ "$(cat /tmp/args.out)" = "a b|c'd|\$(touch PWNED)|*|" ] || { echo "argument quoting failed: $(cat /tmp/args.out)"; return 1; }
    echo "argument quoting: ok"
    termios-remote run -q -- sh -c 'echo generated >out.txt' || return 1
    [ "$(cat out.txt)" = generated ] || { echo "copy back failed"; return 1; }
    echo "copy back: ok"
    for i in 1 2 3 4 5; do
        t0=$(now); termios-remote run -q -- true; t1=$(now)
        echo "no-change run $i: $(elapsed "$t0" "$t1") s"
    done
    termios-remote run --timings -q -- true
    termios-remote start --name gjob --backend nohup -- sh -c 'sleep 2; echo job-done >job.txt' || return 1
    termios-remote wait gjob --pull || return 1
    [ "$(cat job.txt)" = job-done ] || { echo "job output missing"; return 1; }
    echo "persistent job: ok"
}

step_suite() {
    cd /mnt/share/tests || return 1
    TRR_SSH_CONFIG=/root/.ssh/trr_config TRR_TEST_BASE=.trr-guest-suite TRR_OVERHEAD_LIMIT=60 \
        python3 -m unittest -v \
        test_remote_run.RemoteRunTest.test_c_project_round_trip \
        test_remote_run.RemoteRunTest.test_exit_status \
        test_remote_run.RemoteRunTest.test_binary_stdin_stdout_stderr \
        test_remote_run.RemoteRunTest.test_argument_quoting \
        test_remote_run.RemoteRunTest.test_file_name_torture \
        test_remote_run.RemoteRunTest.test_sync_back_rules \
        test_remote_run.RemoteRunTest.test_conflict_keeps_local_version \
        test_remote_run.RemoteRunTest.test_ctrl_c_stops_remote_process \
        test_remote_run.RemoteRunTest.test_unreachable_host_falls_back_to_local \
        test_remote_run.RemoteRunTest.test_wrappers \
        test_remote_run.RemoteRunTest.test_concurrent_invocations \
        test_remote_run.RemoteRunTest.test_no_change_overhead \
        test_remote_run.RemoteRunTest.test_jobs_nohup
}

lua_tree() {
    rm -rf "$1"
    mkdir -p "$1"
    tar -xzf /mnt/share/lua.tar.gz -C "$1" || return 1
    : >"$1/lua-5.4.7/.termios-remote.toml"
}

step_lua_local() {
    lua_tree /root/lua-local || return 1
    cd /root/lua-local/lua-5.4.7 || return 1
    t0=$(now)
    make -j4 linux >/root/lua-local/build.log 2>&1
    rc=$?
    t1=$(now)
    tail -3 /root/lua-local/build.log
    echo "LUA_LOCAL_SECONDS=$(elapsed "$t0" "$t1") rc=$rc"
    [ $rc -eq 0 ] && ./src/lua -e 'print("guest-built lua runs: " .. _VERSION)'
}

step_lua_remote() {
    lua_tree /root/lua-remote || return 1
    cd /root/lua-remote/lua-5.4.7 || return 1
    t0=$(now)
    termios-remote run --timings -- make -j4 linux >/root/lua-remote/build.log 2>/root/lua-remote/build.err
    rc=$?
    t1=$(now)
    tail -3 /root/lua-remote/build.log
    cat /root/lua-remote/build.err
    echo "LUA_REMOTE_SECONDS=$(elapsed "$t0" "$t1") rc=$rc"
    touch src/lapi.c
    t0=$(now)
    termios-remote run --timings -- make -j4 linux >/dev/null 2>/root/lua-remote/build2.err
    rc2=$?
    t1=$(now)
    cat /root/lua-remote/build2.err
    echo "LUA_REMOTE_INCREMENTAL_SECONDS=$(elapsed "$t0" "$t1") rc=$rc2"
    [ $rc -eq 0 ] && [ $rc2 -eq 0 ] && test -x src/lua
}

step_lua_container() {
    lua_tree /root/lua-ct || return 1
    cd /root/lua-ct/lua-5.4.7 || return 1
    t0=$(now)
    termios-remote run --timings --image "$1" -- make -j4 linux >/root/lua-ct/build.log 2>/root/lua-ct/build.err
    rc=$?
    t1=$(now)
    cat /root/lua-ct/build.err
    echo "LUA_CONTAINER_SECONDS=$(elapsed "$t0" "$t1") rc=$rc"
    [ $rc -eq 0 ] && ./src/lua -e 'print("container-built lua runs in the guest: " .. _VERSION)'
}

"step_$@"
EOF

guest() {
    name=$1
    shift
    printf '\n## %s\n\n```\n' "$name" >>"$report"
    start=$(date +%s)
    ISH_BIND_MOUNTS="/mnt/share=$share:rw" timeout "$timeout_s" \
        "$ish" -f "$rootfs" /bin/sh /mnt/share/steps.sh "$name" "$@" >"$work/$name.log" 2>&1
    rc=$?
    end=$(date +%s)
    cat "$work/$name.log" >>"$report"
    printf '```\n\nstatus %s, %s s wall time\n' "$rc" "$((end - start))" >>"$report"
    echo "== guest step $name: status $rc ($((end - start)) s)"
    tail -40 "$work/$name.log"
    if [ "$rc" -ne 0 ]; then
        failures=$((failures + 1))
    fi
    return "$rc"
}

printf '# termios-remote in the TermiOS guest\n\nhost: %s, %s cores\n' "$(uname -m)" "$(nproc)" >"$report"
guest packages "$nameserver" || exit 1
guest install || exit 1
guest ssh || exit 1
guest setup || exit 1
guest smoke
guest suite
guest lua_local
guest lua_remote
if [ -n "${TRR_GUEST_IMAGE:-}" ]; then
    guest lua_container "$TRR_GUEST_IMAGE"
fi

# Native reference: the same build directly on the runner.
rm -rf "$work/lua-native"
mkdir -p "$work/lua-native"
tar -xzf "$work/lua.tar.gz" -C "$work/lua-native"
t0=$(date +%s.%N)
make -C "$work/lua-native/lua-5.4.7" -j4 linux >/dev/null 2>&1
t1=$(date +%s.%N)
native=$(awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%.2f", b - a }')

lua_local=$(sed -n 's/^LUA_LOCAL_SECONDS=\([0-9.]*\).*/\1/p' "$work/lua_local.log")
lua_remote=$(sed -n 's/^LUA_REMOTE_SECONDS=\([0-9.]*\).*/\1/p' "$work/lua_remote.log")
lua_incr=$(sed -n 's/^LUA_REMOTE_INCREMENTAL_SECONDS=\([0-9.]*\).*/\1/p' "$work/lua_remote.log")
{
    printf '\n## Lua 5.4.7 build (make -j4 linux)\n\n'
    printf '| Where | Seconds |\n|---|---|\n'
    printf '| Guest, local compile | %s |\n' "${lua_local:-failed}"
    printf '| Guest, termios-remote run (cold mirror) | %s |\n' "${lua_remote:-failed}"
    printf '| Guest, termios-remote run (one file changed) | %s |\n' "${lua_incr:-failed}"
    if [ -f "$work/lua_container.log" ]; then
        printf '| Guest, termios-remote run in an Alpine container | %s |\n' \
            "$(sed -n 's/^LUA_CONTAINER_SECONDS=\([0-9.]*\).*/\1/p' "$work/lua_container.log")"
    fi
    printf '| Runner, native make | %s |\n' "$native"
    if [ -n "$lua_local" ] && [ -n "$lua_remote" ]; then
        printf '\nSpeed-up of the cold remote build over the guest build: %s\n' \
            "$(awk -v a="$lua_local" -v b="$lua_remote" 'BEGIN { printf "%.1fx", a / b }')"
    fi
} >>"$report"
cat "$report" >>"${GITHUB_STEP_SUMMARY:-/dev/null}"
echo "guest steps failed: $failures"
[ "$failures" -eq 0 ]
