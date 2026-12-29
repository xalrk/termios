#!/bin/sh
# Tests of tools/setup/login-as with stand-in system commands: user
# creation from a request, the password hash on standard input only, pending
# tools with and without network, and refusals of bad requests.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SCRIPT=$HERE/../../tools/setup/login-as
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/run" "$T/state" "$T/etc"
LOG=$T/log
# Stand-ins: each records its arguments and standard input.
for cmd in adduser addgroup chpasswd apk termios-setup login; do
    cat > "$T/bin/$cmd" <<STUB
#!/bin/sh
printf '%s' "$cmd" >> "$LOG"
for a in "\$@"; do printf ' [%s]' "\$a" >> "$LOG"; done
if [ "$cmd" = chpasswd ]; then printf ' stdin=%s' "\$(cat)" >> "$LOG"; fi
if [ "$cmd" = termios-setup ]; then printf ' target=%s' "\${TERMIOS_SETUP_TARGET_USER-}" >> "$LOG"; fi
printf '\n' >> "$LOG"
if [ "$cmd" = adduser ]; then
    for a in "\$@"; do last=\$a; done
    echo "\$last:x:1000:1000::/home/\$last:/bin/ash" >> "$T/etc/passwd"
fi
exit 0
STUB
    chmod +x "$T/bin/$cmd"
done
printf '#!/bin/sh\necho 0\n' > "$T/bin/id"
chmod +x "$T/bin/id"
# grep reads /etc/passwd and /etc/group: point it at the test files.
cat > "$T/bin/grep" <<STUB
#!/bin/sh
last=
for a in "\$@"; do last=\$a; done
case \$last in
    /etc/passwd|/etc/group) n=\$#; set -- \$(printf '%s ' "\$@" | sed "s|\$last|$T\$last|") ;;
esac
exec /bin/grep "\$@"
STUB
chmod +x "$T/bin/grep"
: > "$T/etc/passwd"
echo "wheel:x:10:root" > "$T/etc/group"

run() {
    PATH="$T/bin:$PATH" TERMIOS_LOGIN_PATH="$T/bin:$PATH" TERMIOS_LOGIN_REQUEST="$T/run/request" \
        TERMIOS_LOGIN_STATE="$T/state" \
        TERMIOS_LOGIN_PROGRAM="$T/bin/login" TERMIOS_LOGIN_DOAS_CONF="$T/doas.d/termios.conf" \
        TERMIOS_LOGIN_ONLINE=${ONLINE:-0} sh "$SCRIPT" "$@" > "$T/out" 2>&1
}
fail() { echo "scripts-login: $*" >&2; cat "$T/log" >&2 2>/dev/null; cat "$T/out" >&2; exit 1; }
HASH='$6$saltstring$svn8UoSVapNtMuq1ukKS4tPQd8iKwSMHWjl/O817G3uBnIFNjnQJuesI68u4OTLiBFdcbYEdFCoEOfaS35inz1'

# 1. A request without network: the user is made, the tools wait.
printf 'user=mobile\nhash=%s\nprofiles=base agent-cli node\n' "$HASH" > "$T/run/request"
: > "$LOG"
ONLINE=0 run mobile
grep -q '^adduser \[-D\] \[-s\] \[/bin/ash\] \[-h\] \[/home/mobile\] \[mobile\]$' "$LOG" || fail "adduser"
grep -q '^addgroup \[mobile\] \[wheel\]$' "$LOG" || fail "addgroup wheel"
grep -qF "chpasswd [-e] stdin=mobile:$HASH" "$LOG" || fail "chpasswd"
grep -q 'login \[-f\] \[mobile\]' "$LOG" || fail "login as mobile"
[ ! -e "$T/run/request" ] || fail "request kept"
grep -qx 'base agent-cli node' "$T/state/pending-profiles" || fail "pending profiles"
[ ! -e "$T/doas.d/termios.conf" ] || fail "login-as wrote a doas rule: the app owns it"
grep -q 'the package server cannot be reached' "$T/out" || fail "offline message"
# The marker the app reads: the user exists, no failure.
grep -qx 'mobile' "$T/state/user" || fail "user marker"
[ ! -e "$T/state/failed" ] || fail "failure marker after success"
! grep -q '^termios-setup' "$LOG" || fail "applied offline"
# The hash is never an argument.
! grep -F "[$HASH]" "$LOG" >/dev/null || fail "hash on a command line"

