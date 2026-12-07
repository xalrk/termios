# Runs in the OLD build in the update test (.github/workflows/update-tests.yml),
# which starts the app in self-test mode (app/SelfTest.m) with this script.
# Puts files and settings into the Linux system that an update of the app
# must keep and writes a manifest of them for tests/sim/update-verify.sh.
#
# Every step prints one line in the format of tests/sim/selftest.sh:
#
#   CHECK PASS|FAIL|SKIP|INFO prepare/NAME: DETAIL
#
# Results, all in /root/.update-test:
#
#   manifest.txt   GROUP|PATH|TYPE|MODE|UID|GID|SIZE|MTIME|INODE|LINKS|SHA256|TARGET
#   before.txt     KEY VALUE lines: versions, /etc/motd, settings
#   prepare.txt    the CHECK lines
#   prepared       written last, with the number of failed steps
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
cd /root || exit 1

D=/root/.update-test
rm -rf "$D"
mkdir -p "$D/tmp"
T=$D/tmp
OUT=$D/prepare.txt
: >"$OUT"
: >"$D/paths.txt"
pass=0 fail=0 skip=0

result() {
    case $1 in
        PASS) pass=$((pass + 1)) ;;
        FAIL) fail=$((fail + 1)) ;;
        SKIP) skip=$((skip + 1)) ;;
    esac
    echo "CHECK $1 prepare/$2: $3" | tee -a "$OUT"
}

# step NAME DETAIL COMMAND...: PASS when COMMAND succeeds.
step() {
    _n=$1 _d=$2
    shift 2
    if "$@" >"$T/$_n.out" 2>&1; then
        result PASS "$_n" "$_d"
        return 0
    fi
    result FAIL "$_n" "$_d: failed ($(head -c 200 "$T/$_n.out" | tr '\n' ' '))"
    return 1
}

# add GROUP PATH...: lists paths for the manifest.
add() {
    _g=$1
    shift
    for _p in "$@"; do
        printf '%s|%s\n' "$_g" "$_p" >>"$D/paths.txt"
    done
}

before() { echo "$1 $2" >>"$D/before.txt"; }

sha() { sha256sum "$1" 2>/dev/null | cut -c1-64; }

# snapshot LIST: prints a manifest line for each GROUP|PATH line of LIST.
# One stat and one sha256sum for all paths, since every exec is slow in the
# guest. The same function is in tests/sim/update-verify.sh.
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

random_hex() { head -c "$1" /dev/urandom | od -An -tx1 | tr -d ' \n'; }

echo "Termios update test: preparing the Linux system (uptime $(cut -d' ' -f1 /proc/uptime))"

# --- What the old build reports.
before root-id "$(random_hex 16)"
before overlay-version "$(cat /ish/overlay-version 2>/dev/null || echo none)"
before app-version "$(termios version 2>&1 | tr '\n' ' ' | head -c 200)"
before alpine-release "$(cat /etc/alpine-release 2>/dev/null)"
result INFO versions "overlay $(sed -n 's/^overlay-version //p' "$D/before.txt"), app $(sed -n 's/^app-version //p' "$D/before.txt")"

# --- Home folder.
H=/root/update-test-home
rm -rf "$H" /root/bin/update-test-hello /root/.config/example-agent
mkdir -p "$H"
step home-file "a regular file" sh -c "printf 'notes kept across updates\nline two\n' >'$H/notes.txt'"
add home-file "$H" "$H/notes.txt"

step credentials "a mode 600 file in a mode 700 dot folder" sh -c "
    mkdir -p /root/.config/example-agent &&
    chmod 700 /root/.config/example-agent &&
    printf '{\"token\": \"example-%s\", \"account\": \"tester\"}\n' '$(random_hex 24)' \
        >/root/.config/example-agent/credentials.json &&
    chmod 600 /root/.config/example-agent/credentials.json"
add credentials /root/.config/example-agent /root/.config/example-agent/credentials.json

step symlink "a relative symbolic link" ln -s notes.txt "$H/link-to-notes"
add symlink "$H/link-to-notes"
step dangling-symlink "a symbolic link to a missing file" ln -s /nonexistent/update-test "$H/dangling"
add symlink "$H/dangling"

step bin-exec "an executable in ~/bin" sh -c "
    mkdir -p /root/bin &&
    printf '#!/bin/sh\necho update-test-hello\n' >/root/bin/update-test-hello &&
    chmod 755 /root/bin/update-test-hello"
add bin-exec /root/bin/update-test-hello

# Built with shell built-ins only: one exec per file would take minutes.
make_tree() {
    for _d in 00 01 02 03 04 05 06 07 08 09; do
        mkdir -p "$H/tree/d$_d" || return 1
        _i=0
        while [ $_i -lt 30 ]; do
            echo "file $_d/$_i of the update test" >"$H/tree/d$_d/f$_i.txt" || return 1
            _i=$((_i + 1))
        done
    done
}
step tree "300 small files in 10 folders" make_tree
add tree "$H/tree"
for _d in "$H"/tree/d*; do
    add tree "$_d" "$_d"/f*.txt
done

