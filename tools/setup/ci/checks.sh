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
git-status-default|base|300|10|tuning: 3 x git status, default settings
git-status-tuned|base|300|10|tuning: 3 x git status with feature.manyFiles (index v4, untracked cache)
git-gc|base|1800|300|git gc of the clone (what gc.auto eventually triggers)
git-clone-https|base|900|120|git clone --depth 1 over HTTPS from GitHub
curl-https|base|300|30|curl over HTTPS: Alpine package index (about 1 MB)
find-rg|base|300|30|find all files, then rg for a word across the clone
tar-create|base|1800|300|tar -cf of 256 MiB of mixed files
gzip|base|2400|600|gzip -6 of the 256 MiB tar
gunzip-extract|base|1800|300|tar -xzf of the gzip archive
xz|base|3600|900|xz -1 -T1 of the 256 MiB tar
xz-threads|base|3600|900|tuning: xz -1 -T0 (one thread per CPU) of the 256 MiB tar
gzip-fast|base|2400|600|tuning: gzip -1 of the 256 MiB tar
zstd|base|1800|300|zstd -3 of the 256 MiB tar, then zstd -d
zstd-threads|base|1800|300|tuning: zstd -3 -T0 of the 256 MiB tar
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
node-fetch|node|600|120|node: fetch() from servers on 127.0.0.1, with answers it must take and answers it must refuse
npm-ci-default|node|1800|300|tuning: npm ci of the project with npm's default settings (cold cache)
npm-ci-tuned|node|1800|300|tuning: npm ci of the project with the profile's ~/.npmrc (cold cache)
npm-ci-test|node|1800|300|npm ci of a small pure-JavaScript project with the profile's ~/.npmrc (cold cache), then npm test
npm-ci-warm|node|1800|300|tuning: npm ci again with the profile's ~/.npmrc and a warm cache (prefer-offline)
pnpm-yarn|node|600|120|pnpm --version and yarn --version
bun-install-run|bun|900|120|bun install of the same project, then run it
pip-pure|python|900|180|pip install of a pure-Python wheel (hash-pinned) in a venv
pip-wheel|python|900|180|pip install of a musllinux AArch64 wheel (markupsafe)
pip-compile|python|900|180|tuning: pip install of pygments (compiles bytecode, the default), then two imports
pip-nocompile|python|900|180|tuning: pip install --no-compile of pygments, then two imports
uv-venv|python|900|180|uv venv and uv pip install of the same wheels
http-server|python|300|30|python -m http.server and a request to it
ruby-gem|ruby|600|60|ruby: run a script and list gems
php-cli|php|300|30|php: run a script
lua-run|lua|300|30|lua5.4: run a script
c-hello|c-cpp|600|60|compile and run hello world with gcc and with clang
c-lua-build|c-cpp|3600|900|make -j2 of the Lua 5.4.8 sources (about 30 C files), then run lua
c-lua-build-j1|c-cpp|3600|900|tuning: the same with make -j1
c-lua-build-j4|c-cpp|3600|900|tuning: the same with make -j4
cargo-build|rust|3600|900|cargo build of a tiny crate, then run it
go-build|go|3600|900|go build of a tiny module with an empty build cache, then run it
zig-build|zig|3600|900|zig build-exe of hello world with an empty cache, then run it
java-hello|java|1800|300|javac and java of hello world
login-hint|base|120|10|the first-run hint at login: shown before termios setup base, gone after
install-cut-off|base|900|300|a first installation of tools ended in the middle five times, then finished by the next session
broken-shell|base|300|60|login-as for a user whose login shell is gone, empty, or without its loader starts ash as that user
archive-install|base|300|60|install.sh from a source copy into ~/.local, then that copy lists profiles
agent-doctor|agent-cli|600|60|termios setup doctor agent
redis-service|base|600|60|redis as a termios service: start, PING, SET and GET on 127.0.0.1 with the password, refused without it, stop
nginx-service|base|600|60|nginx as a termios service: start, GET / on 127.0.0.1, stop
postgres-service|base|900|300|PostgreSQL as a termios service: initdb, start, select 1 over the Unix socket and on 127.0.0.1 with the password, refused without it, stop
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

