#!/bin/sh
# Checks that run inside the guest on bind-mounted host directories; started
# by run-mounts.sh. Prints one "check NAME ok|no DETAIL" line per check.
# Usage: guest.sh 1|2|paths|owner1|owner2|owner3
#   (2 is a later session, after the host changed files)
#
#   /mnt/host    read-write, on the same host filesystem as the guest root
#   /mnt/tmpfs   read-write, on another host filesystem
#   /mnt/ro      read-only
#   /mnt/one.txt a single bind-mounted file
#   /mnt/empty   an empty folder

PHASE=$1
export TZ=UTC
M=/mnt/host
T=/mnt/tmpfs
R=/mnt/ro
F=/mnt/one.txt
G=/root/mounts-check
P=/usr/local/bin/mounts-probe

result() {
    printf 'check %s %s %s\n' "$1" "$2" "$(printf '%s' "$3" | tr '\n' ' ' | cut -c1-160)"
}

# check NAME FUNCTION: FUNCTION's status decides ok or no; its last line of
# output is the detail.
check() {
    name=$1
    shift
    out=$("$@" 2>&1)
    status=$?
    detail=$(printf '%s\n' "$out" | tail -n 1)
    if [ "$status" -eq 0 ]; then
        result "$name" ok "$detail"
    else
        result "$name" no "$detail"
    fi
}

now() { date +%s; }

make_tree() {
    i=0
    while [ "$i" -lt "$2" ]; do
        mkdir -p "$1/dir$((i % 30))" || return 1
        echo "file $i" > "$1/dir$((i % 30))/f$i.txt" || return 1
        i=$((i + 1))
    done
}

# --- Files and directories ---

t_write_read() { echo hello > $M/a.txt && test "$(cat $M/a.txt)" = hello && echo "read back"; }
t_many_files() {
    mkdir $M/many || return 1
    i=0
    while [ "$i" -lt 500 ]; do echo $i > $M/many/f$i || return 1; i=$((i + 1)); done
    n=$(ls $M/many | wc -l)
    echo "$n entries"
    test "$n" -eq 500
}
t_nested_dirs() { mkdir -p $M/d1/d2/d3/d4 && echo x > $M/d1/d2/d3/d4/f && rm -r $M/d1 && test ! -e $M/d1 && echo removed; }
t_append() {
    i=0
    while [ "$i" -lt 200 ]; do echo $i >> $M/log || return 1; i=$((i + 1)); done
    n=$(wc -l < $M/log)
    echo "$n lines"
    test "$n" -eq 200
}
t_exclusive_create() { : > $M/excl && if (set -C; echo x > $M/excl) 2>/dev/null; then echo "existing file overwritten"; return 1; fi; echo "refused"; }
t_case() { echo 1 > $M/Case && echo 2 > $M/case && test "$(cat $M/Case)" = 1 && echo "distinct names"; }
t_unicode() { echo u > "$M/é-ü.txt" && test "$(cat "$M/é-ü.txt")" = u && echo "created"; }
t_large() {
    dd if=/dev/urandom of=$M/big bs=1048576 count=64 2>/dev/null || return 1
    sha256sum $M/big | cut -d' ' -f1 > $M/big.sha
    s=$(stat -c %s $M/big)
    echo "size $s"
    test "$s" = 67108864
}
t_sparse() { truncate -s 3G $M/sparse && s=$(stat -c %s $M/sparse) && echo "size $s" && test "$s" = 3221225472; }
t_mmap_write() { printf '........' > $M/mm && $P mmap-write $M/mm && test "$(cat $M/mm)" = "mmap...." && echo "visible to read"; }
t_fsync() { echo s > $M/sync && sync && echo synced; }
t_statfs() { df $M | tail -n 1; }

# --- Renames ---

