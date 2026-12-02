#!/usr/bin/env bash
# Debian arm64 (glibc) under chroot inside the Alpine guest, run by the
# emulator CLI on an AArch64 Linux runner.
#
#   debian-chroot.sh prepare     build the Alpine+Debian fakefs ($OUT/fs-distro)
#   debian-chroot.sh base        chroot, mounts, shells, apt, languages, kernel probes
#   debian-chroot.sh toolchains  Node.js, Go, .NET runtime, rustup
#   debian-chroot.sh proot       Alpine's proot as an alternative to chroot
#
# Results go to $OUT/results.tsv; logs to $OUT/logs.
set -uo pipefail
. "$(dirname "$0")/lib.sh"

FS="${FS:-$OUT/fs-distro}"
STAGE="$OUT/stage-distro"
D=/distros/debian
GUEST_PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

# Quote a string for /bin/sh.
sq() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }

MOUNTS="mount -t proc proc $D/proc 2>/dev/null; mount -t devpts devpts $D/dev/pts 2>/dev/null; mount -t tmpfs tmpfs $D/dev/shm 2>/dev/null;"
CH="$MOUNTS chroot $D /usr/bin/env -i HOME=/root TERM=dumb LANG=C.UTF-8 PATH=$GUEST_PATH"

# dc NAME AREA ITEM TIMEOUT BASH_CMD [EXPECT]: run a bash command inside the chroot.
dc() {
    check "$1" "$2" "$3" "$4" "$CH /bin/bash -c $(sq "$5")" "${6:-}"
}

prepare() {
    log "staging Alpine"
    sudo rm -rf "$STAGE"
    stage_alpine "$STAGE" || { record setup alpine-rootfs fails "download or checksum failed"; exit 1; }
    record setup alpine-rootfs works "$(alpine_rootfs_pin | cut -d' ' -f1)"
    log "debootstrap Debian"
    if bash "$REPO/tests/distro/make-debian-rootfs.sh" "$STAGE$D" "$OUT/debian-manifest.txt" >"$LOGS/debootstrap.out" 2>&1; then
        record setup debian-rootfs works "$(tr '\n' ';' <"$OUT/debian-manifest.txt" | cut -c1-380)"
    else
        record setup debian-rootfs fails "$(grep -E '^(E:|W:|dpkg)|rror' "$LOGS/debootstrap.out" | tail -n 6 | tr '\n' ' ')"
        exit 1
    fi
    log "toolchains"
    if bash "$REPO/tests/distro/fetch-toolchains.sh" "$STAGE$D" >"$LOGS/fetch-toolchains.out" 2>&1; then
        record setup toolchain-downloads works "$(tr '\n' ';' <"$OUT/toolchains-manifest.txt")"
    else
        record setup toolchain-downloads fails "$(tail -n 3 "$LOGS/fetch-toolchains.out" | tr '\n' ' ')"
    fi
    log "probe programs (built natively in the same Debian root)"
    sudo mkdir -p "$STAGE$D/opt/probe"
    sudo cp "$REPO/tests/distro/sysprobe.c" "$STAGE$D/opt/probe/"
    sudo chroot "$STAGE$D" gcc -O1 -pthread /opt/probe/sysprobe.c -o /opt/probe/sysprobe
    # Native oracle: the same binary in the same root, on the real kernel.
    sudo mount -t proc proc "$STAGE$D/proc"
    sudo mount -t tmpfs tmpfs "$STAGE$D/dev/shm" 2>/dev/null || true
    sudo chroot "$STAGE$D" /opt/probe/sysprobe >"$OUT/sysprobe-native.txt" 2>&1 || true
    sudo umount "$STAGE$D/dev/shm" 2>/dev/null || true
    sudo umount "$STAGE$D/proc"
    # Optional .NET test program, built only when the runner has an SDK.
    if command -v dotnet >/dev/null 2>&1; then
        local d="$OUT/dotnet-hello"
        rm -rf "$d" && mkdir -p "$d"
        (cd "$d" && DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 dotnet new console -o hello >/dev/null 2>&1 &&
            DOTNET_CLI_TELEMETRY_OPTOUT=1 dotnet build hello -c Release -o out >/dev/null 2>&1) &&
            sudo cp -r "$d/out" "$STAGE$D/opt/dotnet-hello" &&
            echo "built with runner SDK $(dotnet --version)" >"$OUT/dotnet-hello.txt"
    fi
    log "fakefs"
    make_fakefs "$STAGE" "$FS"
    sudo rm -rf "$STAGE"
    record setup fakefs works "$(du -sh "$FS" | cut -f1) on the host"
}

