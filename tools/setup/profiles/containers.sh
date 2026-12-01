# termios-setup profile
# name: containers
# summary: Docker and Podman clients for a daemon on another machine (no local daemon)
# packages: docker-cli
# optional: podman-remote
#
# Questions (environment variable, default):
#   TERMIOS_SETUP_PODMAN       install podman-remote as well   no
#   TERMIOS_SETUP_DOCKER_HOST  daemon address, for example ssh://user@build-host  (none)
#
# No container engine can run in the guest: the runtime has no namespaces,
# cgroups or overlay mounts (docs/LIMITATIONS.md). These are remote clients.

containers_questions() {
    [ -n "${TS_CT_ASKED-}" ] && return 0
    TS_CT_ASKED=1
    ts_yesno PODMAN "Install podman-remote as well (it pulls in about 100 MB of engine packages that cannot run here)" no
    ts_ask DOCKER_HOST "Remote daemon, such as ssh://user@build-host (empty for none)" ""
    case $TS_DOCKER_HOST in ''|ssh://*|tcp://*|unix://*) ;; *) ts_die "TERMIOS_SETUP_DOCKER_HOST must start with ssh://, tcp:// or unix://" ;; esac
}

profile_plan() {
    containers_questions
    ts_info "no local daemon: containers cannot run in this guest; the clients talk to a remote engine"
    [ "$TS_PODMAN" = yes ] && ts_info "also install podman-remote"
    [ -n "$TS_DOCKER_HOST" ] && ts_info "~/.profile block: DOCKER_HOST and CONTAINER_HOST=$TS_DOCKER_HOST"
    return 0
}

profile_apply() {
    containers_questions
    [ "$TS_PODMAN" = yes ] && ts_apk_add_optional podman-remote
    if [ -n "$TS_DOCKER_HOST" ]; then
        ts_block "$TS_HOME/.profile" containers <<EOF
export DOCKER_HOST=$TS_DOCKER_HOST CONTAINER_HOST=$TS_DOCKER_HOST
EOF
        [ "$TS_DRY" = 1 ] || ts_own "$TS_HOME/.profile"
    fi
    return 0
}

profile_test() {
    docker --version || return 1
    if ts_have podman-remote; then
        podman-remote --version || return 1
    fi
    return 0
}
