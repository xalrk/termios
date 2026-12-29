#!/bin/sh
# termios jit setup: install the pinned packages of the JIT lane's tools
# (TypeScript, esbuild-wasm) into $TERMIOS_JIT_HOME/vendor, by default
# /usr/local/lib/termios-jit/vendor. POSIX sh with BusyBox tools (wget or
# curl, sha512sum, tar), so it works before Python is installed.
#
#   termios jit setup            download, check and install what is missing
#   termios jit setup --check    exit 0 when everything is installed, else 1
#   termios jit setup --from DIR take the tarballs from DIR instead of the
#                                network (same names as in the URLs)
#
# Each tarball comes from registry.npmjs.org over HTTPS and must match the
# sha512 in vendor.lock.tsv before anything is extracted. Only the listed
# regular files are installed; nothing from a package is run.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
home=${TERMIOS_JIT_HOME:-$here}
lock=${TERMIOS_JIT_LOCK:-$here/vendor.lock.tsv}
vendor=$home/vendor
from=
check=0

while [ $# -gt 0 ]; do
    case $1 in
        --check) check=1 ;;
        --from) from=$2; shift ;;
        -h|--help) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "termios jit setup: unknown option $1" >&2; exit 2 ;;
    esac
    shift
done

fail() {
    echo "termios jit setup: $*" >&2
    exit 1
}

fetch() { # url output
    case $1 in https://registry.npmjs.org/*) ;; *) fail "refusing $1" ;; esac
    if command -v wget >/dev/null 2>&1; then
        wget -q -O "$2" "$1"
    elif command -v curl >/dev/null 2>&1; then
        curl -fsSL --proto '=https' -o "$2" "$1"
    else
        fail "needs wget or curl"
    fi
}

[ -f "$lock" ] || fail "no lock file at $lock"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
tab=$(printf '\t')
missing=0

while IFS="$tab" read -r id version url sha512 dest files; do
    case $id in ''|'#'*) continue ;; esac
    case $dest in ''|*/*|.*) fail "bad directory name in the lock file: $dest" ;; esac
    marker=$vendor/$dest/.termios-jit-installed
    if [ -f "$marker" ] && [ "$(cat "$marker")" = "$version $sha512" ]; then
        echo "$id $version: installed"
        continue
    fi
    if [ "$check" = 1 ]; then
        echo "$id $version: missing"
        missing=1
        continue
    fi
    tarball=$tmp/$id.tgz
    if [ -n "$from" ]; then
        cp "$from/${url##*/}" "$tarball" || fail "no ${url##*/} in $from"
    else
        fetch "$url" "$tarball" || fail "download failed: $url"
    fi
    actual=$(sha512sum "$tarball" | cut -d ' ' -f 1)
    [ "$actual" = "$sha512" ] || fail "$id: sha512 mismatch, refusing to install"
    mkdir "$tmp/$id"
    tar -xzf "$tarball" -C "$tmp/$id" || fail "$id: cannot unpack"
    stage=$tmp/$id.stage
    mkdir "$stage"
    count=0
    for pattern in $files; do
        found=0
        for file in "$tmp/$id/package/"$pattern; do
            [ -f "$file" ] && [ ! -L "$file" ] || continue
            relative=${file#"$tmp/$id/package/"}
            case $relative in /*|*..*) fail "$id: unsafe path $relative" ;; esac
            mkdir -p "$stage/$(dirname "$relative")"
            cp "$file" "$stage/$relative"
            chmod 644 "$stage/$relative"
            found=1
            count=$((count + 1))
        done
        [ "$found" = 1 ] || fail "$id: nothing matches $pattern"
    done
    echo "$version $sha512" >"$stage/.termios-jit-installed"
    mkdir -p "$vendor"
    rm -rf "$vendor/$dest.old"
    if [ -d "$vendor/$dest" ]; then mv "$vendor/$dest" "$vendor/$dest.old"; fi
    mv "$stage" "$vendor/$dest"
    rm -rf "$vendor/$dest.old" "$tmp/$id" "$tarball"
    echo "$id $version: installed $count files, sha512 verified"
done <"$lock"

exit "$missing"
