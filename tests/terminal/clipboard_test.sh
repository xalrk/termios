#!/bin/sh
# Tests for the guest clipboard commands in
# app/RootfsPatch.bundle/files/usr/local/bin/termios-clipboard, against a
# plain file standing in for /dev/clipboard. Uses the calls tmux, neovim and
# common scripts make. Run with tests/terminal/run.sh (any POSIX sh).
set -u
script=$(cd "$(dirname "$0")/../.." && pwd)/app/RootfsPatch.bundle/files/usr/local/bin/termios-clipboard
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
for name in pbcopy pbpaste xclip xsel wl-copy wl-paste termux-clipboard-get termux-clipboard-set; do
	ln -s "$script" "$dir/$name"
done
PATH="$dir:$PATH"
TERMIOS_CLIPBOARD="$dir/clipboard"
export PATH TERMIOS_CLIPBOARD
: > "$TERMIOS_CLIPBOARD"
failures=0

# expect NAME WANT COMMAND...: the command's stdout must be WANT exactly.
expect() {
	name=$1 want=$2
	shift 2
	got=$( "$@"; printf x )
	got=${got%x}
	if [ "$got" != "$want" ]; then
		printf 'FAIL %s: got [%s] want [%s]\n' "$name" "$got" "$want"
		failures=$((failures + 1))
	fi
}

expect_fail() {
	name=$1
	shift
	if "$@" > /dev/null 2>&1; then
		printf 'FAIL %s: succeeded\n' "$name"
		failures=$((failures + 1))
	fi
}

clipboard() { cat "$TERMIOS_CLIPBOARD"; }

printf 'hello' | pbcopy
expect "pbcopy/pbpaste" "hello" pbpaste

# tmux copy-pipe and neovim's xclip provider
printf 'from tmux\n' | xclip -in -selection clipboard
expect "xclip -in" "from tmux
" clipboard
printf 'line 1\nline 2\n' > "$dir/in"
xclip -quiet -i -selection clipboard < "$dir/in"
expect "xclip -o" "line 1
line 2
" xclip -o -selection clipboard
expect "xclip file argument" "line 1
line 2
" sh -c 'xclip -sel clip "$1" && xclip -o' sh "$dir/in"
expect "xclip -filter" "pass
" sh -c 'printf "pass\n" | xclip -f -i'
printf 'trail\n' | xclip -rmlastnl -i
expect "xclip -rmlastnl in" "trail" clipboard
expect "xclip TARGETS" "TARGETS
UTF8_STRING
text/plain
" xclip -o -selection clipboard -t TARGETS
expect "xclip text target" "trail" xclip -o -t UTF8_STRING
expect_fail "xclip image target" xclip -o -selection clipboard -t image/png
expect_fail "xclip unknown option" xclip -bogus

# neovim's xsel provider
xsel --nodetach -i -b < "$dir/in"
expect "xsel -o -b" "line 1
line 2
" xsel -o -b
expect "xsel combined -ob" "line 1
line 2
" xsel -ob
printf 'more' | xsel -a -b
expect "xsel append" "line 1
line 2
more" clipboard
xsel -c -b
expect "xsel clear" "" clipboard
expect "xsel default both" "piped" sh -c 'printf piped | xsel'

# neovim's wl-copy provider and wl-paste
wl-copy --foreground --type text/plain < "$dir/in"
expect "wl-paste --no-newline" "line 1
line 2
" wl-paste --no-newline
wl-copy hello world
expect "wl-copy arguments" "hello world" wl-paste -n
expect "wl-paste newline" "hello world
" wl-paste
printf 'x\n' | wl-copy -n
expect "wl-copy -n" "x" clipboard
expect "wl-paste -l" "text/plain;charset=utf-8
text/plain
" wl-paste -l
expect_fail "wl-copy image" wl-copy -t image/png x
expect_fail "wl-paste watch" wl-paste --watch cat
wl-copy --clear
expect "wl-copy --clear" "" clipboard

# neovim's termux provider
termux-clipboard-set "set by argument"
expect "termux get" "set by argument" termux-clipboard-get
printf 'from stdin' | termux-clipboard-set
expect "termux set stdin" "from stdin" termux-clipboard-get

# UTF-8 passes through
printf 'caf\303\251 \360\237\231\202' | pbcopy
expect "utf-8" "$(printf 'caf\303\251 \360\237\231\202')" pbpaste

expect_fail "unknown name" sh "$script"

if [ "$failures" -ne 0 ]; then
	echo "$failures failure(s)"
	exit 1
fi
echo "clipboard_test: all passed"