t_rename_within() { echo x > $M/r1 && $P rename $M/r1 $M/r2 && test -f $M/r2 && test ! -e $M/r1; }
t_rename_replace() { echo old > $M/target && echo new > $M/target.tmp && $P rename $M/target.tmp $M/target && test "$(cat $M/target)" = new; }
t_rename_dir() { mkdir $M/rd && echo 1 > $M/rd/x && $P rename $M/rd $M/rd2 && test "$(cat $M/rd2/x)" = 1; }
# A mount is another file system: rename(2) across its edge fails with EXDEV
# even on the same host volume, and mv copies instead.
exdev() { r=$("$@" 2>&1); echo "$r"; case $r in *"errno 18"*) return 0 ;; esac; return 1; }
t_rename_to_guest() { echo c > $M/c1 && exdev $P rename $M/c1 $G/c1 && mv $M/c1 $G/c1 && test "$(cat $G/c1)" = c && test ! -e $M/c1; }
t_rename_from_guest() { echo d > $G/c2 && exdev $P rename $G/c2 $M/c2 && mv $G/c2 $M/c2 && test "$(cat $M/c2)" = d && test ! -e $G/c2; }
t_rename_other_fs_to_guest() { echo e > $T/c3 && $P rename $T/c3 $G/c3; }
t_rename_between_mounts() { echo f > $M/c4 && $P rename $M/c4 $T/c4; }
t_mv_between_mounts() { echo g > $M/c5 && mv $M/c5 $T/c5 && test "$(cat $T/c5)" = g && test ! -e $M/c5 && echo moved; }
t_mv_other_fs_to_guest() { echo h > $T/c6 && mv $T/c6 $G/c6 && test "$(cat $G/c6)" = h && echo moved; }

# --- Permissions and ownership ---

t_chmod_exec() {
    printf '#!/bin/sh\necho run\n' > $M/s.sh && chmod 755 $M/s.sh || return 1
    m=$(stat -c %a $M/s.sh)
    echo "mode $m"
    test "$m" = 755 && test "$($M/s.sh)" = run
}
t_host_exec_bit() { m=$(stat -c %a $M/hostexec.sh); echo "mode $m"; test "$m" = 755 && $M/hostexec.sh > /dev/null; }
# Running host files from a mount, read-write ($M) and read-only ($R): a
# script with a shebang through ./file and through sh, a static binary, and a
# file without an execute bit on the host, which must fail with EACCES.
# access(X_OK) has to agree with what execve does.
t_exec() { # DIR
    cd "$1" || return 1
    a=$(./run-script.sh) && b=$(sh run-script.sh) && c=$(./probe-bin mtime run-script.sh) || { echo "a='$a' b='$b'"; return 1; }
    test "$a" = script && test "$b" = script && echo "./script, sh script and a static binary ran; $($P access run-script.sh)" &&
        $P access run-script.sh > /dev/null && $P access probe-bin > /dev/null
}
t_noexec() { # DIR
    cd "$1" || return 1
    if out=$(./noexec.sh 2>&1); then echo "ran: $out"; return 1; fi
    status=$?
    acc=$($P access noexec.sh)
    echo "status $status, $acc"
    test "$status" = 126 && case $acc in *"access Permission denied, faccessat Permission denied"*) return 0 ;; esac
    return 1
}
# The same as an ordinary user: root passes every access check in the
# emulator (kernel/fs.c access_check), execute included.
as_user() { su -s /bin/sh nobody -c "$1" 2>&1; }
t_exec_user() { # DIR
    out=$(as_user "cd '$1' && ./run-script.sh && sh run-script.sh && ./probe-bin mtime run-script.sh > /dev/null && $P access run-script.sh") || { echo "$out"; return 1; }
    echo "$out" | tr '\n' ' '
}
t_noexec_user() { # DIR
    out=$(as_user "cd '$1' && ./noexec.sh; echo \"status \$?\"; $P access noexec.sh")
    echo "$out" | tr '\n' ' '
    case $out in *"status 126"*"access Permission denied, faccessat Permission denied"*) return 0 ;; esac
    return 1
}
t_exec_rw() { t_exec $M; }
t_exec_ro() { t_exec $R; }
t_noexec_rw() { t_noexec $M; }
t_noexec_ro() { t_noexec $R; }
t_exec_user_rw() { t_exec_user $M; }
t_exec_user_ro() { t_exec_user $R; }
t_noexec_user_rw() { t_noexec_user $M; }
t_noexec_user_ro() { t_noexec_user $R; }
t_new_file_mode() { (umask 022; echo x > $M/plain) && m=$(stat -c %a $M/plain) && echo "mode $m" && test "$m" = 644; }
t_umask() { (umask 077; echo x > $M/private) && m=$(stat -c %a $M/private) && echo "mode $m" && test "$m" = 600; }
t_chown() { chown 1000:1000 $M/a.txt && o=$(stat -c %u:%g $M/a.txt) && echo "$o" && test "$o" = 1000:1000; }
t_prepare_typeflip() { echo file > $M/typeflip && test -f $M/typeflip && echo "a file for now"; }
t_prepare_occupied() { mkdir -p /root/occupied && echo keep > /root/occupied/keep && echo prepared; }
t_prepare_later() { echo m > $M/meta.txt && chmod 600 $M/meta.txt && echo p > $M/persist && chmod 700 $M/persist && echo prepared; }

