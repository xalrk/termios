#!/usr/bin/env python3
"""End-to-end checks for logging in to the guest from another computer.

Runs on an AArch64 Linux host with the command-line runtime and an Alpine
fakefs (docs/LINUX_DEVELOPMENT.md). The host stands in for the laptop: its
OpenSSH client, scp, sftp, rsync and mosh connect to an OpenSSH server in the
guest that `termios sshd` sets up. The guest's console stands in for the
Termios terminal.

    ISH=build-arm64-linux/ish FAKEFS=/path/to/fakefs-copy WORK=/path/to/work \\
        python3 -I tools/inbound/tests/e2e.py [PHASE...]

FAKEFS is changed (packages are installed), so use a copy. PHASES (default:
all, in this order): setup defaults ssh pty forward tmux screen mosh suspend
listen user session stop.

Every check waits for an event (output on a terminal, a file, a process
appearing or going) with a generous bound; none passes or fails because of
how long something took. Each check is written to WORK/results.tsv as works,
fails or info; check-expected.sh fails the job when a check listed in
expected-works is not "works". Only processes this script started are
signalled.

Environment: LAN_ADDRESS (an address of this host other than loopback),
VPN_ADDRESS (an extra address of this host in 100.64.0.0/10 standing in for a
VPN interface; the vpn listen check is skipped without it).
"""
import hashlib
import os
import pty
import re
import select
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import termios
import threading
import time
import fcntl

HERE = os.path.dirname(os.path.abspath(__file__))
KIT = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(KIT))
ISH = os.path.realpath(os.environ.get('ISH', os.path.join(REPO, 'build-arm64-linux', 'ish')))
FAKEFS = os.path.realpath(os.environ.get('FAKEFS', os.path.join(REPO, 'alpine-arm64-fakefs')))
WORK = os.path.realpath(os.environ.get('WORK', os.path.join(REPO, 'inbound-work')))
LAN = os.environ.get('LAN_ADDRESS', '')
VPN = os.environ.get('VPN_ADDRESS', '')
CTL = os.path.join(WORK, 'ctl')
LOGS = os.path.join(WORK, 'logs')
RESULTS = os.path.join(WORK, 'results.tsv')
PORT = 8022
GUEST_PATH = '/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'
PACKAGES = ('openssh-server openssh-keygen openssh-client-default openssh-sftp-server tmux screen '
            'mosh-server busybox-extras rsync ncurses-terminfo-base')
# Bounds: long enough that only a missing event reaches them.
LOGIN = 300
STEP = 180

ANSI = re.compile(rb'\x1b\[[0-9;?<=>]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[()][A-Za-z0-9]|\x1b[=>78DEHMNOZc]|\r|\x0f|\x0e')


def log(*args):
    print(time.strftime('%H:%M:%S'), *args, file=sys.stderr, flush=True)


def clean(data):
    return ANSI.sub(b'', data).decode('utf-8', 'replace')


# ---------------------------------------------------------------------------
# Results

def record(name, result, detail=''):
    if isinstance(result, bool):
        result = 'works' if result else 'fails'
    detail = ' '.join(str(detail).split())[:500].replace('|', '/')
    with open(RESULTS, 'a') as f:
        f.write(f'{name}\t{result}\t{detail}\n')
    log(f'check {name}: {result}  {detail[:200]}')
    return result == 'works'


def tail(text, n=600):
    text = text if isinstance(text, str) else clean(text)
    return text[-n:]


# ---------------------------------------------------------------------------
# Terminals: a program on a new pseudo-terminal, its output kept and matched.

class Term:
    def __init__(self, name, argv, rows=40, cols=120, env=None):
        self.name = name
        self.buf = b''
        self.cond = threading.Condition()
        self.logf = open(os.path.join(LOGS, name + '.log'), 'ab', buffering=0)
        self.logf.write(('$ ' + ' '.join(shlex.quote(a) for a in argv) + '\n').encode())
        pid, fd = pty.fork()
        if pid == 0:
            try:
                if env:
                    os.environ.update(env)
                os.execvp(argv[0], argv)
            finally:
                os._exit(127)
        self.pid, self.fd = pid, fd
        self.resize(rows, cols)
        self.status = None
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        while True:
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                data = b''
            with self.cond:
                if not data:
                    self.eof = True
                    self.cond.notify_all()
                    return
                self.buf += data
                self.logf.write(data)
                self.cond.notify_all()

    def text(self, since=0):
        with self.cond:
            return clean(self.buf[since:])

    def mark(self):
        with self.cond:
            return len(self.buf)

    def send(self, text):
        os.write(self.fd, text.encode() if isinstance(text, str) else text)

    def expect(self, pattern, timeout=STEP, since=0):
        """The match of PATTERN in the output after SINCE, or None."""
        rx = re.compile(pattern)
        end = time.monotonic() + timeout
        with self.cond:
            while True:
                m = rx.search(clean(self.buf[since:]))
                if m:
                    return m
                left = end - time.monotonic()
                if left <= 0 or (getattr(self, 'eof', False) and not self.alive()):
                    return rx.search(clean(self.buf[since:]))
                self.cond.wait(min(left, 1.0))

    def resize(self, rows, cols):
        # Setting the size on the master signals SIGWINCH to the terminal's
        # foreground process group, as a terminal window does.
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))

    def alive(self):
        if self.status is not None:
            return False
        pid, raw = os.waitpid(self.pid, os.WNOHANG)
        if pid:
            self.status = os.waitstatus_to_exitcode(raw)
            return False
        return True

    def wait(self, timeout=STEP):
        end = time.monotonic() + timeout
        while self.alive():
            if time.monotonic() > end:
                return None
            time.sleep(0.2)
        return self.status

    def kill(self, sig=signal.SIGKILL):
        if self.alive():
            os.kill(self.pid, sig)
        self.wait(30)

    def close(self):
        self.kill(signal.SIGTERM)
        self.kill()
        try:
            os.close(self.fd)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# The guest. One runtime process runs the console (a login shell on a
