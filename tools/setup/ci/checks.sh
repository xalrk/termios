#!/bin/sh
# Everyday-command checks for docs/TOOL_COMPATIBILITY.md. The same script runs
# inside the emulated guest and in a native chroot of the same Alpine release.
#
#   sh checks.sh list            id|profile|timeout|slow|title, one per line
#   sh checks.sh prepare ID      untimed set-up (copies inputs, starts nothing)
#   sh checks.sh run ID          the timed command
#
# Environment: ASSETS (inputs, read-only), CHECK_SIDE (guest or native).
# "slow" is the time in seconds above which a passing check counts as too
# slow for interactive use.

ASSETS=${ASSETS:-/mnt/assets}
W=/root/w
SIDE=${CHECK_SIDE:-guest}
if [ "$SIDE" = native ]; then PORT_OFFSET=10; else PORT_OFFSET=0; fi

list() {
    cat <<'EOF'
git-clone|base|900|120|git clone (file://) of this repository: full history
git-status|base|300|10|git status in that clone after editing two files
git-log|base|300|30|git log over the whole history, then log -p of the last 50 commits
git-commit|base|300|10|git commit -a of the edited files
git-clone-https|base|900|120|git clone --depth 1 over HTTPS from GitHub
curl-https|base|300|30|curl over HTTPS: Alpine package index (about 1 MB)
find-rg|base|300|30|find all files, then rg for a word across the clone
tar-create|base|1800|300|tar -cf of 256 MiB of mixed files
gzip|base|2400|600|gzip -6 of the 256 MiB tar
gunzip-extract|base|1800|300|tar -xzf of the gzip archive
xz|base|3600|900|xz -1 -T1 of the 256 MiB tar
zstd|base|1800|300|zstd -3 of the 256 MiB tar, then zstd -d
stdout-guest-file|base|120|10|Rust programs (rg, fd) with stdout redirected to a file in the guest
cli-stdout-file|base|120|10|the same with the ish process's own stdout redirected to a host file (Linux CLI)
tmux|base|300|30|tmux: start a server, run a command in a pane, read the pane
setup-rerun|base|900|300|termios setup base --yes again (nothing to change)
doctor|base|300|60|termios setup doctor
ssh-localhost|git-ssh|600|60|sshd on 127.0.0.1 and ssh to it with the new key
gh-api|github-cli|300|60|gh api (authenticated HTTPS request from a Go program)
sqlite-queries|sqlite|600|60|sqlite3: 200k-row insert, index, group-by and join
glibc-hello|glibc-compat|120|10|run a small C program built against glibc
glibc-jq|glibc-compat|120|10|run Ubuntu's jq (glibc build with its libraries)
npm-ci-test|node|1800|300|npm ci of a small pure-JavaScript project, then npm test
pnpm-yarn|node|600|120|pnpm --version and yarn --version
bun-install-run|bun|900|120|bun install of the same project, then run it
pip-pure|python|900|180|pip install of a pure-Python wheel (hash-pinned) in a venv
pip-wheel|python|900|180|pip install of a musllinux AArch64 wheel (markupsafe)
uv-venv|python|900|180|uv venv and uv pip install of the same wheels
http-server|python|300|30|python -m http.server and a request to it
ruby-gem|ruby|600|60|ruby: run a script and list gems
php-cli|php|300|30|php: run a script
lua-run|lua|300|30|lua5.4: run a script
c-hello|c-cpp|600|60|compile and run hello world with gcc and with clang
c-lua-build|c-cpp|3600|900|make of the Lua 5.4.8 sources (about 30 C files), then run lua
cargo-build|rust|3600|900|cargo build of a tiny crate, then run it
go-build|go|3600|900|go build of a tiny module with an empty build cache, then run it
zig-build|zig|3600|900|zig build-exe of hello world with an empty cache, then run it
java-hello|java|1800|300|javac and java of hello world
EOF
}

die() { echo "checks.sh: $*" >&2; exit 2; }

ensure_clone() {
    [ -d "$W/repo/.git" ] && return 0
    mkdir -p "$W"
    git clone -q "file://$ASSETS/repo.git" "$W/repo"
}

ensure_tar() {
    [ -f "$W/data.tar" ] && return 0
    mkdir -p "$W"
    rm -rf "$W/data"
    cp -r "$ASSETS/data" "$W/data" && tar -cf "$W/data.tar" -C "$W" data
}

# retry N CMD...: run CMD once a second until it succeeds, at most N times.
retry() {
    _n=$1
    shift
    while :; do
        "$@" && return 0
        _n=$((_n - 1))
        [ "$_n" -gt 0 ] || return 1
        sleep 1
    done
}

prepare() {
    case $1 in
        git-clone) rm -rf "$W/repo"; mkdir -p "$W" ;;
        git-status) ensure_clone && echo "// edited" >> "$W/repo/README.md" && echo edited >> "$W/repo/Makefile" ;;
        git-log) ensure_clone ;;
        git-commit) ensure_clone && echo "// edited again" >> "$W/repo/README.md" ;;
        git-clone-https) rm -rf "$W/https-clone"; mkdir -p "$W" ;;
        find-rg) ensure_clone ;;
        tar-create) rm -rf "$W/data" "$W/data.tar"; mkdir -p "$W" && cp -r "$ASSETS/data" "$W/data" ;;
        gzip) ensure_tar && rm -f "$W/data.tar.gz" ;;
        gunzip-extract) ensure_tar && { [ -f "$W/data.tar.gz" ] || gzip -1 -k "$W/data.tar"; } && rm -rf "$W/extract" ;;
        xz) ensure_tar && rm -f "$W/data.tar.xz" ;;
        zstd) ensure_tar && rm -f "$W/data.tar.zst" "$W/data.tar.out" ;;
        ssh-localhost)
            apk add -q openssh-server >/dev/null || return 1
            ssh-keygen -A >/dev/null || return 1
            mkdir -p /root/.ssh && chmod 700 /root/.ssh
            cat /root/.ssh/id_ed25519.pub > /root/.ssh/authorized_keys && chmod 600 /root/.ssh/authorized_keys
            ;;
        gh-api) [ -s "$ASSETS/gh-token" ] || { echo "no token supplied" >&2; return 1; } ;;
        npm-ci-test) rm -rf "$W/npm-project"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/npm-project" "$W/npm-project" ;;
        bun-install-run) rm -rf "$W/bun-project"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/npm-project" "$W/bun-project" && rm -f "$W/bun-project/package-lock.json" ;;
        pip-pure) rm -rf "$W/venv-pure"; mkdir -p "$W" && python3 -m venv "$W/venv-pure" ;;
        pip-wheel) rm -rf "$W/venv-wheel"; mkdir -p "$W" && python3 -m venv "$W/venv-wheel" ;;
        uv-venv) rm -rf "$W/venv-uv"; mkdir -p "$W" ;;
        http-server) mkdir -p "$W/www" && head -c 1048576 /dev/zero | tr '\0' 'x' > "$W/www/blob.txt" ;;
        c-hello) rm -rf "$W/c-hello"; mkdir -p "$W/c-hello" && cp "$ASSETS/fixtures/hello.c" "$W/c-hello/" ;;
        c-lua-build) rm -rf "$W/lua-5.4.8"; mkdir -p "$W" && tar -xzf "$ASSETS/lua-5.4.8.tar.gz" -C "$W" ;;
        cargo-build) rm -rf "$W/hello-crate"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/hello-crate" "$W/hello-crate" ;;
        go-build) rm -rf "$W/hello-go" "$W/gocache"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/hello-go" "$W/hello-go" ;;
        zig-build) rm -rf "$W/hello-zig"; mkdir -p "$W/hello-zig" && cp "$ASSETS/fixtures/hello.zig" "$W/hello-zig/" ;;
        java-hello) rm -rf "$W/java"; mkdir -p "$W/java" && cp "$ASSETS/fixtures/Hello.java" "$W/java/" ;;
        *) : ;;
    esac
}

