# termios setup profile
# name: glibc-compat
# summary: gcompat, a glibc loader and symbol shim on musl, for prebuilt glibc programs
# packages: gcompat libgcc libstdc++
#
# gcompat installs /lib/ld-linux-aarch64.so.1 and maps common glibc symbols
# to musl. Small programs built against glibc can start; programs that use
# glibc-only interfaces or check glibc versions fail. Prefer musl builds.

profile_plan() {
    ts_info "installs the glibc loader name /lib/ld-linux-aarch64.so.1 backed by musl"
}

profile_test() {
    [ -e /lib/ld-linux-aarch64.so.1 ] || { ts_warn "/lib/ld-linux-aarch64.so.1 is missing"; return 1; }
    ls -l /lib/ld-linux-aarch64.so.1
}
