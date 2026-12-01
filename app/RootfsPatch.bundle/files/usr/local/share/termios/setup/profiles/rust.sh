# termios setup profile
# name: rust
# summary: Rust compiler and Cargo from Alpine (musl host toolchain)
# packages: rust cargo build-base
#
# rustup's default downloads target glibc hosts; Alpine's rust and cargo
# packages are built for musl and updated with the release.

profile_plan() {
    ts_info "~/.profile block: ~/.cargo/bin on PATH"
}

profile_apply() {
    ts_block "$TS_HOME/.profile" rust <<'EOF'
case ":$PATH:" in *":$HOME/.cargo/bin:"*) ;; *) PATH="$PATH:$HOME/.cargo/bin" ;; esac
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile"
}

profile_test() {
    rustc --version || return 1
    cargo --version || return 1
    _d=$(mktemp -d) || return 1
    (cd "$_d" && cargo new --quiet --vcs none hello && cd hello && cargo run --quiet --offline)
    _rc=$?
    rm -rf "$_d"
    return $_rc
}
