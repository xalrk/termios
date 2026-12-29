#!/usr/bin/env bash
# Build the read-only inputs for checks.sh, mounted at /mnt/assets in the
# guest and in the native chroot.
# Usage: make-assets.sh ASSETS_DIR REPO_DIR [DATA_MIB]
# GH_TOKEN_FOR_CHECKS, when set, is written to ASSETS_DIR/gh-token (mode 600).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="$1"
repo="$2"
data_mib="${3:-256}"

LUA_URL=https://www.lua.org/ftp/lua-5.4.8.tar.gz
LUA_SHA256=4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae

mkdir -p "$out"
rm -rf "$out/fixtures" "$out/setup"
cp -r "$here/fixtures" "$here/checks.sh" "$out/"
# A source copy of termios-setup for the archive-install check.
mkdir -p "$out/setup"
cp -r "$here/../termios-setup" "$here/../doctor.sh" "$here/../install.sh" "$here/../profiles" "$out/setup/"

# A real repository with its whole history: this one.
rm -rf "$out/repo.git"
git clone -q --bare --no-local "$repo" "$out/repo.git"
echo "repo.git: $(git -C "$out/repo.git" rev-list --count HEAD) commits, $(du -sh "$out/repo.git" | cut -f1)"

if [ ! -f "$out/lua-5.4.8.tar.gz" ]; then
    curl --proto '=https' --fail --location --retry 3 --silent --show-error -o "$out/lua-5.4.8.tar.gz" "$LUA_URL"
fi
echo "$LUA_SHA256  $out/lua-5.4.8.tar.gz" | sha256sum -c -

# Mixed data for the archive checks: source text, host binaries and
# incompressible bytes, generated the same way on every run.
[ "$data_mib" -gt 0 ] && python3 -I - "$out/data" "$data_mib" "$repo" <<'PY'
import os, random, sys
dest, mib, repo = sys.argv[1], int(sys.argv[2]), sys.argv[3]
os.makedirs(dest, exist_ok=True)
def files(root, exts):
    for d, dirs, names in os.walk(root):
        dirs[:] = sorted(x for x in dirs if not x.startswith('.') and not x.startswith('build'))
        for n in sorted(names):
            if n.endswith(exts):
                yield os.path.join(d, n)
text = b''.join(open(p, 'rb').read() for p in files(repo, ('.c', '.h', '.md', '.py', '.sh', '.ts')))
def readable(p):
    return os.path.isfile(p) and not os.path.islink(p) and os.access(p, os.R_OK)
binary = b''.join(open(p, 'rb').read() for p in [q for q in sorted(os.path.join('/usr/bin', n) for n in os.listdir('/usr/bin')) if readable(q)][:400])
chunk = 4 << 20
for i in range(mib // 4):
    kind = ('text', 'text', 'binary', 'random')[i % 4]
    if kind == 'random':
        data = random.Random(i).randbytes(chunk)
    else:
        src = text if kind == 'text' else binary
        off = (i * 7919 * 4096) % max(1, len(src) - chunk)
        data = (src[off:] + src)[:chunk]
    with open(os.path.join(dest, f'{i:03d}-{kind}.bin'), 'wb') as f:
        f.write(data)
print(f'data: {mib // 4} files, {mib} MiB')
PY

# glibc programs for the gcompat checks (AArch64 glibc host only).
if [ "$(uname -m)" = aarch64 ] && ldd --version 2>&1 | grep -qi 'gnu\|glibc'; then
    mkdir -p "$out/glibc/lib"
    cc -O2 -o "$out/glibc/hello-glibc" "$out/fixtures/hello.c"
    jq_bin="$(command -v jq)"
    cp "$jq_bin" "$out/glibc/jq"
    # Copy jq's libraries other than the C library itself.
    ldd "$jq_bin" | awk '$3 ~ /^\// { print $3 }' | while read -r lib; do
        case "$(basename "$lib")" in libc.so.*|ld-linux-*|libm.so.*) continue ;; esac
        cp -L "$lib" "$out/glibc/lib/"
    done
    echo "glibc: hello-glibc, jq with $(ls "$out/glibc/lib" | wc -l) libraries"
fi

if [ -n "${GH_TOKEN_FOR_CHECKS:-}" ]; then
    (umask 077; printf '%s' "$GH_TOKEN_FOR_CHECKS" > "$out/gh-token")
fi
