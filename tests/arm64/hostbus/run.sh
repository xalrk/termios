#!/usr/bin/env bash
# Host bus tests (docs/HOST_BUS.md).
#
#   run.sh native    unit, agent framing, fuzz and client tests with the
#                    native stubs; any Linux host. SANITIZE=address,undefined
#                    or SANITIZE=thread adds sanitizers. FUZZ_ITERATIONS sets
#                    the fuzz length.
#   run.sh linked    the same unit tests linked against BUILD_DIR's libish.a
#   run.sh prepare   AArch64 Linux with sudo and network: Alpine rootfs with
#                    OpenSSH, static guest tools built in an Alpine chroot,
#                    converted to a fakefs under WORK
#   run.sh guest     test CLI (fake providers compiled in) and the guest
#                    tests under the emulator; HOSTBUS_SSHD=1 also runs an
#                    sshd on 127.0.0.1 for the agent login check
#
# BUILD_DIR defaults to build-arm64-linux, WORK to a temporary directory,
# EVIDENCE_DIR (logs) to WORK/evidence.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT=$(cd "$HERE/../../.." && pwd)
CC=${CC:-clang}
BUILD_DIR=$(cd "$PROJECT" && realpath -m "${BUILD_DIR:-build-arm64-linux}")
WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK"
WORK=$(realpath "$WORK")
EV=${EVIDENCE_DIR:-$WORK/evidence}
mkdir -p "$EV"
EV=$(realpath "$EV")
ALPINE_URL=https://dl-cdn.alpinelinux.org/alpine/v3.24/releases/aarch64/alpine-minirootfs-3.24.2-aarch64.tar.gz
ALPINE_SHA256=9bf70a7f18ea44094cbb5f70c58f9af129c8214745743db0e68e5502cc2ce773
DEFS=(-D_GNU_SOURCE -DGUEST_ARM64=1 -DENGINE_ASBESTOS=1)
CFLAGS=(-O1 -g -Wall -Wextra -Werror -pthread -I"$PROJECT" -I"$PROJECT/app")