# 2. The next session with network installs the tools for the user.
: > "$LOG"
ONLINE=1 run mobile
grep -q '^termios-setup \[apply\] \[--yes\] \[base\] \[agent-cli\] \[node\] target=mobile$' "$LOG" || fail "apply"
grep -q '^apk \[add\] \[--quiet\] \[doas\]$' "$LOG" || fail "doas install"
[ ! -e "$T/state/pending-profiles" ] || fail "pending kept after success"
grep -q 'login \[-f\] \[mobile\]' "$LOG" || fail "login after apply"

# 3. Later sessions only log in.
: > "$LOG"
ONLINE=1 run mobile
[ "$(cat "$LOG")" = "login [-f] [mobile]" ] || fail "plain login"

# 4. Bad requests are dropped and never create a user.
for bad in 'user=root' 'user=Bad Name' 'user=x;reboot' 'user=../../etc'; do
    printf '%s\nhash=%s\nprofiles=base\n' "$bad" "$HASH" > "$T/run/request"
    : > "$LOG"
    run nobodyhere
    ! grep -q '^adduser' "$LOG" || fail "adduser for $bad"
    [ ! -e "$T/run/request" ] || fail "bad request kept: $bad"
    grep -q 'login \[-f\] \[root\]' "$LOG" || fail "no fallback for $bad"
    [ -s "$T/state/failed" ] || fail "no failure marker for $bad"
    rm -f "$T/state/failed"
done
printf 'user=ok\nhash=plain\n' > "$T/run/request"
: > "$LOG"
run ok
! grep -q '^adduser' "$LOG" || fail "adduser without a hash"
printf 'user=ok2\nhash=$6$a:b\n' > "$T/run/request"
: > "$LOG"
run ok2
! grep -q '^chpasswd' "$LOG" || fail "hash with a colon"

# 5. Profile names are data: anything but plain names becomes base.
printf 'user=dev\nhash=%s\nprofiles=base;reboot $(x)\n' "$HASH" > "$T/run/request"
: > "$LOG"
ONLINE=0 run dev
grep -qx 'base' "$T/state/pending-profiles" || fail "profile names not checked"

# 6. A login shell that cannot be run: the user gets ash (sh where there is
# none), as themselves. The stand-in su runs the check and records the rest.
cat > "$T/bin/su" <<STUB
#!/bin/sh
printf 'su' >> "$LOG"
for a in "\$@"; do printf ' [%s]' "\$a" >> "$LOG"; done
printf '\n' >> "$LOG"
[ ! -e "$T/no-su" ] || exit 127
[ "\$3" != -c ] || exec "\$2" -c "\$4" "\$6"
STUB
chmod +x "$T/bin/su"
printf '#!/bin/sh\necho "$*" > "%s/ran"\nexit 1\n' "$T" > "$T/shell-ok"
printf '#!/bin/sh\nexec sleep 30\n' > "$T/shell-waits"
printf '#!/nowhere/loader\n' > "$T/shell-no-loader"
printf '#!/bin/sh\n' > "$T/shell-not-executable"
printf '#!/bin/sh\nexit 127\n' > "$T/shell-no-library"
chmod +x "$T/shell-ok" "$T/shell-waits" "$T/shell-no-loader" "$T/shell-no-library"
mkdir "$T/shell-folder"
ash=/bin/ash
[ -x "$ash" ] || ash=/bin/sh
with_shell() {
    echo "dev2:x:1001:1001::/home/dev2:$1" > "$T/etc/passwd"
    : > "$LOG"
    run dev2
    [ "$(cat "$T/etc/passwd")" = "dev2:x:1001:1001::/home/dev2:$1" ] || fail "$1: passwd changed"
    ! grep -q '\[root\]' "$LOG" || fail "$1: something for root"
}
rm -f "$T/state/pending-profiles"
for shell in shell-gone shell-no-loader shell-not-executable shell-no-library shell-folder; do
    with_shell "$T/$shell"
    [ "$(tail -n 1 "$LOG")" = "su [-l] [-s] [$ash] [dev2]" ] || fail "$shell: not ash as the user"
    ! grep -q '^login' "$LOG" || fail "$shell: login too"
    grep -qxF "termios: the login shell $T/$shell cannot be run; this session starts $ash instead" "$T/out" ||
        fail "$shell: message"
done
for shell in shell-ok shell-waits; do
    with_shell "$T/$shell"
    [ "$(tail -n 1 "$LOG")" = "login [-f] [dev2]" ] || fail "$shell: not the user's shell"
    [ ! -s "$T/out" ] || fail "$shell: says something"
