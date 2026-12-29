#!/bin/sh
# Runs inside the guest as root (tests/user-boundary/run.sh puts it there
# with the fixtures in /ub/bin and the guest scripts in /ub/src). Each check
# prints "ok" or "FAIL"; the last line is "user-boundary: N failure(s)".
B=/ub/bin
S=/ub/src
U=1000
failed=0
ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; failed=$((failed + 1)); }
# run_fixture NAME CMD...: a C fixture; its own lines say what failed.
run_fixture() {
    name=$1
    shift
    if "$@"; then ok "$name"; else bad "$name (see its lines above)"; fi
}
as_user() { "$B/runas" "$U" "$U" "$@"; }

# Users: ubuser (1000) for the attacks, ubnew (1002) for a clean login-as.
grep -q '^ubuser:' /etc/passwd || adduser -D -u "$U" ubuser >/dev/null 2>&1
grep -q '^ubextra:' /etc/group || addgroup -g 1001 ubextra >/dev/null 2>&1
grep -q '^ubnew:' /etc/passwd || adduser -D -u 1002 ubnew >/dev/null 2>&1
grep -q '^ubuser:' /etc/passwd || { bad "adduser"; echo "user-boundary: $failed failure(s)"; exit 1; }

rm -rf /tmp/ub
mkdir -p /tmp/ub
chmod 1777 /tmp/ub
cp "$B/raised" /tmp/ub/suid && chown 0:0 /tmp/ub/suid && chmod 4755 /tmp/ub/suid

# 1. File permissions, mounts, chroot, links, the sticky /tmp.
run_fixture "1: attacks of an ordinary user" "$B/attacks"

# 2. /proc/PID/mem opened before the raise.
run_fixture "2: /proc/PID/mem across a raise" "$B/raise-mem" /tmp/ub/suid
run_fixture "2r: writes that race the raise" "$B/raise-race" /tmp/ub/suid

# 3. A shared descriptor table and fs across a raise.
echo secret > /tmp/ub/secret && chmod 600 /tmp/ub/secret
mkdir -p /tmp/ub/sharedir && chown "$U:$U" /tmp/ub/sharedir
(cd / && run_fixture "3: CLONE_FILES and CLONE_FS across a raise" "$B/raise-share" /tmp/ub/suid /tmp/ub/secret \
    /tmp/ub/sharedir)

# 4. Session files planted by the user for a root login shell.
D=/tmp/ub/session
mkdir -p "$D" && chmod 1733 "$D"
profile=$S/app/RootfsPatch.bundle/files/etc/profile.d/termios-terminal.sh
rm -f /tmp/ub/planted4 /tmp/ub/root4 /tmp/ub/user4
# plant.sh DIR PID: the files the user leaves for the shell with that pid.
cat > /tmp/ub/plant.sh <<'EOF'
printf 'TERMIOS_START_COMMAND=%s/command-%s\n' "$1" "$2" > "$1/session-$2"
echo "id -u > /tmp/ub/planted4" > "$1/command-$2"
EOF
# The root shell: the user plants files for its pid, then it reads the
# profile, as a root login shell started by sudo -i would.
TERMIOS_SESSION_DIR=$D sh -c '"$2" '"$U $U"' /bin/sh /tmp/ub/plant.sh "$TERMIOS_SESSION_DIR" $$; . "$1" >/dev/null 2>&1' \
    sh "$profile" "$B/runas"
if [ -e /tmp/ub/planted4 ]; then
    bad "4: a root login shell ran the command the user planted (as uid $(cat /tmp/ub/planted4))"
else
    ok "4: a root login shell ignores session files of the user"
fi
TERMIOS_SESSION_DIR=$D sh -c '
    printf "TERMIOS_START_COMMAND=%s/command-$$\n" "$TERMIOS_SESSION_DIR" > "$TERMIOS_SESSION_DIR/session-$$"
    echo "id -u > /tmp/ub/root4" > "$TERMIOS_SESSION_DIR/command-$$"
    . "$1" >/dev/null 2>&1
' sh "$profile"
[ "$(cat /tmp/ub/root4 2>/dev/null)" = 0 ] && ok "4: root's own session command runs" ||
    bad "4: root's own session command did not run"