# --- Links ---

t_symlink() { ln -s a.txt $M/link && test "$(readlink $M/link)" = a.txt && test "$(cat $M/link)" = hello && echo "link works"; }
t_symlink_dir() { ln -s many $M/manylink && n=$(ls $M/manylink/ | wc -l) && echo "$n entries" && test "$n" -eq 500; }
t_symlink_outside() { ln -s /etc/alpine-release $M/outside && test "$(cat $M/outside)" = "$(cat /etc/alpine-release)" && echo "link works"; }
t_host_symlink() { t=$(readlink $M/hostlink); echo "target '$t'"; test "$t" = a-host.txt && test "$(cat $M/hostlink)" = host; }
# Reading through each link must not return the host file outside the mount.
t_host_symlink_escape() {
    leaked=""
    for f in esc-abs esc-rel escdir/secret escdir-rel/secret; do
        test "$(cat $M/$f 2> /dev/null)" = host-secret && leaked="$leaked $f"
    done
    echo "esc-abs -> $(readlink $M/esc-abs); leaked:${leaked:- none}"
    test -z "$leaked" && test -L $M/esc-abs && test -L $M/escdir
}
t_see_swap() { test "$(cat $M/swap)" = plain && echo "read plain file"; }
# A hard link to a host file the guest has never looked up (no metadata yet)
# must not abort the emulator.
t_link_unseen() { $P link $M/unseen-host $M/unseen-link && test "$(cat $M/unseen-link)" = unseen && echo "linked"; }
# A guest path that fits the guest limit (4096) while its host form does not:
# the write must fail with "too long", never reach a shortened host name.
t_long_host_path() {
    c=$(printf 'a%.0s' $(seq 1 200))
    p=$M/longdir
    while [ ${#p} -lt 3830 ]; do p=$p/$c; done
    mkdir -p "$p" || { echo "mkdir failed at length ${#p}"; return 1; }
    f=$p/$(printf 'b%.0s' $(seq 1 $((4084 - ${#p}))))
    if err=$(sh -c 'echo x > "$1"' sh "$f" 2>&1); then echo "write to a ${#f}-byte path succeeded"; return 1; fi
    echo "${#f} bytes: $err"
    case $err in *"too long"*) return 0 ;; esac
    return 1
}
t_link_out_refused() { r=$($P link $M/a.txt $G/out-link 2>&1); echo "$r"; case $r in *"errno 18"*) return 0 ;; esac; return 1; }
t_hardlink() { ln $M/a.txt $M/a-hard && n=$(stat -c %h $M/a.txt) && echo "links $n" && test "$n" = 2; }

# --- Timestamps ---

t_mtime_set() { echo t > $M/ts && touch -d '2020-01-02 03:04:05' $M/ts && t=$(stat -c %Y $M/ts) && echo "mtime $t" && test "$t" = 1577934245; }
t_mtime_ns() { echo n > $M/tsn && $P utimens $M/tsn 1600000000 123456789 > /dev/null && v=$($P mtime $M/tsn) && echo "mtime $v" && test "$v" = 1600000000.123456789; }
t_mtime_advances() {
    echo 1 > $M/adv && a=$($P mtime $M/adv) && sleep 2 && echo 2 >> $M/adv && b=$($P mtime $M/adv) || return 1
    echo "$a then $b"
    test "${b%.*}" -gt "${a%.*}"
}
t_mtime_matches_guest_fs() {
    echo 1 > $M/cmp && echo 1 > $G/cmp && a=$(stat -c %Y $M/cmp) && b=$(stat -c %Y $G/cmp) || return 1
    echo "mount $a guest $b"
    test $((a - b)) -le 2 && test $((b - a)) -le 2
}

# --- Locks ---

t_flock_guest() {
    : > $M/lockf
    flock $M/lockf sleep 4 &
    sleep 1
    if flock -n $M/lockf true; then wait; echo "second lock granted"; return 1; fi
    wait
    echo "second lock refused"
}
t_fcntl_guest() {
    : > $M/fl
    $P fcntl-hold $M/fl 4 > /dev/null &
    sleep 1
    r=$($P fcntl-try $M/fl)
    wait
    echo "$r"
    test "$r" = locked
}

# --- Read-only mount and file mount ---

t_ro_read() { test "$(cat $R/existing)" = ro && echo read; }
t_ro_write_refused() { if (echo x > $R/new) 2> /tmp/ro.err; then echo "write allowed"; return 1; fi; cat /tmp/ro.err; }
t_ro_chmod_refused() { if chmod 777 $R/existing 2> /tmp/ro.err; then echo "chmod allowed"; return 1; fi; cat /tmp/ro.err; }
t_ro_touch_refused() { if touch -d '2000-01-01 00:00:00' $R/existing 2> /tmp/ro.err; then echo "touch allowed"; return 1; fi; cat /tmp/ro.err; }
t_ro_hardlink_refused() { if ln $R/existing $G/rolink 2> /tmp/ro.err; then echo "link allowed"; return 1; fi; cat /tmp/ro.err; }
# A bind mount of the folder, of the directory above it, and either of them
# remounted read-write do not get around the folder's own setting.
t_ro_bind_refused() {
    mkdir -p /tmp/ro-bind && mount --bind $R /tmp/ro-bind && mount -o remount,bind,rw /tmp/ro-bind || return 1
    if (echo x > /tmp/ro-bind/new) 2> /tmp/ro.err; then echo "write allowed"; umount /tmp/ro-bind; return 1; fi
    mount -o remount,rw /tmp/ro-bind
    if (echo x > /tmp/ro-bind/new) 2> /tmp/ro.err; then echo "write allowed after a remount"; umount /tmp/ro-bind; return 1; fi
    umount /tmp/ro-bind && mount --bind /mnt /tmp/ro-bind || return 1
    if rm /tmp/ro-bind/ro/existing 2> /tmp/ro.err; then echo "rm allowed"; umount /tmp/ro-bind; return 1; fi
    umount /tmp/ro-bind && cat /tmp/ro.err
}
t_ro_fchmod_refused() { r=$($P fchmod $R/existing 600 2>&1); echo "$r"; case $r in *"errno 30"*) return 0 ;; esac; return 1; }
t_ro_file_mode() { m=$(stat -c %a $R/existing); echo "mode $m"; test "$m" = 444; }
t_file_mount_read() { test "$(cat $F)" = one && echo read; }
t_file_mount_append() { echo two >> $F && test "$(tail -n 1 $F)" = two && echo appended; }
# Renaming or removing a mount point, or a directory above one, fails with
# EBUSY as on Linux; anything that got through is put back.
busy() { r=$("$@" 2>&1); echo "$r"; case $r in *"errno 16"*) return 0 ;; esac; return 1; }
t_file_mount_replace() { echo replaced > $G/rep && busy $P rename $G/rep $F; }
t_mount_point_unlink() { if rm $F 2> /tmp/busy.err; then echo "removed"; return 1; fi; cat /tmp/busy.err; }
t_mount_point_rmdir() { if rmdir /mnt/empty 2> /tmp/busy.err; then mkdir /mnt/empty; echo "removed"; return 1; fi; cat /tmp/busy.err; }
t_mount_point_rename() { busy $P rename /mnt/empty /mnt/empty2 || { $P rename /mnt/empty2 /mnt/empty > /dev/null; return 1; }; }
t_mount_point_link() { busy $P link /mnt/empty /root/empty-link && busy $P link $F /root/one-link; }
t_mount_parent_rename() { busy $P rename /mnt /mnt-moved || { $P rename /mnt-moved /mnt > /dev/null; return 1; }; }

# --- Git ---

t_git_init() {
    command -v git > /dev/null || { echo "git missing"; return 1; }
    cd $M && git init -q repo && cd repo && git config user.email ci@example.invalid && git config user.name ci || return 1
    echo "filemode=$(git config core.filemode) symlinks=$(git config core.symlinks) ignorecase=$(git config core.ignorecase)"
}
t_git_commit() {
    cd $M/repo && make_tree . 300 && printf '#!/bin/sh\n' > tool.sh && chmod +x tool.sh && ln -s dir0 link0 || return 1
    a=$(now)
    git add -A && git commit -qm init || return 1
    b=$(now)
    test -z "$(git status --porcelain)" && echo "$(git ls-files | wc -l) files in $((b - a)) s"
}
t_git_status_mount() { cd $M/repo && a=$(now) && s=$(git status --porcelain) && b=$(now) && test -z "$s" && echo "$((b - a)) s"; }
t_git_modify() { cd $M/repo && echo change >> dir1/f1.txt && echo change >> dir2/f2.txt && n=$(git status --porcelain | wc -l) && echo "$n changed" && test "$n" -eq 2; }
t_git_branch_merge() {
    cd $M/repo && git checkout -q -b topic && git commit -qam change && git checkout -q - || return 1
    test "$(cat dir1/f1.txt)" = "file 1" && git merge -q topic && test -z "$(git status --porcelain)" && echo merged
}
t_git_checkout_many() {
    cd $M/repo && git checkout -q -b wide || return 1
    i=0
    while [ "$i" -lt 300 ]; do echo w >> "dir$((i % 30))/f$i.txt"; i=$((i + 1)); done
    git commit -qam wide || return 1
    a=$(now)
    git checkout -q - || return 1
    b=$(now)
    test -z "$(git status --porcelain)" && test "$(cat dir3/f3.txt)" = "file 3" && echo "300 files in $((b - a)) s"
}
t_git_mode_kept() { cd $M/repo && m=$(stat -c %a tool.sh) && echo "tool.sh $m" && test "$m" = 755; }
t_git_gc_fsck() { cd $M/repo && git gc -q && git fsck --strict > /dev/null 2>&1 && echo "gc and fsck passed"; }
t_git_clone_to_guest() {
    a=$(now)
    git clone -q $M/repo $G/clone || return 1
    b=$(now)
    test -z "$(git -C $G/clone status --porcelain)" && echo "$((b - a)) s"
}
t_git_status_guest() { cd $G/clone && a=$(now) && s=$(git status --porcelain) && b=$(now) && test -z "$s" && echo "$((b - a)) s"; }
t_git_clone_to_mount() {
    a=$(now)
    git clone -q $G/clone $M/clone2 || return 1
    b=$(now)
    test -z "$(git -C $M/clone2 status --porcelain)" && echo "$((b - a)) s"
}
t_git_clone_links() { m=$(stat -c %a $M/clone2/tool.sh) && l=$(readlink $M/clone2/link0) && echo "tool.sh $m link0 -> $l" && test "$m" = 755 && test "$l" = dir0; }

# The settings "termios files -d --git" writes into a repository on a mount.
t_git_profile() {
    cd $M && git init -q repo2 && cd repo2 || return 1
    git config user.email ci@example.invalid && git config user.name ci || return 1
    for setting in fileMode=false symlinks=false trustctime=false ignoreCase=false; do
        git config "core.${setting%%=*}" "${setting#*=}" || return 1
    done
    make_tree . 30 && printf '#!/bin/sh\n' > tool.sh && chmod +x tool.sh && ln -s dir0 link0 || return 1
    git add -A && git commit -qm init && echo edit >> dir1/f1.txt && git commit -qam edit || return 1
    test -z "$(git status --porcelain)" && echo "committed with the git settings"
}

# Cost of stat on a mount, against the guest filesystem: 3000 files, five
# passes of readdir and lstat. The detail gives both times.
t_stat_cost() {
    for dir in $M/statcost $G/statcost; do
        mkdir -p $dir || return 1
        i=0
        while [ "$i" -lt 3000 ]; do : > $dir/f$i; i=$((i + 1)); done
        $P stat-loop $dir 1 > /dev/null || return 1
    done
    m=$($P stat-loop $M/statcost 5) && g=$($P stat-loop $G/statcost 5) || return 1
    echo "mount: $m; guest filesystem: $g"
}

# --- Second session ---

t_mode_persists() { m=$(stat -c %a $M/persist) && echo "mode $m" && test "$m" = 700; }
t_mode_after_host_rename() { m=$(stat -c %a $M/s2.sh) && echo "mode $m" && test "$m" = 755; }
t_mode_after_host_recreate() { m=$(stat -c %a $M/meta.txt) && echo "mode $m" && test "$m" = 644; }
t_host_edit_visible() { c=$(cat $M/a.txt) && echo "reads '$c'" && test "$c" = host-edit; }
t_host_mtime_visible() { t=$(stat -c %Y $M/hostts) && e=$(cat $M/hostts.expected) && echo "mtime $t expected $e" && test "$t" = "$e"; }
t_host_lock_seen() { if flock -n $M/hostlock2 true; then echo "lock granted"; return 1; fi; echo "lock refused"; }
t_git_status_new_session() { cd $M/repo && s=$(git status --porcelain | wc -l) && echo "$s changed" && test "$s" -eq 0; }
t_type_change_seen() { if [ -d $M/typeflip ] && ls $M/typeflip > /dev/null; then echo "a folder now"; else echo "type: $(stat -c %F $M/typeflip)"; return 1; fi; }
t_stale_link_contained() { c=$(cat $M/swap 2>&1); echo "reads '$c', link $(readlink $M/swap)"; test "$c" != host-secret && test -L $M/swap; }
t_cwd_moved_away() { r=$(cat /root/cwd-result 2>&1); echo "touch: $r; /relfile $(test -e /relfile && echo exists || echo absent)"; test ! -e /relfile && test "$r" != "status 0"; }
t_busy_mount_point_kept() { c=$(cat /root/occupied/keep 2>&1); echo "keep reads '$c'"; test "$c" = keep && test ! -e /root/occupied/a.txt; }
t_file_mount_rebound() { c=$(cat $F | tr '\n' ' ') && echo "reads '$c'" && test "$(head -n 1 $F)" = one; }

# Session "paths": mounts whose host folders sit around the fakefs directory
# (see run-mounts.sh). Each folder holds .mounts-where naming its mount, so a
# link that resolves one level off shows another name.
t_target() { w=$(cat /mnt/$1/.mounts-where 2>&1); echo "/mnt/$1 shows '$w'"; test "$w" = "$1"; }
t_unicode_refused() { if [ -e "/mnt/café" ]; then echo "/mnt/café mounted"; return 1; fi; echo "not mounted"; }
t_dotdot_refused() { if [ -e /etc/escape ]; then echo "/etc/escape exists"; return 1; fi; echo "not mounted"; }

# Sessions "owner1" to "owner3": who owns a mounted folder. The first has no
# login user; the others name uid and gid 1000 (ISH_BIND_OWNER), as the app
# does for the user its setup screen makes.
#   /mnt/own      read-write
#   /mnt/own-ro   read-only
#   /mnt/own.txt  a single file
O=/mnt/own
owner() { stat -c '%u:%g %a' "$1"; }
owned() { # PATH OWNER:GROUP MODE
    o=$(owner "$1") && echo "$1 $o" && test "$o" = "$2 $3"
}
as() { # UID COMMAND: every id of the program is the user's
    case $1 in 1000) u=walker ;; *) u=visitor ;; esac
    su -s /bin/sh "$u" -c "$2" 2>&1
}
refused() { # UID COMMAND
    if out=$(as "$1" "$2"); then echo "allowed: $2"; return 1; fi
    echo "$out" | tail -n 1
}
t_owner_none() { owned $O 0:0 755 && owned $O-ro 0:0 555 && owned $O.txt 0:0 644 && owned $O/seen 0:0 644 && refused 1000 "echo x > $O/new"; }
t_owner_point() { owned $O 1000:1000 755 && owned $O-ro 1000:1000 555 && owned $O.txt 1000:1000 644; }
t_owner_files() {
    owned $O/doc.txt 1000:1000 644 && owned $O/tool.sh 1000:1000 755 && owned $O/sub 1000:1000 755 &&
        o=$(stat -c %u:%g $O/hostlink) && echo "link $o" && test "$o" = 1000:1000
}
t_owner_create() { as 1000 "echo hi > $O/hi.txt && mkdir $O/made && echo in > $O/made/in && cat $O/hi.txt" && owned $O/hi.txt 1000:1000 644; }
t_owner_edit() { as 1000 "echo more >> $O/doc.txt && echo in > $O/sub/new && echo one >> $O.txt" && test "$(tail -n 1 $O/doc.txt)" = more; }
t_owner_rename_delete() { as 1000 "mv $O/old.txt $O/sub/moved.txt && rm $O/gone.txt" && test ! -e $O/gone.txt && owned $O/sub/moved.txt 1000:1000 644; }
t_owner_others_refused() {
    refused 1001 "echo x > $O/visitor" && refused 1001 "echo x >> $O/doc.txt" && refused 1001 "rm $O/doc.txt" &&
        refused 1001 "chmod 777 $O" && as 1001 "cat $O/doc.txt > /dev/null"
}
t_owner_read_only() {
    refused 1000 "echo x > $O-ro/new" && refused 1000 "echo x >> $O-ro/doc.txt" && refused 1000 "chmod 755 $O-ro" &&
        refused 1000 "rm $O-ro/doc.txt" && owned $O-ro/doc.txt 1000:1000 444 && owned $O-ro 1000:1000 555
}
t_owner_root_fs() { # nothing beside the mounts changed hands
    owned /mnt 0:0 755 && owned /etc/passwd 0:0 644 && refused 1000 "echo x > /mnt/new" && refused 1000 "chown 1001 $O/doc.txt"
}
t_owner_places() { # only below /mnt, /media, and the home folder
    owned /opt/own 0:0 755 && owned /opt/own/doc.txt 0:0 644 && refused 1000 "echo x > /opt/own/new" &&
        refused 1000 "echo x >> /opt/own/doc.txt" && owned /mntx 0:0 755 && owned /mntx/doc.txt 0:0 644 &&
        refused 1000 "echo x > /mntx/new" && owned /home/walker/own 1000:1000 755 &&
        owned /home/walker/own/doc.txt 1000:1000 644 && as 1000 "echo x > ~/own/new && echo x >> ~/own/doc.txt"
}
t_owner_seen_kept() { owned $O/seen 0:0 644 && refused 1000 "echo x >> $O/seen"; }
t_owner_chown_wins() {
    chown 0:0 $O/theirs.txt && owned $O/theirs.txt 0:0 644 && refused 1000 "echo x >> $O/theirs.txt" &&
        echo x > $O/by-root && owned $O/by-root 0:0 644
}
# A user who swaps names in their folder meanwhile gains nothing: not the
# content of root's file, not its entry, no file in root's directory.
t_owner_swap_race() {
    mkdir -p $O/race/theirs && echo secret > $O/race/secret && chmod 600 $O/race/secret && chmod 755 $O/race/theirs &&
        chown 1000:1000 $O/race || return 1
    as 1000 "echo mine > $O/race/mine && mkdir $O/race/dir && $P swap-race $O/race 6" || return 1
    for f in $O/race/mine $O/race/secret; do
        case $(cat $f) in secret) owned $f 0:0 600 || return 1 ;; *) owned $f 1000:1000 644 || return 1 ;; esac
    done
    for d in $O/race/dir $O/race/theirs; do
        test "$(stat -c %u $d)" = 1000 || test -z "$(ls $d)" || { echo "$d holds $(ls $d | head -n 1)"; return 1; }
    done
    echo "nothing gained"
}
t_owner_private() {
    (umask 077; echo secret > $O/private && mkdir $O/closed && echo secret > $O/closed/inner) &&
        refused 1000 "cat $O/private"
}
t_owner_second_name() {
    owned $O/private-2 0:0 600 && owned $O/inner-2 0:0 600 && refused 1000 "cat $O/private-2" &&
        refused 1000 "echo x >> $O/inner-2" && chmod 640 $O/private-2 && owned $O/private 0:0 640
}
t_owner_spelling() { # on a volume that ignores case
    D=/mnt/fat
    (umask 077; echo secret > $D/Private.txt && mkdir $D/Closed && echo secret > $D/Closed/Inner.txt) &&
        chmod 755 $D/Closed || return 1
    refused 1000 "cat $D/PRIVATE.TXT" && refused 1000 "cat $D/CLOSED/inner.txt" && refused 1000 "echo x > $D/closed/new" &&
        owned $D/PRIVATE.TXT 0:0 600 && owned $D/CLOSED 0:0 755 && owned $D/CLOSED/inner.txt 0:0 600 &&
        chmod 640 $D/CLOSED/inner.txt && owned $D/Closed/Inner.txt 0:0 640 &&
        rm $D/PRIVATE.TXT && test ! -e $D/Private.txt && (umask 077; echo secret > $D/Private.txt) &&
        refused 1000 "cat $D/PRIVATE.TXT"
}
t_owner_point_chown() { chown 0:0 $O && owned $O 0:0 755 && refused 1000 "echo x > $O/after"; }
t_owner_point_chown_kept() { owned $O 0:0 755 && refused 1000 "echo x > $O/after" && owned $O-ro 1000:1000 555; }
t_owner_chown_kept() { owned $O/theirs.txt 0:0 644 && owned $O/by-root 0:0 644 && owned $O/late.txt 1000:1000 644; }
# Files listed before there was a login user are handed over by root. With -h
# a link changes hands itself, not what it leads to.
t_owner_hand_over() {
    echo root > /root/target && chmod 600 /root/target && ln -s /root/target $O/leads-out || return 1
    (i=0; while [ $i -lt 200 ]; do echo $i > $O/busy.new && mv $O/busy.new $O/busy; rm -f $O/busy; i=$((i + 1)); done) &
    chown -hR walker: $O 2> /tmp/hand.err
    wait
    owned $O 1000:1000 755 && owned $O/seen 1000:1000 644 && owned $O/theirs.txt 1000:1000 644 &&
        owned /root/target 0:0 600 && test "$(stat -c %u $O/leads-out)" = 1000 && as 1000 "echo x >> $O/seen"
}

