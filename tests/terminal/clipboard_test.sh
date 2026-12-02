#!/bin/sh
# Tests for the clipboard commands of other systems in app/termios-clipboard.sh
# (pbcopy, pbpaste, xclip, xsel, wl-copy, wl-paste, termux-clipboard-get and
# -set), against a stand-in termios that keeps the clipboard in files. Covers
# the calls tmux, neovim and common scripts make, and the image calls
# terminal programs make to paste a picture: wl-paste --list-types,
# wl-paste --type image/png, xclip -selection clipboard -t TARGETS -o and
# xclip -selection clipboard -t image/png -o. Run with tests/terminal/run.sh
# or alone under any POSIX sh (busybox ash in the Guest scripts workflow).
set -u
script=$(cd "$(dirname "$0")/../.." && pwd)/app/termios-clipboard.sh
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkdir "$dir/links" "$dir/bin" "$dir/sys" "$dir/clip" "$dir/tools"
# Only these tools are on PATH, so a real xclip or wl-copy on the machine
# running the test is not found (the commands would run it instead).
for tool in sh cat cmp head od tr grep mktemp rm mv cp chmod env; do
	path=$(command -v "$tool") && [ "${path#/}" != "$path" ] && ln -s "$path" "$dir/tools/$tool"
done
for name in pbcopy pbpaste xclip xsel wl-copy wl-paste termux-clipboard-get termux-clipboard-set; do
	ln -s "$script" "$dir/links/$name"