# retry_within SECONDS CMD...: run CMD once a second until it succeeds or
# SECONDS have passed since the first try.
retry_within() {
    _end=$(($(date +%s) + $1))
    shift
    while :; do
        "$@" && return 0
        [ "$(date +%s)" -lt "$_end" ] || return 1
        sleep 1
    done
}

# service_probe [--within SECONDS] NAME PROBE...: start the termios service
# NAME (added by the caller), run PROBE once a second until it succeeds (at
# most 120 times, or until SECONDS have passed), then stop the service. On
# failure the end of the service's log goes to stderr.
service_probe() {
    _within=
    if [ "$1" = --within ]; then
        _within=$2
        shift 2
    fi
    _service=$1
    shift
    termios-service start "$_service" || { tail -n 30 "/root/.termios/services/$_service/log" >&2; return 1; }
    if [ -n "$_within" ]; then
        retry_within "$_within" "$@"
    else
        retry 120 "$@"
    fi
    _rc=$?
    termios-service stop "$_service" || _rc=1
    [ "$_rc" = 0 ] || tail -n 30 "/root/.termios/services/$_service/log" >&2
    return $_rc
}

# redis-cli with the password from the configuration file, as documented.
redis_auth_cli() {
    REDISCLI_AUTH=$(sed -n 's/^requirepass //p' /etc/redis-auth.conf) redis-cli "$@"
}

# With the password: PING, SET and GET. Without it: refused.
redis_answers() {
    [ "$(redis_auth_cli -h 127.0.0.1 -p "$1" ping 2>/dev/null)" = PONG ] &&
        redis_auth_cli -h 127.0.0.1 -p "$1" set termios-check ok > /dev/null &&
        [ "$(redis_auth_cli -h 127.0.0.1 -p "$1" get termios-check)" = ok ] || return 1
    _out=$(env -u REDISCLI_AUTH redis-cli -h 127.0.0.1 -p "$1" ping 2>&1)
    case $_out in
        *NOAUTH*) ;;
        *) echo "redis without the password answered: $_out" >&2; return 1 ;;
    esac
}

