# termios setup profile
# name: github-cli
# summary: GitHub CLI (gh); browser sign-in opens through termios open or xdg-open
# packages: github-cli git
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_GH_LOGIN     sign in now (device flow)   yes on a terminal, no otherwise
#   TERMIOS_SETUP_GH_PROTOCOL  git protocol: https or ssh  https
#
# gh keeps its token in ~/.config/gh/hosts.yml (mode 600) because the guest
# has no keyring. The token is never printed by this profile.

ghcli_questions() {
    [ -n "${TS_GHCLI_ASKED-}" ] && return 0
    TS_GHCLI_ASKED=1
    _login=no
    ts_interactive && _login=yes
    ts_yesno GH_LOGIN "Sign in to GitHub now" "$_login"
    ts_ask GH_PROTOCOL "Git protocol for gh: https or ssh" "https"
    case $TS_GH_PROTOCOL in https|ssh) ;; *) ts_die "TERMIOS_SETUP_GH_PROTOCOL must be https or ssh" ;; esac
}

ghcli_browser() {
    for _b in /usr/local/bin/termios-open /usr/bin/xdg-open /usr/local/bin/xdg-open; do
        [ -x "$_b" ] && { printf '%s\n' "$_b"; return 0; }
    done
    return 1
}

profile_plan() {
    ghcli_questions
    if _b=$(ghcli_browser); then
        ts_info "gh opens sign-in pages with $_b"
    else
        ts_info "no URL opener found; gh prints the sign-in URL and a one-time code to open on any device"
    fi
    [ "$TS_GH_LOGIN" = yes ] && ts_info "sign in with gh auth login --web (git protocol: $TS_GH_PROTOCOL)"
    return 0
}

ghcli_gh() { ts_as_owner "$TS_HOME/.config/gh" env HOME="$TS_HOME" gh "$@"; }

profile_apply() {
    ghcli_questions
    if _b=$(ghcli_browser); then
        ts_user_do "$TS_HOME/.config/gh" env HOME="$TS_HOME" gh config set browser "$_b"
    fi
    if [ "$TS_GH_LOGIN" = yes ] && [ "$TS_DRY" = 0 ]; then
        if ghcli_gh auth status --hostname github.com >/dev/null 2>&1; then
            ts_info "already signed in to github.com"
        else
            ts_say "gh shows a one-time code; enter it on the page that opens."
            ghcli_gh auth login --hostname github.com --git-protocol "$TS_GH_PROTOCOL" --web ||
                ts_warn "sign-in did not finish; run later: gh auth login --web"
        fi
        if [ "$TS_GH_PROTOCOL" = https ] && ghcli_gh auth status --hostname github.com >/dev/null 2>&1; then
            ts_user_do "$TS_HOME/.config/gh" env HOME="$TS_HOME" gh auth setup-git --hostname github.com
        fi
    elif [ "$TS_GH_LOGIN" != yes ]; then
        ts_info "sign in later with: gh auth login --web"
    fi
    if [ "$TS_DRY" = 0 ] && [ -d "$TS_HOME/.config/gh" ]; then
        ts_as_owner "$TS_HOME/.config/gh" sh -c 'chmod 700 "$1" && { [ ! -f "$1/hosts.yml" ] || chmod 600 "$1/hosts.yml"; }' sh "$TS_HOME/.config/gh"
        ts_own "$TS_HOME/.config/gh"
        [ -f "$TS_HOME/.gitconfig" ] && ts_own "$TS_HOME/.gitconfig"
    fi
    return 0
}

profile_test() {
    gh --version || return 1
    if gh auth status --hostname github.com >/dev/null 2>&1; then
        ts_info "signed in to github.com"
    else
        ts_info "not signed in (gh auth login --web)"
    fi
    return 0
}
