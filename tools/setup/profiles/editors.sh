# termios-setup profile
# name: editors
# summary: Neovim, Helix or micro
# optional: neovim helix micro
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_EDITORS  any of neovim, helix, micro   neovim

editors_questions() {
    [ -n "${TS_ED_ASKED-}" ] && return 0
    TS_ED_ASKED=1
    ts_ask EDITORS "Editors to install (neovim, helix, micro)" "neovim"
    for _e in $TS_EDITORS; do
        case $_e in neovim|helix|micro) ;; *) ts_die "unknown editor: $_e" ;; esac
    done
}

editors_cmd() {
    case $1 in neovim) echo nvim ;; helix) echo hx ;; *) echo "$1" ;; esac
}

profile_plan() {
    editors_questions
    ts_info "install: $TS_EDITORS"
}

profile_apply() {
    editors_questions
    # shellcheck disable=SC2086
    ts_apk_add $TS_EDITORS
}

profile_check() {
    for _e in ${TERMIOS_SETUP_EDITORS:-neovim}; do
        ts_pkg_installed "$_e" || return 1
    done
}

profile_test() {
    _rc=0
    if ts_have nvim; then nvim --headless '+lua io.write("nvim ok\n")' +qa || _rc=1; fi
    if ts_have hx; then hx --version || _rc=1; fi
    if ts_have micro; then micro -version | head -n 1 || _rc=1; fi
    return $_rc
}
