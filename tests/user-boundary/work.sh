#!/bin/sh
# Runs inside the guest as root after guest.sh (tests/user-boundary/run.sh
# with WORK=1; needs the network): ordinary work keeps working with the
# user boundary in place. apk as root; git, Python, Node.js, npm and a C
# build in the home of uid 1000; files in /tmp shared between root and the
# user as Linux allows. The last line is "work: N failure(s)".
B=/ub/bin
U=1000
failed=0
ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; failed=$((failed + 1)); }
as_user() { "$B/runas" "$U" "$U" env HOME="$H" PATH=/usr/local/bin:/usr/bin:/bin "$@"; }
H=$(awk -F: '$1 == "ubuser" { print $6 }' /etc/passwd)
[ -n "$H" ] || { bad "no user ubuser (run guest.sh first)"; echo "work: $failed failure(s)"; exit 1; }

# Root: packages.
test -s /etc/resolv.conf || echo "nameserver 1.1.1.1" > /etc/resolv.conf
pkgs="git python3 nodejs npm make gcc musl-dev"
if apk update >/dev/null 2>&1 && apk add --no-cache $pkgs >/dev/null 2>&1; then
    ok "root: apk add $pkgs"
else
    # The index is signature-checked either way.
    sed -i 's|https://|http://|g' /etc/apk/repositories
    if apk update >/dev/null 2>&1 && apk add --no-cache $pkgs >/dev/null 2>&1; then
        ok "root: apk add $pkgs (over HTTP)"
    else
        bad "root: apk add $pkgs"
    fi
fi
# The user cannot.
if as_user apk add --no-cache tree >/dev/null 2>&1; then
    bad "user: apk add succeeded"
else
    ok "user: apk add is refused"
fi

# The user: work in the home folder.
W=$H/work
as_user mkdir -p "$W"
if as_user sh -c "cd '$W' && git init -q repo && cd repo && git config user.name U && git config user.email u@example.invalid &&
        echo hello > a.txt && git add a.txt && git commit -qm first && git log --oneline | grep -q first"; then
    ok "user: git init, add, commit"
else
    bad "user: git"
fi
if [ "$(as_user python3 -c 'import os, json; print(json.dumps(os.getuid()))')" = "$U" ] &&
        as_user python3 -c "open('$W/py.txt', 'w').write('x')"; then
    ok "user: python3"
else
    bad "user: python3"
fi
if [ "$(as_user node -e 'console.log(process.getuid())')" = "$U" ]; then
    ok "user: node"
else
    bad "user: node"
fi
as_user mkdir -p "$W/pkg" "$W/app"
as_user sh -c "printf '{\"name\":\"ubpkg\",\"version\":\"1.0.0\",\"main\":\"index.js\"}\n' > '$W/pkg/package.json';
        echo 'module.exports = 42;' > '$W/pkg/index.js'"
if as_user sh -c "cd '$W/app' && npm init -y >/dev/null && npm install --offline --no-audit --no-fund ../pkg >/dev/null 2>&1 &&
        node -e 'process.exit(require(\"ubpkg\") === 42 ? 0 : 1)'"; then
    ok "user: npm install of a local package"
else
    bad "user: npm"
fi
as_user mkdir -p "$W/c"
as_user sh -c "printf 'int main(void) { return 7; }\n' > '$W/c/m.c'; printf 'm: m.c\n\tcc -O1 -o m m.c\n' > '$W/c/Makefile'"
as_user sh -c "cd '$W/c' && make -s >/dev/null 2>&1 && ./m"
if [ $? = 7 ]; then ok "user: make and cc in the home folder"; else bad "user: C build"; fi

# /tmp: shared as Linux allows.
echo root > /tmp/ub-root-file && chmod 644 /tmp/ub-root-file
as_user sh -c 'echo user > /tmp/ub-user-file'
[ "$(as_user cat /tmp/ub-root-file)" = root ] && ok "user: read a file of root in /tmp" || bad "user: read root's /tmp file"
[ "$(cat /tmp/ub-user-file)" = user ] && ok "root: read a file of the user in /tmp" || bad "root: read the user's /tmp file"
if as_user rm -f /tmp/ub-root-file 2>/dev/null && [ ! -e /tmp/ub-root-file ]; then
    bad "user: removed a file of root in /tmp"
else
    ok "user: cannot remove a file of root in /tmp"
fi
rm -f /tmp/ub-user-file && [ ! -e /tmp/ub-user-file ] && ok "root: remove a file of the user in /tmp" ||
    bad "root: remove the user's /tmp file"
rm -f /tmp/ub-root-file

echo "work: $failed failure(s)"
[ "$failed" = 0 ]
