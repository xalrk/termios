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

echo "setup-flow-login-ok"