base() {
    AREA=chroot
    check chroot-true chroot "chroot /distros/debian /bin/true" 60 "chroot $D /bin/true"
    check mount-proc chroot "mount -t proc inside the root" 60 \
        "mount -t proc proc $D/proc && chroot $D /bin/cat /proc/self/stat | cut -d' ' -f1-3" '^[0-9]+ '
    check mount-sysfs chroot "mount -t sysfs" 60 "mount -t sysfs sysfs $D/sys && ls $D/sys"
    check dev-nodes chroot "/dev nodes from debootstrap" 60 \
        "chroot $D /bin/sh -c 'echo x >/dev/null && head -c 8 /dev/urandom | od -An -tx1 && ls -l /dev/null /dev/zero /dev/tty /dev/ptmx'"
    check mount-devpts chroot "mount -t devpts at /dev/pts" 60 \
        "mount -t devpts devpts $D/dev/pts && chroot $D /bin/sh -c 'ls -l /dev/pts/ && test -c /dev/pts/ptmx'"
    check mount-devshm chroot "mount -t tmpfs at /dev/shm" 60 \
        "mount -t tmpfs tmpfs $D/dev/shm && chroot $D /bin/sh -c 'echo x >/dev/shm/t && cat /dev/shm/t'"
    check mount-in-chroot chroot "util-linux mount inside the chroot" 60 \
        "chroot $D /usr/bin/mount -t proc proc /proc && chroot $D /bin/sh -c 'head -1 /proc/self/status; cat /proc/mounts | head -5'"
    check bind-mount chroot "mount --bind (share a directory)" 60 \
        "mkdir -p /root/share $D/mnt/share && echo hi >/root/share/f && mount --bind /root/share $D/mnt/share && cat $D/mnt/share/f"
    check bind-mount-o chroot "mount -o bind" 60 \
        "mkdir -p /root/share $D/mnt/share && mount -o bind /root/share $D/mnt/share && ls $D/mnt/share"
    check getcwd-in-chroot chroot "getcwd and /proc/self/cwd inside the root" 60 \
        "$CH /bin/sh -c 'cd /usr/lib && pwd && /bin/pwd && readlink /proc/self/cwd && readlink /proc/self/exe'" '^/usr/lib'

    AREA=debian
    dc bash debian "bash" 60 'echo "bash $BASH_VERSION"; type -a ls; echo $((6*7))' 'bash 5'
    dc coreutils debian "coreutils" 120 'ls --version | head -1; sort -R /etc/passwd >/dev/null; date -u; stat -c %A /; df -h / | tail -1; sha256sum /etc/os-release; head -2 /etc/os-release; id' 'GNU coreutils'
    dc ld-show-auxv debian "glibc LD_SHOW_AUXV" 60 'LD_SHOW_AUXV=1 /bin/true' 'AT_HWCAP'
    dc ld-diagnostics debian "ld.so --list-diagnostics" 60 \
        '/lib/ld-linux-aarch64.so.1 --list-diagnostics | grep -E "^(version|dl_hwcap|dl_hwcap2|dl_pagesize|dl_platform|cpu_features)" ; /lib/ld-linux-aarch64.so.1 --list-tunables | grep -E "rseq|cpu|hwcap" ' 'dl_hwcap'
    dc ld-glibc-hwcaps debian "ld.so glibc-hwcaps selection" 60 '/lib/ld-linux-aarch64.so.1 --help | sed -n "/Subdirectories of glibc-hwcaps/,\$p"'
    dc procps debian "procps (ps, top, free)" 60 'ps -ef | head -5; free -m | head -2; top -bn1 | head -5; uptime' 'PID'
    dc getent debian "getent hosts (DNS via glibc NSS)" 60 'getent hosts deb.debian.org' '[0-9a-f:.]+ +deb'
    dc probe debian "kernel probe (glibc)" 300 '/opt/probe/sysprobe' 'PROBE proc_sys_dev_paths'
    dc probe-rseq-off debian "GLIBC_TUNABLES=glibc.pthread.rseq=0" 60 'GLIBC_TUNABLES=glibc.pthread.rseq=0 /opt/probe/sysprobe rseq; GLIBC_TUNABLES=glibc.pthread.rseq=0 /opt/probe/sysprobe threads'
    dc apt-version debian "apt-get --version" 60 'apt-get --version | head -1' '^apt '
    dc dpkg-audit debian "dpkg -l and --audit" 120 'dpkg-query -W | wc -l; dpkg --audit && echo audit-clean' 'audit-clean'
    dc apt-update debian "apt-get update" 1500 'apt-get update >/tmp/apt-update.out 2>&1; tail -n 6 /tmp/apt-update.out; ! grep -q "^E:" /tmp/apt-update.out' 'Reading package lists'
    dc apt-install debian "apt-get install hello jq (dpkg, triggers)" 1500 \
        'DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends hello jq 2>&1 | tail -n 8; hello; echo "{\"a\": 42}" | jq .a' '^42$'
    dc dpkg-unsafe-io debian "apt-get install with dpkg force-unsafe-io" 1500 \
        'echo force-unsafe-io >/etc/dpkg/dpkg.cfg.d/unsafe-io; start=$(date +%s); DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends tree 2>&1 | tail -n 2; echo "seconds=$(( $(date +%s) - start ))"; tree -L 1 /opt | head -3' 'seconds='
    dc python3 debian "python3 (ssl, sqlite3, threads, subprocess)" 300 \
        'python3 -c "import sys,ssl,sqlite3,json,threading,subprocess,hashlib,zlib,ctypes; t=threading.Thread(target=print,args=(\"thread ok\",)); t.start(); t.join(); print(sys.version.split()[0], ssl.OPENSSL_VERSION, sqlite3.sqlite_version, subprocess.check_output([\"echo\",\"sub ok\"]).decode().strip())"' 'sub ok'
    dc python3-mp debian "python3 multiprocessing.Pool" 300 \
        'python3 -c "import multiprocessing as m; print(m.Pool(2).map(abs,[-1,-2,-3]))"' '\[1, 2, 3\]'
    dc python3-asyncio debian "python3 asyncio subprocess" 300 \
        'python3 -c "
import asyncio
async def main():
    p = await asyncio.create_subprocess_exec(\"echo\", \"async ok\", stdout=asyncio.subprocess.PIPE)
    out, _ = await p.communicate()
    print(out.decode().strip())
asyncio.run(main())"' 'async ok'
    dc perl debian "perl" 120 'perl -MPOSIX -MDigest::SHA=sha256_hex -e "print qq(perl \$^V ), (POSIX::uname())[0], qq( ), substr(sha256_hex(q(x)),0,8), qq(\n)"' '^perl v'
    dc gcc-hello debian "gcc hello world" 900 \
        'cd /tmp && printf "#include <stdio.h>\nint main(void){puts(\"hello from gcc\");return 0;}\n" >h.c && gcc -O2 h.c -o h && ./h' 'hello from gcc'
    dc gcc-pthread debian "gcc + pthreads program" 900 'cd /tmp && cat >t.c <<"END"
#include <pthread.h>
#include <stdio.h>
static void *f(void *a) { return a; }
int main(void) {
    pthread_t t[8];
    long s = 0;
    for (long i = 0; i < 8; i++) pthread_create(&t[i], 0, f, (void *)i);
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); s += (long)r; }
    printf("sum=%ld\n", s);
    return 0;
}
END
gcc -O2 -pthread t.c -o t && ./t' 'sum=28'
    dc git-local debian "git init/commit/clone (local)" 300 \
        'git --version && cd /tmp && rm -rf r r2 && git init -q r && cd r && git -c user.email=t@example.invalid -c user.name=t commit -q --allow-empty -m init && echo x >f && git add f && git -c user.email=t@example.invalid -c user.name=t commit -qm f && git log --oneline | wc -l && git clone -q /tmp/r /tmp/r2 && ls /tmp/r2' '^f$'
    dc git-https debian "git ls-remote over HTTPS" 300 'git ls-remote https://salsa.debian.org/debian/hello.git HEAD' 'HEAD'
    dc curl-https debian "curl HTTPS" 300 \
        'curl -fsS -o /dev/null -w "%{http_code} verify=%{ssl_verify_result} %{time_total}s\n" https://deb.debian.org/debian/dists/stable/Release' '^200 verify=0'
    dc locale-gen debian "locale-gen en_US.UTF-8" 1200 \
        'sed -i "s/^# *en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/" /etc/locale.gen && locale-gen && LANG=en_US.UTF-8 locale 2>&1 | head -3 && locale -a' 'en_US.utf8'
    dc service-cron debian "apt-get install cron, then service cron start (no systemd)" 1500 \
        'DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends cron systemd-standalone-sysusers 2>&1 | tail -n 2; rm -f /usr/sbin/policy-rc.d; service cron start; sleep 2; pgrep -a cron; service cron status; service cron stop' 'cron'
    dc daemon-direct debian "start-stop-daemon background daemon" 120 \
        'start-stop-daemon --start --background --make-pidfile --pidfile /run/sl.pid --exec /usr/bin/sleep -- 300 && sleep 1 && kill -0 "$(cat /run/sl.pid)" && echo daemon-running && start-stop-daemon --stop --pidfile /run/sl.pid' 'daemon-running'
    dc useradd-su debian "non-root user with su" 300 \
        'useradd -m -s /bin/bash dev && su - dev -c "id -un; touch ~/x && ls ~"' '^x$'
    dc runuser debian "runuser -u (util-linux)" 120 'id -u dev >/dev/null 2>&1 || useradd -m dev; runuser -u dev -- id -un' '^dev$'
    dc setpriv debian "setpriv --reuid" 120 'id -u dev >/dev/null 2>&1 || useradd -m dev; setpriv --reuid=dev --regid=dev --init-groups id -un' '^dev$'
    dc unshare-user debian "unshare --user (user namespaces)" 60 'unshare --user --map-root-user id'
    dc bwrap debian "bubblewrap" 60 'bwrap --ro-bind / / /bin/true && echo bwrap-ok' 'bwrap-ok'
    dc strace debian "strace (ptrace)" 120 'strace -f -o /tmp/st /bin/true; head -n 3 /tmp/st' 'execve'
    dc startup-times debian "start-up times inside the chroot" 300 '