native() {
    local out=$WORK/native stubs=$WORK/native/stubinc
    mkdir -p "$out" "$stubs"
    # fs/fake-db.h names SQLite types; the bus never calls SQLite.
    printf 'typedef struct sqlite3 sqlite3;\ntypedef struct sqlite3_stmt sqlite3_stmt;\ntypedef struct sqlite3_mutex sqlite3_mutex;\n' >"$stubs/sqlite3.h"
    local san=()
    if [[ -n ${SANITIZE:-} ]]; then san=(-fsanitize="$SANITIZE" -fno-omit-frame-pointer); fi
    local core=("$PROJECT/kernel/hostbus.c" "$PROJECT/util/sync.c" "$HERE/native-stubs.c" "$HERE/test-providers.c")
    for t in unit fuzz; do
        "$CC" "${CFLAGS[@]}" "${san[@]}" "${DEFS[@]}" -I"$stubs" "${core[@]}" "$HERE/$t.c" -o "$out/$t"
    done
    "$CC" "${CFLAGS[@]}" "${san[@]}" "${DEFS[@]}" -I"$stubs" "${core[@]}" "$PROJECT/app/HostBusAgentProto.c" \
        "$HERE/agent-service.c" "$PROJECT/app/HostBusCore.c" "$HERE/agent-unit.c" -o "$out/agent-unit"
    timeout -k 5 120 "$out/unit" | tee "$EV/native-unit.log"
    grep -q '^hostbus-unit-ok' "$EV/native-unit.log"
    timeout -k 5 60 "$out/agent-unit" | tee "$EV/native-agent-unit.log"
    grep -q '^hostbus-agent-unit-ok' "$EV/native-agent-unit.log"
    # App-side pure code; fingerprints are also checked against ssh-keygen.
    # GuestPolicyCore.c's table uses designated initializers, built as
    # tests/policy/run.sh builds it.
    "$CC" "${CFLAGS[@]}" -Wno-missing-field-initializers "${san[@]}" "$HERE/app-core-unit.c" \
        "$PROJECT/app/HostBusCore.c" "$PROJECT/app/HostBusAgentProto.c" "$PROJECT/app/GuestPolicyCore.c" \
        -o "$out/app-core-unit"
    local pairs=()
    if command -v ssh-keygen >/dev/null; then
        for t in ed25519 ecdsa rsa; do
            rm -f "$out/key-$t" "$out/key-$t.pub"
            ssh-keygen -q -t "$t" -N '' -f "$out/key-$t"
            pairs+=("$(cut -d' ' -f2 "$out/key-$t.pub")" "$(ssh-keygen -lf "$out/key-$t.pub" | cut -d' ' -f2)")
        done
    fi
    timeout -k 5 120 "$out/app-core-unit" "${pairs[@]}" | tee "$EV/native-app-core.log"
    grep -q '^hostbus-app-core-ok' "$EV/native-app-core.log"
    local iters=${FUZZ_ITERATIONS:-50000}
    for seed in 1 2 3 4; do
        timeout -k 5 600 "$out/fuzz" "$iters" "$seed" | tee -a "$EV/native-fuzz.log"
    done
    [[ $(grep -c '^hostbus-fuzz-ok' "$EV/native-fuzz.log") -eq 4 ]]
    # The overlay ships copies of the guest tool sources; they must match.
    local t
    for t in termios-bus.c termios-ssh-agent.c termios_bus.h; do
        cmp "$PROJECT/tools/guest/termios-bus/$t" "$PROJECT/app/RootfsPatch.bundle/files/usr/local/src/termios-bus/$t"
    done
    cmp "$PROJECT/tools/guest/termios-bus/termios-bus.sh" \
        "$PROJECT/app/RootfsPatch.bundle/files/usr/local/share/termios-bus/termios-bus.sh"
    # Client tools against the bus through a pseudo-terminal bridge.
    if [[ -z ${SANITIZE:-} || $SANITIZE != thread ]]; then
        "$CC" "${CFLAGS[@]}" "${san[@]}" "${DEFS[@]}" -I"$stubs" "${core[@]}" "$HERE/pty-bridge.c" \
            -lutil -o "$out/pty-bridge"
        "$CC" -O2 -Wall -Wextra -Werror "${san[@]}" "$PROJECT/tools/guest/termios-bus/termios-bus.c" -o "$out/termios-bus"
        client_checks "$out/pty-bridge" "$out/termios-bus" | tee "$EV/native-client.log"
        grep -q '^client-ok' "$EV/native-client.log"
        "$CC" -O2 -Wall -Wextra -Werror "${san[@]}" "$PROJECT/tools/guest/termios-bus/termios-ssh-agent.c" \
            -o "$out/termios-ssh-agent"
        timeout -k 5 120 python3 "$HERE/agent-program.py" "$out/termios-ssh-agent" | tee "$EV/native-agent-program.log"
        grep -q '^agent-program-ok' "$EV/native-agent-program.log"
    fi
}

client_checks() {
    local bridge=$1 tool=$2 got
    got=$(timeout 20 "$bridge" "$tool" call test.echo ping '{"q":1}')
    [[ $got == '{"q":1}' ]] || { echo "call: $got"; return 1; }
    timeout 20 "$bridge" "$tool" list | grep -q '"name":"test.echo"'
    set +e
    timeout 20 "$bridge" "$tool" call no.such x 2>/dev/null; [[ $? -eq 69 ]] || { echo "unknown status"; return 1; }
    timeout 20 "$bridge" "$tool" -t 1 call test.echo hang 2>/dev/null; [[ $? -eq 124 ]] || { echo "timeout status"; return 1; }
    HOSTBUS_TEST_DENY=test.echo/ping timeout 20 "$bridge" "$tool" call test.echo ping 2>/dev/null
    [[ $? -eq 77 ]] || { echo "denied status"; return 1; }
    set -e
    head -c 2000000 /dev/urandom >"$WORK/native/in.bin"
    timeout 60 "$bridge" "$tool" stream test.echo stream <"$WORK/native/in.bin" >"$WORK/native/out.bin"
    cmp "$WORK/native/in.bin" "$WORK/native/out.bin"
    [[ $(timeout 20 "$bridge" "$tool" listen -n 5 test.echo tick '{"interval_ms":2,"count":50}' | wc -l) -eq 5 ]]
    got=$(timeout 20 "$bridge" sh "$PROJECT/tools/guest/termios-bus/termios-bus.sh" call test.echo ping '{"sh":1}')
    [[ $got == '{"sh":1}' ]] || { echo "shell call: $got"; return 1; }
    echo client-ok
}

