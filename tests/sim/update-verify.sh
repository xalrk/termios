# Runs in the NEW build in the update test (.github/workflows/update-tests.yml)
# after the build was installed over the one that ran
# tests/sim/update-prepare.sh; the workflow starts the app in self-test mode
# (app/SelfTest.m) with this script. Checks that everything that script
# prepared is still there and unchanged.
#
#   update-verify.sh [ROUND]
#
# ROUND names the launch (update, relaunch, reinstall, ...); without it the
# script reads it from $SELFTEST_DIR/files/round. The workflow writes the
# file $SELFTEST_DIR/files/expect.txt (or $UPDATE_EXPECT) with the lines
#
#   overlay-version N        the overlay version of the installed build
#   root-id ID               the id update-prepare.sh wrote in before.txt
#   overlay DST SHA256 MODE  each file of the build's overlay (MODE or -)
#   app-overlay-version N    the version in the build's overlay manifest
#
# and, for some rounds, lines that change what is expected or done:
#
#   overlay-version N        (again) the version expected after a partial
#                            failure, when it differs from the build's
#   blocked DIR              the overlay files under DIR cannot be written;
#                            /ish/overlay-pending must list them
#   pending-empty yes        /ish/overlay-pending must be empty or absent
#   motd-want kept|replaced  what the launch must have done to /etc/motd
#   after-block DIR          at the end, replace the folder DIR with a file
#   after-unblock DIR        at the end, remove that file again
#   after-fifo PATH...       at the end, put a FIFO at each PATH (the
#                            overlay's own records), for the next launch
#   fifo-replaced PATH...    each PATH, a FIFO before this launch, must be a
#                            regular file again: the launch neither waited
#                            on it nor left it
#
# Every check prints one line in the format of tests/sim/selftest.sh:
#
#   CHECK PASS|FAIL|SKIP|INFO ROUND/NAME: DETAIL
#
# Results, in /root/.update-test: verify-ROUND.txt (the CHECK lines),
# verify-ROUND-manifest.txt (the manifest as found) and verify-ROUND.done,
# written last with the number of failed checks. The exit status is 1 if a
# check failed.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
cd /root || exit 1

FILES=${SELFTEST_DIR:-/var/tmp/termios-selftest}/files
ROUND=${1:-$(cat "$FILES/round" 2>/dev/null)}
ROUND=${ROUND:-verify}
D=/root/.update-test
T=$D/tmp-$ROUND
EXPECT=${UPDATE_EXPECT:-$FILES/expect.txt}
OUT=$D/verify-$ROUND.txt
mkdir -p "$T" 2>/dev/null
rm -f "$D/verify-$ROUND.done"
: >"$OUT" 2>/dev/null
pass=0 fail=0 skip=0

result() {
    case $1 in
        PASS) pass=$((pass + 1)) ;;
        FAIL) fail=$((fail + 1)) ;;
        SKIP) skip=$((skip + 1)) ;;
    esac
    echo "CHECK $1 $ROUND/$2: $3" | tee -a "$OUT"
}

# check NAME DETAIL COMMAND...: PASS when COMMAND succeeds.
check() {
    _n=$1 _d=$2
    shift 2
    if "$@" >"$T/$_n.out" 2>&1; then
        result PASS "$_n" "$_d"
    else
        result FAIL "$_n" "$_d: not true ($(head -c 200 "$T/$_n.out" | tr '\n' ' '))"
    fi
}

finish() {
    echo "SUMMARY $ROUND $pass passed, $fail failed, $skip skipped" | tee -a "$OUT"
    sync
    echo "status $fail" >"$D/verify-$ROUND.done"
    sync
    [ "$fail" = 0 ]
    exit
}

before() { sed -n "s/^$1 //p" "$D/before.txt" | head -n 1; }
# The last line for KEY wins, so the workflow can append an override.
expect() { sed -n "s/^$1 //p" "$EXPECT" | tail -n 1; }
sha() { sha256sum "$1" 2>/dev/null | cut -c1-64; }

