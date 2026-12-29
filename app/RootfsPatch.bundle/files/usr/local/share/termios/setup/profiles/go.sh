# termios setup profile
# name: go
# summary: Go toolchain from Alpine; toolchain downloads off
# packages: go
#
# The runtime sets GODEBUG=asyncpreemptoff=1 and GOMAXPROCS=2 for every
# program unless they are already set (see docs/LIMITATIONS.md).
# GOTOOLCHAIN=local stops the go command from downloading another toolchain
# when a module asks for a newer Go.

profile_plan() {
    ts_info "~/.profile block: GOTOOLCHAIN=local, ~/go/bin on PATH"
}

profile_apply() {
    ts_block "$TS_HOME/.profile" go <<'EOF'
export GOTOOLCHAIN=local
case ":$PATH:" in *":$HOME/go/bin:"*) ;; *) PATH="$PATH:$HOME/go/bin" ;; esac
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile"
}

profile_test() {
    go version || return 1
    _d=$(mktemp -d) || return 1
    printf 'module example.com/hello\n\ngo 1.22\n' > "$_d/go.mod"
    printf 'package main\n\nimport "fmt"\n\nfunc main() { fmt.Println("hello from Go") }\n' > "$_d/main.go"
    (cd "$_d" && GOTOOLCHAIN=local GOFLAGS=-mod=mod go run .)
    _rc=$?
    rm -rf "$_d"
    return $_rc
}