linked() {
    local out=$WORK/linked
    mkdir -p "$out"
    local libs=(-Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" "$BUILD_DIR/libfakefs.a"
        -Wl,--end-group -lrt -lm -ldl -lsqlite3)
    local defs=("${DEFS[@]}")
    if grep -q -- '-DISH_JIT=1' "$BUILD_DIR/compile_commands.json"; then defs+=(-DISH_JIT=1); fi
    for t in unit fuzz; do
        "$CC" "${CFLAGS[@]}" "${defs[@]}" -I"$BUILD_DIR" "$HERE/test-providers.c" "$HERE/$t.c" \
            "${libs[@]}" -o "$out/$t"
    done
    timeout -k 5 120 "$out/unit" | tee "$EV/linked-unit.log"
    grep -q '^hostbus-unit-ok' "$EV/linked-unit.log"
    timeout -k 5 300 "$out/fuzz" "${FUZZ_ITERATIONS:-50000}" 7 | tee "$EV/linked-fuzz.log"
    grep -q '^hostbus-fuzz-ok' "$EV/linked-fuzz.log"
}

chroot_run() {
    local root=$1
    shift
    sudo mount --bind /dev "$root/dev"
    sudo mount -t proc proc "$root/proc"
    sudo cp -L /etc/resolv.conf "$root/etc/resolv.conf"
    local rc=0
    sudo chroot "$root" /bin/sh -ec "$*" || rc=$?
    sudo umount "$root/proc" "$root/dev"
    return $rc
}

prepare() {
    local tarball=$WORK/alpine-minirootfs.tar.gz
    if [[ ! -f $tarball ]]; then
        curl -fsSL --retry 3 -o "$tarball.part" "$ALPINE_URL"
        echo "$ALPINE_SHA256  $tarball.part" | sha256sum -c -
        mv "$tarball.part" "$tarball"
    fi
    # The overlay files the app installs (app/RootfsPatch.bundle), at their
    # guest paths, with their modes.
    local overlay=$WORK/overlay
    rm -rf "$overlay"
    mkdir -p "$overlay"
    python3 - "$PROJECT/app/RootfsPatch.bundle" "$overlay" <<'PY'
import os, plistlib, shutil, sys
bundle, out = sys.argv[1], sys.argv[2]
manifest = plistlib.load(open(os.path.join(bundle, "manifest.plist"), "rb"))
for entry in manifest["files"]:
    if "termios-bus" not in entry["dst"] and "termios-ssh-agent" not in entry["dst"] and \
            "termios_bus.h" not in entry["dst"]:
        continue
    dst = os.path.join(out, entry["dst"].lstrip("/"))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(os.path.join(bundle, entry["src"]), dst)
    os.chmod(dst, entry.get("mode", 0o644))
PY
    # Build the tools the way a user does on first use: the overlay's
    # termios-bus-build with Alpine's compiler, in an Alpine (musl) chroot.
    local build=$WORK/build-root
    sudo rm -rf "$build"
    mkdir -p "$build"
    sudo tar -xzf "$tarball" -C "$build"
    sudo cp -a "$overlay/." "$build/"
    sudo mkdir -p "$build/src/tests" "$build/out"
    sudo cp "$HERE/guest-tests.c" "$build/src/tests/"
    chroot_run "$build" 'apk add --no-cache build-base >/dev/null
        termios-bus-build
        cc -static -O2 -Wall -Wextra -I/usr/local/include -o /out/hostbus-guest-tests /src/tests/guest-tests.c'
    # The guest root: Alpine with the OpenSSH client, the overlay files and
    # the built tools, without a compiler (the shell fallback is tested too).
    local root=$WORK/guest-root
    sudo rm -rf "$root"
    mkdir -p "$root"
    sudo tar -xzf "$tarball" -C "$root"
    chroot_run "$root" 'apk add --no-cache openssh-client-default openssh-keygen >/dev/null
        command -v ssh ssh-add ssh-keygen'
    sudo cp -a "$overlay/." "$root/"
    sudo mkdir -p "$root/usr/local/libexec/termios-bus" "$root/usr/local/libexec/hostbus"
    sudo cp -a "$build/usr/local/libexec/termios-bus/." "$root/usr/local/libexec/termios-bus/"
    sudo install -m 0755 "$build/out/hostbus-guest-tests" "$HERE/guest.sh" "$root/usr/local/libexec/hostbus/"
    sudo rm -f "$root/etc/resolv.conf"
    sudo tar -C "$root" -czf "$WORK/guest-root.tar.gz" .
    sudo chown "$(id -u):$(id -g)" "$WORK/guest-root.tar.gz"
    rm -rf "$WORK/guest-fakefs"
    "$BUILD_DIR/tools/fakefsify" "$WORK/guest-root.tar.gz" "$WORK/guest-fakefs"
    echo "prepared $WORK/guest-fakefs"
}

