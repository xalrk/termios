# termios setup profile
# name: git-ssh
# summary: ed25519 SSH key, ssh-agent, verified host key, connection test and optional commit signing
# packages: git openssh-client-default openssh-keygen
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_SSH_KEY         key file                         ~/.ssh/id_ed25519
#   TERMIOS_SETUP_SSH_COMMENT     comment stored in the key        USER@termios
#   TERMIOS_SETUP_SSH_PASSPHRASE  ask (ssh-keygen prompts) or none ask
#   TERMIOS_SETUP_SSH_AGENT       start ssh-agent at login         yes
#   TERMIOS_SETUP_GIT_HOST        Git host to test                 github.com
#   TERMIOS_SETUP_GIT_SIGNING     sign commits with the key        no
#
# The passphrase is typed into ssh-keygen itself: it never passes through
# this script, an environment variable or shell history.

# Host key fingerprints published by GitHub (https://api.github.com/meta).
GITSSH_GITHUB_FPS="SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU SHA256:p2QAMXNIC1TJYWeIOttrVc98/R1BUFWu3/LiyKgUfQM SHA256:uNiVztksCsDhcc0u9e8BujQXVUpKZIDTMczCvj3tD2s"

gitssh_questions() {
    [ -n "${TS_GITSSH_ASKED-}" ] && return 0
    TS_GITSSH_ASKED=1
    ts_ask SSH_KEY "Key file" "$TS_HOME/.ssh/id_ed25519"
    ts_ask SSH_COMMENT "Key comment" "$TS_USER@termios"
    _pp=ask
    ts_interactive || _pp=none
    ts_ask SSH_PASSPHRASE "Passphrase: ask (typed into ssh-keygen) or none" "$_pp"
    case $TS_SSH_PASSPHRASE in ask|none) ;; *) ts_die "TERMIOS_SETUP_SSH_PASSPHRASE must be ask or none (the passphrase itself is never passed in)" ;; esac
    ts_yesno SSH_AGENT "Start ssh-agent at login and add the key on first use" yes
    ts_ask GIT_HOST "Git host to test the key with" "github.com"
    case $TS_GIT_HOST in *[!A-Za-z0-9.-]*|'') ts_die "invalid host name: $TS_GIT_HOST" ;; esac
    ts_yesno GIT_SIGNING "Sign commits and tags with this key" no
}

profile_plan() {
    gitssh_questions
    if [ -f "$TS_SSH_KEY" ]; then
        ts_info "keep the existing key $TS_SSH_KEY"
    else
        ts_info "create an ed25519 key $TS_SSH_KEY (passphrase: $TS_SSH_PASSPHRASE)"
    fi
    ts_info "add the host key of $TS_GIT_HOST to ~/.ssh/known_hosts after checking its fingerprint"
    [ "$TS_SSH_AGENT" = yes ] && ts_info "~/.profile block: one ssh-agent per user; ~/.ssh/config: AddKeysToAgent"
    [ "$TS_GIT_SIGNING" = yes ] && ts_info "git: sign commits and tags with the SSH key"
    ts_info "test: ssh -T git@$TS_GIT_HOST"
    return 0
}

gitssh_key() {
    _dir=$(dirname "$TS_SSH_KEY")
    if [ "$TS_DRY" = 0 ]; then
        ts_as_owner "$_dir/x" sh -c 'mkdir -p "$1" && chmod 700 "$1"' sh "$_dir"
    fi
    if [ -f "$TS_SSH_KEY" ]; then
        ts_info "using the existing key $TS_SSH_KEY"
    elif [ "$TS_SSH_PASSPHRASE" = none ]; then
        ts_user_do "$TS_SSH_KEY" ssh-keygen -q -t ed25519 -f "$TS_SSH_KEY" -C "$TS_SSH_COMMENT" -N '' || return 1
    else
        [ -t 0 ] || [ "$TS_DRY" = 1 ] || ts_die "ssh-keygen needs a terminal to ask for the passphrase (or set TERMIOS_SETUP_SSH_PASSPHRASE=none)"
        ts_user_do "$TS_SSH_KEY" ssh-keygen -t ed25519 -f "$TS_SSH_KEY" -C "$TS_SSH_COMMENT" || return 1
    fi
    [ "$TS_DRY" = 1 ] && return 0
    ts_as_owner "$TS_SSH_KEY" chmod 600 "$TS_SSH_KEY"
    ts_as_owner "$TS_SSH_KEY" chmod 644 "$TS_SSH_KEY.pub"
    ts_own "$_dir"
}