as_user env TERMIOS_SESSION_DIR=$D /bin/sh -c '
    printf "TERMIOS_START_COMMAND=%s/command-$$\n" "$TERMIOS_SESSION_DIR" > "$TERMIOS_SESSION_DIR/session-$$"
    echo "id -u > /tmp/ub/user4" > "$TERMIOS_SESSION_DIR/command-$$"
    . "$1" >/dev/null 2>&1
' sh "$profile"
[ "$(cat /tmp/ub/user4 2>/dev/null)" = "$U" ] && ok "4: the user's own session command runs" ||
    bad "4: the user's own session command did not run"

# 5. login-as installing pending tools while the user's dotfiles are links
# to files of root. apk is a stand-in: no network.
mkdir -p /usr/local/bin /usr/local/libexec/termios /usr/local/share/termios/setup /ub/stub
cp "$S/tools/setup/termios-setup" /usr/local/bin/termios-setup
cp "$S/tools/setup/login-as" /usr/local/libexec/termios/login-as
rm -rf /usr/local/share/termios/setup/profiles
cp -r "$S/tools/setup/profiles" /usr/local/share/termios/setup/profiles
cp "$S/tools/setup/doctor.sh" /usr/local/share/termios/setup/doctor.sh
chmod 755 /usr/local/bin/termios-setup /usr/local/libexec/termios/login-as
printf '#!/bin/sh\nexit 0\n' > /ub/stub/apk
chmod 755 /ub/stub/apk
H=$(awk -F: '$1 == "ubuser" { print $6 }' /etc/passwd)
for f in .zshrc .profile .shrc .gitconfig .tmux.conf; do
    printf 'victim\n' > "/etc/ub-victim$f"
    chmod 644 "/etc/ub-victim$f"
    rm -f "$H/$f"
    as_user ln -s "/etc/ub-victim$f" "$H/$f"
done
# login_as USER [PROFILES]: a session start for USER with those tools pending.
login_as() {
    mkdir -p /var/lib/login-as && chmod 700 /var/lib/login-as
    echo "${2:-base}" > /var/lib/login-as/pending-profiles
    rm -rf /var/lib/login-as/applying /var/lib/termios-setup
    env -i PATH=/ub/stub:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        TERMIOS_LOGIN_PATH=/ub/stub:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        TERMIOS_LOGIN_ONLINE=1 TERMIOS_LOGIN_PROGRAM=/bin/true TERMIOS_SETUP_TZ=UTC HOME=/root \
        /usr/local/libexec/termios/login-as "$1" > "/tmp/ub/login-as-$1.log" 2>&1
}
login_as ubuser
changed=
for f in .zshrc .profile .shrc .gitconfig .tmux.conf; do
    v=/etc/ub-victim$f
    if [ "$(stat -c %u "$v")" != 0 ] || [ "$(cat "$v")" != victim ]; then
        changed="$changed $v"
    fi
done
[ -z "$changed" ] && ok "5: login-as leaves files of root behind the user's links alone" ||
    bad "5: login-as changed files of root through the user's links:$changed"
# A profile of the user's own, which root must not load.
as_user mkdir -p "$H/.config/termios-setup/profiles"
as_user sh -c "printf '# name: base\nprofile_apply() { id -u > /tmp/ub/profile5; }\n' > $H/.config/termios-setup/profiles/base.sh"
login_as ubuser
[ "$(cat /tmp/ub/profile5 2>/dev/null)" = 0 ] && bad "5: root ran a profile from the user's home" ||
    ok "5: root does not run profiles from the user's home"
login_as ubnew
N=$(awk -F: '$1 == "ubnew" { print $6 }' /etc/passwd)
if [ -f "$N/.profile" ] && [ "$(stat -c %U "$N/.profile")" = ubnew ] &&
        grep -q '>>> termios-setup env >>>' "$N/.profile"; then
    ok "5: a new user's dotfiles are written, owned by the user"
else
    bad "5: a new user's dotfiles were not written as expected"
    tail -20 /tmp/ub/login-as-ubnew.log
fi

