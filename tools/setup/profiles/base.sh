# termios setup profile
# name: base
# summary: repositories, shell, prompt, git, editors and everyday command-line tools
# packages: ca-certificates curl git less openssh-client-default tzdata musl-locales ripgrep fd jq xz zstd ncurses-terminfo-base
# optional: bash zsh nano vim tmux mandoc man-pages mandoc-apropos doas
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_MIRROR     package mirror           https://dl-cdn.alpinelinux.org/alpine
#   TERMIOS_SETUP_SHELL      ash, bash or zsh         ash
#   TERMIOS_SETUP_EDITOR     nano, vim or both        nano
#   TERMIOS_SETUP_TMUX       install tmux             yes
#   TERMIOS_SETUP_MAN        install man pages        no
#   TERMIOS_SETUP_TZ         time zone (Area/City)    current zone, else UTC
#   TERMIOS_SETUP_ADD_USER   extra non-root user      (none)
#   TERMIOS_SETUP_GIT_NAME   git user.name            (asked, never guessed)
#   TERMIOS_SETUP_GIT_EMAIL  git user.email           (asked, never guessed)

base_release() {
    _v=$(cut -d. -f1,2 /etc/alpine-release 2>/dev/null)
    case $_v in
        [0-9]*.[0-9]*) printf 'v%s\n' "$_v" ;;
        *) printf 'edge\n' ;;
    esac
}

# The shell offered: bash or zsh where the user has it already, or root, whose
# shell an earlier run set; else ash. Enter then changes nothing.
base_current_shell() {
    for _u in "$TS_USER" root; do
        case $(ts_passwd_field "$_u" 7) in
            */bash) echo bash; return ;;
            */zsh) echo zsh; return ;;
        esac
    done
    echo ash
}