build_test_cli() {
    local out=$WORK/testcli
    mkdir -p "$out"
    # Compile main.c exactly as Meson does, plus the test-provider switch.
    python3 - "$BUILD_DIR" "$out/main.o" <<'PY'
import json, shlex, subprocess, sys
build, out = sys.argv[1], sys.argv[2]
for e in json.load(open(build + "/compile_commands.json")):
    if e["file"].endswith("main.c") and "/tools/" not in e["file"] and "ish.p" in e.get("output", e["command"]):
        args = shlex.split(e["command"])
        i = args.index("-o")
        args[i + 1] = out
        args.insert(1, "-DISH_HOSTBUS_TEST_PROVIDERS=1")
        subprocess.check_call(args, cwd=e["directory"])
        break
else:
    sys.exit("main.c not found in compile_commands.json")
PY
    local defs=("${DEFS[@]}" -DHOSTBUS_TEST_AGENT=1)
    "$CC" "${CFLAGS[@]}" "${defs[@]}" -c "$HERE/test-providers.c" -o "$out/test-providers.o"
    "$CC" "${CFLAGS[@]}" "${defs[@]}" -c "$PROJECT/app/HostBusAgentProto.c" -o "$out/agent-proto.o"
    "$CC" "${CFLAGS[@]}" "${defs[@]}" -c "$HERE/agent-service.c" -o "$out/agent-service.o"
    "$CC" "${CFLAGS[@]}" "${defs[@]}" -c "$PROJECT/app/HostBusCore.c" -o "$out/hostbus-core.o"
    "$CC" "${CFLAGS[@]}" "${defs[@]}" -c "$HERE/agent-openssl.c" -o "$out/agent-openssl.o"
    "$CC" -pthread -o "$out/ish-hostbus-test" "$out/main.o" "$out/test-providers.o" "$out/agent-proto.o" "$out/agent-service.o" "$out/hostbus-core.o" \
        "$out/agent-openssl.o" -Wl,--start-group "$BUILD_DIR/libish.a" "$BUILD_DIR/libish_emu.a" \
        "$BUILD_DIR/libfakefs.a" -Wl,--end-group -lcrypto -lsqlite3 -lrt -lm -ldl
    echo "$out/ish-hostbus-test"
}

start_sshd() {
    local d=$WORK/sshd
    mkdir -p "$d"
    rm -f "$d/ssh_host_ed25519_key"*
    ssh-keygen -q -t ed25519 -N '' -f "$d/ssh_host_ed25519_key"
    : >"$d/authorized_keys"
    cat >"$d/sshd_config" <<EOF
Port 2222
ListenAddress 127.0.0.1
HostKey $d/ssh_host_ed25519_key
AuthorizedKeysFile $d/authorized_keys
StrictModes no
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
UsePAM yes
PidFile $d/sshd.pid
LogLevel VERBOSE
EOF
    sudo mkdir -p /run/sshd
    sudo /usr/sbin/sshd -f "$d/sshd_config" -E "$EV/sshd.log"
    echo "$d/authorized_keys"
}

stop_sshd() {
    if [[ -f $WORK/sshd/sshd.pid ]]; then sudo kill "$(cat "$WORK/sshd/sshd.pid")" || true; fi
    sudo chown -R "$(id -u):$(id -g)" "$EV" || true
}