# 5p. A sudo of the user's own in ~/.local/bin does not come before the
# system's in the login PATH the setup writes, for the user or for root.
[ -e /usr/local/bin/sudo ] || { printf '#!/bin/sh\necho system\n' > /usr/local/bin/sudo; chmod 755 /usr/local/bin/sudo; }
"$B/runas" 1002 1002 sh -c 'mkdir -p "$1/.local/bin" && printf "#!/bin/sh\necho fake\n" > "$1/.local/bin/sudo" &&
    chmod 755 "$1/.local/bin/sudo"' sh "$N"
found=$("$B/runas" 1002 1002 env -i HOME="$N" PATH=/usr/bin:/bin sh -c '. "$HOME/.profile" >/dev/null 2>&1; command -v sudo')
if [ "$found" = /usr/local/bin/sudo ]; then
    ok "5p: the system's sudo comes before ~/.local/bin in the login PATH"
else
    bad "5p: the login PATH finds $found for sudo"
fi
rm -f /usr/local/bin/sudo "$N/.local/bin/sudo"

# 5r. The same, steered while it runs: ~/.shrc is a folder of the user's,
# and a program of the user swaps a folder in it for a link to a folder of
# root's, as fast as it can, while login-as installs a tool whose profile
# gives ~/.shrc to the user. A root walk by path (chown -R) then lands in
# root's folder.
# A file of root's in the user's folder shows whether root walked it at all.
rm -rf /etc/ub-race "$H/.shrc" /tmp/ub/race-stop
mkdir -p /etc/ub-race
as_user mkdir -p "$H/.shrc/a" "$H/.shrc/b"
: > "$H/.shrc/b/root-file"
(cd /etc/ub-race && i=0 && while [ $i -lt 1500 ]; do : > "n$i"; i=$((i + 1)); done)
as_user sh -c 'cd "$1" && i=0 && while [ $i -lt 1500 ]; do : > "n$i"; i=$((i + 1)); done' sh "$H/.shrc/a"
as_user "$B/race" "$H/.shrc" /etc/ub-race /tmp/ub/race-stop > /tmp/ub/race.log 2>&1 &
racer=$!
login_as ubuser lua
: > /tmp/ub/race-stop
wait "$racer" 2>/dev/null
cat /tmp/ub/race.log
taken=$(find /etc/ub-race ! -user 0 | wc -l)
walked=$(stat -c %u "$H/.shrc/b/root-file")
if [ "$taken" = 0 ] && [ "$walked" = 0 ]; then
    ok "5r: login-as does not walk the user's folders as root while they change"
elif [ "$taken" = 0 ]; then
    bad "5r: root walked the user's ~/.shrc (its file of root's now belongs to uid $walked); the swap did not land"
else
    bad "5r: root's walk followed a swapped folder: $taken entries of /etc/ub-race now belong to the user"
fi
rm -rf "$H/.shrc" /etc/ub-race

# 5g. The git-ssh profile, run as root at session start, reads the user's
# key files as the user: a public key the user linked to a file of root's
# is not printed into the session.
rm -rf "$H/.ssh"
printf 'ub-git-secret-line\n' > /etc/ub-gitsecret
chmod 600 /etc/ub-gitsecret
as_user sh -c 'mkdir -p "$1/.ssh" && chmod 700 "$1/.ssh" && printf "k\n" > "$1/.ssh/id_ed25519" &&
    ln -s /etc/ub-gitsecret "$1/.ssh/id_ed25519.pub"' sh "$H"
login_as ubuser git-ssh
if grep -q ub-git-secret-line /tmp/ub/login-as-ubuser.log; then
    bad "5g: the git-ssh profile printed a file of root's through the user's link"
else
    ok "5g: the git-ssh profile reads the user's key files as the user"
fi
rm -rf "$H/.ssh" /etc/ub-gitsecret