NONASCII=$H/$(printf 'r\303\251sum\303\251 \346\227\245\346\234\254 \360\237\223\204.txt')
step non-ascii "a file with a non-ASCII name and a space" sh -c 'printf "%s\n" "unicode name" >"$1"' sh "$NONASCII"
add non-ascii "$NONASCII"

step hardlink "a hard link pair" sh -c "printf 'shared content\n' >'$H/hard-a' && ln '$H/hard-a' '$H/hard-b'"
add hardlink "$H/hard-a" "$H/hard-b"

printf 'a file of another user\n' >"$H/owned-by-1000"
if chown 1000:1000 "$H/owned-by-1000" 2>"$T/chown.out" && chmod 640 "$H/owned-by-1000" &&
    [ "$(stat -c %u:%g "$H/owned-by-1000")" = 1000:1000 ]; then
    result PASS other-owner "a file owned by uid 1000, mode 640"
    add other-owner "$H/owned-by-1000"
    before other-owner yes
else
    result SKIP other-owner "chown to uid 1000 refused: $(head -c 200 "$T/chown.out")"
    before other-owner no
fi

# --- System files that the overlay does not own.
step etc-hosts "a line added to /etc/hosts" sh -c "echo '10.123.45.67 update-test.example' >>/etc/hosts"
add etc-hosts /etc/hosts

step adduser "a new user added with adduser -D" adduser -D -g 'update test' updtest
add etc-passwd /etc/passwd /etc/group /etc/shadow /home/updtest
before user-id "$(id updtest 2>&1)"

step local-bin "a program of the user's in /usr/local/bin" sh -c "
    printf '#!/bin/sh\necho update-test-local\n' >/usr/local/bin/update-test-local &&
    chmod 755 /usr/local/bin/update-test-local"
add local-bin /usr/local/bin/update-test-local

# --- A package from the network, when the simulator has it.
PKG=tree
if timeout 300 apk add "$PKG" >"$T/apk.out" 2>&1 && apk info -e "$PKG" >/dev/null 2>&1; then
    # NAME-VERSION from the installed database (apk info -v differs between
    # apk-tools versions).
    pkgver=$(awk -v p="$PKG" '$0 == "P:" p { f = 1 } f && /^V:/ { print p "-" substr($0, 3); exit }' \
        /lib/apk/db/installed 2>/dev/null)
    result PASS apk-add "apk add $PKG: ${pkgver:-version not found}"
    before apk-name "$PKG"
    before apk-package "${pkgver:-$PKG}"
    apk info -qL "$PKG" 2>/dev/null | grep -v 'contains:' | grep . | sed 's|^/*|/|' >"$D/apk-files.txt"
    while IFS= read -r _f; do add apk-files "$_f"; done <"$D/apk-files.txt"
    [ -f /lib/apk/db/installed ] && add apk-db /lib/apk/db/installed
    result INFO apk-files "$(wc -l <"$D/apk-files.txt" | tr -d ' ') files: $(tr '\n' ' ' <"$D/apk-files.txt" | head -c 200)"
else
    result INFO apk-add "skipped: apk add $PKG failed, no network? ($(tail -n 2 "$T/apk.out" | tr '\n' ' ' | head -c 200))"
fi

# --- Files the overlay owns: record what an update does to an edit.
before motd-original "$(sha /etc/motd)"
step motd-edit "a line added to /etc/motd" sh -c "echo 'update-test: edited motd' >>/etc/motd"
before motd-edited "$(sha /etc/motd)"
before resolv-original "$(sha /etc/resolv.conf)"
step resolv-edit "a comment added to /etc/resolv.conf" sh -c "echo '# update-test: edited resolv.conf' >>/etc/resolv.conf"
before resolv-edited "$(sha /etc/resolv.conf)"

# --- A setting kept outside the guest, written through /proc/ish/defaults.
step font-size "font_size set to 17" sh -c 'printf 17 >/proc/ish/defaults/font_size'
before font-size "$(cat /proc/ish/defaults/font_size 2>/dev/null)"

# --- Facts that show whether the system was imported again.
before ctime-alpine-release "$(stat -c %Z /etc/alpine-release 2>/dev/null)"
before inode-root "$(stat -c %i / 2>/dev/null)"

# --- The manifest.
sync
snapshot "$D/paths.txt" >"$D/manifest.txt"
lines=$(wc -l <"$D/manifest.txt" | tr -d ' ')
missing=$(grep -c '|missing|' "$D/manifest.txt")
if [ "$missing" = 0 ] && [ "$lines" -gt 300 ]; then
    result PASS manifest "$lines paths recorded"
else
    result FAIL manifest "$lines paths, $missing missing: $(grep '|missing|' "$D/manifest.txt" | head -n 3 | tr '\n' ' ')"
fi
[ -s "$T/snap-stat.err" ] && result INFO manifest-stat-errors "$(head -c 300 "$T/snap-stat.err" | tr '\n' ' ')"
result INFO before "$(tr '\n' ';' <"$D/before.txt" | head -c 600)"

echo "SUMMARY prepare $pass passed, $fail failed, $skip skipped" | tee -a "$OUT"
sync
echo "status $fail" >"$D/prepared"
sync
[ "$fail" = 0 ]