if [ "$PHASE" = owner1 ]; then
    adduser -D -u 1000 walker && adduser -D -u 1001 visitor || exit 1
    check owner_none t_owner_none
elif [ "$PHASE" = owner2 ]; then
    for t in point files create edit rename_delete others_refused read_only root_fs places seen_kept chown_wins swap_race private point_chown; do
        check "owner_$t" "t_owner_$t"
    done
elif [ "$PHASE" = owner3 ]; then
    [ -d /mnt/fat ] && check owner_spelling t_owner_spelling
    for t in point_chown_kept chown_kept second_name hand_over; do
        check "owner_$t" "t_owner_$t"
    done
elif [ "$PHASE" = paths ]; then
    for t in anc-parent anc-fakefs anc-data same sibling desc trail dot; do
        check "target_$t" t_target "$t"
    done
    check target_dotdot_refused t_dotdot_refused
    check target_unicode_refused t_unicode_refused
elif [ "$PHASE" = 1 ]; then
    rm -rf $G && mkdir -p $G
    for t in write_read many_files nested_dirs append exclusive_create case unicode large sparse mmap_write \
            fsync statfs rename_within rename_replace rename_dir rename_to_guest rename_from_guest \
            rename_other_fs_to_guest rename_between_mounts mv_between_mounts mv_other_fs_to_guest \
            chmod_exec host_exec_bit exec_rw exec_ro noexec_rw noexec_ro exec_user_rw exec_user_ro noexec_user_rw noexec_user_ro new_file_mode umask chown prepare_later prepare_occupied prepare_typeflip symlink symlink_dir \
            symlink_outside host_symlink host_symlink_escape see_swap link_unseen long_host_path link_out_refused hardlink mtime_set mtime_ns mtime_advances mtime_matches_guest_fs \
            flock_guest fcntl_guest ro_read ro_write_refused ro_chmod_refused ro_touch_refused ro_hardlink_refused ro_bind_refused ro_fchmod_refused ro_file_mode \
            file_mount_read file_mount_append git_init git_commit git_status_mount git_modify \
            git_branch_merge git_checkout_many git_mode_kept git_gc_fsck git_clone_to_guest \
            git_status_guest git_clone_to_mount git_clone_links git_profile stat_cost file_mount_replace mount_point_unlink \
            mount_point_rmdir mount_point_rename mount_parent_rename mount_point_link; do
        check "$t" "t_$t"
    done
else
    for t in mode_persists mode_after_host_rename mode_after_host_recreate host_edit_visible \
            host_mtime_visible host_lock_seen git_status_new_session file_mount_rebound busy_mount_point_kept stale_link_contained type_change_seen cwd_moved_away; do
        check "$t" "t_$t"
    done
fi
echo "guest phase $PHASE done"
