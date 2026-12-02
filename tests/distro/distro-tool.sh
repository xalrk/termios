#!/usr/bin/env bash
# tools/guest/termios-distro end to end inside the Alpine guest under the
# emulator CLI: install (downloads and verification run in the guest), run,
# login, users, sharing, DNS, list and remove.
#
#   distro-tool.sh prepare   Alpine fakefs with termios-distro ($OUT/fs-tool)
#   distro-tool.sh ubuntu    the ubuntu-base tarball route
#   distro-tool.sh debian    the debootstrap route (slow: the second stage runs dpkg under the emulator)
set -uo pipefail
. "$(dirname "$0")/lib.sh"

FS="${FS:-$OUT/fs-tool}"

prepare() {
    local stage="$OUT/stage-tool"
    sudo rm -rf "$stage"
    stage_alpine "$stage" || { record setup alpine-rootfs fails "download or checksum failed"; exit 1; }
    sudo install -m 0755 "$REPO/tools/guest/termios-distro" "$stage/usr/local/bin/termios-distro"
    make_fakefs "$stage" "$FS"
    sudo rm -rf "$stage"
    record setup fakefs works "$(du -sh "$FS" | cut -f1) on the host"
}

T=termios-distro

ubuntu() {
    AREA=tool
    check tool-help tool "termios-distro --help" 60 "$T --help" 'install NAME'
    check tool-ubuntu-install tool "install ubuntu (24.04 base tarball, checksum)" 1800 \
        "s=\$(date +%s); $T install ubuntu --keep-cache; echo install_seconds=\$((\$(date +%s) - s)); $T list" 'installed ubuntu'
    check tool-ubuntu-resume tool "reinstall after a cut-off download (resumes, verifies)" 900 \
        "$T remove ubuntu --yes >/dev/null; f=\$(ls /distros/.cache/ubuntu-base-*.tar.gz | head -1); head -c 10000000 \$f >\$f.part && mv \$f.part \$f && ls -l \$f && $T install ubuntu 2>&1 | tail -n 6" 'checksum verified'
    check tool-ubuntu-run tool "run ubuntu -- cat /etc/os-release" 300 "$T run ubuntu -- cat /etc/os-release" 'Ubuntu'
    check tool-ubuntu-login tool "login ubuntu (shell reading commands from stdin)" 300 \
        "printf 'echo shell=\$0 user=\$(id -un) home=\$HOME\nexit\n' | $T login ubuntu" 'user=root'
    check tool-ubuntu-dns tool "DNS inside (getent hosts)" 300 "$T run ubuntu -- getent hosts archive.ubuntu.com" 'archive'
    check tool-ubuntu-apt tool "apt-get update and install hello inside ubuntu" 2400 \
        "$T run ubuntu -- sh -c 'apt-get update >/tmp/u.log 2>&1; tail -n 2 /tmp/u.log; DEBIAN_FRONTEND=noninteractive apt-get install -y hello 2>&1 | tail -n 2; hello'" 'Hello, world'
    check tool-ubuntu-adduser tool "adduser + login --user" 300 \
        "$T adduser ubuntu dev && $T login ubuntu --user dev -- sh -c 'echo user=\$(id -un) home=\$HOME'" 'user=dev'
    check tool-ubuntu-run-user tool "run --user with arguments containing spaces and quotes" 300 \
        "$T run ubuntu --user dev -- printf '[%s]\n' 'a b' \"it's\"" "\[it's\]"
    check tool-mount-home tool "mount-home (bind mount)" 300 "mkdir -p /root/proj && echo shared >/root/proj/f && $T mount-home ubuntu /root/proj"
    check tool-mount-home-relocate tool "mount-home --relocate, seen from both sides" 300 \
        "mkdir -p /root/proj && echo shared >/root/proj/f; $T mount-home ubuntu /root/proj --relocate && ls -l /root/proj && $T run ubuntu -- cat /root/proj/f && echo from-ubuntu >/root/proj/g && $T run ubuntu -- cat /root/proj/g" 'from-ubuntu'
    check tool-unmount-home tool "unmount-home moves the directory back" 300 \
        "$T unmount-home ubuntu /root/proj && test -d /root/proj && ! test -L /root/proj && cat /root/proj/g" 'from-ubuntu'
    check tool-list tool "list (sizes)" 300 "$T list" 'ubuntu'
    check tool-ubuntu-remove tool "remove ubuntu --yes" 600 "$T remove ubuntu --yes && $T list" 'no distributions'
    check tool-noname tool "bad name is refused" 60 "$T install '../x' 2>&1; test \$? -ne 0" 'invalid name'
}

debian() {
    AREA=tool
    check tool-debian-install tool "install debian (debootstrap in the guest, gpgv)" 9000 \
        "s=\$(date +%s); $T install debian; echo install_seconds=\$((\$(date +%s) - s)); $T list" 'installed debian'
    check tool-debian-run tool "run debian -- bash --version" 300 "$T run debian -- bash --version" 'GNU bash'
    check tool-debian-apt tool "apt-get update inside debian" 1800 \
        "$T run debian -- sh -c 'apt-get update 2>&1 | tail -n 3'" 'Reading package lists'
    check tool-debian-remove tool "remove debian --yes" 600 "$T remove debian --yes && $T list" 'no distributions'
}

case "${1:-}" in
prepare) prepare ;;
ubuntu) ubuntu ;;
debian) debian ;;
*) echo "usage: $0 prepare|ubuntu|debian" >&2; exit 2 ;;
esac
exit 0
