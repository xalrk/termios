# termios setup profile
# name: net-tools
# summary: drill, mtr, nmap, socat and websocat
# packages: drill mtr nmap socat
# optional: websocat
#
# mtr and some nmap scans need raw sockets, which an iOS app cannot open.

profile_plan() {
    ts_info "also install websocat when the repositories offer it"
}

profile_apply() {
    ts_apk_add_optional websocat
}

profile_test() {
    drill -Q dl-cdn.alpinelinux.org A | head -n 1 || return 1
    socat -V | head -n 2 || return 1
    nmap --version | head -n 1 || return 1
    mtr --version || return 1
    if ts_have websocat; then websocat --version || return 1; fi
    return 0
}
