# The TermiOS terminal renders 24-bit colour. login keeps only TERM from
# the app, so announce it here for login shells.
if [ -z "$COLORTERM" ]; then
	export COLORTERM=truecolor
fi
