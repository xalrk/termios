# termios setup profile
# name: node
# summary: Node.js LTS and npm from Alpine; pnpm and yarn optional
# packages: nodejs npm
# optional: pnpm yarn
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_NODE_EXTRA  package managers to add: pnpm, yarn, both or none   none
#
# The runtime starts every program named node with --jitless, --no-lazy and
# --max-old-space-size=512 (kernel/exec.c). V8 then runs JavaScript in its
# interpreter only and has no WebAssembly; set ISH_NODE_NO_ARG_INJECTION=1 in
# the environment to start node without these flags.

node_questions() {
    [ -n "${TS_NODE_ASKED-}" ] && return 0
    TS_NODE_ASKED=1
    ts_ask NODE_EXTRA "Package managers to add: pnpm, yarn, both or none" "none"
    case $TS_NODE_EXTRA in
        none|'') TS_NODE_EXTRA= ;;
        both) TS_NODE_EXTRA="pnpm yarn" ;;
        pnpm|yarn|"pnpm yarn"|"yarn pnpm") ;;
        *) ts_die "TERMIOS_SETUP_NODE_EXTRA must be pnpm, yarn, both or none" ;;
    esac
}

profile_plan() {
    node_questions
    ts_info "~/.npmrc: global packages go to ~/.local (no root needed); no audit, funding, progress or update requests; cached packages first"
    if [ -n "$TS_NODE_EXTRA" ]; then
        if ts_have corepack; then
            ts_info "enable through corepack: $TS_NODE_EXTRA"
        else
            ts_info "install from Alpine (this nodejs package has no corepack): $TS_NODE_EXTRA"
        fi
    fi
    ts_info "note: node runs with --jitless --no-lazy --max-old-space-size=512 added by the runtime"
    return 0
}

profile_apply() {
    node_questions
    ts_block "$TS_HOME/.npmrc" npm <<EOF
prefix=$TS_HOME/.local
fund=false
audit=false
progress=false
update-notifier=false
prefer-offline=true
EOF
    [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.npmrc"
    for _pm in $TS_NODE_EXTRA; do
        if ts_have "$_pm"; then
            ts_info "$_pm is already available"
        elif ts_have corepack; then
            ts_do corepack enable "$_pm" || return 1
        else
            ts_apk_add_optional "$_pm"
        fi
    done
    return 0
}

profile_test() {
    node -e 'const f = process.execArgv.filter((a) => a.startsWith("--")); console.log("node", process.version, "flags:", f.join(" ") || "(none)", "WebAssembly:", typeof WebAssembly)' || return 1
    npm --version || return 1
    for _pm in pnpm yarn; do
        ts_have "$_pm" && { "$_pm" --version || return 1; }
    done
    return 0
}