# One GET of at most 5 s: an nginx that accepts and never answers (no
# worker) fails the check in about a minute.
nginx_answers() {
    [ "$(timeout 5 wget -q -T 4 -O - "http://127.0.0.1:$1/" 2>/dev/null)" = 'served by nginx' ]
}

# select 1 over the Unix socket and over TCP with the password from
# ~/.pgpass; over TCP without a password: refused.
postgres_answers() {
    [ "$(PGCONNECT_TIMEOUT=10 timeout 20 psql -h /tmp -p "$1" -U postgres -Atc 'select 1' 2>/dev/null)" = 1 ] &&
        [ "$(PGCONNECT_TIMEOUT=10 timeout 20 psql -h 127.0.0.1 -p "$1" -U postgres -Atc 'select 1' 2>/dev/null)" = 1 ] ||
        return 1
    if PGCONNECT_TIMEOUT=10 PGPASSFILE=/nonexistent timeout 20 env -u PGPASSWORD \
            psql -w -h 127.0.0.1 -p "$1" -U postgres -Atc 'select 1' > /dev/null 2>&1; then
        echo 'postgres over TCP without the password answered' >&2
        return 1
    fi
}

prepare() {
    case $1 in
        redis-service) apk add -q redis > /dev/null ;;
        nginx-service)
            apk add -q nginx > /dev/null || return 1
            mkdir -p /var/lib/nginx/html && echo 'served by nginx' > /var/lib/nginx/html/index.html &&
                printf 'server {\n\tlisten 127.0.0.1:%s;\n\troot /var/lib/nginx/html;\n}\n' \
                    "$((8080 + PORT_OFFSET))" > /etc/nginx/http.d/default.conf &&
                sed -i 's/^worker_processes .*/worker_processes 1;/' /etc/nginx/nginx.conf &&
                grep -qx 'worker_processes 1;' /etc/nginx/nginx.conf ;;
        postgres-service) apk add -q postgresql > /dev/null && rm -rf /var/lib/postgresql/data ;;
        git-clone) rm -rf "$W/repo"; mkdir -p "$W" ;;
        git-status) ensure_clone && echo "// edited" >> "$W/repo/README.md" && echo edited >> "$W/repo/Makefile" ;;
        git-log) ensure_clone ;;
        git-commit) ensure_clone && echo "// edited again" >> "$W/repo/README.md" ;;
        git-status-default) ensure_clone && git -C "$W/repo" config feature.manyFiles false && git -C "$W/repo" config core.untrackedCache false &&
            git -C "$W/repo" update-index --index-version 2 && git -C "$W/repo" status --porcelain > /dev/null ;;
        git-status-tuned) ensure_clone && git -C "$W/repo" config feature.manyFiles true && git -C "$W/repo" config core.untrackedCache true &&
            git -C "$W/repo" update-index --index-version 4 && git -C "$W/repo" status --porcelain > /dev/null && git -C "$W/repo" status --porcelain > /dev/null ;;
        git-gc) ensure_clone ;;
        git-clone-https) rm -rf "$W/https-clone"; mkdir -p "$W" ;;
        find-rg) ensure_clone ;;
        tar-create) rm -rf "$W/data" "$W/data.tar"; mkdir -p "$W" && cp -r "$ASSETS/data" "$W/data" ;;
        gzip) ensure_tar && rm -f "$W/data.tar.gz" ;;
        gunzip-extract) ensure_tar && { [ -f "$W/data.tar.gz" ] || gzip -1 -k "$W/data.tar"; } && rm -rf "$W/extract" ;;
        xz|xz-threads) ensure_tar && rm -f "$W/data.tar.xz" ;;
        gzip-fast) ensure_tar && rm -f "$W/data.tar.gz" ;;
        zstd-threads) ensure_tar && rm -f "$W/data.tar.zst" ;;
        zstd) ensure_tar && rm -f "$W/data.tar.zst" "$W/data.tar.out" ;;
        ssh-localhost)
            apk add -q openssh-server >/dev/null || return 1
            ssh-keygen -A >/dev/null || return 1
            mkdir -p /root/.ssh && chmod 700 /root/.ssh
            cat /root/.ssh/id_ed25519.pub > /root/.ssh/authorized_keys && chmod 600 /root/.ssh/authorized_keys
            ;;
        gh-api) [ -s "$ASSETS/gh-token" ] || { echo "no token supplied" >&2; return 1; } ;;
        npm-ci-test|npm-ci-default|npm-ci-tuned) rm -rf "$W/npm-project" /root/.npm; mkdir -p "$W" && cp -r "$ASSETS/fixtures/npm-project" "$W/npm-project" ;;
        npm-ci-warm) rm -rf "$W/npm-project" /root/.npm; mkdir -p "$W" && cp -r "$ASSETS/fixtures/npm-project" "$W/npm-project" &&
            (cd "$W/npm-project" && npm ci --ignore-scripts > /dev/null) && rm -rf "$W/npm-project/node_modules" ;;
        bun-install-run) rm -rf "$W/bun-project"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/npm-project" "$W/bun-project" && rm -f "$W/bun-project/package-lock.json" ;;
        pip-pure) rm -rf "$W/venv-pure"; mkdir -p "$W" && python3 -m venv "$W/venv-pure" ;;
        pip-wheel) rm -rf "$W/venv-wheel"; mkdir -p "$W" && python3 -m venv "$W/venv-wheel" ;;
        pip-compile|pip-nocompile) rm -rf "$W/venv-$1"; mkdir -p "$W" && python3 -m venv "$W/venv-$1" ;;
        uv-venv) rm -rf "$W/venv-uv"; mkdir -p "$W" ;;
        http-server) mkdir -p "$W/www" && head -c 1048576 /dev/zero | tr '\0' 'x' > "$W/www/blob.txt" ;;
        c-hello) rm -rf "$W/c-hello"; mkdir -p "$W/c-hello" && cp "$ASSETS/fixtures/hello.c" "$W/c-hello/" ;;
        c-lua-build|c-lua-build-j1|c-lua-build-j4) rm -rf "$W/lua-5.4.8"; mkdir -p "$W" && tar -xzf "$ASSETS/lua-5.4.8.tar.gz" -C "$W" ;;
        cargo-build) rm -rf "$W/hello-crate"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/hello-crate" "$W/hello-crate" ;;
        go-build) rm -rf "$W/hello-go" "$W/gocache"; mkdir -p "$W" && cp -r "$ASSETS/fixtures/hello-go" "$W/hello-go" ;;
        zig-build) rm -rf "$W/hello-zig"; mkdir -p "$W/hello-zig" && cp "$ASSETS/fixtures/hello.zig" "$W/hello-zig/" ;;
        java-hello) rm -rf "$W/java"; mkdir -p "$W/java" && cp "$ASSETS/fixtures/Hello.java" "$W/java/" ;;
        *) : ;;
    esac
}

