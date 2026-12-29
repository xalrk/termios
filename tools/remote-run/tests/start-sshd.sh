#!/bin/sh
# Start a throwaway sshd that acts as the build host for the tests.
#
#   start-sshd.sh WORKDIR [REMOTE_USER]
#
# With REMOTE_USER (CI), the user is created with sudo and the system sshd
# listens on 127.0.0.1:2222 as root. Without it, sshd runs as the current
# user on 127.0.0.1:${TRR_SSHD_PORT:-2299} and only accepts that user.
# Writes WORKDIR/ssh_config with a "trr-test" host entry that uses a fresh
# key pair and a pinned known_hosts file (no StrictHostKeyChecking=no).
set -eu

work=$1
remote_user=${2:-}
mkdir -p "$work"
work=$(cd "$work" && pwd -P)
sshd_bin=${SSHD:-$(command -v sshd || echo /usr/sbin/sshd)}

rm -f "$work/client_key" "$work/client_key.pub" "$work/host_key" "$work/host_key.pub"
ssh-keygen -q -t ed25519 -N '' -C trr-test-client -f "$work/client_key"
ssh-keygen -q -t ed25519 -N '' -C trr-test-host -f "$work/host_key"

if [ -n "$remote_user" ]; then
    port=2222
    if ! id "$remote_user" >/dev/null 2>&1; then
        sudo useradd --create-home --shell /bin/bash "$remote_user"
    fi
    # No PAM, so the runner's /etc/environment does not leak into sessions;
    # sshd then refuses locked ("!") accounts, so set an unusable password.
    sudo usermod -p '*' "$remote_user"
    remote_home=$(getent passwd "$remote_user" | cut -d: -f6)
    sudo install -d -m 700 -o "$remote_user" "$remote_home/.ssh"
    sudo install -m 600 -o "$remote_user" "$work/client_key.pub" "$remote_home/.ssh/authorized_keys"
    sudo install -m 600 -o root "$work/host_key" /etc/ssh/trr_test_host_key
    sudo mkdir -p /run/sshd
    cat >"$work/sshd_config" <<EOF
Port $port
ListenAddress 127.0.0.1
HostKey /etc/ssh/trr_test_host_key
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
PermitRootLogin no
AllowUsers $remote_user
UsePAM no
MaxSessions 64
MaxStartups 64:30:128
PidFile $work/sshd.pid
Subsystem sftp internal-sftp
EOF
    sudo "$sshd_bin" -t -f "$work/sshd_config"
    sudo "$sshd_bin" -f "$work/sshd_config" -E "$work/sshd.log"
    user_line="User $remote_user"
else
    port=${TRR_SSHD_PORT:-2299}
    cp "$work/client_key.pub" "$work/authorized_keys"
    chmod 600 "$work/authorized_keys"
    if [ -f "$work/sshd.pid" ]; then
        kill "$(cat "$work/sshd.pid")" 2>/dev/null || true
        sleep 0.5
    fi
    cat >"$work/sshd_config" <<EOF
Port $port
ListenAddress 127.0.0.1
HostKey $work/host_key
AuthorizedKeysFile $work/authorized_keys
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
StrictModes no
UsePAM no
MaxSessions 64
MaxStartups 64:30:128
PidFile $work/sshd.pid
EOF
    "$sshd_bin" -t -f "$work/sshd_config"
    "$sshd_bin" -f "$work/sshd_config" -E "$work/sshd.log"
    user_line="User $(id -un)"
fi

printf '[127.0.0.1]:%s %s\n' "$port" "$(cut -d' ' -f1,2 "$work/host_key.pub")" >"$work/known_hosts"
cat >"$work/ssh_config" <<EOF
Host trr-test
    HostName 127.0.0.1
    Port $port
    $user_line
    IdentityFile $work/client_key
    IdentitiesOnly yes
    UserKnownHostsFile $work/known_hosts
    StrictHostKeyChecking yes
EOF

i=0
until ssh -F "$work/ssh_config" -o BatchMode=yes trr-test true 2>/dev/null; do
    i=$((i + 1))
    if [ "$i" -ge 20 ]; then
        echo "sshd did not come up; log follows" >&2
        cat "$work/sshd.log" >&2 || true
        exit 1
    fi
    sleep 0.5
done
echo "sshd ready on 127.0.0.1:$port; ssh -F $work/ssh_config trr-test"