done
cat > "$dir/bin/termios" <<'STUB'
#!/bin/sh
# Stand-in for termios clipboard: text in $CLIP/text, an image in $CLIP/image
# (each absent when the clipboard holds none); calls are logged.
echo "$*" >> "$CLIP/calls"
[ "$1" = clipboard ] || exit 2
shift
case $1 in
types)
	[ $# -eq 1 ] || exit 2
	[ -f "$CLIP/text" ] && printf 'text/plain;charset=utf-8\ntext/plain\n'
	[ -f "$CLIP/image" ] && echo image/png
	exit 0
	;;
get)
	if [ "${2-}" = -t ] && [ "${3-}" = image/png ]; then
		[ -f "$CLIP/image" ] || { echo "termios clipboard: the clipboard holds no image" >&2; exit 1; }
		cat "$CLIP/image"
	elif [ $# -eq 1 ]; then
		[ -f "$CLIP/text" ] && cat "$CLIP/text"
	else
		exit 2
	fi
	exit 0
	;;
set)
	shift
	if [ "${1-}" = -t ]; then
		[ "$2" = image/png ] || exit 2
		shift 2
		rm -f "$CLIP/text"
		if [ $# -gt 0 ]; then cat "$1"; else cat; fi > "$CLIP/image.new" || exit 1
		magic=$(head -c 4 "$CLIP/image.new" | od -An -tx1 | tr -d ' \n')
		[ "$magic" = 89504e47 ] || { rm -f "$CLIP/image.new"; echo "not an image" >&2; exit 2; }
		mv "$CLIP/image.new" "$CLIP/image"
	else
		rm -f "$CLIP/image"
		if [ $# -gt 0 ]; then printf '%s' "$*"; else cat; fi > "$CLIP/text"
	fi
	;;
*) exit 2 ;;
esac
STUB
chmod +x "$dir/bin/termios"
CLIP=$dir/clip
unset DISPLAY WAYLAND_DISPLAY
PATH="$dir/links:$dir/bin:$dir/sys:$dir/tools"
export PATH CLIP
failures=0
printf '\211PNG\r\n\032\nfake image data\n' > "$dir/picture.png"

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

# expect_status NAME STATUS COMMAND...
expect_status() {
	name=$1 want=$2
	shift 2
	"$@" > /dev/null 2>&1
	got=$?
	if [ "$got" -ne "$want" ]; then
		printf 'FAIL %s: status %s, want %s\n' "$name" "$got" "$want"
		failures=$((failures + 1))
	fi
}

same_file() {
	name=$1
	if ! cmp -s "$2" "$3"; then
		printf 'FAIL %s: files differ\n' "$name"
		failures=$((failures + 1))
	fi
}

clipboard() { cat "$CLIP/text" 2>/dev/null; }
empty() { rm -f "$CLIP/text" "$CLIP/image"; }
copy_picture() { empty; cp "$dir/picture.png" "$CLIP/image"; }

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
printf 'trail\n\n' | xclip -rmlastnl -i
expect "xclip -rmlastnl in removes one newline" "trail
" clipboard
expect "xclip -rmlastnl out" "trail" xclip -o -rmlastnl
expect "xclip TARGETS with text" "TARGETS
UTF8_STRING
STRING
text/plain;charset=utf-8
text/plain
" xclip -selection clipboard -t TARGETS -o
expect "xclip text target" "trail
" xclip -o -t UTF8_STRING
expect_status "xclip image target without an image" 1 xclip -selection clipboard -t image/png -o
expect_status "xclip unknown option" 1 xclip -bogus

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
expect "wl-paste --type text" "hello world
" wl-paste --type text
printf 'x\n' | wl-copy -n
expect "wl-copy -n" "x" clipboard
expect "wl-paste -l with text" "text/plain;charset=utf-8
text/plain
" wl-paste -l
expect_status "wl-paste image/png without an image" 1 wl-paste --type image/png
expect_status "wl-paste watch" 1 wl-paste --watch cat
wl-copy --clear
expect "wl-copy --clear" "" clipboard

# Images: what a terminal program runs to paste a picture.
copy_picture
expect "wl-paste --list-types with an image" "image/png
" wl-paste --list-types
wl-paste --type image/png > "$dir/out.png"
same_file "wl-paste --type image/png" "$dir/picture.png" "$dir/out.png"
wl-paste -t image > "$dir/out.png"
same_file "wl-paste -t image" "$dir/picture.png" "$dir/out.png"
wl-paste > "$dir/out.png"
same_file "wl-paste picks the image when there is no text, with no newline" "$dir/picture.png" "$dir/out.png"
expect_status "wl-paste text from an image" 1 wl-paste --type text
expect_status "wl-paste another image type" 1 wl-paste --type image/jpeg
expect "xclip TARGETS with an image" "TARGETS
image/png
" xclip -selection clipboard -t TARGETS -o
xclip -selection clipboard -t image/png -o > "$dir/out.png"
same_file "xclip -t image/png -o" "$dir/picture.png" "$dir/out.png"
expect_status "xclip text from an image" 1 xclip -selection clipboard -o
expect_status "xclip another image type" 1 xclip -selection clipboard -t image/jpeg -o

# Copying an image.
empty
xclip -selection clipboard -t image/png -i "$dir/picture.png"
same_file "xclip -t image/png -i FILE" "$dir/picture.png" "$CLIP/image"
empty
xclip -selection clipboard -t image/png < "$dir/picture.png"
same_file "xclip -t image/png from stdin" "$dir/picture.png" "$CLIP/image"
empty
wl-copy --type image/png < "$dir/picture.png"
same_file "wl-copy --type image/png" "$dir/picture.png" "$CLIP/image"
empty
wl-copy < "$dir/picture.png"
same_file "wl-copy recognises an image without a type" "$dir/picture.png" "$CLIP/image"
expect_status "wl-copy image from arguments" 1 wl-copy -t image/png x
echo text | wl-copy
expect "text replaces the image" "text/plain;charset=utf-8
text/plain
" wl-paste --list-types

# File names with spaces and wildcard characters stay whole.
printf 'spaced\n' > "$dir/my notes.txt"
printf 'star\n' > "$dir/*"
xclip -selection clipboard "$dir/my notes.txt"
expect "xclip file name with a space" "spaced
" clipboard
xclip -selection clipboard "$dir/*"
expect "xclip file named *" "star
" clipboard
xclip -i "$dir/my notes.txt" "$dir/*"
expect "xclip two files" "spaced
star
" clipboard
expect_status "xclip missing file" 1 xclip -i "$dir/no such file"
cp "$dir/picture.png" "$dir/a picture.png"
empty
xclip -selection clipboard -t image/png -i "$dir/a picture.png"
same_file "xclip image file name with a space" "$dir/picture.png" "$CLIP/image"

# Nothing on the clipboard.
empty
expect_status "wl-paste with nothing copied" 1 wl-paste
expect_status "wl-paste -l with nothing copied" 1 wl-paste -l
expect_status "xclip TARGETS with nothing" 1 xclip -selection clipboard -t TARGETS -o
expect_status "xclip -o with nothing" 1 xclip -o
expect "pbpaste with nothing" "" pbpaste

# neovim's termux provider
termux-clipboard-set "set by argument"
expect "termux get" "set by argument" termux-clipboard-get
printf 'from stdin' | termux-clipboard-set
expect "termux set stdin" "from stdin" termux-clipboard-get

# UTF-8 passes through
printf 'caf\303\251 \360\237\231\202' | pbcopy
expect "utf-8" "$(printf 'caf\303\251 \360\237\231\202')" pbpaste

# As the launchers in /usr/local/bin call it.
printf 'launcher' | sh "$script" pbcopy
expect "launcher form" "launcher" sh "$script" pbpaste
expect_status "unknown name" 1 sh "$script" nothing
expect_status "no name" 1 sh "$script"

# A program of the same name later on PATH (from the package manager) runs
# instead when it can work (an X or Wayland display is set); files carrying
# the Termios-managed marker are skipped.
printf '#!/bin/sh\necho "real xclip $*"\n' > "$dir/sys/xclip"
printf '#!/bin/sh\necho "real wl-paste $*"\n' > "$dir/sys/wl-paste"
chmod +x "$dir/sys/xclip" "$dir/sys/wl-paste"
printf 'mine' | pbcopy
expect "without a display the real xclip is not used" "mine" xclip -o
expect "without Wayland the real wl-paste is not used" "mine
" wl-paste
expect "real xclip wins with a display" "real xclip -o
" env DISPLAY=:0 xclip -o
expect "real xclip from the launcher" "real xclip -version
" env DISPLAY=:0 sh "$script" xclip -version
expect "real wl-paste wins with Wayland" "real wl-paste -n
" env WAYLAND_DISPLAY=wayland-0 wl-paste -n
expect "an X display does not hand wl-paste over" "mine
" env DISPLAY=:0 wl-paste
rm "$dir/sys/xclip" "$dir/sys/wl-paste"
: > "$CLIP/calls"
xclip -o > /dev/null 2>&1
expect "the stand-in is used again" "clipboard get
" cat "$CLIP/calls"

if [ "$failures" -ne 0 ]; then
	echo "$failures failure(s)"
	exit 1
fi
echo "clipboard_test: all passed"