# terminal, standing in for the app's terminal) and an agent that runs
# request files from the bind-mounted control directory.

AGENT = r'''#!/bin/sh
n=0
while [ ! -e /mnt/ctl/stop ]; do
    if [ -e "/mnt/ctl/req.$n" ]; then
        t=$(sed -n '1s/^# timeout=//p' "/mnt/ctl/req.$n")
        timeout -s KILL "${t:-120}" sh "/mnt/ctl/req.$n" > "/mnt/ctl/res.$n.out" 2>&1 < /dev/null
        echo $? > "/mnt/ctl/res.$n.tmp"
        mv "/mnt/ctl/res.$n.tmp" "/mnt/ctl/res.$n.rc"
        n=$((n + 1))
    else
        sleep 0.2
    fi
done
'''


class Guest:
    def __init__(self):
        self.console = None
        self.n = 0

    def binds(self):
        return f'/mnt/ctl={CTL}:rw,/mnt/kit={KIT}:ro,/mnt/repo-app={os.path.join(REPO, "app")}:ro'

    def once(self, script, timeout=600):
        """A separate runtime run, only while the console is stopped."""
        env = dict(os.environ, ISH_BIND_MOUNTS=self.binds())
        p = subprocess.run(['timeout', '-k', '10', str(timeout), ISH, '-f', FAKEFS, '/bin/sh', '-c',
                            f'export PATH={GUEST_PATH} HOME=/root; {script}'],
                           env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return p.returncode, p.stdout.decode('utf-8', 'replace')

    def start(self):
        for f in os.listdir(CTL):
            if f.startswith(('req.', 'res.')) or f == 'stop':
                os.unlink(os.path.join(CTL, f))
        with open(os.path.join(CTL, 'agent.sh'), 'w') as f:
            f.write(AGENT)
        self.n = 0
        # Process 1 is a shell that waits for the login shell (a command
        # after it keeps the shell from replacing itself), so it reaps
        # orphans, such as a daemon that exited, as /sbin/init does in the app.
        self.console = Term('console', [ISH, '-f', FAKEFS, '/bin/sh', '-c',
                                        'setsid sh /mnt/ctl/agent.sh </dev/null >/mnt/ctl/agent.log 2>&1 & '
                                        'cd /root; /bin/sh -l; s=$?; exit $s'],
                            env={'ISH_BIND_MOUNTS': self.binds()})
        rc, out = self.x('echo agent-ready', 120)
        return 'agent-ready' in out

    @property
    def pid(self):
        return self.console.pid

    def x(self, script, timeout=STEP):
        """Run SCRIPT in the live guest; (status, output). 124: no answer."""
        n = self.n
        self.n += 1
        req = os.path.join(CTL, f'req.{n}')
        with open(req + '.tmp', 'w') as f:
            f.write(f'# timeout={timeout}\nexport PATH={GUEST_PATH} HOME=/root TERM=xterm-256color\n{script}\n')
        os.rename(req + '.tmp', req)
        rcfile = os.path.join(CTL, f'res.{n}.rc')
        end = time.monotonic() + timeout + 60
        while not os.path.exists(rcfile):
            if time.monotonic() > end:
                return 124, self._out(n) + '\n(no answer from the guest agent)'
            time.sleep(0.2)
        with open(rcfile) as f:
            return int(f.read().strip() or 1), self._out(n)

    def _out(self, n):
        try:
            with open(os.path.join(CTL, f'res.{n}.out'), errors='replace') as f:
                return f.read()
        except OSError:
            return ''

    def until(self, script, timeout=STEP):
        """Run SCRIPT repeatedly until it succeeds; (ok, last output)."""
        end = time.monotonic() + timeout
        while True:
            rc, out = self.x(script, 60)
            if rc == 0:
                return True, out
            if time.monotonic() > end:
                return False, out
            time.sleep(1)

    def stop(self):
        if self.console is None:
            return
        open(os.path.join(CTL, 'stop'), 'w').close()
        try:
            os.kill(self.console.pid, signal.SIGCONT)
        except OSError:
            pass
        self.console.close()
        self.console = None


G = Guest()

# The guest's process table and terminals, for leak checks. Busybox ps;
# names only, matched with awk, so nothing here can match this script.
SNAPSHOT = "ls /dev/pts | sort | tr '\\n' ' '; echo; ps -o pid,user,args | awk 'NR > 1 {print}'"


def snapshot():
    rc, out = G.x(SNAPSHOT, 60)
    lines = out.splitlines()
    pts = set(lines[0].split()) if lines else set()
    procs = lines[1:]
    return pts, procs


def count(procs, pattern):
    rx = re.compile(pattern)
    return [p for p in procs if rx.search(p)]


# ---------------------------------------------------------------------------
# The laptop side: keys and an ssh_config every client tool reads.

SSHCFG = os.path.join(WORK, 'ssh_config')
K1 = os.path.join(WORK, 'id_laptop')
K2 = os.path.join(WORK, 'id_agent')


def make_keys():
    for k, c in ((K1, 'laptop'), (K2, 'agent-only')):
        for f in (k, k + '.pub'):
            if os.path.exists(f):
                os.unlink(f)
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', c, '-f', k], check=True)
    shutil.copy(K1 + '.pub', os.path.join(CTL, 'laptop.pub'))
    shutil.copy(K2 + '.pub', os.path.join(CTL, 'clipboard'))
    with open(K1) as f:
        private = f.read()
    with open(os.path.join(CTL, 'private-key'), 'w') as f:
        f.write(private)


def write_sshcfg():
    with open(SSHCFG, 'w') as f:
        for alias, host, user in (('guest', '127.0.0.1', 'root'), ('guest-lan', LAN or '127.0.0.1', 'root'),
                                  ('guest-vpn', VPN or '127.0.0.1', 'root'), ('guest-dev', '127.0.0.1', 'dev')):
            f.write(f'''Host {alias}
    HostName {host}
    Port {PORT}
    User {user}
    IdentityFile {K1}
    IdentitiesOnly yes
    UserKnownHostsFile {WORK}/known_hosts
    StrictHostKeyChecking yes
    HostKeyAlias termios
    BatchMode yes
    ConnectTimeout {LOGIN}
    LogLevel ERROR
''')


def ssh(*args, timeout=LOGIN, opts=()):
    p = subprocess.run(['timeout', '-k', '5', str(timeout), 'ssh', '-F', SSHCFG, *opts, *args],
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode('utf-8', 'replace')


def ssh_term(name, *remote, opts=(), rows=40, cols=120, host='guest'):
    return Term(name, ['ssh', '-F', SSHCFG, '-tt', *opts, host, *remote], rows=rows, cols=cols)


def run(argv, timeout=LOGIN, **kw):
    p = subprocess.run(['timeout', '-k', '5', str(timeout), *argv], stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    return p.returncode, p.stdout.decode('utf-8', 'replace')


def port_open(host, port):
    try:
        with socket.create_connection((host, port), timeout=10) as s:
            s.settimeout(60)
            return s.recv(64).startswith(b'SSH-')
    except OSError:
        return False


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


# ---------------------------------------------------------------------------
# Phases

def phase_setup():
    log('guest packages')
    ns = '1.1.1.1'
    try:
        with open('/run/systemd/resolve/resolv.conf') as f:
            ns = next((l.split()[1] for l in f if l.startswith('nameserver')), ns)
    except OSError:
        pass
    rc, out = G.once(f"echo 'nameserver {ns}' > /etc/resolv.conf && apk update && "
                     f"apk add --no-progress {PACKAGES}", 1800)
    with open(os.path.join(LOGS, 'apk.log'), 'w') as f:
        f.write(out)
    if not record('setup.packages', rc == 0, tail(out, 300)):
        return False
    rc, out = G.once("cat /etc/alpine-release; apk info -v 2>/dev/null | grep -E "
                     "'^(openssh-server|openssh-client-default|tmux|screen|mosh-server|busybox|musl)-[0-9]' | sort")
    record('setup.versions', 'info', out)
    # The kit as the app ships it, the termios command generated from
    # app/TermiosDispatch.h, and stand-ins for two app commands that exist
    # only on a phone: termios network (interfaces as JSON) and termios
    # clipboard get.
    net = {'interfaces': {'lo0': {'up': True, 'loopback': True,
                                  'addresses': [{'family': 'ipv4', 'address': '127.0.0.1'}]}},
           'path': {'status': 'satisfied', 'wifi': True}}
    if LAN:
        net['interfaces']['en0'] = {'addresses': [{'address': LAN, 'family': 'ipv4'}], 'up': True, 'loopback': False}
    if VPN:
        net['interfaces']['utun4'] = {'up': True, 'addresses': [{'family': 'ipv4', 'address': VPN}], 'loopback': False}
    import json
    with open(os.path.join(CTL, 'network.json'), 'w') as f:
        json.dump(net, f, indent=2)
    rc, out = G.once(r'''set -e
install -m 755 /mnt/kit/termios-sshd /usr/local/bin/termios-sshd
install -m 755 /mnt/kit/termios-session /usr/local/bin/termios-session
install -m 755 /mnt/ctl/termios /usr/local/bin/termios
printf '#!/bin/sh\ncat /mnt/ctl/network.json\n' > /usr/local/bin/termios-network
printf '#!/bin/sh\n[ "$1" = get ] && exec cat /mnt/ctl/clipboard\nexit 2\n' > /usr/local/bin/termios-clipboard
chmod 755 /usr/local/bin/termios-network /usr/local/bin/termios-clipboard
printf '#!/bin/sh\necho started-$1\nwhile read -r l; do echo "got-$l"; done\n' > /root/echoer.sh
printf '#!/bin/sh\ntrap '"'"'echo "winch-$(stty size | tr " " x)"; exit 0'"'"' WINCH\necho waiting-winch\nwhile :; do sleep 1; done\n' > /root/winch.sh
chmod 755 /root/echoer.sh /root/winch.sh
cat /root/winch.sh
termios help | head -n 1; termios sshd help | head -n 1''')
    return record('setup.kit', rc == 0 and 'Usage: termios sshd' in out, out)


def phase_defaults():
    rc, out = G.x('termios sshd status')
    record('sshd.status-before-setup', rc == 4 and 'Not set up' in out, f'rc={rc} {out}')
    # setup asks nothing for loopback, writes the configuration and does
    # not start anything.
    rc, out = G.x('termios sshd setup --no-install', 300)
    ok = rc == 0 and 'not running' in out
    record('sshd.setup', ok, out)
    rc2, out2 = G.x("termios sshd status; echo rc=$?; nc -w 5 127.0.0.1 8022 < /dev/null; echo nc=$?; "
                    "grep -rls termios-sshd /etc/init.d /etc/runlevels /etc/local.d /etc/profile.d /etc/inittab /root/.profile 2>/dev/null; echo end")
    record('security.setup-does-not-start', 'rc=3' in out2 and 'SSH-' not in out2 and 'Reachable: nobody' in out2
           and not port_open('127.0.0.1', PORT) and re.search(r'nc=\d+\s*end', out2) is not None, out2)
    # Keys: never from a URL, never a private key, and a confirmation.
    rc, out = G.x('termios sshd add-key https://example.com/me.keys; echo rc=$?; '
                  'termios sshd add-key --github me; echo rc=$?')
    record('security.add-key-refuses-url', out.count('rc=2') == 2 and 'not fetched' in out, out)
    rc, out = G.x('termios sshd add-key -y < /mnt/ctl/private-key; echo rc=$?')
    record('security.add-key-refuses-private-key', 'rc=1' in out and 'private key' in out, out)
    rc, out = G.x('termios sshd add-key < /mnt/ctl/laptop.pub; echo rc=$?; cat /root/.ssh/authorized_keys | wc -l')
    record('security.add-key-asks', 'rc=1' in out and 'pass -y' in out and out.strip().endswith('0'), out)
    rc, out = G.x('termios sshd add-key -y < /mnt/ctl/laptop.pub && termios sshd add-key -y --clipboard && '
                  'termios sshd list-keys')
    record('sshd.add-key-stdin-and-clipboard', rc == 0 and 'laptop' in out and 'agent-only' in out, out)
    # The host key is made once and kept.
    rc, before = G.x('ssh-keygen -l -f /etc/termios-sshd/ssh_host_ed25519_key.pub')
    G.x('termios sshd setup --no-install', 300)
    rc, after = G.x('ssh-keygen -l -f /etc/termios-sshd/ssh_host_ed25519_key.pub; ls -l /etc/termios-sshd/ssh_host_ed25519_key')
    record('sshd.host-key-kept', before.split()[:2] == after.split()[:2] and after.count('-rw-------') == 1,
           before + ' / ' + after)
    with open(os.path.join(WORK, 'known_hosts'), 'w') as f:
        rc, pub = G.x('cat /etc/termios-sshd/ssh_host_ed25519_key.pub')
        f.write('termios ' + ' '.join(pub.split()[:2]) + '\n')
    rc, out = G.x("grep -E '^(Password|KbdInteractive|AuthenticationMethods|PermitRootLogin|ListenAddress)' "
                  "/etc/termios-sshd/sshd_config; /usr/sbin/sshd -T -f /etc/termios-sshd/sshd_config 2>&1 | "
                  "grep -E '^(passwordauthentication|kbdinteractiveauthentication|authenticationmethods|permitrootlogin|listenaddress) '")
    record('security.key-only-config', all(s in out for s in ('passwordauthentication no', 'kbdinteractiveauthentication no',
                                                                'authenticationmethods publickey', 'listenaddress 127.0.0.1:8022'))
           and re.search(r'permitrootlogin (without|prohibit)-password', out) is not None, out)
    rc, out = G.x('termios sshd start', 300)
    with open(os.path.join(LOGS, 'start.log'), 'w') as f:
        f.write(out)
    ok = rc == 0 and 'listening on 127.0.0.1 port 8022' in out and 'Reachable from: this phone only' in out
    record('sshd.start', ok, out)
    if not ok:
        return False
    rc, out = G.x('termios sshd status; echo rc=$?')
    record('sshd.status', 'rc=0' in out and 'running (pid' in out and 'Reachable: this phone only' in out
           and 'Answers:   SSH-2.0-OpenSSH' in out and 'PRIVATE' not in out, out)
    rc, out = G.x('termios sshd doctor; echo rc=$?', 300)
    record('sshd.doctor', 'rc=0' in out, out)
    rc, out = ssh('guest', 'true', opts=('-o', 'PreferredAuthentications=password,keyboard-interactive',
                                         '-o', 'PubkeyAuthentication=no'))
    record('security.password-refused', rc == 255 and 'Permission denied (publickey)' in out, out)
    if LAN:
        record('security.loopback-not-on-lan', not port_open(LAN, PORT), f'{LAN}:{PORT}')
    return True


def phase_ssh():
    rc, out = ssh('guest', 'echo exec-ok; id -un; echo "PATH=$PATH"')
    record('ssh.exec', rc == 0 and 'exec-ok' in out and '\nroot' in out and '/usr/local/bin' in out, out)
    rc, out = ssh('guest', 'exit 7')
    rc2, out2 = ssh('guest', 'false')
    record('ssh.exit-status', rc == 7 and rc2 == 1, f'exit 7 -> {rc}, false -> {rc2}')
    # Privilege separation as shipped: an unauthenticated connection is
    # handled by a process that runs as the sshd user.
    probe = socket.create_connection(('127.0.0.1', PORT), timeout=30)
    probe.settimeout(120)
    probe.recv(256)
    probe.sendall(b'SSH-2.0-PrivsepProbe\r\n')
    ok, out = G.until("ps -o user,args | awk '$1 == \"sshd\" && /sshd/ {print; found = 1} END {exit !found}'", 25)
    probe.close()
    record('ssh.privsep-preauth-user', 'works' if ok else 'info', out)

    data = os.path.join(WORK, 'data')
    os.makedirs(data, exist_ok=True)
    blob = os.path.join(data, 'blob')
    with open(blob, 'wb') as f:
        f.write(os.urandom(700000))
    want = sha256(blob)
    G.x('rm -rf /tmp/xfer; mkdir -p /tmp/xfer')
    rc, out = run(['scp', '-F', SSHCFG, blob, 'guest:/tmp/xfer/blob-scp'])
    rc2, gsum = G.x('sha256sum /tmp/xfer/blob-scp')
    G.x('cp /tmp/xfer/blob-scp /tmp/xfer/blob-scp-down')
    rc3, out3 = run(['scp', '-F', SSHCFG, 'guest:/tmp/xfer/blob-scp-down', blob + '.scp'])
    record('ssh.scp-both-ways', rc == 0 and rc3 == 0 and gsum.split()[:1] == [want]
           and os.path.exists(blob + '.scp') and sha256(blob + '.scp') == want, out + gsum + out3)
    batch = os.path.join(data, 'batch')
    with open(batch, 'w') as f:
        f.write(f'put {blob} /tmp/xfer/blob-sftp\nget /tmp/xfer/blob-scp-down {blob}.sftp\n')
    rc, out = run(['sftp', '-F', SSHCFG, '-b', batch, 'guest'])
    rc2, gsum = G.x('sha256sum /tmp/xfer/blob-sftp')
    record('ssh.sftp-both-ways', rc == 0 and gsum.split()[:1] == [want] and os.path.exists(blob + '.sftp')
           and sha256(blob + '.sftp') == want, out + gsum)
    tree = os.path.join(data, 'tree')
    os.makedirs(os.path.join(tree, 'sub'), exist_ok=True)
    for name, text in (('a', 'one\n'), ('sub/b', 'two\n')):
        with open(os.path.join(tree, name), 'w') as f:
            f.write(text)
    rc, out = run(['rsync', '-a', '-e', f'ssh -F {SSHCFG}', tree + '/', 'guest:/tmp/xfer/tree/'])
    rc2, out2 = run(['rsync', '-a', '-e', f'ssh -F {SSHCFG}', 'guest:/tmp/xfer/tree/', tree + '-back/'])
    rc3, out3 = run(['diff', '-r', tree, tree + '-back'])
    record('ssh.rsync', rc == 0 and rc2 == 0 and rc3 == 0, out + out2 + out3)


def phase_pty():
    pts0, procs0 = snapshot()
    sessions0 = sshd_sessions()
    t = ssh_term('pty', opts=('-o', 'ServerAliveInterval=0'))
    try:
        if not t.expect(r'[#$] $', LOGIN):
            record('pty.login', False, t.text())
            return
        m = t.mark()
        t.send('tty; stty size\r')
        got = t.expect(r'/dev/pts/\d+\n40 120', STEP, m)
        record('pty.tty-and-size', got is not None, t.text(m))
        # A window size change reaches the program as SIGWINCH.
        m = t.mark()
        t.send('/root/winch.sh\r')
        if t.expect(r'waiting-winch\n', STEP, m):
            m2 = t.mark()
            t.resize(30, 100)
            got = t.expect(r'winch-30x100', STEP, m2)
            record('pty.sigwinch', got is not None, t.text(m))
        else:
            record('pty.sigwinch', False, t.text(m))
        # Ctrl-C reaches the foreground job, and the shell stays.
        t.expect(r'winch-30x100\n(.*\n)*.*[#$] $', STEP, m)
        m = t.mark()
        t.send('sleep 3101\r')
        ok, out = G.until("ps -o args | awk '$0 == \"sleep 3101\" {f = 1} END {exit !f}'")
        t.send(b'\x03')
        gone, out2 = G.until("ps -o args | awk '$0 == \"sleep 3101\" {f = 1} END {exit f}'")
        t.send('echo rc-$?\r')
        got = t.expect(r'rc-130', STEP, m)
        record('pty.ctrl-c', ok and got is not None and gone, t.text(m))
        # A dropped connection ends the session: nothing left running, no
        # terminal left allocated.
        m = t.mark()
        t.send('sleep 3102\r')
        ok, mid = G.until("ps -o args | awk '$0 == \"sleep 3102\" {f = 1} END {exit !f}'")
        pts1, procs1 = snapshot()
        conn = sshd_sessions() - sessions0
        t.kill(signal.SIGKILL)
        gone, out = G.until("ps -o pid,args | awk '$2 == \"sleep\" && $3 == \"3102\" {f = 1} %s END {exit f}'"
                            % ' '.join(f'$1 == {p} {{f = 1}}' for p in conn), 300)
        pts2, procs2 = snapshot()
        leaked = pts2 - pts0
        record('pty.disconnect-cleans-up', ok and len(pts1 - pts0) == 1 and bool(conn) and gone and not leaked,
               f'pts before {sorted(pts0)} during {sorted(pts1)} after {sorted(pts2)}; left: '
               + '; '.join(count(procs2, r'sleep 3102|sshd-session')))
    finally:
        t.close()


def phase_forward():
    # -L to a web server in the guest.
    G.x('mkdir -p /srv/www && echo guest-marker > /srv/www/m.txt && busybox-extras httpd -p 127.0.0.1:18080 -h /srv/www')
    f = subprocess.Popen(['ssh', '-F', SSHCFG, '-N', '-o', 'ExitOnForwardFailure=yes', '-L', '28080:127.0.0.1:18080', 'guest'],
                         stdout=subprocess.DEVNULL, stderr=open(os.path.join(LOGS, 'fwd-L.log'), 'w'))
    out = ''
    end = time.monotonic() + LOGIN
    while time.monotonic() < end and f.poll() is None:
        rc, out = run(['curl', '-fsS', '--max-time', '60', 'http://127.0.0.1:28080/m.txt'], 90)
        if 'guest-marker' in out:
            break
        time.sleep(1)
    f.terminate(); f.wait()
    record('forward.L', 'guest-marker' in out, out)
    # -R: a web server on the laptop, reached from the guest.
    os.makedirs(os.path.join(WORK, 'hostweb'), exist_ok=True)
    with open(os.path.join(WORK, 'hostweb', 'm.txt'), 'w') as fh:
        fh.write('laptop-marker\n')
    web = subprocess.Popen([sys.executable, '-I', '-m', 'http.server', '29090', '--bind', '127.0.0.1'],
                           cwd=os.path.join(WORK, 'hostweb'), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    f = subprocess.Popen(['ssh', '-F', SSHCFG, '-N', '-o', 'ExitOnForwardFailure=yes', '-R', '39090:127.0.0.1:29090', 'guest'],
                         stdout=subprocess.DEVNULL, stderr=open(os.path.join(LOGS, 'fwd-R.log'), 'w'))
    ok, out = G.until('wget -qO- http://127.0.0.1:39090/m.txt', LOGIN)
    f.terminate(); f.wait(); web.terminate(); web.wait()
    record('forward.R', ok and 'laptop-marker' in out, out)
    # -A: a key held only by the laptop's agent logs in from the guest to
    # the guest itself through the forwarded agent socket.
    sock = os.path.join(WORK, 'agent.sock')
    if os.path.exists(sock):
        os.unlink(sock)
    agent = subprocess.Popen(['ssh-agent', '-D', '-a', sock], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        end = time.monotonic() + 60
        while not os.path.exists(sock) and time.monotonic() < end:
            time.sleep(0.2)
        env = dict(os.environ, SSH_AUTH_SOCK=sock)
        subprocess.run(['ssh-add', K2], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        rc, pub = G.x('cat /etc/termios-sshd/ssh_host_ed25519_key.pub')
        G.x(f"mkdir -p /root/.ssh && echo '[127.0.0.1]:{PORT} {' '.join(pub.split()[:2])}' > /tmp/agent_known_hosts; "
            "ls /root/.ssh")
        p = subprocess.run(['timeout', '600', 'ssh', '-F', SSHCFG, '-A', '-o', f'IdentityAgent={sock}', 'guest',
                            'test -S "$SSH_AUTH_SOCK" && echo agent-socket; ssh-add -l; '
                            f'ssh -p {PORT} -o BatchMode=yes -o IdentitiesOnly=no -o UserKnownHostsFile=/tmp/agent_known_hosts '
                            'root@127.0.0.1 echo nested-$((20+1)); ls /root/.ssh'],
                           env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out = p.stdout.decode('utf-8', 'replace')
        record('forward.agent', 'agent-socket' in out and 'agent-only' in out and 'nested-21' in out
               and 'id_' not in out, out)
    finally:
        agent.terminate(); agent.wait()


# Multiplexers: (name, start, attach, attach-second, detach keys, end)
MUX = {
    'tmux': ('tmux new-session -s work /root/echoer.sh work', 'tmux attach -t work', 'tmux attach -t work',
             b'\x02d', 'tmux kill-server', 'tmux'),
    'screen': ('screen -S work /root/echoer.sh work', 'screen -r work', 'screen -x work',
               b'\x01d', 'screen -S work -X quit', 'screen'),
}


def phase_mux(name):
    create, attach, share, detach, end, proc = MUX[name]
    pts0, procs0 = snapshot()
    terms = []
    try:
        a = ssh_term(f'{name}-A', create)
        terms.append(a)
        if not a.expect(r'started-work', LOGIN):
            record(f'{name}.create', False, a.text())
            return
        a.send('one\r')
        record(f'{name}.create', a.expect(r'got-one', STEP) is not None, a.text())
        a.send(detach)
        detached = a.expect(r'detached', STEP) is not None
        st = a.wait(STEP)
        ok, out = G.until(f"{'tmux has-session -t work' if name == 'tmux' else 'screen -ls | grep -q work'} && "
                          "ps -o args | grep -q '[e]choer.sh work'")
        record(f'{name}.detach-and-disconnect', detached and st == 0 and ok, a.text()[-300:] + out)
        # Reconnect and attach: the program is still running, with its output.
        b = ssh_term(f'{name}-B', attach)
        terms.append(b)
        shown = b.expect(r'got-one', LOGIN) is not None
        m = b.mark()
        b.send('two\r')
        record(f'{name}.reattach', shown and b.expect(r'got-two', STEP, m) is not None, b.text())
        # A dropped connection leaves the session, detached.
        b.kill(signal.SIGKILL)
        if name == 'tmux':
            ok, out = G.until("tmux has-session -t work && [ -z \"$(tmux list-clients -t work)\" ]", 300)
        else:
            ok, out = G.until("screen -ls | grep work | grep -q Detached", 300)
        record(f'{name}.survives-dropped-connection', ok, out)
        # Two clients at once.
        c = ssh_term(f'{name}-C', attach)
        terms.append(c)
        c_ok = c.expect(r'got-two', LOGIN) is not None
        d = ssh_term(f'{name}-D', share)
        terms.append(d)
        d_ok = d.expect(r'got-two', LOGIN) is not None
        m = d.mark()
        c.send('three\r')
        record(f'{name}.two-clients', c_ok and d_ok and d.expect(r'got-three', STEP, m) is not None,
               d.text()[-400:])
        # Ending the server cleans everything up.
        rc, out = ssh('guest', end)
        c_end, d_end = c.wait(STEP), d.wait(STEP)
        gone, out2 = G.until(f"ps -o args | awk '/[e]choer.sh work/ || $1 ~ /^({proc}|SCREEN)/ {{f = 1}} END {{exit f}}'", 300)
        pts1, procs1 = snapshot()
        record(f'{name}.end-cleans-up', rc == 0 and c_end is not None and d_end is not None and gone and not (pts1 - pts0),
               f'rc={rc} clients={c_end},{d_end} pts before {sorted(pts0)} after {sorted(pts1)} '
               + '; '.join(count(procs1, rf'echoer|{proc}|SCREEN')))
    finally:
        for t in terms:
            t.close()


def phase_mosh():
    if not shutil.which('mosh'):
        record('mosh.session', 'info', 'mosh is not installed on the host')
        return
    env = {'LANG': 'C.UTF-8', 'LC_ALL': 'C.UTF-8'}
    t = Term('mosh', ['mosh', f'--ssh=ssh -F {SSHCFG}', '--predict=never', '--', 'guest', '/root/echoer.sh', 'mosh'],
             env=env)
    try:
        ok = t.expect(r'started-mosh', LOGIN) is not None
        if ok:
            t.send('m1\r')
            ok = t.expect(r'got-m1', STEP) is not None
        rc, out = G.x("ps -o args | grep '[m]osh-server'")
        record('mosh.session', ok, t.text()[-400:] + ' | ' + out)
        if not ok:
            return
        # The runtime stopped and continued, as iOS suspends and resumes the
        # app: mosh notices the silence, then carries on over UDP.
        m = t.mark()
        os.kill(G.pid, signal.SIGSTOP)
        try:
            silent = t.expect(r'Last contact|not responding|Connecting', STEP, m) is not None
        finally:
            os.kill(G.pid, signal.SIGCONT)
        m2 = t.mark()
        t.send('m2\r')
        back = t.expect(r'got-m2', STEP, m2) is not None
        record('mosh.survives-suspension', silent and back, t.text(m)[-400:])
        t.send(b'\x1e.')
        quit_ = t.wait(STEP) is not None
        gone, out = G.until("ps -o args | awk '/[m]osh-server/ {f = 1} END {exit f}'", 300)
        record('mosh.quit-cleans-up', quit_ and gone, out)
    finally:
        t.close()


def sshd_sessions():
    rc, out = G.x("ps -o pid,args | awk '/[s]shd-session/ {print $1}'")
    return set(out.split())


def phase_suspend():
    # A client with keep-alive probes gives up while the runtime is stopped;
    # the tmux session inside survives and the server drops the dead
    # connection after it continues.
    before = sshd_sessions()
    # ssh reports the timeout at log level INFO.
    e = ssh_term('suspend-E', 'tmux new-session -s keep /root/echoer.sh keep',
                 opts=('-o', 'ServerAliveInterval=5', '-o', 'ServerAliveCountMax=2', '-o', 'LogLevel=INFO'))
    terms = [e]
    try:
        if not (e.expect(r'started-keep', LOGIN) and (e.send('k1\r') or e.expect(r'got-k1', STEP))):
            record('suspend.client-times-out', False, e.text())
            return
        conn = sshd_sessions() - before
        os.kill(G.pid, signal.SIGSTOP)
        try:
            st = e.wait(300)
            seen = e.text()[-300:]
        finally:
            os.kill(G.pid, signal.SIGCONT)
        record('suspend.client-times-out', st is not None and 'Timeout' in seen,
               f'ssh exit status {st}; client printed: {seen}')
        f = ssh_term('suspend-F', 'tmux attach -t keep')
        terms.append(f)
        shown = f.expect(r'got-k1', LOGIN) is not None
        m = f.mark()
        f.send('k2\r')
        record('suspend.tmux-survives', shown and f.expect(r'got-k2', STEP, m) is not None, f.text()[-300:])
        ok, out = G.until("ps -o pid | awk 'NR > 1 {print $1}' | grep -qxE '%s' && exit 1 || exit 0" %
                          '|'.join(conn or {'none'}), 300)
        record('suspend.server-drops-dead-connection', bool(conn) and ok, f'old connection processes {sorted(conn)}')
        f.send(b'\x02d')
        f.wait(STEP)
        # Without keep-alive probes on either side, a stop that ends before
        # anything gives up leaves the connection working: text typed while
        # the runtime was stopped is answered after it continues.
        g = ssh_term('suspend-G', opts=('-o', 'ServerAliveInterval=0'))
        terms.append(g)
        if g.expect(r'[#$] $', LOGIN):
            m = g.mark()
            os.kill(G.pid, signal.SIGSTOP)
            try:
                g.send('echo during-stop-$((2+2))\r')
            finally:
                os.kill(G.pid, signal.SIGCONT)
            record('suspend.short-stop-keeps-connection', g.expect(r'during-stop-4\n', STEP, m) is not None,
                   g.text(m))
            g.send('exit\r')
            g.wait(STEP)
        else:
            record('suspend.short-stop-keeps-connection', False, g.text())
        G.x('tmux kill-server')
    finally:
        for t in terms:
            t.close()


def restart(listen, extra=''):
    rc, out = G.x(f'termios sshd stop; termios sshd setup --no-install --listen {listen} {extra}; echo setup-rc=$?; '
                  'termios sshd start; echo start-rc=$?', 400)
    with open(os.path.join(LOGS, f'listen-{listen}.log'), 'w') as f:
        f.write(out)
    return out


def phase_listen():
    rc, out = G.x('termios sshd setup --no-install --listen all; echo rc=$?; grep LISTEN /etc/termios-sshd/config')
    record('security.listen-all-asks', 'rc=1' in out and 'pass -y' in out and 'LISTEN=loopback' in out, out)
    if LAN:
        out = restart('all', '-y')
        rc, ex = ssh('guest-lan', 'echo lan-ok')
        record('listen.all', 'start-rc=0' in out and 'Reachable from: every network' in out and 'lan-ok' in ex, out + ex)
        out = restart('wifi', '-y')
        rc, ex = ssh('guest-lan', 'echo wifi-ok')
        record('listen.wifi', 'start-rc=0' in out and f'listening on {LAN} port' in out and 'wifi-ok' in ex
               and not port_open('127.0.0.1', PORT), out + ex)
    else:
        record('listen.all', 'info', 'LAN_ADDRESS not set')
    if VPN:
        out = restart('vpn', '-y')
        rc, ex = ssh('guest-vpn', 'echo vpn-ok')
        record('listen.vpn', 'start-rc=0' in out and f'listening on {VPN} port' in out and 'vpn-ok' in ex
               and not port_open('127.0.0.1', PORT) and not (LAN and port_open(LAN, PORT)), out + ex)
    else:
        record('listen.vpn', 'info', 'VPN_ADDRESS not set')
    out = restart('loopback')
    record('listen.loopback-again', 'start-rc=0' in out and port_open('127.0.0.1', PORT)
           and not (LAN and port_open(LAN, PORT)), out)
    # Under a supervisor: in the foreground, ended with TERM.
    rc, out = G.x("termios sshd stop >/dev/null; termios sshd start --foreground > /tmp/fg.log 2>&1 & fg=$!; "
                  "i=0; until termios sshd status >/dev/null || [ $i -ge 120 ]; do sleep 1; i=$((i+1)); done; "
                  "termios sshd status >/dev/null; echo running-rc=$?; kill -TERM $fg; wait $fg; echo fg-rc=$?; "
                  "termios sshd status > /dev/null; echo after-rc=$?; ls /etc/termios-sshd/server.pid 2>&1", 400)
    record('sshd.foreground', 'running-rc=0' in out and 'after-rc=3' in out and 'No such file' in out, out)
    rc, out = G.x('termios sshd start', 300)


def phase_user():
    rc, out = G.x('adduser -D -s /bin/sh dev; '
                  'termios sshd stop; termios sshd setup --no-install --user dev && '
                  'termios sshd add-key -y < /mnt/ctl/laptop.pub && termios sshd start && '
                  'ls -ld /home/dev/.ssh /home/dev/.ssh/authorized_keys', 400)
    if not record('user.setup', rc == 0 and 'for dev' in out, out):
        return
    rc, ex = ssh('guest-dev', 'id -un; id -u; touch /etc/termios-test 2>&1; echo touch-rc=$?')
    lines = ex.split()
    record('user.login-not-root', rc == 0 and lines[:1] == ['dev'] and len(lines) > 1 and lines[1] != '0'
           and 'touch-rc=1' in ex, ex)
    rc, ex = ssh('guest', 'true')
    record('user.root-refused', rc == 255 and 'Permission denied' in ex, ex)
    rc, ex = ssh('guest-dev', 'tty && test -w "$(tty)" && echo pty-owned', opts=('-tt',))
    record('user.pty', 'pty-owned' in ex, ex)
    rc, out = G.x('termios sshd stop; termios sshd setup --no-install --user root && termios sshd start', 400)
    record('user.back-to-root', rc == 0, out)


def phase_session():
    # The phone's terminal and a laptop in one session.
    con = G.console
    m = con.mark()
    con.send('termios session main\r')
    G.until('tmux has-session -t main')
    b = ssh_term('session-B', 'termios session attach main')
    try:
        # tmux draws the prompt without its trailing space.
        b_ok = b.expect(r':~ ?[#$]', LOGIN) is not None
        m = con.mark()
        b.send('echo from-laptop-$((50+5))\r')
        got = con.expect(r'from-laptop-55', STEP, m)
        record('session.laptop-to-phone', b_ok and got is not None, con.text(m)[-300:])
        m = b.mark()
        con.send('echo from-phone-$((60+6))\r')
        record('session.phone-to-laptop', b.expect(r'from-phone-66', STEP, m) is not None, b.text(m)[-300:])
        rc, out = ssh('guest', 'termios session new -d agent -- /root/echoer.sh agent; termios session list')
        record('session.new-and-list', rc == 0 and re.search(r'^agent ', out, re.M) is not None
               and re.search(r'^main ', out, re.M) is not None, out)
        w = ssh_term('session-watch', 'termios session watch agent')
        try:
            shown = w.expect(r'started-agent', LOGIN) is not None
            w.send('typed-while-watching\r')
            rc, out = ssh('guest', 'termios session send agent marker-$((3+4)); '
                                   'until tmux capture-pane -p -t agent | grep -q got-marker-7; do sleep 1; done; '
                                   'tmux capture-pane -p -t agent')
            record('session.watch-read-only', shown and 'got-marker-7' in out and 'typed-while-watching' not in out, out)
        finally:
            w.close()
    finally:
        b.close()
        G.x('tmux kill-server')
        con.send('\r')


def phase_stop():
    rc, out = G.x('termios sshd stop; termios sshd status >/dev/null; echo status-rc=$?')
    record('sshd.stop', 'Stopped sshd' in out and 'status-rc=3' in out and not port_open('127.0.0.1', PORT), out)


PHASES = ['setup', 'defaults', 'ssh', 'pty', 'forward', 'tmux', 'screen', 'mosh', 'suspend', 'listen',
          'user', 'session', 'stop']


def main(argv):
    wanted = argv[1:] or PHASES
    os.makedirs(CTL, exist_ok=True)
    os.makedirs(LOGS, exist_ok=True)
    os.environ.update(LANG='C.UTF-8', LC_ALL='C.UTF-8', TERM='xterm-256color')
    if 'setup' in wanted:
        open(RESULTS, 'w').close()
        # The guest's termios command, as the app generates it.
        exe = os.path.join(WORK, 'dispatch-script')
        subprocess.run(['cc', '-I' + os.path.join(REPO, 'app'), '-o', exe,
                        os.path.join(REPO, 'tests', 'selftest-script', 'dispatch-script.c')], check=True)
        with open(os.path.join(CTL, 'termios'), 'wb') as f:
            f.write(subprocess.run([exe], check=True, stdout=subprocess.PIPE).stdout)
        make_keys()
        if not phase_setup():
            return 1
    write_sshcfg()
    if not G.start():
        record('console.start', False, G.console.text() if G.console else '')
        G.stop()
        return 1
    try:
        for phase in PHASES[1:]:
            if phase not in wanted:
                continue
            log(f'phase {phase}')
            try:
                if phase in MUX:
                    phase_mux(phase)
                elif globals()[f'phase_{phase}']() is False:
                    log(f'phase {phase} failed; later phases depend on it')
                    break
            except Exception as e:  # a harness error is a failed phase, not a crash
                record(f'{phase}.harness', False, repr(e))
    finally:
        G.stop()
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