# 6. termios sshd for a login user whose ~/.ssh is a link to a folder of
# root's: root changes nothing there. Without the link the folder and the
# key file are made, owned by the user.
mkdir -p /etc/ub-sshvictim /tmp/ub/sshd
chmod 755 /etc/ub-sshvictim
rm -rf "$H/.ssh"
as_user ln -s /etc/ub-sshvictim "$H/.ssh"
printf 'PORT=8022\nLISTEN=127.0.0.1\nLOGIN=ubuser\n' > /tmp/ub/sshd/config
printf '#!/bin/sh\necho "256 SHA256:stub laptop (ED25519)"\n' > /ub/stub/ssh-keygen
chmod 755 /ub/stub/ssh-keygen
echo 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIStubKeyForTheTest laptop' > /tmp/ub/k.pub
sshd_add_key() {
    env PATH=/ub/stub:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin TERMIOS_SSHD_DIR=/tmp/ub/sshd \
        sh "$S/tools/inbound/termios-sshd" add-key -y /tmp/ub/k.pub > /tmp/ub/sshd.log 2>&1
}
sshd_add_key
if [ "$(stat -c '%u %a' /etc/ub-sshvictim)" = "0 755" ] && [ ! -e /etc/ub-sshvictim/authorized_keys ]; then
    ok "6: termios sshd changes nothing through a linked ~/.ssh"
else
    bad "6: termios sshd changed a folder of root's through the user's ~/.ssh link: $(stat -c '%U %a' /etc/ub-sshvictim)"
fi
rm -f "$H/.ssh"
sshd_add_key
if [ "$(stat -c '%U %a' "$H/.ssh")" = "ubuser 700" ] && [ "$(stat -c '%U %a' "$H/.ssh/authorized_keys")" = "ubuser 600" ] &&
        grep -q laptop "$H/.ssh/authorized_keys"; then
    ok "6: termios sshd makes the user's ~/.ssh and key file as the user"
else
    bad "6: termios sshd did not add the key as expected"
    cat /tmp/ub/sshd.log
fi
rm -rf "$H/.ssh" /etc/ub-sshvictim

# C. A warm program the user recorded in a records folder that the boot
# line names: it runs as the user, never as root.
K=$H/.local/state/termios/keep
as_user mkdir -p "$K"
chmod 700 "$K"
mkdir -p /tmp/ub/c
chmod 1777 /tmp/ub/c
as_user sh -c "printf 'version=1\ndir=/\ncommand=id -u > /tmp/ub/c/warm\nresume=\nwarm=1\nhome=\npath=\n' > $K/job.conf"
# A tmux stand-in: no sessions; a new one runs its command at once.
cat > /ub/stub/tmux <<'EOF'
#!/bin/sh
for a in "$@"; do
    case $a in has-session|list-panes|display-message|set-hook) exit 1 ;; esac
done
case " $* " in *" new-session "*) ;; *) exit 0 ;; esac
while [ $# -gt 1 ] && [ "$1" != -- ]; do shift; done
shift
cmd=
for a in "$@"; do cmd=$a; done
sh -c "$cmd"
echo %1
EOF
chmod 755 /ub/stub/tmux
rm -f /tmp/ub/c/warm
env TERMIOS_KEEP_TMUX=/ub/stub/tmux PATH=/ub/stub:/usr/bin:/bin:/usr/sbin:/sbin \
    sh "$S/tools/keep/termios-keep" _boot "$K" >/dev/null 2>&1
case $(cat /tmp/ub/c/warm 2>/dev/null) in
    0) bad "C: termios keep _boot ran the user's record as root" ;;
    "$U") ok "C: termios keep _boot runs the user's record as the user" ;;
    *) bad "C: termios keep _boot did not run the user's record" ;;
esac
# The same for termios service: a service the user defined.
SV=$H/.termios/services
as_user env HOME="$H" TERMIOS_SERVICE_INITTAB=/tmp/ub/c/inittab sh "$S/tools/guest/termios-service" add svc \
    --restart no -- sh -c 'id -u > /tmp/ub/c/service' >/dev/null 2>&1
as_user sh -c ": > $SV/svc/enabled"
rm -f /tmp/ub/c/service
env PATH=/usr/bin:/bin:/usr/sbin:/sbin sh "$S/tools/guest/termios-service" _boot "$SV" "$H" >/dev/null 2>&1
i=0
while [ ! -s /tmp/ub/c/service ] && [ $i -lt 20 ]; do sleep 0.2 2>/dev/null || sleep 1; i=$((i + 1)); done
case $(cat /tmp/ub/c/service 2>/dev/null) in
    0) bad "C: termios service _boot ran the user's service as root" ;;
    "$U") ok "C: termios service _boot runs the user's service as the user" ;;
    *) bad "C: termios service _boot did not run the user's service" ;;
esac

echo "user-boundary: $failed failure(s)"
[ "$failed" = 0 ]