t() { s=$(date +%s%N); for i in 1 2 3 4 5; do "$@" >/dev/null 2>&1; done; echo "$* : $(( ($(date +%s%N) - s) / 5000000 )) ms"; }
t /bin/true; t /bin/bash -c true; t python3 -c pass; t perl -e 1; t git --version' 'python3'
    check alpine-startup alpine "start-up times in Alpine (musl) for comparison" 300 '
t() { s=$(date +%s%N); for i in 1 2 3 4 5; do "$@" >/dev/null 2>&1; done; echo "$* : $(( ($(date +%s%N) - s) / 5000000 )) ms"; }
t /bin/true; t /bin/sh -c true; t chroot /distros/debian /bin/true' 'chroot'

    # Per-probe rows with the native result for comparison.
    if [ -f "$LOGS/probe.out" ]; then
        python3 -I "$REPO/tests/distro/probe-table.py" "$OUT/sysprobe-native.txt" "$LOGS/probe.out" >>"$RESULTS"
    fi
}

toolchains() {
    AREA=toolchain
    dc node-version toolchain "Node.js $(grep -o 'node: [0-9.]*' "$OUT/toolchains-manifest.txt" 2>/dev/null | cut -d' ' -f2) --version" 300 \
        's=$(date +%s%N); /opt/node/bin/node --version; echo "ms=$(( ($(date +%s%N) - s) / 1000000 ))"' '^v24'
    dc node-script toolchain "Node.js script (fs, crypto, child_process, worker_threads)" 600 \
        '/opt/node/bin/node -e "
const {execFileSync}=require(\"child_process\");const {Worker}=require(\"worker_threads\");
console.log(require(\"crypto\").createHash(\"sha256\").update(\"x\").digest(\"hex\").slice(0,8), execFileSync(\"echo\",[\"child ok\"]).toString().trim());
new Worker(\"require(\\\"worker_threads\\\").parentPort.postMessage(\\\"worker ok\\\")\",{eval:true}).on(\"message\",m=>console.log(m));"' 'worker ok'
    dc node-https toolchain "Node.js HTTPS request" 600 \
        '/opt/node/bin/node -e "require(\"https\").get(\"https://deb.debian.org/debian/dists/stable/Release\",r=>{console.log(\"status\",r.statusCode);r.resume()}).on(\"error\",e=>{console.log(e.message);process.exit(1)})"' 'status 200'
    dc npm-version toolchain "npm --version" 900 'PATH=/opt/node/bin:$PATH npm --version' '^[0-9]+\.'
    dc go-version toolchain "Go go version" 300 \
        's=$(date +%s%N); /usr/local/go/bin/go version; echo "ms=$(( ($(date +%s%N) - s) / 1000000 ))"' 'go version go1'
    dc go-build toolchain "Go build and run hello" 2400 \
        'export PATH=/usr/local/go/bin:$PATH GOCACHE=/tmp/gocache GOPATH=/tmp/gopath; mkdir -p /tmp/gh && cd /tmp/gh && printf "package main\nimport \"fmt\"\nfunc main(){ fmt.Println(\"hello from go\") }\n" >main.go && (test -f go.mod || go mod init gh) && s=$(date +%s) && go build -o gh . && ./gh && echo "build_seconds=$(( $(date +%s) - s ))"' 'hello from go'
    dc dotnet-info toolchain ".NET runtime --info" 600 \
        's=$(date +%s%N); /opt/dotnet/dotnet --list-runtimes; DOTNET_CLI_TELEMETRY_OPTOUT=1 /opt/dotnet/dotnet --info | head -12; echo "ms=$(( ($(date +%s%N) - s) / 1000000 ))"' 'Microsoft.NETCore.App'
    if [ -f "$OUT/dotnet-hello.txt" ]; then
        dc dotnet-hello toolchain ".NET console program ($(cat "$OUT/dotnet-hello.txt"))" 900 \
            's=$(date +%s%N); DOTNET_ROLL_FORWARD=Major /opt/dotnet/dotnet /opt/dotnet-hello/hello.dll; echo "ms=$(( ($(date +%s%N) - s) / 1000000 ))"' 'Hello'
        dc dotnet-hello-nojit toolchain ".NET console program, DOTNET_TieredCompilation=0 DOTNET_TC_QuickJitForLoops=1" 900 \
            'DOTNET_ROLL_FORWARD=Major DOTNET_TieredPGO=0 DOTNET_TieredCompilation=0 /opt/dotnet/dotnet /opt/dotnet-hello/hello.dll' 'Hello'
    else
        record toolchain ".NET console program" skip "the runner has no .NET SDK to build a test program; only the runtime host was started"
    fi
    dc rustup-version toolchain "rustup-init --version" 300 '/root/rustup-init --version' 'rustup-init'
    dc rustup-install toolchain "rustup-init minimal stable toolchain" 3600 \
        's=$(date +%s); /root/rustup-init -y --no-modify-path --profile minimal --default-toolchain stable 2>&1 | tail -n 8; echo "install_seconds=$(( $(date +%s) - s ))"; du -sh /root/.rustup 2>/dev/null' 'installed'
    dc rustc-version toolchain "rustc --version" 600 \
        's=$(date +%s%N); /root/.cargo/bin/rustc --version; echo "ms=$(( ($(date +%s%N) - s) / 1000000 ))"' '^rustc 1'
    dc cargo-run toolchain "cargo build and run hello" 3600 \
        'export PATH=/root/.cargo/bin:$PATH; cd /tmp && rm -rf hr && cargo new -q hr && cd hr && s=$(date +%s) && cargo run -q && echo "build_seconds=$(( $(date +%s) - s ))"' 'Hello, world'
}

proot_tests() {
    AREA=proot
    check apk-proot proot "apk add proot" 900 'apk add --no-cache proot 2>&1 | tail -n 2; proot --version | head -3' 'proot'
    check proot-true proot "proot -r debian /bin/true" 300 "proot -r $D -b /proc -b /dev /bin/true && echo proot-ok" 'proot-ok'
    check proot-noseccomp proot "PROOT_NO_SECCOMP=1 proot" 300 "PROOT_NO_SECCOMP=1 proot -r $D -b /proc -b /dev /bin/cat /etc/debian_version" '^[0-9]+\.'
    check proot-bash proot "proot bash -c" 600 \
        "s=\$(date +%s%N); PROOT_NO_SECCOMP=1 proot -r $D -b /proc -b /dev /usr/bin/env -i PATH=$GUEST_PATH /bin/bash -c 'echo \$BASH_VERSION; ls /usr | wc -l'; echo ms=\$(( (\$(date +%s%N) - s) / 1000000 ))" 'ms='
}

case "${1:-}" in
prepare) prepare ;;
base) base ;;
toolchains) toolchains ;;
proot) proot_tests ;;
*) echo "usage: $0 prepare|base|toolchains|proot" >&2; exit 2 ;;
esac
exit 0