done
grep -qx -- '--version' "$T/ran" || fail "the shell was not tried with --version"
for shell in /bin/ash /bin/sh ''; do
    with_shell "$shell"
    [ "$(cat "$LOG")" = "login [-f] [dev2]" ] || fail "'$shell': more than a login"
done
# su itself failing says nothing about the shell.
: > "$T/no-su"
with_shell "$T/shell-gone"
[ "$(tail -n 1 "$LOG")" = "login [-f] [dev2]" ] || fail "a broken su counts as a broken shell"

# 7. ~/Termios, once for each user and never in the place of something, and
# one line, once, when files in the shared folder are root's.
rm -f "$T/no-su" "$T/state/shared-link" "$T/state/shared-files"
mkdir -p "$T/homes/dev2" "$T/shared" "$T/elsewhere"
export TERMIOS_LOGIN_HOMES="$T/homes" TERMIOS_LOGIN_SHARED="$T/shared"
link=$T/homes/dev2/Termios
rm -rf "$T/shared"
with_shell /bin/ash
[ ! -L "$link" ] || fail "a link to no folder"
mkdir "$T/shared"
with_shell /bin/ash
[ "$(readlink "$link")" = "$T/shared" ] || fail "no ~/Termios"
rm "$link"
with_shell /bin/ash
[ ! -L "$link" ] || fail "a removed link came back"
for there in file folder link dangling; do
    rm -rf "$link" "$T/state/shared-link"
    case $there in
        file) echo mine > "$link" ;;
        folder) mkdir "$link" ;;
        link) ln -s "$T/elsewhere" "$link" ;;
        dangling) ln -s "$T/nowhere" "$link" ;;
    esac
    before=$(ls -ld "$link")
    with_shell /bin/ash
    [ "$(ls -ld "$link")" = "$before" ] || fail "~/Termios: $there replaced"
    [ -z "$(ls -A "$T/elsewhere")" ] && [ ! -e "$T/nowhere" ] || fail "~/Termios: $there followed"
    [ "$there" != folder ] || [ -z "$(ls -A "$link")" ] || fail "~/Termios: went into the folder"
    [ ! -s "$T/out" ] || fail "~/Termios: $there: says something"
done
rm -rf "$T/homes/dev2" "$T/state/shared-link"
ln -s "$T/elsewhere" "$T/homes/dev2"
with_shell /bin/ash
[ -z "$(ls -A "$T/elsewhere")" ] || fail "a home that is a link was followed"
# No test runs as root: find names root's files as the stand-in says.
cat > "$T/bin/find" <<STUB
#!/bin/sh
echo "\$*" >> "$T/finds"
[ ! -e "$T/find-waits" ] || exec sleep 30
cat "$T/roots" 2>/dev/null
STUB
chmod +x "$T/bin/find"
[ ! -e "$T/state/shared-files" ] || fail "an empty folder counts as looked at"
echo x > "$T/shared/old.txt"
echo "$T/shared/old.txt" > "$T/roots"
with_shell /bin/ash
grep -qxF "termios: older files in $T/shared still belong to root; this gives them to you: sudo chown -hR dev2: $T/shared" "$T/out" ||
    fail "root's files: no line"
[ "$(cat "$T/finds")" = "$T/shared -mindepth 1 -maxdepth 1 -user 0 -print -quit" ] || fail "root's files: looks at more"
with_shell /bin/ash
[ ! -s "$T/out" ] || fail "root's files: said twice"
rm "$T/state/shared-files"
: > "$T/find-waits"
with_shell /bin/ash
[ "$(cat "$LOG")" = "login [-f] [dev2]" ] && [ ! -s "$T/out" ] || fail "root's files: a slow folder"
rm "$T/find-waits" "$T/state/shared-files" "$T/finds"
# The session that makes the user leaves the files alone.
printf 'user=dev3\nhash=%s\nprofiles=base\n' "$HASH" > "$T/run/request"
mkdir "$T/homes/dev3"
run dev3
[ ! -e "$T/finds" ] || fail "root's files: looked at too early"
[ -L "$T/homes/dev3/Termios" ] || fail "no ~/Termios for the new user"
# Nothing of this for root.
run nobodyhere
[ ! -e "$T/finds" ] && [ ! -e "$T/homes/root" ] || fail "root gets a user's share"

echo "setup-flow-login-ok"