base_questions() {
    [ -n "${TS_BASE_ASKED-}" ] && return 0
    TS_BASE_ASKED=1
    ts_ask MIRROR "Package mirror" "https://dl-cdn.alpinelinux.org/alpine"
    TS_MIRROR=${TS_MIRROR%/}
    case $TS_MIRROR in https://*) ;; *) ts_die "the mirror must be an https:// URL" ;; esac
    ts_ask SHELL "Login shell: ash, bash or zsh" "$(base_current_shell)"
    case $TS_SHELL in ash|bash|zsh) ;; *) ts_die "unknown shell: $TS_SHELL" ;; esac
    ts_ask EDITOR "Editor: nano, vim or both" "nano"
    case $TS_EDITOR in nano|vim|both) ;; *) ts_die "unknown editor: $TS_EDITOR" ;; esac
    ts_yesno TMUX "Install tmux" yes
    ts_yesno MAN "Install man pages (about 10 MB)" no
    _zone=UTC
    if [ -L /etc/localtime ]; then
        _zone=$(readlink /etc/localtime | sed 's|.*/zoneinfo/||')
    elif [ -s /etc/timezone ]; then
        _zone=$(cat /etc/timezone)
    fi
    ts_ask TZ "Time zone, such as Europe/Berlin or America/New_York" "$_zone"
    case $TS_TZ in *..*|/*) ts_die "invalid time zone: $TS_TZ" ;; esac
    ts_ask ADD_USER "Name of a non-root user to create (empty for none)" ""
    case $TS_ADD_USER in
        '') ;;
        root) TS_ADD_USER= ;;
        *[!a-z0-9_-]*|-*) ts_die "invalid user name: $TS_ADD_USER" ;;
    esac
    _cur_name=$(ts_as_owner "$TS_HOME/.gitconfig" git config --file "$TS_HOME/.gitconfig" user.name 2>/dev/null)
    _cur_email=$(ts_as_owner "$TS_HOME/.gitconfig" git config --file "$TS_HOME/.gitconfig" user.email 2>/dev/null)
    ts_ask GIT_NAME "Name for git commits (empty to skip)" "$_cur_name"
    ts_ask GIT_EMAIL "Email for git commits (empty to skip)" "$_cur_email"
}

base_packages() {
    _list=
    case $TS_SHELL in bash|zsh) _list="$_list $TS_SHELL" ;; esac
    case $TS_EDITOR in nano) _list="$_list nano" ;; vim) _list="$_list vim" ;; both) _list="$_list nano vim" ;; esac
    [ "$TS_TMUX" = yes ] && _list="$_list tmux"
    [ "$TS_MAN" = yes ] && _list="$_list mandoc man-pages mandoc-apropos"
    [ -n "$TS_ADD_USER" ] && _list="$_list doas"
    printf '%s\n' "$_list"
}

base_repo_lines() {
    _rel=$(base_release)
    printf '%s/%s/main\n%s/%s/community\n' "$TS_MIRROR" "$_rel" "$TS_MIRROR" "$_rel"
}

profile_plan() {
    base_questions
    ts_info "package repositories ($(base_release), HTTPS): $TS_MIRROR"
    ts_info "extra packages:$(base_packages)"
    ts_info "login shell: $TS_SHELL; editor: $TS_EDITOR; time zone: $TS_TZ"
    ts_info "~/.profile and ~/.shrc blocks: TERM, COLORTERM, UTF-8, PATH, prompt, aliases"
    if [ -n "$TS_GIT_NAME$TS_GIT_EMAIL" ]; then
        ts_info "git identity: ${TS_GIT_NAME:-?} <${TS_GIT_EMAIL:-?}>"
    else
        ts_info "git identity: not set (answer the questions, or set TERMIOS_SETUP_GIT_NAME and TERMIOS_SETUP_GIT_EMAIL)"
    fi
    [ -n "$TS_ADD_USER" ] && ts_info "create user $TS_ADD_USER (wheel group, doas)"
    return 0
}

base_repositories() {
    _want=$(base_repo_lines)
    # Keep tagged repositories (lines starting with @) the user added.
    _tagged=$(grep '^@' /etc/apk/repositories 2>/dev/null)
    _new=$(printf '%s\n%s\n' "$_want" "$_tagged" | sed '/^$/d')
    _cur=$(grep -v '^[[:space:]]*#' /etc/apk/repositories 2>/dev/null | sed '/^[[:space:]]*$/d')
    if [ "$_cur" = "$_new" ]; then
        ts_info "repositories unchanged"
        return 0
    fi
    if [ "$TS_DRY" = 1 ]; then
        ts_info "would write /etc/apk/repositories:"
        printf '%s\n' "$_new" | sed 's/^/    /'
        return 0
    fi
    [ -f /etc/apk/repositories ] && cp /etc/apk/repositories /etc/apk/repositories.termios-setup.bak
    printf '%s\n' "$_new" > /etc/apk/repositories.new && mv -f /etc/apk/repositories.new /etc/apk/repositories || return 1
    ts_info "wrote /etc/apk/repositories (previous list saved as repositories.termios-setup.bak)"
    rm -f /var/cache/apk/APKINDEX.*.tar.gz 2>/dev/null
    TS_UPDATED=0
}

base_timezone() {
    if [ "$TS_DRY" = 0 ] && [ ! -f "/usr/share/zoneinfo/$TS_TZ" ]; then
        ts_warn "unknown time zone $TS_TZ; keeping the current one (see /usr/share/zoneinfo)"
        return 0
    fi
    if [ "$(readlink /etc/localtime 2>/dev/null)" = "/usr/share/zoneinfo/$TS_TZ" ]; then
        ts_info "time zone unchanged: $TS_TZ"
        return 0
    fi
    ts_do ln -sf "/usr/share/zoneinfo/$TS_TZ" /etc/localtime
    [ "$TS_DRY" = 1 ] || printf '%s\n' "$TS_TZ" > /etc/timezone
}

base_shell_path() {
    case $TS_SHELL in
        bash) printf '/bin/bash\n' ;;
        zsh) printf '/bin/zsh\n' ;;
        *) printf '/bin/ash\n' ;;
    esac
}

base_set_shell() {
    _user=$1
    _path=$(base_shell_path)
    _cur=$(ts_passwd_field "$_user" 7)
    [ "$_cur" = "$_path" ] && return 0
    # /bin/sh is busybox ash as well.
    [ "$_path" = /bin/ash ] && [ "$_cur" = /bin/sh ] && return 0
    if [ "$TS_DRY" = 1 ]; then
        ts_info "would set the login shell of $_user to $_path"
        return 0
    fi
    grep -qx "$_path" /etc/shells 2>/dev/null || printf '%s\n' "$_path" >> /etc/shells
    # Renamed into place: writing into /etc/passwd itself would leave it empty
    # when the app is ended at that instant.
    awk -F: -v OFS=: -v u="$_user" -v s="$_path" '$1 == u { $7 = s } { print }' /etc/passwd > /etc/passwd.termios-setup &&
        chmod 644 /etc/passwd.termios-setup && mv -f /etc/passwd.termios-setup /etc/passwd || return 1
    ts_info "login shell of $_user: $_path"
}

base_user() {
    _u=$TS_ADD_USER
    [ -n "$_u" ] || return 0
    if [ -z "$(ts_passwd_field "$_u" 1)" ]; then
        ts_do adduser -D -s "$(base_shell_path)" "$_u" || return 1
    else
        ts_info "user $_u exists"
    fi
    if ! id -nG "$_u" 2>/dev/null | tr ' ' '\n' | grep -qx wheel; then
        ts_do addgroup "$_u" wheel
    fi
    # No doas rule: sudo asks on the device, and the password makes a member
    # of wheel root only while "Administrator commands" is Off in Termios,
    # which writes and removes that rule itself (/etc/doas.d/termios.conf).
    if [ "$TS_DRY" = 0 ] && ts_interactive; then
        ts_say "Set a password for $_u (login asks for it):"
        passwd "$_u" || ts_warn "no password set; set one with: passwd $_u"
    elif [ "$TS_DRY" = 0 ]; then
        ts_warn "$_u has no password; set one with: passwd $_u"
    fi
}

base_dotfiles() {
    _home=$1 _owner=$2
    _editor=nano
    [ "$TS_EDITOR" = vim ] && _editor='vi'
    ts_block "$_home/.profile" env <<EOF
# Login environment. The Termios terminal understands xterm-256color.
export TERM="\${TERM:-xterm-256color}"
[ "\$TERM" = dumb ] || export COLORTERM="\${COLORTERM:-truecolor}"
export LANG="\${LANG:-C.UTF-8}" CHARSET=UTF-8
export EDITOR=$_editor VISUAL=$_editor PAGER=less LESS=-FRX
# zstd on every CPU: 256 MiB took 40 s with one thread, 6 s with four (setup-tests).
export ZSTD_NBTHREADS=0
# The system's programs first (sudo among them), then the user's own.
case ":\$PATH:" in *":/usr/local/bin:"*) ;; *) PATH="/usr/local/bin:\$PATH" ;; esac
case ":\$PATH:" in *":\$HOME/.local/bin:"*) ;; *) PATH="\$PATH:\$HOME/.local/bin" ;; esac
export PATH
# Interactive settings: ash reads \$ENV, bash reads ~/.bashrc.
export ENV="\$HOME/.shrc"
if [ -n "\$BASH_VERSION" ] && [ -r "\$HOME/.bashrc" ]; then . "\$HOME/.bashrc"; fi
EOF
    ts_block "$_home/.shrc" interactive <<'EOF'
# Interactive shells only.
case $- in *i*) ;; *) return 0 ;; esac
alias ll='ls -lh' la='ls -lAh' l='ls -CF' ..='cd ..'
alias gs='git status -sb' gl='git log --oneline --graph -20' gd='git diff'
# A bare prompt, so commands keep the whole width and height of a phone
# screen: $ for a user, # for root. pwd shows the directory.
if [ -n "$ZSH_VERSION" ]; then
    PROMPT='%# '
else
    PS1='\$ '
fi
# Tells the Termios terminal the folder, and where prompts and output start.
# After the prompt above; a prompt set further down is left as it is.
if [ -r /usr/local/share/termios/setup/shell-integration.sh ]; then
    . /usr/local/share/termios/setup/shell-integration.sh
fi
EOF
    if [ "$TS_SHELL" = bash ]; then
        ts_block "$_home/.bashrc" interactive <<'EOF'
[ -r "$HOME/.shrc" ] && . "$HOME/.shrc"
EOF
    fi
    if [ "$TS_SHELL" = zsh ]; then
        ts_block "$_home/.zprofile" env <<'EOF'
emulate sh -c '. "$HOME/.profile"'
EOF
        ts_block "$_home/.zshrc" interactive <<'EOF'
[ -r "$HOME/.shrc" ] && emulate sh -c '. "$HOME/.shrc"'
PROMPT=$'%~\n%# '
EOF
    fi
    if [ "$TS_TMUX" = yes ]; then
        ts_write_new "$_home/.tmux.conf" 0644 <<'EOF'
# Written by termios setup; edit freely (it is not rewritten).
set -g mouse on
set -g escape-time 10
set -g history-limit 5000
set -g default-terminal "tmux-256color"
set -g status-right "%H:%M"
EOF
    fi
    # The files above were written by their user (ts_block); this gives
    # ones left by older versions, written by root, to the user. Never
    # through a link.
    if [ "$TS_DRY" = 0 ] && [ "$_owner" != root ]; then
        for _f in .profile .shrc .bashrc .zprofile .zshrc .tmux.conf; do
            [ -f "$_home/$_f" ] && [ ! -L "$_home/$_f" ] && chown -h "$_owner:$(id -gn "$_owner")" "$_home/$_f"
        done
    fi
    return 0
}

base_gitset() {
    if [ -z "$(ts_as_owner "$1" git config --file "$1" "$2" 2>/dev/null)" ]; then
        ts_user_do "$1" git config --file "$1" "$2" "$3"
    fi
}

base_git() {
    _cfg=$1/.gitconfig _owner=$2
    # git config follows a link: a .gitconfig that is one is left alone.
    if [ -L "$_cfg" ]; then
        ts_warn "$_cfg is a link; git settings not written"
        return 0
    fi
    # A run that was cut off can leave git's lock on the file, and every
    # later setting would fail. git holds it for an instant only.
    if [ "$TS_DRY" = 0 ] && [ -e "$_cfg.lock" ]; then
        sleep 2
        ts_as_owner "$_cfg" rm -f "$_cfg.lock"
    fi
    [ -n "$TS_GIT_NAME" ] && ts_user_do "$_cfg" git config --file "$_cfg" user.name "$TS_GIT_NAME"
    [ -n "$TS_GIT_EMAIL" ] && ts_user_do "$_cfg" git config --file "$_cfg" user.email "$TS_GIT_EMAIL"
    _editor=nano
    [ "$TS_EDITOR" = vim ] && _editor=vim
    base_gitset "$_cfg" init.defaultBranch main
    base_gitset "$_cfg" pull.rebase false
    base_gitset "$_cfg" fetch.prune true
    base_gitset "$_cfg" core.editor "$_editor"
    # Index version 4 and the untracked cache: fewer bytes and stat calls per
    # git status (setup-tests: 3 x git status 0.40 s -> 0.30 s in the guest).
    base_gitset "$_cfg" feature.manyFiles true
    if [ "$TS_DRY" = 0 ] && [ "$_owner" != root ] && [ -f "$_cfg" ] && [ ! -L "$_cfg" ]; then
        chown -h "$_owner:$(id -gn "$_owner")" "$_cfg"
    fi
    if [ -z "$TS_GIT_NAME" ] || [ -z "$TS_GIT_EMAIL" ]; then
        ts_info "git identity not set for $_owner; later: git config --global user.name 'Your Name'; git config --global user.email you@example.com"
    fi
    return 0
}

# Runs before the packages in the header are installed: they come from the
# repositories written here.
profile_pre() {
    base_questions
    ts_head "repositories"
    base_repositories
}

profile_apply() {
    base_questions
    ts_head "packages"
    # shellcheck disable=SC2046
    ts_apk_add $(base_packages) || return 1
    ts_head "time zone"
    base_timezone
    ts_head "users and shells"
    base_user || return 1
    base_set_shell root
    [ -n "$TS_ADD_USER" ] && base_set_shell "$TS_ADD_USER"
    ts_head "dotfiles and git"
    # Configure root, the user who ran doas (if any) and the new user.
    _done=
    for _u in root "$TS_USER" "$TS_ADD_USER"; do
        [ -n "$_u" ] || continue
        case " $_done " in *" $_u "*) continue ;; esac
        _done="$_done $_u"
        _h=$(ts_passwd_field "$_u" 6)
        [ -n "$_h" ] || continue
        [ -d "$_h" ] || [ "$TS_DRY" = 1 ] || continue
        base_dotfiles "$_h" "$_u"
        base_git "$_h" "$_u"
    done
    return 0
}

# base_step NAME CMD...: run one smoke-test step and name it on failure.
base_step() {
    _name=$1
    shift
    if "$@"; then
        ts_info "ok: $_name"
    else
        ts_warn "failed: $_name"
        return 1
    fi
}

base_git_roundtrip() {
    (
        cd "$1" && git init -q && echo hi > f && git add f &&
            git -c user.name=t -c user.email=t@example.invalid commit -qm t && git log --oneline | grep -q t
    )
}

base_tmux() {
    tmux -L termios-setup-test new-session -d 'sleep 30' && tmux -L termios-setup-test ls >/dev/null
    _tmux_rc=$?
    tmux -L termios-setup-test kill-server 2>/dev/null
    return $_tmux_rc
}

profile_test() {
    for _c in git curl rg fd jq less ssh xz zstd; do
        ts_have "$_c" || { ts_warn "$_c not found"; return 1; }
    done
    _d=$(mktemp -d) || return 1
    _rc=0
    base_step "curl https" curl -fsS -o /dev/null https://dl-cdn.alpinelinux.org/alpine/ || _rc=1
    base_step "jq" sh -c 'printf "{\"ok\":[1,2]}" | jq -e ".ok[1] == 2" >/dev/null' || _rc=1
    base_step "git init, commit, log" base_git_roundtrip "$_d" || _rc=1
    base_step "rg" rg -q hi "$_d" || _rc=1
    base_step "fd" fd -q f "$_d" || _rc=1
    base_step "xz and zstd round trip" sh -c "echo data | xz | xz -d | zstd -q | zstd -qd | grep -q data" || _rc=1
    if ts_have tmux; then
        base_step "tmux server" base_tmux || _rc=1
    fi
    rm -rf "$_d"
    return $_rc
}
