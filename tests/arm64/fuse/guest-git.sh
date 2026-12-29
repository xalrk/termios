# Guest side of "run.sh git": $1 user, $2 port, $3 exported directory with
# repo.git. Prepended with guest-common.sh by run.sh.
U=$1 P=$2 E=$3 M=/mnt/gitfs
OPTS="StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null,BatchMode=yes,IdentityFile=/root/.ssh/fuse_test_key,port=$P"
mkdir -p $M
sshfs -o "$OPTS" "$U@127.0.0.1:$E" $M > /tmp/sshfs.err 2>&1 && wait_mounted $M 60 || { res mount fail "$(cat /tmp/sshfs.err)"; exit 1; }
res mount ok
# the bare repository belongs to the runner account, the guest runs as root
git config --global --add safe.directory '*'
t0=$(date +%s)
# A local clone hard-links objects and checks that the link has the source's
# inode number; sshfs gives each path its own inode number.
git clone -q $M/repo.git $M/work > /tmp/git.log 2>&1 && res clone-hardlinks ok || res clone-hardlinks info "$(cat /tmp/git.log)"
rm -rf $M/work
t0=$(date +%s)
git clone -q --no-hardlinks $M/repo.git $M/work > /tmp/git.log 2>&1 && res clone ok "$(( $(date +%s) - t0 ))s" || res clone fail "$(cat /tmp/git.log)"
cd $M/work || exit 1
t0=$(date +%s)
make > /tmp/make.log 2>&1 && res make ok "$(( $(date +%s) - t0 ))s" || res make fail "$(cat /tmp/make.log)"
[ "$(./hello)" = "built on sshfs" ] && res run-built-binary ok || res run-built-binary fail "$(./hello 2>&1)"
echo '/* change */' >> hello.c
git -c user.name=t -c user.email=t@example.invalid commit -q -am change > /tmp/commit.log 2>&1 && \
    [ "$(git log --oneline | wc -l)" = 2 ] && res commit ok || res commit fail "$(cat /tmp/commit.log)"
[ -z "$(git status --porcelain --untracked-files=no)" ] && res status-clean ok || res status-clean fail "$(git status --porcelain)"
git push -q origin HEAD > /tmp/push.log 2>&1 && res push-to-bare ok || res push-to-bare fail "$(cat /tmp/push.log)"
cd /
unmount_check git $M
