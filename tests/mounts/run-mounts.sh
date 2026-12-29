#!/usr/bin/env bash
# Exercises host directories bind-mounted into the guest through
# ISH_BIND_MOUNTS, the fakefs code path the iOS app uses for folders picked in
# the Files app, and records what works: file operations, renames across the
# mount boundary, permission bits, links, timestamps, locks, large files and
# git. The host side checks what other programs see in the same directory.
#
# Usage: run-mounts.sh ISH FAKEFS WORKDIR [REPORT.md]
#   ISH      the Linux command-line build (build-arm64-linux/ish)
#   FAKEFS   an Alpine fakefs, ideally with git installed; it is modified
#   WORKDIR  an empty scratch directory on a disk filesystem
#
# Each check is compared with tests/mounts/expected.txt. The script exits 0
# when every result matches, 1 when one differs or is not listed, and 2 when
# the guest could not be run.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ISH=$(realpath "$1")
FAKEFS=$(realpath "$2")
WORK=$(realpath "$3")
REPORT=${4:-$WORK/report.md}
EXPECTED=$HERE/expected.txt
RESULTS=$WORK/results.txt
PHASE_TIMEOUT=${PHASE_TIMEOUT:-1800}

HOSTDIR=$WORK/host
RODIR=$WORK/ro
FILE=$WORK/file.txt
EMPTYDIR=$WORK/empty
SHMDIR=$(mktemp -d /dev/shm/mounts-XXXXXX)
trap 'rm -rf "$SHMDIR"' EXIT

mkdir -p "$HOSTDIR" "$RODIR" "$EMPTYDIR"
: > "$RESULTS"

record() { # NAME ok|no DETAIL
    printf 'check %s %s %s\n' "$1" "$2" "$(printf '%s' "$3" | tr '\n' ' ' | cut -c1-160)" >> "$RESULTS"
}
host_check() { # NAME COMMAND...: the command's status decides, its last line is the detail
    local name=$1 out status
    shift
    out=$("$@" 2>&1)
    status=$?
    if [ "$status" -eq 0 ]; then record "$name" ok "$(tail -n 1 <<< "$out")"; else record "$name" no "$(tail -n 1 <<< "$out")"; fi
}
mounts() {
    printf '/mnt/host=%s,/mnt/tmpfs=%s,/mnt/ro=%s:ro,/mnt/one.txt=%s,/mnt/empty=%s%s' \
        "$HOSTDIR" "$SHMDIR" "$RODIR" "$FILE" "$EMPTYDIR" "${EXTRA_MOUNTS:-}"
}
guest() { # LOG ARGS...: runs a guest command with the mounts
    local log=$1
    shift
    ISH_BIND_MOUNTS=$(mounts) timeout -k 10 "$PHASE_TIMEOUT" "$ISH" -f "$FAKEFS" "$@" > "$log.out" 2> "$log.err"
}

# --- Setup ---

: "${CC:=clang}"
"$CC" -O2 -static -Wall -Wextra -Werror "$HERE/probe.c" -o "$WORK/mounts-probe" || exit 2
tar -C "$WORK" -cf - mounts-probe | timeout -k 5 120 "$ISH" -f "$FAKEFS" /bin/tar -xf - -C /usr/local/bin || exit 2
cp "$HERE/guest.sh" "$RODIR/guest.sh"
echo ro > "$RODIR/existing"
echo one > "$FILE"
printf '#!/bin/sh\necho host\n' > "$HOSTDIR/hostexec.sh"
chmod 755 "$HOSTDIR/hostexec.sh"
for dir in "$HOSTDIR" "$RODIR"; do
    printf '#!/bin/sh\necho script\n' > "$dir/run-script.sh"
    printf '#!/bin/sh\necho ran\n' > "$dir/noexec.sh"
    cp "$WORK/mounts-probe" "$dir/probe-bin"
    chmod 755 "$dir/run-script.sh" "$dir/probe-bin"
    chmod 644 "$dir/noexec.sh"
done
echo unseen > "$HOSTDIR/unseen-host"
echo host > "$HOSTDIR/a-host.txt"
ln -s a-host.txt "$HOSTDIR/hostlink"
# Host links that point out of the mounted folder must not reach host files.
mkdir -p "$WORK/outside"
echo host-secret > "$WORK/outside/secret"
ln -s "$WORK/outside/secret" "$HOSTDIR/esc-abs"
ln -s ../outside/secret "$HOSTDIR/esc-rel"
ln -s "$WORK/outside" "$HOSTDIR/escdir"
ln -s ../outside "$HOSTDIR/escdir-rel"
echo plain > "$HOSTDIR/swap"