run() {
    case $1 in
        node-fetch) node "$ASSETS/fixtures/fetch.mjs" ;;
        git-clone)
            git clone -q "file://$ASSETS/repo.git" "$W/repo" &&
                echo "commits: $(git -C "$W/repo" rev-list --count HEAD), files: $(git -C "$W/repo" ls-files | wc -l)" ;;
        git-status) git -C "$W/repo" status --porcelain ;;
        git-log)
            echo "commits: $(git -C "$W/repo" log --oneline | wc -l)" &&
                git -C "$W/repo" log -p -50 > /dev/null ;;
        git-commit) git -C "$W/repo" -c user.name=check -c user.email=check@example.invalid commit -q -a -m "check commit" && git -C "$W/repo" log --oneline -1 ;;
        git-status-default|git-status-tuned)
            for _i in 1 2 3; do git -C "$W/repo" status --porcelain > /dev/null || return 1; done
            echo "feature.manyFiles=$(git -C "$W/repo" config --get feature.manyFiles || echo unset)" ;;
        git-gc) git -C "$W/repo" gc --quiet && git -C "$W/repo" count-objects -vH | grep size-pack ;;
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
        xz-threads) xz -1 -T0 -k "$W/data.tar" && ls -l "$W/data.tar.xz" | awk '{ print $5 " bytes" }' ;;
        gzip-fast) gzip -1 -k "$W/data.tar" && ls -l "$W/data.tar.gz" | awk '{ print $5 " bytes" }' ;;
        zstd-threads) zstd -q -3 -T0 -k "$W/data.tar" && ls -l "$W/data.tar.zst" | awk '{ print $5 " bytes" }' ;;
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
        npm-ci-default)
            # npm's defaults: an empty user config instead of the profile's ~/.npmrc.
            : > "$W/empty-npmrc"
            cd "$W/npm-project" && npm ci --ignore-scripts --userconfig "$W/empty-npmrc" ;;
        npm-ci-test) cd "$W/npm-project" && npm ci --ignore-scripts && npm test ;;
        npm-ci-warm|npm-ci-tuned) cd "$W/npm-project" && npm ci --ignore-scripts ;;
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
        pip-compile|pip-nocompile)
            # Install, then start Python twice with the imports; print each time.
            python3 - "$W/venv-$1" "$1" "$ASSETS/fixtures/pip-many-modules.txt" <<'PY'
import subprocess, sys, time
venv, kind, req = sys.argv[1:4]
cmd = [venv + '/bin/pip', 'install', '-q', '--disable-pip-version-check', '--require-hashes', '-r', req]
if kind == 'pip-nocompile':
    cmd.insert(2, '--no-compile')
