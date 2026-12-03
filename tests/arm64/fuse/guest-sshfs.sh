# Guest side of "run.sh sshfs": $1 user, $2 port, $3 exported directory.
# Prepended with guest-common.sh by run.sh.
U=$1 P=$2 E=$3 M=/mnt/sshfs
OPTS="StrictHostKeyChecking=no,UserKnownHostsFile=/dev/null,BatchMode=yes,IdentityFile=/root/.ssh/fuse_test_key,port=$P"
mkdir -p $M
t0=$(date +%s)
if sshfs -o "$OPTS" "$U@127.0.0.1:$E" $M > /tmp/sshfs.err 2>&1 && wait_mounted $M 60; then
    res mount ok "$(( $(date +%s) - t0 ))s"
else
    res mount fail "$(cat /tmp/sshfs.err)"
    exit 1
fi
ls $M > /tmp/ls.log 2>&1 && grep -q hello.txt /tmp/ls.log && res list ok || res list fail "$(cat /tmp/ls.log)"
[ "$(cat $M/hello.txt)" = "hello from runner" ] && res read ok || res read fail "$(cat $M/hello.txt 2>&1)"
echo "written in guest" > $M/from-guest.txt && res write ok || res write fail
mv $M/from-guest.txt $M/renamed.txt && [ -f $M/renamed.txt ] && [ ! -e $M/from-guest.txt ] && res rename ok || res rename fail
mkdir $M/newdir && rmdir $M/newdir && res mkdir-rmdir ok || res mkdir-rmdir fail
ln -s renamed.txt $M/sym && [ "$(readlink $M/sym)" = renamed.txt ] && [ "$(cat $M/sym)" = "written in guest" ] && res symlink ok || res symlink fail
rm $M/sym && res unlink ok || res unlink fail
chmod 640 $M/renamed.txt && [ "$(stat -c %a $M/renamed.txt)" = 640 ] && res chmod ok || res chmod fail "$(stat -c %a $M/renamed.txt)"
touch -d '2020-01-02 03:04:05' $M/renamed.txt && [ "$(stat -c %Y $M/renamed.txt)" = "$(date -d '2020-01-02 03:04:05' +%s)" ] && res utimens ok || res utimens fail
t0=$(date +%s)
n=$(ls -lR $M/tree | grep -c 'f[0-9]*\.txt')
[ "$n" = 200 ] && res list-200 ok "$(( $(date +%s) - t0 ))s" || res list-200 fail "$n"
# large file copy with checksum
dd if=/dev/urandom of=/tmp/big.bin bs=1M count=8 2> /dev/null
t0=$(date +%s)
cp /tmp/big.bin $M/big.bin && res copy-8M-in ok "$(( $(date +%s) - t0 ))s" || res copy-8M-in fail
sha256sum /tmp/big.bin | sed 's| .*||' > $M/big.bin.sha256
t0=$(date +%s)
a=$(sha256sum /tmp/big.bin | cut -d ' ' -f 1); b=$(sha256sum $M/big.bin | cut -d ' ' -f 1)
[ "$a" = "$b" ] && res checksum-8M ok "$(( $(date +%s) - t0 ))s" || res checksum-8M fail "$a $b"
# concurrent access
( sha256sum $M/big.bin > /tmp/c1 ) & ( ls -lR $M/tree > /tmp/c2 ) & ( cat $M/tree/f1*.txt > /tmp/c3 ) & ( for i in 1 2 3 4 5; do echo $i >> $M/conc.txt; done ) &
wait
[ "$(cut -d ' ' -f 1 /tmp/c1)" = "$a" ] && [ "$(grep -c 'f[0-9]*\.txt' /tmp/c2)" = 200 ] && [ "$(wc -l < /tmp/c3)" = 111 ] && \
    [ "$(wc -l < $M/conc.txt)" = 5 ] && res concurrent ok || res concurrent fail "$(wc -l /tmp/c2 /tmp/c3 $M/conc.txt | tr '\n' ' ')"
rm -f $M/conc.txt
# measurements
/tmp/fusetest seqw $M/w.bin 8 > /tmp/perf.log 2>&1
/tmp/fusetest seq $M/w.bin >> /tmp/perf.log 2>&1
/tmp/fusetest opbench $M/hello.txt 200 >> /tmp/perf.log 2>&1
rm -f $M/w.bin
t0=$(date +%s); ls -lR $M/tree > /dev/null; echo "lsR_secs=$(( $(date +%s) - t0 ))" >> /tmp/perf.log
res perf info "$(cat /tmp/perf.log)"
cd /
unmount_check sshfs $M
sleep 2
pgrep -x sshfs > /dev/null && res daemon-exit fail "sshfs still running" || res daemon-exit ok