# --- First session ---

guest "$WORK/guest-1" /bin/sh /mnt/ro/guest.sh 1
status=$?
grep '^check ' "$WORK/guest-1.out" >> "$RESULTS"
if ! grep -q '^guest phase 1 done' "$WORK/guest-1.out"; then
    echo "guest phase 1 did not finish (status $status)" >&2
    tail -n 20 "$WORK/guest-1.out" "$WORK/guest-1.err" >&2
    exit 2
fi

# What other programs on the host see.
host_check host_long_path_nothing_created bash -c "n=\$(find '$HOSTDIR/longdir' -type f | wc -l); echo \"\$n files\"; test \"\$n\" -eq 0"
host_check host_sees_content test "$(cat "$HOSTDIR/a.txt" 2> /dev/null)" = hello
host_check host_sees_many_files bash -c "n=\$(ls '$HOSTDIR/many' | wc -l); echo \"\$n entries\"; test \"\$n\" -eq 500"
host_check host_large_file_intact bash -c "test \"\$(sha256sum '$HOSTDIR/big' | cut -d' ' -f1)\" = \"\$(cat '$HOSTDIR/big.sha')\""
host_check host_sees_symlink bash -c "if [ -L '$HOSTDIR/link' ]; then echo symlink; else echo \"regular file containing '\$(head -c 40 '$HOSTDIR/link')'\"; false; fi"
host_check host_sees_chmod bash -c "m=\$(stat -c %a '$HOSTDIR/s.sh'); echo \"mode \$m\"; test \"\$m\" = 755"
host_check host_sees_chown bash -c "o=\$(stat -c %u '$HOSTDIR/a.txt'); echo \"uid \$o\"; test \"\$o\" = 1000"
host_check host_sees_hardlink bash -c "n=\$(stat -c %h '$HOSTDIR/a.txt'); echo \"links \$n\"; test \"\$n\" = 2"
host_check host_sees_mtime bash -c "t=\$(stat -c %Y '$HOSTDIR/ts'); echo \"mtime \$t\"; test \"\$t\" = 1577934245"
host_check host_sees_mtime_ns bash -c "t=\$(stat -c %y '$HOSTDIR/tsn'); echo \"\$t\"; [[ \$t == *.123456789* ]]"
host_check host_sees_unicode_name test -f "$HOSTDIR/é-ü.txt"
host_check host_sees_mmap_write bash -c "test \"\$(cat '$HOSTDIR/mm')\" = mmap...."
host_check host_ro_file_unchanged bash -c "c=\$(cat '$RODIR/existing'); t=\$(stat -c %Y '$RODIR/existing'); echo \"reads '\$c' mtime \$t\"; test \"\$c\" = ro && test \"\$t\" != 946684800"
host_check host_file_mount_content bash -c "c=\$(tr '\n' ' ' < '$FILE'); echo \"host file reads '\$c'\"; test \"\$c\" = 'one two '"
if command -v git > /dev/null && [ -d "$HOSTDIR/repo" ]; then
    host_check host_git_fsck git -C "$HOSTDIR/repo" fsck --strict
    host_check host_git_profile_clean bash -c "s=\$(git -C '$HOSTDIR/repo2' status --porcelain); echo \"\$s\" | tr '\n' ' '; test -z \"\$s\""
    host_check host_git_status_clean bash -c "s=\$(git -C '$HOSTDIR/repo' status --porcelain); echo \"\$s\" | tr '\n' ' '; test -z \"\$s\""
fi

# A lock taken in the guest, seen from the host.
rm -f "$HOSTDIR/hostlock.ready"
ISH_BIND_MOUNTS=$(mounts) timeout -k 5 120 "$ISH" -f "$FAKEFS" /bin/sh -c \
    'flock /mnt/host/hostlock sh -c "echo > /mnt/host/hostlock.ready; sleep 10"' > "$WORK/lock.out" 2> "$WORK/lock.err" &
LOCKER=$!
for _ in $(seq 1 120); do [ -e "$HOSTDIR/hostlock.ready" ] && break; sleep 0.5; done
if [ ! -e "$HOSTDIR/hostlock.ready" ]; then
    record host_sees_guest_flock no "guest did not take the lock"
elif flock -n "$HOSTDIR/hostlock" true; then
    record host_sees_guest_flock no "host got the lock the guest holds"