t = time.time()
subprocess.run(cmd, check=True)
times = ['install %.1f s' % (time.time() - t)]
for i in (1, 2):
    t = time.time()
    subprocess.run([venv + '/bin/python', '-c', 'import pygments.lexers.python, pygments.formatters.terminal256, pygments.styles'], check=True)
    times.append('import %d %.1f s' % (i, time.time() - t))
print(', '.join(times))
PY
            ;;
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
        c-lua-build|c-lua-build-j1|c-lua-build-j4)
            _jobs=2
            case $1 in *-j1) _jobs=1 ;; *-j4) _jobs=4 ;; esac
            make -C "$W/lua-5.4.8" -j"$_jobs" linux > "$W/lua-build.log" 2>&1 || { tail -n 20 "$W/lua-build.log"; return 1; }
            "$W/lua-5.4.8/src/lua" -e 'print(_VERSION .. " built")' ;;
        cargo-build) cd "$W/hello-crate" && cargo build --offline --quiet && ./target/debug/hello-crate ;;
        go-build) cd "$W/hello-go" && GOCACHE="$W/gocache" GOTOOLCHAIN=local GOFLAGS=-mod=mod go build -o hello . && ./hello ;;
        zig-build) cd "$W/hello-zig" && ZIG_GLOBAL_CACHE_DIR="$W/hello-zig/cache" zig build-exe hello.zig && ./hello ;;
        login-hint)
            _m=/var/lib/termios-setup/applied/base
            mv "$_m" "$_m.away" || return 1
            _before=$(ash -il < /dev/null 2>&1)
            mv "$_m.away" "$_m"
            _after=$(ash -il < /dev/null 2>&1)
            printf 'before: %s\nafter: %s\n' "$_before" "$_after"
            case $_before in *"termios setup base"*) ;; *) return 1 ;; esac
            case $_after in *"termios setup base"*) return 1 ;; esac ;;
        install-cut-off)
            # login-as as the app starts it, with the real apk. SIGKILL for
            # all of the session's programs is what they get when iOS ends
            # the app.
            _s=/tmp/install-cut-off
            _p=/etc/termios-setup/profiles
            rm -rf "$_s"
            mkdir -p "$_s" "$_p"
            printf '# termios setup profile\n# name: cut-off\n# packages: gnupg gawk\n' > "$_p/cut-off.sh"
            echo cut-off > "$_s/pending-profiles"
            _u=$(awk -F: '$3 >= 1000 && $3 < 60000 { print $1; exit }' /etc/passwd)
            for _d in 1 2 3 5 8; do
                TERMIOS_LOGIN_STATE=$_s TERMIOS_LOGIN_PROGRAM=/bin/true setsid \
                    sh /usr/local/libexec/termios/login-as "$_u" > "$_s/out" 2>&1 < /dev/null &
                _pid=$!
                sleep "$_d"
                kill -9 "-$_pid" 2>/dev/null || break # finished before that
                wait "$_pid" 2>/dev/null
                echo "ended after $_d s, at: $(tail -n 1 "$_s/out")"
            done
            TERMIOS_LOGIN_STATE=$_s TERMIOS_LOGIN_PROGRAM=/bin/true \
                sh /usr/local/libexec/termios/login-as "$_u" > "$_s/out" 2>&1 < /dev/null
            tail -n 3 "$_s/out"
            _rc=0
            [ ! -e "$_s/pending-profiles" ] && gpg --version | head -n 1 && gawk 'BEGIN { print "gawk ok" }' &&
                apk info -e gnupg gawk || _rc=1
            apk del --quiet gnupg gawk
            rm -rf "$_s" "$_p/cut-off.sh"
            return $_rc ;;
        broken-shell)
            # With the real su, env, and loader. The session's commands come
            # on standard input; /bin/true stands for login.
            _s=/tmp/broken-shell
            rm -rf "$_s"
            mkdir -p "$_s/state" && chmod 755 "$_s"
            adduser -D -s "$_s/shell" shelltest || return 1
            _rc=0
            for _case in gone empty not-executable no-loader fine; do
                rm -f "$_s/shell"
                case $_case in
                    empty) : > "$_s/shell" ;;
                    no-loader) sed 's/ld-musl-/ld-gone-/' /bin/busybox > "$_s/shell" ;;
                    not-executable|fine) printf '#!/bin/sh\n' > "$_s/shell" ;;
                esac
                case $_case in gone|not-executable) ;; *) chmod 755 "$_s/shell" ;; esac
                echo 'echo "$(id -un) $0 $SHELL $HOME $(pwd)"' |
                    TERMIOS_LOGIN_STATE=$_s/state TERMIOS_LOGIN_PROGRAM=/bin/true \
                        sh /usr/local/libexec/termios/login-as shelltest > "$_s/out" 2>&1
                echo "$_case:"
                cat "$_s/out"
                if [ "$_case" = fine ]; then
                    [ ! -s "$_s/out" ] || _rc=1
                else
                    grep -qxF "termios: the login shell $_s/shell cannot be run; this session starts /bin/ash instead" "$_s/out" &&
                        grep -qxF -e 'shelltest -ash /bin/ash /home/shelltest /home/shelltest' "$_s/out" || _rc=1
                fi
            done
            deluser --remove-home shelltest
            rm -rf "$_s"
            return $_rc ;;
        archive-install)
            rm -rf /root/.local/share/termios /root/.local/bin/termios-setup
            sh "$ASSETS/setup/install.sh" && /root/.local/bin/termios-setup list | head -n 3 ;;
        agent-doctor) termios-setup doctor agent ;;
        # The service definitions of docs/JOB_SPOOL.md, "Server services",
        # with termios-service, which termios service runs.
        redis-service)
            _port=$((6379 + PORT_OFFSET))
            redis-server --version
            # Redis refuses to start on AArch64 when it cannot test the
            # kernel for a copy-on-write bug of some Linux versions.
            redis-server --check-system 2>&1 | tail -n 5
            (umask 077; printf 'requirepass %s\n' "$(head -c 24 /dev/urandom | base64)" > /etc/redis-auth.conf) ||
                return 1
            termios-service add redis --replace -- redis-server /etc/redis-auth.conf --bind 127.0.0.1 --port "$_port" \
                --dir /var/lib/redis --ignore-warnings ARM64-COW-BUG > /dev/null || return 1
            service_probe redis redis_answers "$_port" ;;
        nginx-service)
            _port=$((8080 + PORT_OFFSET))
            nginx -v 2>&1
            termios-service add nginx --replace -- nginx -g 'daemon off;' > /dev/null || return 1
            service_probe --within 60 nginx nginx_answers "$_port" ||
                { tail -n 20 /var/log/nginx/error.log >&2; ps -o pid,user,args >&2; return 1; } ;;
        postgres-service)
            _port=$((5432 + PORT_OFFSET))
            postgres --version
            su postgres -s /bin/sh -c 'umask 077; head -c 24 /dev/urandom | base64 > /var/lib/postgresql/password' ||
                return 1
            su postgres -s /bin/sh -c 'initdb -D /var/lib/postgresql/data -U postgres --auth-local=trust \
  --auth-host=scram-sha-256 --pwfile=/var/lib/postgresql/password' > /dev/null || return 1
            (umask 077; printf '127.0.0.1:%s:*:postgres:%s\n' "$_port" "$(cat /var/lib/postgresql/password)" > ~/.pgpass) ||
                return 1
            termios-service add postgresql --replace -- su postgres -s /bin/sh -c \
                "exec postgres -D /var/lib/postgresql/data -c listen_addresses=127.0.0.1 -p $_port -k /tmp" > /dev/null || return 1
            service_probe postgresql postgres_answers "$_port" ;;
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
