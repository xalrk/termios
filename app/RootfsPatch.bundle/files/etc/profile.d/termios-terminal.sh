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
