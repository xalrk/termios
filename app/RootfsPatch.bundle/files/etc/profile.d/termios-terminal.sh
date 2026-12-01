# Set for the TermiOS terminal. login keeps only TERM from the app, so the
# rest is announced here for login shells.
# 24-bit colour
if [ -z "$COLORTERM" ]; then
	export COLORTERM=truecolor
fi
# The terminal program, for programs that adapt to it
if [ -z "$TERM_PROGRAM" ]; then
	export TERM_PROGRAM=TermiOS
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
# Values the app hands a new session's login shell, which login does not
# pass on: TZ, the app version and the directory to start in.
termios_session_file=${TERMIOS_SESSION_DIR:-/run/termios}/session-$$
if [ -r "$termios_session_file" ]; then
	while IFS='=' read -r termios_key termios_value; do
		case "$termios_key" in
		TZ) [ -z "$TZ" ] && export TZ="$termios_value" ;;
		TERM_PROGRAM_VERSION) export TERM_PROGRAM_VERSION="$termios_value" ;;
		TERMIOS_START_DIR) [ -d "$termios_value" ] && cd "$termios_value" ;;
		esac
	done < "$termios_session_file"
	rm -f "$termios_session_file"
fi
unset termios_session_file termios_key termios_value
