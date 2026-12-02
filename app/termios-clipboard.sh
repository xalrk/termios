#!/bin/sh
# Termios-managed: the clipboard commands of other systems, for programs and
# scripts that call them, on top of termios clipboard (the iOS clipboard:
# text, and images as PNG). Termios installs this file as
# /usr/local/share/termios/clipboard.sh and rewrites it at startup.
#
# Termios also installs a small launcher for each of pbcopy, pbpaste, xclip,
# xsel, wl-copy, wl-paste, termux-clipboard-get and termux-clipboard-set in
# /usr/local/bin, when no program of that name is installed, which runs
# "sh clipboard.sh NAME ARGUMENTS...". Called through a link, the link's name
# picks the behaviour instead. xclip, wl-copy and wl-paste follow their
# manual pages (xclip(1); wl-clipboard(1)): exit status 1 when the clipboard
# holds nothing or not the requested type (and for any other failure, a
# refusal by the permission policy included: these tools have no other
# failure status), binary data without a newline added. A real program of
# the same name later on PATH, such as one from the package manager, is run
# instead when it can work: xclip and xsel when DISPLAY is set, wl-copy and
# wl-paste when WAYLAND_DISPLAY is set, the others always. Text printed to a
# terminal has its control characters removed, as termios clipboard get does.
set -u

case ${0##*/} in
clipboard.sh|termios-clipboard*)
	name=${1-}
	[ $# -gt 0 ] && shift
	;;
*) name=${0##*/} ;;
esac

fail() {
	echo "$name: $*" >&2
	exit 1
}

# The first executable NAME on PATH that is not one of these launchers.
real_program() {
	saved_ifs=$IFS
	set -f
	IFS=:
	for dir in ${PATH:-/usr/local/bin:/usr/bin:/bin}; do
		IFS=$saved_ifs
		candidate=${dir:-.}/$name
		[ -f "$candidate" ] && [ -x "$candidate" ] || continue
		head -c 512 "$candidate" 2>/dev/null | grep -q 'Termios-managed' && continue
		set +f
		printf '%s\n' "$candidate"
		return 0
	done
	IFS=$saved_ifs
	set +f
	return 1
}

case $name in
pbcopy|pbpaste|xclip|xsel|wl-copy|wl-paste|termux-clipboard-get|termux-clipboard-set)
	# Without a display server an X or Wayland tool cannot work.
	case $name in
	xclip|xsel) usable=${DISPLAY:-} ;;
	wl-copy|wl-paste) usable=${WAYLAND_DISPLAY:-} ;;
	*) usable=yes ;;
	esac
	if [ -n "$usable" ] && program=$(real_program); then
		exec "$program" "$@"
	fi
	;;
*)
	echo "termios-clipboard: call this as pbcopy, pbpaste, xclip, xsel, wl-copy, wl-paste," \
		"termux-clipboard-get or termux-clipboard-set" >&2
	exit 1
	;;
esac

tmp=
cleanup() {
	[ -n "$tmp" ] && rm -f "$tmp"
}
trap cleanup EXIT
temporary() {
	[ -n "$tmp" ] || tmp=$(mktemp) || fail "no temporary file"
}

# What the clipboard holds, one MIME type per line (termios clipboard types).
clip_types() {
	termios clipboard types || exit 1
}
has_type() {
	case "
$1
" in
	*"
$2
"*) return 0 ;;
	esac
	return 1
}

# Prints the clipboard's text to a terminal: termios clipboard get removes
# control characters there.
text_to_terminal() {
	termios clipboard get || exit 1
}

# The text on the clipboard, exactly, into the variable text.
read_text() {
	text=$(termios clipboard get && printf x) || exit 1
	text=${text%x}
}

# Copies stdin, or the files given, as text.
copy_text() {
	if [ $# -gt 0 ]; then
		cat -- "$@" | termios clipboard set || exit 1
	else
		termios clipboard set || exit 1
	fi
}

copy_string() {
	printf '%s' "$1" | termios clipboard set || exit 1
}

paste_image() {
	termios clipboard get -t image/png || exit 1
}

# Copies the image in the file given, or stdin.
copy_image() {
	termios clipboard set -t image/png "$@" || exit 1
}

# Whether the file starts like an image (PNG, JPEG, GIF, WebP, TIFF, HEIC).
looks_like_image() {
	magic=$(head -c 12 "$1" | od -An -tx1 | tr -d ' \n')
	case $magic in
	89504e470d0a1a0a*|ffd8ff*|474946383[79]61*|52494646????????57454250|49492a00*|4d4d002a*) return 0 ;;
	????????667479706865*|????????667479706d6966*) return 0 ;;
	esac
	return 1
}