gitssh_known_host() {
    _kh=$TS_HOME/.ssh/known_hosts
    # Files in the home are read as their user (ts_as_owner), never by root
    # through a link the user put there.
    if [ -f "$_kh" ] && ts_as_owner "$_kh" ssh-keygen -F "$TS_GIT_HOST" -f "$_kh" >/dev/null 2>&1; then
        ts_info "$TS_GIT_HOST is already in $_kh"
        return 0
    fi
    [ "$TS_DRY" = 1 ] && { ts_info "would fetch and check the host key of $TS_GIT_HOST"; return 0; }
    _scan=$(ssh-keyscan -T 20 -t ed25519 "$TS_GIT_HOST" 2>/dev/null)
    [ -n "$_scan" ] || { ts_warn "could not fetch the host key of $TS_GIT_HOST"; return 1; }
    _fp=$(printf '%s\n' "$_scan" | ssh-keygen -l -f - | awk '{ print $2; exit }')
    if [ "$TS_GIT_HOST" = github.com ]; then
        case " $GITSSH_GITHUB_FPS " in
            *" $_fp "*) ts_info "github.com host key $_fp matches the published fingerprint" ;;
            *) ts_die "github.com offered host key $_fp, which is not a published GitHub fingerprint; not trusting it" ;;
        esac
    else
        ts_say "Host key of $TS_GIT_HOST: $_fp"
        ts_say "Compare it with the fingerprint the host publishes before accepting."
        ts_confirm "Trust this host key?" || { ts_warn "host key not trusted; skipping the connection test"; return 1; }
    fi
    printf '%s\n' "$_scan" | ts_as_owner "$_kh" sh -c 'cat >> "$1" && chmod 644 "$1"' sh "$_kh"
    ts_own "$_kh"
}

gitssh_agent() {
    [ "$TS_SSH_AGENT" = yes ] || return 0
    ts_block "$TS_HOME/.profile" ssh-agent <<'EOF'
# One ssh-agent per user, found again through a fixed socket path.
if [ -z "$SSH_AUTH_SOCK" ] && command -v ssh-agent >/dev/null 2>&1; then
    export SSH_AUTH_SOCK="$HOME/.ssh/agent.sock"
    ssh-add -l >/dev/null 2>&1
    if [ $? = 2 ]; then
        rm -f "$SSH_AUTH_SOCK"
        ssh-agent -a "$SSH_AUTH_SOCK" >/dev/null
    fi
fi
EOF
    ts_block "$TS_HOME/.ssh/config" defaults <<EOF
Host *
    AddKeysToAgent yes
    IdentityFile $TS_SSH_KEY
    ServerAliveInterval 30
EOF
    if [ "$TS_DRY" = 0 ]; then
        ts_as_owner "$TS_HOME/.ssh/config" chmod 600 "$TS_HOME/.ssh/config"
        ts_own "$TS_HOME/.profile" "$TS_HOME/.ssh/config"
    fi
}

gitssh_signing() {
    [ "$TS_GIT_SIGNING" = yes ] || return 0
    _cfg=$TS_HOME/.gitconfig
    _email=$(ts_as_owner "$_cfg" git config --file "$_cfg" user.email 2>/dev/null)
    ts_user_do "$_cfg" git config --file "$_cfg" gpg.format ssh
    ts_user_do "$_cfg" git config --file "$_cfg" user.signingkey "$TS_SSH_KEY.pub"
    ts_user_do "$_cfg" git config --file "$_cfg" commit.gpgsign true
    ts_user_do "$_cfg" git config --file "$_cfg" tag.gpgsign true
    if [ -n "$_email" ]; then
        _signers=$TS_HOME/.ssh/allowed_signers
        ts_user_do "$_cfg" git config --file "$_cfg" gpg.ssh.allowedSignersFile "$_signers"
        _pub=$(ts_as_owner "$TS_SSH_KEY.pub" cat "$TS_SSH_KEY.pub")
        if [ "$TS_DRY" = 0 ] && ! ts_as_owner "$_signers" grep -qF "$(printf '%s\n' "$_pub" | cut -d ' ' -f 2)" "$_signers" 2>/dev/null; then
            printf '%s namespaces="git" %s\n' "$_email" "$(printf '%s\n' "$_pub" | cut -d ' ' -f 1,2)" |
                ts_as_owner "$_signers" sh -c 'cat >> "$1"' sh "$_signers"
        fi
    else
        ts_warn "git user.email is not set; set it and rerun to let git verify your own signatures"
    fi
    [ "$TS_DRY" = 1 ] || ts_own "$_cfg" "$TS_HOME/.ssh"
}

