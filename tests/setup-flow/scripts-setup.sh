#!/bin/sh
# Tests of tools/setup/termios-setup and its hint at login: a user who is not
# root is told so before the first question, with the command to use.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SETUP=$HERE/../../tools/setup
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/profiles" "$T/tmp"
fail() { echo "scripts-setup: $*" >&2; cat "$T/out" >&2; exit 1; }
printf '#!/bin/sh\necho 1000\n' > "$T/bin/id"
for c in sudo doas; do printf '#!/bin/sh\n' > "$T/bin/$c"; done
printf '#!/bin/sh\necho "$*" >> "%s/apk"\nexit 1\n' "$T" > "$T/bin/apk"
chmod +x "$T/bin"/*
cat > "$T/profiles/asks.sh" <<'EOS'
# termios setup profile
# name: asks
# summary: asks a question
# packages: something
profile_plan() { ts_ask WORD "A question" ""; ts_info "the plan: $TS_WORD"; }
EOS
setup() {
    printf 'answer\nyes\n' | PATH="$T/bin:$PATH" TMPDIR="$T/tmp" TERMIOS_SETUP_PROFILES="$T/profiles" \
        TERMIOS_SETUP_STATE_DIR="$T/state" sh "$SETUP/termios-setup" "$@" > "$T/out" 2>&1
}

! setup apply asks || fail "applied without root"
grep -qx 'termios setup: installing packages needs root: sudo termios setup apply asks' "$T/out" || fail "which command to use"
! grep -q 'the plan' "$T/out" || fail "the plan came before the check for root"
! setup --yes apply asks || fail "applied without root, --yes"
grep -q 'sudo termios setup --yes apply asks$' "$T/out" || fail "the options are missing in the command"

# A profile from a file is shown, then refused before the question.
! setup run-file "$T/profiles/asks.sh" || fail "run-file without root"
grep -q 'A question' "$T/out" || fail "run-file does not show the profile"
grep -q "sudo termios setup run-file $T/profiles/asks.sh\$" "$T/out" || fail "run-file: which command to use"
! grep -q 'Run this script' "$T/out" || fail "run-file asked first"

# A dry run changes nothing and needs nobody.
setup --dry-run apply asks || fail "dry run"
grep -q 'the plan' "$T/out" || fail "dry run without a plan"

# base offers the shell the user has, or else root's, and not always ash.
printf '#!/bin/sh\necho 0\n' > "$T/bin/id"
cat > "$T/bin/awk" <<STUB
#!/bin/sh
last=
for a in "\$@"; do last=\$a; done
[ "\$last" != /etc/passwd ] || cd "$T"
if [ "\$last" = /etc/passwd ]; then
    n=\$#
    while [ \$n -gt 1 ]; do set -- "\$@" "\$1"; shift; n=\$((n - 1)); done
    shift
    set -- "\$@" "$T/passwd"
fi
exec $(command -v awk) "\$@"
STUB
chmod +x "$T/bin/awk"
offers() { # ROOT'S USER'S EXPECTED
    printf 'root:x:0:0::/root:%s\nme:x:1000:1000::/home/me:%s\n' "$1" "$2" > "$T/passwd"
    PATH="$T/bin:$PATH" TMPDIR="$T/tmp" TERMIOS_SETUP_TARGET_USER=me TERMIOS_SETUP_PROFILES="$SETUP/profiles" \
        TERMIOS_SETUP_STATE_DIR="$T/state" sh "$SETUP/termios-setup" --dry-run --yes apply base > "$T/out" 2>&1 || :
    grep -q "login shell: $3;" "$T/out" || fail "root has $1, the user $2: not $3"
}
offers /bin/ash /bin/ash ash
offers /bin/sh /bin/zsh zsh
offers /bin/bash /bin/ash bash
offers /bin/zsh /bin/bash bash
printf '#!/bin/sh\necho 1000\n' > "$T/bin/id"

# The hint at login names the command that works for that user.
if [ ! -e /var/lib/termios-setup/applied/base ]; then
    sed 's|/usr/local/bin/termios-setup|/bin/sh|' "$SETUP/overlay/termios-setup.sh" > "$T/hint.sh"
    PATH="$T/bin:$PATH" HOME=$T sh -ic ". '$T/hint.sh'" > "$T/out" 2>/dev/null < /dev/null
    grep -q '^New here? sudo termios setup base ' "$T/out" || fail "hint for a user"
    printf '#!/bin/sh\necho 0\n' > "$T/bin/id"
    PATH="$T/bin:$PATH" HOME=$T sh -ic ". '$T/hint.sh'" > "$T/out" 2>/dev/null < /dev/null
    grep -q '^New here? termios setup base ' "$T/out" || fail "hint for root"
fi

echo "setup-flow-setup-ok"
