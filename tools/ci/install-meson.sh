#!/bin/sh
# Installs Meson from its official release (pinned, checksum-checked) for macOS CI
# jobs. Homebrew has no bottles for Intel macOS any more and builds Python from
# source there, which fails. Meson is pure Python and runs from its source tree.
# Ninja is taken from the runner image when present.
set -eu
version=1.12.1
sha256=ab0a6ca09f8ef70c564c8241fb5a23957886a0b53fb58412b5e07eaf07dba743
dest="${RUNNER_TEMP:?}/meson"
mkdir -p "$dest/bin"
curl -fsSL --proto '=https' -o "$dest/meson.tar.gz" \
  "https://github.com/mesonbuild/meson/releases/download/$version/meson-$version.tar.gz"
echo "$sha256  $dest/meson.tar.gz" | shasum -a 256 -c -
tar -C "$dest" -xzf "$dest/meson.tar.gz"
# Meson needs Python 3.10 or later; /usr/bin/python3 on macOS is older.
python=
for candidate in python3.14 python3.13 python3.12 python3.11 python3.10 python3; do
  p=$(command -v "$candidate" 2>/dev/null) || continue
  if "$p" -c 'import sys; sys.exit(sys.version_info < (3, 10))'; then python=$p; break; fi
done
[ -n "$python" ] || { echo "no Python 3.10 or later found" >&2; exit 1; }
printf '#!/bin/sh\nexec "%s" "%s" "$@"\n' "$python" "$dest/meson-$version/meson.py" > "$dest/bin/meson"
chmod +x "$dest/bin/meson"
echo "$dest/bin" >> "${GITHUB_PATH:?}"
command -v ninja >/dev/null 2>&1 || brew install ninja
"$dest/bin/meson" --version
ninja --version