gitssh_test_connection() {
    [ "$TS_DRY" = 1 ] && { ts_info "would run: ssh -T git@$TS_GIT_HOST"; return 0; }
    _opts="-o ConnectTimeout=20 -o StrictHostKeyChecking=yes -i $TS_SSH_KEY"
    [ "$TS_SSH_PASSPHRASE" = none ] && _opts="$_opts -o BatchMode=yes"
    # shellcheck disable=SC2086
    _out=$(ts_as_owner "$TS_SSH_KEY" env HOME="$TS_HOME" ssh -T $_opts "git@$TS_GIT_HOST" 2>&1)
    case $_out in
        *"successfully authenticated"*|*"Welcome to"*|*"Hi "*)
            ts_info "connected to $TS_GIT_HOST: $(printf '%s' "$_out" | head -n 1)" ;;
        *"Permission denied"*)
            ts_info "$TS_GIT_HOST answered, but does not know this key yet. Add the public key below to your account"
            [ "$TS_GIT_HOST" = github.com ] && ts_info "(https://github.com/settings/ssh/new), then test with: ssh -T git@github.com" ;;
        *)
            ts_warn "ssh to $TS_GIT_HOST failed: $(printf '%s' "$_out" | tail -n 1)"
            return 1 ;;
    esac
}

profile_apply() {
    gitssh_questions
    gitssh_key || return 1
    gitssh_agent
    gitssh_known_host && gitssh_test_connection
    gitssh_signing
    if [ "$TS_DRY" = 0 ]; then
        ts_say ""
        ts_say "Public key ($TS_SSH_KEY.pub):"
        # As the key's user, and only a regular file (a FIFO there would
        # hold up the session start).
        if [ -f "$TS_SSH_KEY.pub" ] && [ ! -L "$TS_SSH_KEY.pub" ]; then
            ts_as_owner "$TS_SSH_KEY.pub" cat "$TS_SSH_KEY.pub"
        else
            ts_warn "$TS_SSH_KEY.pub is not a regular file"
        fi
    fi
    return 0
}

profile_check() {
    ts_packages_present || return 1
    _key=${TERMIOS_SETUP_SSH_KEY:-$TS_HOME/.ssh/id_ed25519}
    [ -f "$_key" ] && [ -f "$_key.pub" ]
}

profile_test() {
    _key=${TERMIOS_SETUP_SSH_KEY:-$TS_HOME/.ssh/id_ed25519}
    [ "$(stat -c %a "$_key")" = 600 ] || { ts_warn "$_key is not mode 600"; return 1; }
    ssh-keygen -l -f "$_key.pub" || return 1
    # Start a private agent, load the key when it has no passphrase, list it.
    _sock=$(mktemp -u)
    _agent=$(ssh-agent -s -a "$_sock") || { ts_warn "ssh-agent did not start"; return 1; }
    _pid=$(printf '%s\n' "$_agent" | sed -n 's/^SSH_AGENT_PID=\([0-9]*\);.*/\1/p')
    _rc=0
    if ssh-keygen -y -P '' -f "$_key" >/dev/null 2>&1; then
        SSH_AUTH_SOCK=$_sock ssh-add -q "$_key" </dev/null && SSH_AUTH_SOCK=$_sock ssh-add -l || _rc=1
    else
        SSH_AUTH_SOCK=$_sock ssh-add -l >/dev/null 2>&1
        [ $? = 1 ] || _rc=1
    fi
    [ -n "$_pid" ] && kill "$_pid" 2>/dev/null
    rm -f "$_sock"
    return $_rc
}
