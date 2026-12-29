# Set for the Termios terminal. login keeps only TERM from the app, so the
# rest is announced here for login shells.
# 24-bit colour
if [ -z "$COLORTERM" ]; then
	export COLORTERM=truecolor
fi
# The terminal program, for programs that adapt to it
if [ -z "$TERM_PROGRAM" ]; then
	export TERM_PROGRAM=Termios
fi
# UTF-8 text, which programs such as tmux check the locale for
if [ -z "$LANG" ] && [ -z "$LC_ALL" ] && [ -z "$LC_CTYPE" ]; then
	export LANG=C.UTF-8
fi
# The app's version, from the first word after the name in /proc/ish/version
if [ -z "$TERM_PROGRAM_VERSION" ] && [ -r /proc/ish/version ]; then
	TERM_PROGRAM_VERSION=$(sed -n 's/^[^ ]* \([^ ]*\).*/\1/p' /proc/ish/version)
	[ -n "$TERM_PROGRAM_VERSION" ] && export TERM_PROGRAM_VERSION || unset TERM_PROGRAM_VERSION
fi
# Colours in Alpine's default prompt (host:directory$), as in other
# terminals: the host name green, the directory blue. A prompt set anywhere
# else is left alone.
if [ "$PS1" = '\h:\w\$ ' ]; then
	PS1='\[\033[1;32m\]\h\[\033[0m\]:\[\033[1;34m\]\w\[\033[0m\]\$ '
fi
# Values the app hands a new session's login shell, which login does not
# pass on: TZ, the app version, the directory to start in and a command to
# run first (from the Open Terminal with Command action in Shortcuts).
# The folder is one all may write to (sticky, like /tmp): only a regular
# file of this shell's own user, never a link, is honoured, so that a file
# another user left for this pid (a root shell started by sudo -i keeps the
# pid of the sudo that the user's program ran) does nothing.
termios_session_dir=${TERMIOS_SESSION_DIR:-/run/termios-session}
termios_session_file=$termios_session_dir/session-$$
termios_session_own() { [ -f "$1" ] && [ ! -L "$1" ] && [ -O "$1" ]; }
# The app names the file after the process it started. A login that execs the
# shell leaves it that pid; one that forks and waits is the shell's parent.
if ! termios_session_own "$termios_session_file" &&
	[ "$(sed -n "s/^Name:[[:space:]]*//p" "/proc/$PPID/status" 2>/dev/null)" = login ]; then
	termios_session_file=$termios_session_dir/session-$PPID
fi
termios_start_command=
if termios_session_own "$termios_session_file" && [ -r "$termios_session_file" ]; then
	while IFS='=' read -r termios_key termios_value; do
		case "$termios_key" in
		TZ) [ -z "$TZ" ] && export TZ="$termios_value" ;;
		TERM_PROGRAM_VERSION) export TERM_PROGRAM_VERSION="$termios_value" ;;
		TERMIOS_START_DIR) [ -d "$termios_value" ] && cd "$termios_value" ;;
		TERMIOS_START_COMMAND) termios_start_command=$termios_value ;;
		esac
	done < "$termios_session_file"
	rm -f "$termios_session_file"
fi
case "$termios_start_command" in
"$termios_session_dir"/command-*)
	if termios_session_own "$termios_start_command"; then
		termios_command_text=$(cat "$termios_start_command")
		rm -f "$termios_start_command"
		sh -c "$termios_command_text"
	fi ;;
esac
# Files for sessions whose shell never read them (a launch command that is
# not a login shell) are dropped once their process is gone.
for termios_stale in "$termios_session_dir"/session-* "$termios_session_dir"/command-*; do
	[ -e "$termios_stale" ] || continue
	[ -d "/proc/${termios_stale##*-}" ] || rm -f "$termios_stale" 2>/dev/null
done
unset termios_session_dir termios_session_file termios_key termios_value termios_stale \
	termios_start_command termios_command_text
unset -f termios_session_own
