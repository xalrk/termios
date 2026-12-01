#!/usr/bin/env bash
# Create a view of a build directory whose `ish` drops the "GUEST_SHUTDOWN: "
# lines the emulator prints to stderr when the guest's init exits. Several
# exact-output tests compare emulator output with a native run byte for byte,
# so this line alone fails them; running a target a second time with
# RELEASE_BUILD_DIR pointing at this view shows whether anything else differs.
#
# Every other entry is a symlink to the real build directory, so scripts that
# link test programs against the build's archives keep working.
#
# Usage: filtered-build.sh BUILD_DIR VIEW_DIR
set -euo pipefail

build="$(realpath "${1:?usage: filtered-build.sh BUILD_DIR VIEW_DIR}")"
view="${2:?usage: filtered-build.sh BUILD_DIR VIEW_DIR}"
rm -rf "$view"
mkdir -p "$view"
for entry in "$build"/* "$build"/.[!.]*; do
    [ -e "$entry" ] || continue
    [ "$(basename "$entry")" = ish ] && continue
    ln -s "$entry" "$view/$(basename "$entry")"
done
cat >"$view/ish" <<EOF
#!/usr/bin/env bash
# Runs $build/ish without its GUEST_SHUTDOWN stderr lines.
"$build/ish" "\$@" 2> >(grep --line-buffered -v '^GUEST_SHUTDOWN: ' >&2)
rc=\$?
wait \$! 2>/dev/null
exit \$rc
EOF
chmod +x "$view/ish"
