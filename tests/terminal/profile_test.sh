#!/bin/sh
# Tests for app/RootfsPatch.bundle/files/etc/profile.d/termios-terminal.sh,
# sourced by a clean shell as a login shell would. Run with run.sh.
set -u
profile=$(cd "$(dirname "$0")/../.." && pwd)/app/RootfsPatch.bundle/files/etc/profile.d/termios-terminal.sh
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir "$dir/start dir"
failures=0

check() {
	if [ "$2" != "$3" ]; then
		printf 'FAIL %s: got [%s] want [%s]\n' "$1" "$2" "$3"
		failures=$((failures + 1))
	fi
}

# A session file from the app: TZ, version and start directory.
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" START="$dir/start dir" sh -c '
	printf "TZ=Europe/Berlin\nTERM_PROGRAM_VERSION=9.9\nTERMIOS_START_DIR=%s\nPATH=/evil\n" "$START" > "$TERMIOS_SESSION_DIR/session-$$"
	. "$1"
	printf "%s|%s|%s|%s|%s|%s|" "$TZ" "$TERM_PROGRAM_VERSION" "$(pwd)" "$COLORTERM" "$TERM_PROGRAM" "$LANG"
	[ -e "$TERMIOS_SESSION_DIR/session-$$" ] && echo kept || echo removed
	case "$PATH" in /evil) echo bad ;; esac' sh "$profile")
check "session file" "$got" "Europe/Berlin|9.9|$dir/start dir|truecolor|Termios|C.UTF-8|removed"

# A login that forks: the file has the pid of the shell's parent.
cat > "$dir/login" <<'EOF'
#!/bin/sh
printf 'TZ=Europe/Berlin\nTERMIOS_START_DIR=%s\n' "$START" > "$TERMIOS_SESSION_DIR/session-$$"
sh -c '. "$1"; printf "%s|%s|" "${TZ-unset}" "$(pwd)"' sh "$1"
[ -e "$TERMIOS_SESSION_DIR/session-$$" ] && echo kept || echo removed
EOF
chmod +x "$dir/login"
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" START="$dir/start dir" "$dir/login" "$profile")
check "login that forks" "$got" "Europe/Berlin|$dir/start dir|removed"

# Existing values win; a missing directory is ignored.
got=$(env -i PATH="$PATH" TZ=UTC LANG=en_US.UTF-8 TERMIOS_SESSION_DIR="$dir" sh -c '
	cd /
	printf "TZ=Europe/Berlin\nTERMIOS_START_DIR=/no/such/dir\n" > "$TERMIOS_SESSION_DIR/session-$$"
	. "$1"
	printf "%s|%s|%s" "$TZ" "$LANG" "$(pwd)"' sh "$profile")
check "existing values" "$got" "UTC|en_US.UTF-8|/"

# Stale files of finished sessions are removed; live ones are kept.
printf 'TZ=UTC\n' > "$dir/session-999999"
printf 'TZ=UTC\n' > "$dir/session-$$"
env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '. "$1"' sh "$profile"
check "stale file" "$( [ -e "$dir/session-999999" ] && echo kept || echo removed)" "removed"
check "live file" "$( [ -e "$dir/session-$$" ] && echo kept || echo removed)" "kept"
rm -f "$dir/session-$$"

# A start command (Open Terminal with Command) runs once, in the start
# directory, and its file is removed; text that is not shell code for the
# profile itself stays data.
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" START="$dir/start dir" sh -c '
	printf "echo \"ran in \$(pwd)\"; termios_key=leak\n" > "$TERMIOS_SESSION_DIR/command-$$"
	printf "TERMIOS_START_DIR=%s\nTERMIOS_START_COMMAND=%s\n" "$START" "$TERMIOS_SESSION_DIR/command-$$" \
		> "$TERMIOS_SESSION_DIR/session-$$"
	. "$1"
	[ -e "$TERMIOS_SESSION_DIR/command-$$" ] && echo kept || echo removed
	printf "%s" "${termios_key-unset}"' sh "$profile")
check "start command" "$got" "ran in $dir/start dir
removed
unset"

# A start command path outside the session directory is ignored.
printf 'echo outside\n' > "$dir/elsewhere"
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '
	printf "TERMIOS_START_COMMAND=%s\n" "$2" > "$TERMIOS_SESSION_DIR/session-$$"
	. "$1"' sh "$profile" "$dir/elsewhere")
check "start command elsewhere" "$got" ""

# Stale command files of finished sessions are removed too.
printf 'echo x\n' > "$dir/command-999999"
env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '. "$1"' sh "$profile"
check "stale command file" "$( [ -e "$dir/command-999999" ] && echo kept || echo removed)" "removed"

# No session file: nothing breaks, nothing is left in the environment.
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '
	. "$1"
	printf "%s|%s|%s" "${termios_key-unset}" "${termios_stale-unset}" "${TZ-unset}"' sh "$profile")
check "no session file" "$got" "unset|unset|unset"

# Alpine's default prompt gets colours; any other prompt is kept.
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '
	PS1='"'"'\h:\w\$ '"'"'
	. "$1"
	printf "%s" "$PS1"' sh "$profile")
check "coloured default prompt" "$got" '\[\033[1;32m\]\h\[\033[0m\]:\[\033[1;34m\]\w\[\033[0m\]\$ '
got=$(env -i PATH="$PATH" TERMIOS_SESSION_DIR="$dir" sh -c '
	PS1="mine> "
	. "$1"
	printf "%s" "$PS1"' sh "$profile")
check "own prompt kept" "$got" "mine> "

if [ "$failures" -ne 0 ]; then
	echo "$failures failure(s)"
	exit 1
fi
echo "profile_test: all passed"
