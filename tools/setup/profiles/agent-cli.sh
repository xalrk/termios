# termios setup profile
# name: agent-cli
# summary: what AI coding-agent command-line tools expect: GNU tools, bash, ripgrep, Git, tmux, TLS roots, C++ runtime
# packages: bash coreutils findutils grep sed diffutils patch file procps-ng git ripgrep less openssh-client-default ca-certificates curl libgcc libstdc++ tmux ncurses inotify-tools
#
# Installs no agent itself. Agent tools run shell commands, search the tree
# with ripgrep, call git, read the terminal in raw mode and often ship as
# Node.js packages or native binaries that need libgcc and libstdc++.
# termios setup doctor agent checks the rest of what they rely on.

profile_plan() {
    ts_info "GNU coreutils, findutils, grep, sed, diffutils and procps in place of the BusyBox versions"
    ts_info "check afterwards: termios setup doctor agent"
}

profile_apply() {
    ts_info "run termios setup doctor agent to check the terminal, network, storage and file watching"
}

profile_test() {
    for _c in bash git rg less ssh curl tmux tput inotifywait diff patch ps file; do
        ts_have "$_c" || { ts_warn "$_c not found"; return 1; }
    done
    bash -c 'echo "bash $BASH_VERSION"' || return 1
    ls --version | head -n 1 || return 1
}
