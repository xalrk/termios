# termios-setup profile
# name: bun
# summary: Bun, musl AArch64 build from the oven-sh/bun release, version and SHA-256 pinned
# packages: libgcc libstdc++ ca-certificates unzip
#
# Alpine does not package Bun. This profile downloads the release archive
# that scripts/package-bun-rootfs.py pins for the app's root filesystem,
# checks its SHA-256 and installs the binary as /usr/local/bin/bun.
# The runtime sets JSC_numberOfGCMarkers=1 and JSC_useConcurrentGC=0 (and the
# BUN_JSC_ forms) for every program, which keeps Bun's garbage collector serial.

BUN_VERSION=1.4.4
BUN_ARCHIVE=bun-linux-aarch64-musl.zip
BUN_SHA256=57f01b02ac7113c61c935f28f38c2eab849e3c970dab21f8b640a87b1ef65009
BUN_URL=https://github.com/oven-sh/bun/releases/download/bun-v$BUN_VERSION/$BUN_ARCHIVE

bun_installed_version() {
    [ -x /usr/local/bin/bun ] && /usr/local/bin/bun --version 2>/dev/null
}

profile_plan() {
    if [ "$(bun_installed_version)" = "$BUN_VERSION" ]; then
        ts_info "Bun $BUN_VERSION is already installed"
        return 0
    fi
    ts_info "download $BUN_URL"
    ts_info "expected SHA-256 $BUN_SHA256"
    ts_info "install /usr/local/bin/bun and /usr/local/bin/bunx"
}

profile_apply() {
    if [ "$(bun_installed_version)" = "$BUN_VERSION" ]; then
        ts_info "Bun $BUN_VERSION is already installed"
        return 0
    fi
    if [ "$TS_DRY" = 1 ]; then
        ts_fetch "$BUN_URL" /dev/null "$BUN_SHA256"
        ts_info "would install /usr/local/bin/bun"
        return 0
    fi
    _tmp=$(mktemp -d) || return 1
    if ! ts_fetch "$BUN_URL" "$_tmp/$BUN_ARCHIVE" "$BUN_SHA256"; then
        rm -rf "$_tmp"
        return 1
    fi
    unzip -q "$_tmp/$BUN_ARCHIVE" -d "$_tmp" || { rm -rf "$_tmp"; return 1; }
    install -m 0755 "$_tmp/bun-linux-aarch64-musl/bun" /usr/local/bin/bun.new &&
        mv /usr/local/bin/bun.new /usr/local/bin/bun &&
        ln -sf bun /usr/local/bin/bunx
    _rc=$?
    rm -rf "$_tmp"
    [ "$_rc" = 0 ] && ts_info "installed Bun $(/usr/local/bin/bun --version)"
    return $_rc
}

profile_check() {
    ts_packages_present && [ "$(bun_installed_version)" = "$BUN_VERSION" ]
}

profile_test() {
    /usr/local/bin/bun --version || return 1
    /usr/local/bin/bun -e 'console.log("bun", Bun.version, 6 * 7)' || return 1
}