# The same function as in tests/sim/update-prepare.sh.
snapshot() {
    _list=$1
    cut -d'|' -f2- "$_list" >"$T/snap-paths"
    set --
    while IFS= read -r _p; do set -- "$@" "$_p"; done <"$T/snap-paths"
    stat -c '%n|%A|%a|%u|%g|%s|%Y|%i|%h' "$@" >"$T/snap-stat" 2>"$T/snap-stat.err"
    set --
    : >"$T/snap-links"
    while IFS= read -r _p; do
        if [ -L "$_p" ]; then
            printf '%s|%s\n' "$_p" "$(readlink "$_p")" >>"$T/snap-links"
        elif [ -f "$_p" ]; then
            set -- "$@" "$_p"
        fi
    done <"$T/snap-paths"
    : >"$T/snap-sums"
    [ $# -gt 0 ] && sha256sum "$@" >"$T/snap-sums" 2>/dev/null
    awk -F'|' '
        FILENAME == ARGV[1] { sum[substr($0, 67)] = substr($0, 1, 64); next }
        FILENAME == ARGV[2] { p = $1; sub(/^[^|]*\|/, ""); target[p] = $0; next }
        FILENAME == ARGV[3] { st[$1] = $0; next }
        {
            g = $1; p = $0; sub(/^[^|]*\|/, "", p)
            if (!(p in st)) { print g "|" p "|missing|-|-|-|-|-|-|-|-|-"; next }
            n = split(st[p], f, "|")
            c = substr(f[n - 7], 1, 1)
            type = c == "-" ? "file" : c == "d" ? "dir" : c == "l" ? "link" : c
            print g "|" p "|" type "|" f[n - 6] "|" f[n - 5] "|" f[n - 4] "|" f[n - 3] "|" f[n - 2] "|" \
                f[n - 1] "|" f[n] "|" (p in sum ? sum[p] : "-") "|" (p in target ? target[p] : "-")
        }' "$T/snap-sums" "$T/snap-links" "$T/snap-stat" "$_list"
}

echo "Termios update test: verifying after '$ROUND' (uptime $(cut -d' ' -f1 /proc/uptime))"

if [ ! -f "$D/manifest.txt" ] || [ ! -f "$D/before.txt" ]; then
    result FAIL manifest "no manifest from update-prepare.sh in $D: the Linux system is not the prepared one"
    ls -la /root >"$T/root-listing.txt" 2>&1
    result INFO root-listing "$(head -c 400 "$T/root-listing.txt" | tr '\n' ' ')"
    finish
fi
if [ ! -f "$EXPECT" ]; then
    result FAIL expect "no $EXPECT from the workflow"
    finish
fi

# --- The prepared system, not a new import of the default one.
want=$(expect root-id)
have=$(before root-id)
if [ -n "$want" ] && [ "$want" = "$have" ]; then
    result PASS same-system "the root id written before the update is there ($have)"
else
    result FAIL same-system "root id '$have', the workflow recorded '$want'"
fi

# --- Every manifest line.
cut -d'|' -f1-2 "$D/manifest.txt" >"$T/paths.txt"
snapshot "$T/paths.txt" >"$D/verify-$ROUND-manifest.txt"
# Fields: 1 group, 2 path, 3 type, 4 mode, 5 uid, 6 gid, 7 size, 8 mtime,
# 9 inode, 10 links, 11 sha256, 12 target. A directory is compared by type,
# mode and owner; a file also by size, time, links and content; a link by
# its target. Inodes are compared apart, below.
awk -F'|' '
    FILENAME == ARGV[1] { now[$2] = $0; next }
    {
        g = $1; total[g]++
        if (!(g in order)) { order[g] = ++groups; name[groups] = g }
        split($0, a, "|")
        if (!($2 in now)) { diff = "not checked" }
        else {
            split(now[$2], b, "|")
            diff = ""
            if (a[3] != b[3]) diff = diff " type " a[3] "->" b[3]
            if (a[4] != b[4]) diff = diff " mode " a[4] "->" b[4]
            if (a[5] != b[5] || a[6] != b[6]) diff = diff " owner " a[5] ":" a[6] "->" b[5] ":" b[6]
            if (a[3] == "file" && b[3] == "file") {
                if (a[7] != b[7]) diff = diff " size " a[7] "->" b[7]
                if (a[8] != b[8]) diff = diff " mtime " a[8] "->" b[8]
                if (a[10] != b[10]) diff = diff " links " a[10] "->" b[10]
                if (a[11] != b[11]) diff = diff " content"
            }
            if (a[3] == "link" && a[12] != b[12]) diff = diff " target " a[12] "->" b[12]
            if (a[9] != b[9]) inode_changed++
            inodes++
        }
        if (diff != "") {
            changed[g]++
            if (changed[g] <= 3) detail[g] = detail[g] " " $2 ":" diff ";"
        }
    }
    END {
        for (i = 1; i <= groups; i++) {
            g = name[i]
            print g "|" total[g] "|" changed[g] + 0 "|" detail[g]
        }
        print "inodes|" inodes + 0 "|" inode_changed + 0 "|"
    }' "$D/verify-$ROUND-manifest.txt" "$D/manifest.txt" >"$T/compare.txt"
while IFS='|' read -r g total changed detail; do
    if [ "$g" = inodes ]; then
        if [ "$changed" = 0 ]; then
            result PASS inodes "the $total prepared paths keep their inode numbers"
        else
            result FAIL inodes "$changed of $total prepared paths have another inode number"
        fi
    elif [ "$changed" = 0 ]; then
        result PASS "kept-$g" "$total paths unchanged"
    else
        result FAIL "kept-$g" "$changed of $total paths changed:$detail"
    fi
done <"$T/compare.txt"

# --- Beyond the metadata: the files work as before.
H=/root/update-test-home
check hardlink-pair "hard-a and hard-b are still one file with two links" sh -c "
    [ \"\$(stat -c %i '$H/hard-a')\" = \"\$(stat -c %i '$H/hard-b')\" ] && [ \"\$(stat -c %h '$H/hard-a')\" = 2 ]"
check symlink-read "the link reads the file it points to" sh -c "cmp '$H/link-to-notes' '$H/notes.txt'"
check credentials-mode "the credentials file is mode 600 in a mode 700 folder" sh -c "
    [ \"\$(stat -c %a /root/.config/example-agent/credentials.json)\" = 600 ] &&
    [ \"\$(stat -c %a /root/.config/example-agent)\" = 700 ]"
check bin-exec-runs "~/bin/update-test-hello runs" sh -c '[ "$(/root/bin/update-test-hello)" = update-test-hello ]'
check local-bin-runs "/usr/local/bin/update-test-local runs" sh -c '[ "$(update-test-local)" = update-test-local ]'
check etc-hosts-line "the added /etc/hosts line is there" grep -q '^10\.123\.45\.67 update-test\.example$' /etc/hosts
check added-user "id updtest is unchanged ($(before user-id))" sh -c "[ \"\$(id updtest 2>&1)\" = '$(before user-id)' ]"
if [ "$(before other-owner)" = yes ]; then
    check other-owner "the file of uid 1000 is still owned by 1000:1000" sh -c \
        "[ \"\$(stat -c %u:%g '$H/owned-by-1000')\" = 1000:1000 ]"
else
    result SKIP other-owner "update-prepare.sh could not make a file of uid 1000"
fi

# --- The package installed with apk.
name=$(before apk-name)
if [ -n "$name" ]; then
    pkg=$(before apk-package)
    now=$(awk -v p="$name" '$0 == "P:" p { f = 1 } f && /^V:/ { print p "-" substr($0, 3); exit }' \
        /lib/apk/db/installed 2>/dev/null)
    check apk-db "apk still lists $pkg (now ${now:-none})" sh -c "apk info -e '$name' && [ '$now' = '$pkg' ]"
    check apk-program "the package's program runs" sh -c "$name /root/update-test-home >/dev/null"
else
    result SKIP apk "update-prepare.sh installed no package (no network)"
fi

# --- The setting kept outside the guest.
check font-size "font_size is still $(before font-size)" sh -c "[ \"\$(cat /proc/ish/defaults/font_size)\" = '$(before font-size)' ]"

# --- Termios's own files: the new build's overlay.
want=$(expect overlay-version)
have=$(cat /ish/overlay-version 2>/dev/null | tr -d ' \n')
if [ "$have" = "$want" ]; then
    result PASS overlay-version "overlay version $have, the installed build's (was $(before overlay-version))"
else
    result FAIL overlay-version "overlay version '$have', the installed build has $want (was $(before overlay-version))"
fi
blocked=$(expect blocked)
total=0 bad=0 detail= nblocked=0 written= pending_missing=
while read -r kind dst sum mode; do
    [ "$kind" = overlay ] || continue
    case $dst in /etc/motd | /etc/resolv.conf) continue ;; esac
    if [ -n "$blocked" ]; then
        case $dst in "$blocked"/*)
            nblocked=$((nblocked + 1))
            [ -e "$dst" ] && written="$written $dst"
            grep -qxF "$dst" /ish/overlay-pending 2>/dev/null || pending_missing="$pending_missing $dst"
            continue
            ;;
        esac
    fi
    total=$((total + 1))
    why=
    if [ ! -f "$dst" ]; then
        why=missing
    else
        [ "$(sha "$dst")" = "$sum" ] || why="content differs"
        if [ "$mode" != - ] && [ "$(stat -c %a "$dst")" != "$mode" ]; then
            why="${why:+$why, }mode $(stat -c %a "$dst"), want $mode"
        fi
    fi
    if [ -n "$why" ]; then
        bad=$((bad + 1))
        [ $bad -le 5 ] && detail="$detail $dst ($why);"
    fi
done <"$EXPECT"
if [ $total -eq 0 ]; then
    result FAIL overlay-files "no overlay files listed in $EXPECT"
elif [ $bad -eq 0 ]; then
    result PASS overlay-files "all $total helper files are the installed build's"
else
    result FAIL overlay-files "$bad of $total helper files are not the installed build's:$detail"
fi
if [ -n "$blocked" ]; then
    if [ "$nblocked" -gt 0 ] && [ -z "$written" ]; then
        result PASS overlay-blocked "the $nblocked files under $blocked, a regular file now, were not written"
    else
        result FAIL overlay-blocked "$nblocked files under $blocked; written anyway:${written:- none}"
    fi
    first=$(head -n 1 /ish/overlay-pending 2>/dev/null)
    if [ "$first" = "version $(expect app-overlay-version)" ] && [ -z "$pending_missing" ]; then
        result PASS overlay-pending "/ish/overlay-pending lists the $nblocked files for $first"
    else
        result FAIL overlay-pending "first line '$first', want 'version $(expect app-overlay-version)'; not listed:${pending_missing:- none}"
    fi
fi
if [ "$(expect pending-empty)" = yes ]; then
    if [ ! -s /ish/overlay-pending ]; then
        result PASS overlay-pending-empty "no files wait for another attempt"
    else
        result FAIL overlay-pending-empty "/ish/overlay-pending still lists: $(head -c 200 /ish/overlay-pending | tr '\n' ' ')"
    fi
fi

for path in $(expect fifo-replaced); do
    if [ -f "$path" ] && [ ! -p "$path" ]; then
        result PASS "fifo-replaced-${path##*/}" "$path, a FIFO before this launch, is a regular file again: the launch did not wait on it"
    else
        result FAIL "fifo-replaced-${path##*/}" "$path is $(stat -c %F "$path" 2>/dev/null || echo missing), want a regular file"
    fi
done

# --- What happened to the edited files the app owns.
# Each round edits both files again at its end (below), so every launch
# shows what it does to an edit made since the one before.
motd_edited=$(cat "$D/motd-edited" 2>/dev/null || before motd-edited)
resolv_edited=$(cat "$D/resolv-edited" 2>/dev/null || before resolv-edited)
now=$(sha /etc/motd)
bundled=$(awk '$1 == "overlay" && $2 == "/etc/motd" { print $3 }' "$EXPECT")
if [ "$now" = "$motd_edited" ]; then
    motd=kept
    result INFO motd "kept: the edited /etc/motd is unchanged"
elif [ "$now" = "$bundled" ]; then
    motd=replaced
    result INFO motd "replaced: /etc/motd is the installed build's copy; the edit is gone"
else
    motd=other
    result INFO motd "changed otherwise: sha256 $now"
fi
want=$(expect motd-want)
if [ -n "$want" ]; then
    if [ "$motd" = "$want" ]; then
        result PASS motd-rule "/etc/motd $motd, as the overlay version rule says"
    else
        result FAIL motd-rule "/etc/motd $motd, the overlay version rule says $want"
    fi
fi
now=$(sha /etc/resolv.conf)
if [ "$now" = "$resolv_edited" ]; then
    result INFO resolv-conf "kept: the edited /etc/resolv.conf is unchanged"
elif grep -q 'update-test: edited' /etc/resolv.conf 2>/dev/null; then
    result INFO resolv-conf "changed, the added comment is still there"
else
    result INFO resolv-conf "rewritten: the added comment is gone; now $(grep -c '^nameserver' /etc/resolv.conf) nameserver lines"
fi

# --- Facts.
result INFO versions "app $(termios version 2>&1 | tr '\n' ' ' | head -c 200)(before: $(before app-version))"
result INFO alpine-release "ctime $(stat -c %Z /etc/alpine-release 2>/dev/null), before $(before ctime-alpine-release); inode of / $(stat -c %i / 2>/dev/null), before $(before inode-root)"
[ -s "$T/snap-stat.err" ] && result INFO stat-errors "$(head -c 300 "$T/snap-stat.err" | tr '\n' ' ')"

dir=$(expect after-block)
if [ -n "$dir" ]; then
    rm -rf "$dir" && echo "a file where a folder of the overlay belongs" >"$dir" &&
        result INFO after-block "$dir is now a regular file, for the next launch"
fi
dir=$(expect after-unblock)
if [ -n "$dir" ]; then
    [ -f "$dir" ] && rm -f "$dir" && result INFO after-unblock "removed the file $dir, for the next launch"
fi
for path in $(expect after-fifo); do
    if rm -f "$path" && mkfifo "$path" && [ -p "$path" ]; then
        result INFO "after-fifo-${path##*/}" "$path is now a FIFO, for the next launch"
    else
        result FAIL "after-fifo-${path##*/}" "could not put a FIFO at $path"
    fi
done
echo "update-test: motd edited again after $ROUND" >>/etc/motd && sha /etc/motd >"$D/motd-edited"
echo "# update-test: resolv.conf edited again after $ROUND" >>/etc/resolv.conf &&
    sha /etc/resolv.conf >"$D/resolv-edited"

finish
