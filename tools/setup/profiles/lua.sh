# termios-setup profile
# name: lua
# summary: Lua 5.4 and LuaRocks
# packages: lua5.4 luarocks5.4

profile_plan() {
    ts_info "~/.shrc block: aliases lua and luarocks for the 5.4 commands"
}

profile_apply() {
    ts_block "$TS_HOME/.shrc" lua <<'EOF'
alias lua=lua5.4 luarocks=luarocks-5.4
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.shrc"
}

profile_test() {
    lua5.4 -e 'print(_VERSION, string.format("%d", 6 * 7))' || return 1
    luarocks-5.4 --version | head -n 1 || return 1
}