run() {
    case $1 in
        git-clone)
            git clone -q "file://$ASSETS/repo.git" "$W/repo" &&
                echo "commits: $(git -C "$W/repo" rev-list --count HEAD), files: $(git -C "$W/repo" ls-files | wc -l)" ;;
        git-status) git -C "$W/repo" status --porcelain ;;
        git-log)
            echo "commits: $(git -C "$W/repo" log --oneline | wc -l)" &&
                git -C "$W/repo" log -p -50 > /dev/null ;;
        git-commit) git -C "$W/repo" -c user.name=check -c user.email=check@example.invalid commit -q -a -m "check commit" && git -C "$W/repo" log --oneline -1 ;;
        git-clone-https) git clone -q --depth 1 https://github.com/xalrk/termios "$W/https-clone" && git -C "$W/https-clone" log --oneline -1 ;;
        curl-https)
            curl -fsS -o "$W/APKINDEX.tar.gz" "https://dl-cdn.alpinelinux.org/alpine/v$(cut -d. -f1,2 /etc/alpine-release)/main/$(apk --print-arch)/APKINDEX.tar.gz" &&
                ls -l "$W/APKINDEX.tar.gz" | awk '{ print $5 " bytes" }' ;;
        find-rg)
            # Command substitution keeps rg's exit status, which a pipe to wc would hide.
            _found=$(find "$W/repo" -type f) && _matches=$(rg -c -i syscall "$W/repo") &&
                echo "files: $(printf '%s\n' "$_found" | wc -l), rg matches in $(printf '%s\n' "$_matches" | wc -l) files" ;;
        tar-create) tar -cf "$W/data.tar" -C "$W" data && ls -l "$W/data.tar" | awk '{ print $5 " bytes" }' ;;
        gzip) gzip -6 -k "$W/data.tar" && ls -l "$W/data.tar.gz" | awk '{ print $5 " bytes" }' ;;
        gunzip-extract) mkdir -p "$W/extract" && tar -xzf "$W/data.tar.gz" -C "$W/extract" && du -s "$W/extract" ;;
        xz) xz -1 -T1 -k "$W/data.tar" && ls -l "$W/data.tar.xz" | awk '{ print $5 " bytes" }' ;;
        zstd) zstd -q -3 -k "$W/data.tar" && zstd -q -d -o "$W/data.tar.out" "$W/data.tar.zst" && cmp "$W/data.tar" "$W/data.tar.out" && ls -l "$W/data.tar.zst" | awk '{ print $5 " bytes" }' ;;
        stdout-guest-file)
            mkdir -p "$W" && rg --version > "$W/rg.txt" && fd --version > "$W/fd.txt" && head -n 1 "$W/rg.txt" "$W/fd.txt" ;;
        cli-stdout-file) rg --version | head -n 1 >&2 && rg --version && fd --version ;;
        tmux)
            _s=termios-check-$$
            tmux -L "$_s" new-session -d -s main -x 80 -y 24 'echo pane-says-hello; sleep 60' || return 1
            _ok=1
            _i=0
            while [ "$_i" -lt 30 ]; do
                if tmux -L "$_s" capture-pane -p -t main | grep -q pane-says-hello; then _ok=0; break; fi
                sleep 1
                _i=$((_i + 1))
            done
            tmux -L "$_s" kill-server
            [ "$_ok" = 0 ] && echo "pane output read back" ;;
        setup-rerun) termios-setup base --yes | tail -n 3 ;;
        doctor) termios-setup doctor ;;
        ssh-localhost)
            _port=$((2222 + PORT_OFFSET))
            /usr/sbin/sshd -o "ListenAddress=127.0.0.1:$_port" -o PidFile=/tmp/sshd-check.pid || return 1
            retry 60 ssh -p "$_port" -i /root/.ssh/id_ed25519 -o BatchMode=yes -o StrictHostKeyChecking=no \
                -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 -o LogLevel=ERROR root@127.0.0.1 'echo ssh-ok from $(uname -m)'
            _rc=$?
            kill "$(cat /tmp/sshd-check.pid)" 2>/dev/null
            return $_rc ;;
        gh-api) GH_TOKEN=$(cat "$ASSETS/gh-token") gh api repos/xalrk/termios --jq .full_name ;;
        sqlite-queries)
            sqlite3 "$W/check.db" <<'EOF'
