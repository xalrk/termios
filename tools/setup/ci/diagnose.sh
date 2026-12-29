#!/usr/bin/env bash
# Rerun the commands that fail under the emulator with a build that traces
# system calls (meson -Dlog=strace), and keep the end of each trace.
# Usage: diagnose.sh ISH STRACE_ISH FAKEFS OUT_DIR
set -uo pipefail

ish="$1"
strace_ish="$2"
fakefs="$3"
out="$4"
mkdir -p "$out"

guest() {
    timeout -k 5 "$1" "$ish" -f "$fakefs" /bin/sh -c \
        "export HOME=/root PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin; $2"
}

echo ">>> installing the programs to trace"
guest 1200 'apk add -q ripgrep fd uv helix openssh-server openssh-client-default openssh-keygen inotify-tools &&
    ssh-keygen -A >/dev/null && mkdir -p /root/.ssh && chmod 700 /root/.ssh &&
    { [ -f /root/.ssh/id_ed25519 ] || ssh-keygen -q -t ed25519 -N "" -f /root/.ssh/id_ed25519; } &&
    cp /root/.ssh/id_ed25519.pub /root/.ssh/authorized_keys && echo installed'

# name|command
cases='rg-version|rg --version
rg-search|rg -c root /etc
fd-version|fd --version
uv-version|uv --version
hx-version|hx --version
inotify|mkdir -p /tmp/watch && { inotifywait -t 5 -e create /tmp/watch & } && sleep 1 && touch /tmp/watch/probe && wait
ssh-localhost|/usr/sbin/sshd -o ListenAddress=127.0.0.1:2222 && sleep 2 && ssh -p 2222 -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 root@127.0.0.1 echo ssh-ok'

while IFS='|' read -r name cmd; do
    [ -n "$name" ] || continue
    echo ">>> $name: $cmd"
    # Plain build: result and emulator messages.
    guest 120 "$cmd; echo exit=\$?" > "$out/$name.plain.log" 2>&1
    tail -n 5 "$out/$name.plain.log"
    # Tracing build: the last system calls before the failure.
    timeout -k 5 300 "$strace_ish" -f "$fakefs" /bin/sh -c \
        "export HOME=/root PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin; $cmd; echo exit=\$?" \
        > "$out/$name.stdout.log" 2> "$out/$name.strace.full"
    tail -n 400 "$out/$name.strace.full" > "$out/$name.strace.tail"
    gzip -f "$out/$name.strace.full"
    echo "--- last trace lines"
    tail -n 40 "$out/$name.strace.tail"
done <<<"$cases"