# The type names the X and Wayland tools use for text.
text_type() {
	case $1 in
	text|text/plain|text/plain\;*|UTF8_STRING|STRING|TEXT|COMPOUND_TEXT) return 0 ;;
	esac
	return 1
}

newline='
'

case $name in
pbcopy)
	copy_text
	;;
pbpaste|termux-clipboard-get)
	termios clipboard get || exit 1
	;;
termux-clipboard-set)
	if [ $# -gt 0 ]; then
		copy_string "$*"
	else
		copy_text
	fi
	;;
xclip)
	mode=in rmlastnl='' filter='' target='' files=''
	# File arguments are read as they come, so names with spaces or
	# wildcard characters stay whole.
	while [ $# -gt 0 ]; do
		case $1 in
		-i|-in) mode=in ;;
		-o|-out) mode=out ;;
		-f|-filter) filter=1 ;;
		-r|-rmlastnl) rmlastnl=1 ;;
		-sel|-selection|-d|-display|-l|-loops|-wait|-alt-text)
			[ $# -gt 1 ] || fail "$1 needs a value"
			shift
			;;
		-t|-target)
			[ $# -gt 1 ] || fail "$1 needs a value"
			shift
			target=$1
			;;
		-quiet|-silent|-verbose|-noutf8|-sensitive|-selection=*) ;;
		-version) echo "xclip (Termios clipboard command)"; exit 0 ;;
		-h|-help) echo "usage: xclip [-i | -o] [-selection clipboard] [-t TARGET] [-r] [-f] [FILE...]"; exit 0 ;;
		-*) fail "unknown option $1" ;;
		*)
			temporary
			cat -- "$1" >> "$tmp" || exit 1
			files=1
			;;
		esac
		shift
	done
	if [ $mode = out ]; then
		if [ "$target" = TARGETS ]; then
			types=$(clip_types)
			[ -n "$types" ] || fail "Error: There is no owner for the CLIPBOARD selection"
			echo TARGETS
			has_type "$types" text/plain && printf 'UTF8_STRING\nSTRING\ntext/plain;charset=utf-8\ntext/plain\n'
			has_type "$types" image/png && echo image/png
			exit 0
		fi
		if [ -n "$target" ] && ! text_type "$target"; then
			case $target in
			image/png|image) ;;
			*) fail "Error: target $target not available" ;;
			esac
			has_type "$(clip_types)" image/png || fail "Error: target $target not available"
			paste_image
			exit 0
		fi
		if [ -t 1 ]; then
			has_type "$(clip_types)" text/plain || fail "Error: target ${target:-UTF8_STRING} not available"
			text_to_terminal
			exit 0
		fi
		read_text
		if [ -z "$text" ] && ! has_type "$(clip_types)" text/plain; then
			fail "Error: target ${target:-UTF8_STRING} not available"
		fi
		# -rmlastnl removes one trailing newline.
		[ -n "$rmlastnl" ] && text=${text%"$newline"}
		printf '%s' "$text"
		exit 0
	fi
	if [ -z "$files" ]; then
		temporary
		cat > "$tmp" || exit 1
	fi
	case $target in
	image/*)
		copy_image "$tmp"
		[ -n "$filter" ] && cat "$tmp"
		exit 0
		;;
	''|TARGETS) ;;
	*) text_type "$target" || fail "only text and images can be copied, not $target" ;;
	esac
	if [ -n "$rmlastnl" ]; then
		content=$(cat "$tmp" && printf x)
		content=${content%x}
		copy_string "${content%"$newline"}"
	else
		copy_text "$tmp"
	fi
	[ -n "$filter" ] && cat "$tmp"
	exit 0
	;;
xsel)
	mode=
	while [ $# -gt 0 ]; do
		case $1 in
		-i|--input) mode=in ;;
		-a|--append) mode=append ;;
		-o|--output) mode=out ;;
		-c|--clear|-d|--delete) mode=clear ;;
		-b|--clipboard|-p|--primary|-s|--secondary|-n|--nodetach|-k|--keep|-x|--exchange|-v|--verbose|-z|--zeroflag) ;;
		-t|--selectionTimeout|-l|--logfile|--display) shift ;;
		--help|--version) ;;
		-*)
			# Combined short options such as -ib or -ob.
			case $1 in
			-*i*) mode=in ;;
			-*o*) mode=out ;;
			-*c*) mode=clear ;;
			-*a*) mode=append ;;
			*) fail "unknown option $1" ;;
			esac
			;;
		esac
		shift
	done
	if [ -z "$mode" ]; then
		# Like xsel: read stdin if it is not a terminal, write stdout if it
		# is not one.
		if [ ! -t 0 ]; then
			copy_text
		fi
		if [ ! -t 1 ] || [ -t 0 ]; then
			termios clipboard get || exit 1
		fi
		exit 0
	fi
	case $mode in
	in) copy_text ;;
	out) termios clipboard get || exit 1 ;;
	clear) copy_string '' ;;
	append)
		read_text
		temporary
		{ printf '%s' "$text"; cat; } > "$tmp" && copy_text "$tmp"
		;;
	esac
	;;
wl-copy)
	trim='' clear='' type=''
	while [ $# -gt 0 ]; do
		case $1 in
		-n|--trim-newline) trim=1 ;;
		-c|--clear) clear=1 ;;
		-t|--type)
			[ $# -gt 1 ] || fail "$1 needs a value"
			shift
			type=$1
			;;
		--type=*) type=${1#--type=} ;;
		-s|--seat) shift ;;
		-o|--paste-once|-f|--foreground|-p|--primary|--regular|--sensitive) ;;
		-v|--version) echo "wl-copy (Termios clipboard command)"; exit 0 ;;
		-h|--help) echo "usage: wl-copy [-n] [-c] [-t TYPE] [TEXT...]"; exit 0 ;;
		--) shift; break ;;
		-*) fail "unknown option $1" ;;
		*) break ;;
		esac
		shift
	done
	if [ -n "$clear" ]; then
		copy_string ''
		exit 0
	fi
	case $type in
	image/*|image)
		[ $# -eq 0 ] || fail "an image is read from stdin"
		temporary
		cat > "$tmp" || exit 1
		copy_image "$tmp"
		exit 0
		;;
	''|text/*) ;;
	*) text_type "$type" || fail "only text and images can be copied, not $type" ;;
	esac
	if [ $# -gt 0 ]; then
		copy_string "$*"
		exit 0
	fi
	temporary
	cat > "$tmp" || exit 1
	# Without a type, like wl-copy's own inference, an image stays an image.
	if [ -z "$type" ] && looks_like_image "$tmp"; then
		copy_image "$tmp"
	elif [ -n "$trim" ]; then
		content=$(cat "$tmp" && printf x)
		content=${content%x}
		copy_string "${content%"$newline"}"
	else
		copy_text "$tmp"
	fi
	;;
wl-paste)
	newline_after=1 type='' list=''
	while [ $# -gt 0 ]; do
		case $1 in
		-n|--no-newline) newline_after= ;;
		-l|--list-types) list=1 ;;
		-t|--type)
			[ $# -gt 1 ] || fail "$1 needs a value"
			shift
			type=$1
			;;
		--type=*) type=${1#--type=} ;;
		-s|--seat) shift ;;
		-p|--primary|--sensitive) ;;
		-v|--version) echo "wl-paste (Termios clipboard command)"; exit 0 ;;
		-h|--help) echo "usage: wl-paste [-n] [-l] [-t TYPE]"; exit 0 ;;
		-w|--watch) fail "watching the clipboard is not supported" ;;
		-*) fail "unknown option $1" ;;
		esac
		shift
	done
	types=$(clip_types)
	[ -n "$types" ] || fail "Nothing is copied"
	if [ -n "$list" ]; then
		printf '%s\n' "$types"
		exit 0
	fi
	if [ -z "$type" ]; then
		has_type "$types" text/plain && type=text || type=image/png
	fi
	if text_type "$type" && has_type "$types" text/plain; then
		if [ -t 1 ]; then
			text_to_terminal
			[ -n "$newline_after" ] && echo
			exit 0
		fi
		read_text
		printf '%s' "$text"
		[ -n "$newline_after" ] && echo
		exit 0
	fi
	case $type in
	image|image/png)
		# Binary content never gets a newline.
		has_type "$types" image/png && paste_image && exit 0
		;;
	esac
	fail "Clipboard content is not available as requested type \"$type\""
	;;
esac