drop table if exists items; drop table if exists groups;
create table items(id integer primary key, grp integer, val real, name text);
create table groups(id integer primary key, label text);
with recursive n(i) as (select 1 union all select i + 1 from n where i < 200000)
insert into items(grp, val, name) select i % 97, (i * 7919) % 1000 / 10.0, 'item-' || i from n;
with recursive n(i) as (select 0 union all select i + 1 from n where i < 96)
insert into groups select i, 'group-' || i from n;
create index items_grp on items(grp);
select count(*), round(sum(val), 1) from items;
select g.label, count(*), round(avg(i.val), 2) from items i join groups g on g.id = i.grp group by g.label order by 2 desc, 1 limit 3;
EOF
            ;;
        glibc-hello) "$ASSETS/glibc/hello-glibc" ;;
        glibc-jq) echo '{"a":[1,2,3]}' | LD_LIBRARY_PATH="$ASSETS/glibc/lib" "$ASSETS/glibc/jq" -c '.a | map(. * 2)' ;;
        npm-ci-test) cd "$W/npm-project" && npm ci --ignore-scripts --no-audit --no-fund && npm test ;;
        pnpm-yarn) pnpm --version && yarn --version ;;
        bun-install-run)
            cd "$W/bun-project" && bun install --ignore-scripts &&
                bun -e 'const m = require("./index.js"); const v = m.newest(["1.2.3", "1.10.0"]); if (v !== "1.10.0") process.exit(1); console.log(m.describeRelease(v, "3d"))' ;;
        pip-pure)
            "$W/venv-pure/bin/pip" install -q --disable-pip-version-check --require-hashes -r "$ASSETS/fixtures/pip-pure.txt" &&
                "$W/venv-pure/bin/python" -c 'import six; print("six", six.__version__)' ;;
        pip-wheel)
            "$W/venv-wheel/bin/pip" install -q --disable-pip-version-check --only-binary=:all: --require-hashes -r "$ASSETS/fixtures/pip-wheel.txt" &&
                "$W/venv-wheel/bin/python" -c 'import markupsafe; print(markupsafe.escape("<ok>"), markupsafe._speedups.__file__.rsplit("/", 1)[1])' ;;
        uv-venv)
            export UV_PYTHON_DOWNLOADS=never
            uv venv -q --python /usr/bin/python3 "$W/venv-uv" &&
                VIRTUAL_ENV="$W/venv-uv" uv pip install -q --only-binary :all: --require-hashes -r "$ASSETS/fixtures/pip-wheel.txt" -r "$ASSETS/fixtures/pip-pure.txt" &&
                "$W/venv-uv/bin/python" -c 'import markupsafe, six; print("uv ok")' ;;
        http-server)
            _port=$((8765 + PORT_OFFSET))
            python3 -m http.server "$_port" --bind 127.0.0.1 --directory "$W/www" >/dev/null 2>&1 &
            _pid=$!
            retry 60 python3 -c "import urllib.request as u; d = u.urlopen('http://127.0.0.1:$_port/blob.txt', timeout=30).read(); print(len(d), 'bytes'); assert len(d) == 1048576"
            _rc=$?
            kill "$_pid"
            return $_rc ;;
        ruby-gem) ruby -e 'h = Hash.new(0); %w[a b a c a].each { |w| h[w] += 1 }; puts h.max_by { |_, v| v }.inspect' && gem list --local | wc -l ;;
        php-cli) php85 -r '$a = array_map(fn($x) => $x * $x, range(1, 10)); echo array_sum($a), " ", json_encode(["ok" => true]), "\n";' ;;
        lua-run) lua5.4 -e 'local t = {} for i = 1, 100000 do t[i] = i * i end print(#t, t[100000])' ;;
        c-hello)
            cd "$W/c-hello" && gcc -O2 -o hello-gcc hello.c && ./hello-gcc && clang -O2 -o hello-clang hello.c && ./hello-clang ;;
        c-lua-build)
            make -C "$W/lua-5.4.8" -j2 linux > "$W/lua-build.log" 2>&1 || { tail -n 20 "$W/lua-build.log"; return 1; }
            "$W/lua-5.4.8/src/lua" -e 'print(_VERSION .. " built")' ;;
        cargo-build) cd "$W/hello-crate" && cargo build --offline --quiet && ./target/debug/hello-crate ;;
        go-build) cd "$W/hello-go" && GOCACHE="$W/gocache" GOTOOLCHAIN=local GOFLAGS=-mod=mod go build -o hello . && ./hello ;;
        zig-build) cd "$W/hello-zig" && ZIG_GLOBAL_CACHE_DIR="$W/hello-zig/cache" zig build-exe hello.zig && ./hello ;;
        java-hello) cd "$W/java" && /usr/lib/jvm/default-jvm/bin/javac Hello.java && /usr/lib/jvm/default-jvm/bin/java -cp . Hello ;;
        *) die "unknown check: $1" ;;
    esac
}

case ${1-} in
    list) list ;;
    prepare) [ -n "${2-}" ] || die "usage: checks.sh prepare ID"; prepare "$2" ;;
    run) [ -n "${2-}" ] || die "usage: checks.sh run ID"; run "$2" ;;
    *) die "usage: checks.sh list | prepare ID | run ID" ;;
esac