else
    record host_sees_guest_flock ok "host refused while the guest holds the lock"
fi
wait "$LOCKER"

# A process working inside a folder that another app moves out of the mount:
# its relative paths must fail, not land in the guest root.
mkdir -p "$HOSTDIR/cwdtest"
rm -f "$HOSTDIR/cwd.ready"
ISH_BIND_MOUNTS=$(mounts) timeout -k 5 120 "$ISH" -f "$FAKEFS" /bin/sh -c \
    'cd /mnt/host/cwdtest && echo > /mnt/host/cwd.ready && sleep 6; touch relfile 2> /dev/null; echo "status $?" > /root/cwd-result' \
    > "$WORK/cwd.out" 2> "$WORK/cwd.err" &
MOVER=$!
for _ in $(seq 1 120); do [ -e "$HOSTDIR/cwd.ready" ] && break; sleep 0.5; done
mv "$HOSTDIR/cwdtest" "$WORK/cwd-moved"
wait "$MOVER"

# --- Changes made outside the guest between sessions ---

mv "$HOSTDIR/s.sh" "$HOSTDIR/s2.sh"
# A file the guest has seen becomes a folder.
rm "$HOSTDIR/typeflip"
mkdir "$HOSTDIR/typeflip"
# A file the guest has seen becomes a link out of the folder.
rm "$HOSTDIR/swap"
ln -s "$WORK/outside/secret" "$HOSTDIR/swap"
rm "$HOSTDIR/meta.txt"
echo new > "$HOSTDIR/meta.txt"
echo host-edit > "$HOSTDIR/a.txt"
echo x > "$HOSTDIR/hostts"
touch -d '2001-02-03 04:05:06 UTC' "$HOSTDIR/hostts"
date -u -d '2001-02-03 04:05:06' +%s > "$HOSTDIR/hostts.expected"
# This shell holds a lock for the whole second session.
exec 9> "$HOSTDIR/hostlock2"
flock 9

# --- Second session ---

# /root/occupied holds a guest file, so mounting there has to be refused.
EXTRA_MOUNTS=",/root/occupied=$HOSTDIR" guest "$WORK/guest-2" /bin/sh /mnt/ro/guest.sh 2
grep '^check ' "$WORK/guest-2.out" >> "$RESULTS"
flock -u 9
exec 9>&-
if ! grep -q '^guest phase 2 done' "$WORK/guest-2.out"; then
    echo "guest phase 2 did not finish" >&2
    tail -n 20 "$WORK/guest-2.out" "$WORK/guest-2.err" >&2
    exit 2
fi

# --- Mount targets around the fakefs directory ---
# The links in data/ are relative; each target has to resolve to exactly the
# shared folder, never to a neighbour or a parent.

PARENT=$(dirname "$FAKEFS")
SIBLING=$PARENT/mounts-sibling-$$
DESCENDANT=$FAKEFS/data/mnt/mounts-descendant
mkdir -p "$SIBLING/sub" "$DESCENDANT"
declare -A TARGETS=(
    [anc-parent]=$PARENT [anc-fakefs]=$FAKEFS [anc-data]=$FAKEFS/data [same]=$FAKEFS/data/mnt
    [sibling]=$SIBLING [desc]=$DESCENDANT [trail]=$SIBLING/sub
)
for id in "${!TARGETS[@]}"; do
    echo "$id" > "${TARGETS[$id]}/.mounts-where"
done
mkdir -p "$SIBLING/dotted"
echo dot > "$SIBLING/dotted/.mounts-where"
spec="/mnt/anc-parent=$PARENT:ro,/mnt/anc-fakefs=$FAKEFS:ro,/mnt/anc-data=$FAKEFS/data:ro"
spec="$spec,/mnt/same=$FAKEFS/data/mnt:ro,/mnt/sibling=$SIBLING:ro,/mnt/desc=$DESCENDANT:ro"
spec="$spec,/mnt/trail/=$SIBLING/sub/:ro,/mnt/./dot=$SIBLING/./dotted/.:ro,/mnt/../etc/escape=$SIBLING:ro"
spec="$spec,/mnt/ro-paths=$RODIR:ro"
spec="$spec,/mnt/café=$SIBLING:ro"
ISH_BIND_MOUNTS=$spec timeout -k 10 "$PHASE_TIMEOUT" "$ISH" -f "$FAKEFS" /bin/sh -c \
    'ls -la /mnt/ /mnt/ro-paths/ >&2; exec /bin/sh /mnt/ro-paths/guest.sh paths' \
    > "$WORK/guest-paths.out" 2> "$WORK/guest-paths.err"