guest() {
    local ish root=$WORK/guest-fakefs
    [[ -d $root ]] || { echo "run.sh prepare first" >&2; return 1; }
    ish=$(build_test_cli | tail -1)
    export HOSTBUS_TEST_POLICY_LOG=$EV/policy.log HOSTBUS_TEST_AUDIT_LOG=$EV/audit.log
    : >"$HOSTBUS_TEST_POLICY_LOG"
    : >"$HOSTBUS_TEST_AUDIT_LOG"
    local rc=0

    timeout -k 5 900 "$ish" -f "$root" /usr/local/libexec/hostbus/hostbus-guest-tests all \
        >"$EV/guest-tests.log" 2>&1 || rc=$?
    cat "$EV/guest-tests.log"
    grep -q '^HOSTBUS_GUEST_PASS' "$EV/guest-tests.log" || { echo "guest tests failed ($rc)"; return 1; }
    local child
    child=$(sed -n 's/^INFO fork-child-pid \([0-9]*\)/\1/p' "$EV/guest-tests.log")
    grep -q "policy allow test.echo ping call - pid=$child " "$HOSTBUS_TEST_POLICY_LOG" ||
        { echo "policy did not see the forked child pid $child"; return 1; }

    # Calls and streams of test.echo go through deferred decisions completed
    # inside the policy callback, at once or after a random delay.
    HOSTBUS_TEST_DEFER=test.echo/ping,test.echo/stream,test.echo/sleep HOSTBUS_TEST_DEFER_MS=random \
        timeout -k 5 600 "$ish" -f "$root" /bin/sh /usr/local/libexec/hostbus/guest.sh cli \
        >"$EV/guest-cli.log" 2>&1 || true
    cat "$EV/guest-cli.log"
    grep -q '^HOSTBUS_SH_PASS' "$EV/guest-cli.log" || { echo "guest CLI checks failed"; return 1; }

    # SSH agent acceptance.
    local keys=$WORK/agent-pubkeys login=()
    if [[ ${HOSTBUS_SSHD:-0} == 1 ]]; then
        keys=$(start_sshd)
        trap stop_sshd EXIT
        login=(2222 "$(id -un)" "$(cut -d' ' -f1,2 "$WORK/sshd/ssh_host_ed25519_key.pub")")
    fi
    local before
    before=$(grep -c ' ssh-agent sign ' "$HOSTBUS_TEST_POLICY_LOG" || true)
    HOSTBUS_TEST_AGENT_LOG=$EV/agent.log HOSTBUS_TEST_AGENT_PUBKEYS="$keys" timeout -k 5 600 "$ish" -f "$root" \
        /bin/sh /usr/local/libexec/hostbus/guest.sh agent "${login[@]}" >"$EV/guest-agent.log" 2>&1 || true
    cat "$EV/guest-agent.log"
    grep -q '^HOSTBUS_SH_PASS' "$EV/guest-agent.log" || { echo "agent acceptance failed"; return 1; }
    local signs
    signs=$(grep -c 'policy allow ssh-agent sign call - pid=[0-9]* uid=[0-9]* exe=/usr/local/libexec/termios-bus/termios-ssh-agent' \
        "$HOSTBUS_TEST_POLICY_LOG" || true)
    local want=2
    [[ ${HOSTBUS_SSHD:-0} == 1 ]] && want=3
    if [[ ${HOSTBUS_SSHD:-0} == 1 ]]; then
        grep -q '^PASS ssh login' "$EV/guest-agent.log" || { echo "ssh login did not run"; return 1; }
        # ssh sent session-bind with the sshd host key; the shim named the host
        # from known_hosts and the provider verified the host's signature.
        local fp
        fp=$(ssh-keygen -lf "$WORK/sshd/ssh_host_ed25519_key.pub" | cut -d' ' -f2)
        cat "$EV/agent.log" 2>/dev/null || true
        grep -qF "session-bind hint=[127.0.0.1]:2222 fp=$fp verified=yes" "$EV/agent.log" ||
            { echo "no verified session-bind for $fp"; return 1; }
        # The login's signature carried that session's identifier, which the
        # app's provider requires on a bound connection.
        grep -qx 'sign in-session=yes' "$EV/agent.log" || { echo "no signature in the bound session"; return 1; }
    fi
    (( signs - before >= want )) || { echo "policy saw $((signs - before)) signatures, expected $want"; return 1; }
    echo "policy-checked-signatures $((signs - before))"

    HOSTBUS_TEST_DENY=ssh-agent/sign timeout -k 5 300 "$ish" -f "$root" \
        /bin/sh /usr/local/libexec/hostbus/guest.sh agent-denied >"$EV/guest-agent-denied.log" 2>&1 || true
    cat "$EV/guest-agent-denied.log"
    grep -q '^HOSTBUS_SH_PASS' "$EV/guest-agent-denied.log" || { echo "denial check failed"; return 1; }
    grep -q 'policy deny ssh-agent sign call' "$HOSTBUS_TEST_POLICY_LOG" || { echo "no denial logged"; return 1; }

    # No private key material reached the guest filesystem.
    if grep -rlI -e '-----BEGIN .*PRIVATE KEY-----' "$root/data" 2>/dev/null | grep -q .; then
        echo "private key found in the guest filesystem"
        return 1
    fi
    grep '^INFO' "$EV/guest-tests.log" | tee "$EV/perf.txt"
    echo hostbus-guest-ok
}

case "${1:-}" in
    native) native ;;
    linked) linked ;;
    prepare) prepare ;;
    guest) guest ;;
    *) echo "usage: $0 native|linked|prepare|guest" >&2; exit 2 ;;
esac