grep '^check ' "$WORK/guest-paths.out" >> "$RESULTS"
for id in "${!TARGETS[@]}"; do rm -f "${TARGETS[$id]}/.mounts-where"; done
rm -rf "$SIBLING" "$DESCENDANT"
if ! grep -q '^guest phase paths done' "$WORK/guest-paths.out"; then
    echo "guest session paths did not finish" >&2
    tail -n 20 "$WORK/guest-paths.out" "$WORK/guest-paths.err" >&2
    exit 2
fi

# --- The owner of a mounted folder ---
# Three sessions over the same folders: without a login user, as an existing
# installation has them, then with one, and once more after root took the
# mount point back.

OWN=$WORK/own
mkdir -p "$OWN/sub" "$WORK/own-ro"
for name in opt mntx home; do mkdir -p "$WORK/own-$name"; echo host > "$WORK/own-$name/doc.txt"; done
for name in seen doc.txt old.txt gone.txt theirs.txt; do echo host > "$OWN/$name"; done
printf '#!/bin/sh\necho tool\n' > "$OWN/tool.sh"
chmod 755 "$OWN/tool.sh"
ln -s doc.txt "$OWN/hostlink"
echo host > "$WORK/own-ro/doc.txt"
echo one > "$WORK/own.txt"
spec="/mnt/own=$OWN,/mnt/own-ro=$WORK/own-ro:ro,/mnt/own.txt=$WORK/own.txt,/mnt/ro-paths=$RODIR:ro"
# A volume that ignores case, where this machine can make one.
FAT=$WORK/fat
mkdir -p "$FAT"
if truncate -s 16M "$WORK/fat.img" && mkfs.vfat "$WORK/fat.img" > /dev/null 2>&1 &&
        sudo -n mount -o "loop,uid=$(id -u),gid=$(id -g)" "$WORK/fat.img" "$FAT" 2> /dev/null; then
    trap 'rm -rf "$SHMDIR"; sudo -n umount "$FAT"' EXIT
    spec="$spec,/mnt/fat=$FAT"
fi
spec="$spec,/opt/own=$WORK/own-opt,/mntx=$WORK/own-mntx,/home/walker/own=$WORK/own-home"
for session in owner1 owner2 owner3; do
    login=1000:1000:/home/walker
    [ "$session" = owner1 ] && login=
    if [ "$session" = owner3 ]; then
        echo late > "$OWN/late.txt"
        # Second names, made here, for files the guest made.
        ln "$OWN/private" "$OWN/private-2"
        ln "$OWN/closed/inner" "$OWN/inner-2"
    fi
    ISH_BIND_MOUNTS=$spec ISH_BIND_OWNER=$login timeout -k 10 "$PHASE_TIMEOUT" "$ISH" -f "$FAKEFS" \
        /bin/sh /mnt/ro-paths/guest.sh "$session" > "$WORK/guest-$session.out" 2> "$WORK/guest-$session.err"
    grep '^check ' "$WORK/guest-$session.out" >> "$RESULTS"
    if ! grep -q "^guest phase $session done" "$WORK/guest-$session.out"; then
        echo "guest session $session did not finish" >&2
        tail -n 20 "$WORK/guest-$session.out" "$WORK/guest-$session.err" >&2
        exit 2
    fi
done

# --- Report ---

failed=0
{
    echo "| Check | Result | Expected | Detail | What it covers |"
    echo "|---|---|---|---|---|"
    while read -r _ name result detail; do
        line=$(grep -E "^$name " "$EXPECTED" || true)
        expected=$(awk '{print $2}' <<< "$line")
        about=$(cut -d' ' -f3- <<< "$line")
        mark=$result
        if [ -z "$expected" ]; then
            mark="$result (not listed)"
            failed=1
        elif [ "$expected" != "$result" ]; then
            mark="$result (differs)"
            failed=1
        fi
        printf '| %s | %s | %s | %s | %s |\n' "$name" "$mark" "${expected:--}" "${detail//|/\\|}" "$about"
    done < "$RESULTS"
} > "$REPORT"
cat "$REPORT"
total=$(wc -l < "$RESULTS")
works=$(grep -c ' ok ' "$RESULTS" || true)
echo
echo "$works of $total checks work; differences from expected.txt: $([ "$failed" = 0 ] && echo none || echo yes)"
exit "$failed"
