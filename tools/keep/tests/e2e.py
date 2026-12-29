#!/usr/bin/env python3
"""End-to-end checks for termios keep with the real guest and real tmux.

Runs on an AArch64 Linux host with the command-line runtime and an Alpine
fakefs (docs/LINUX_DEVELOPMENT.md). The guest boots /sbin/init, as the app
does, from an inittab that is Alpine's own without the getty lines, plus a
test agent and a login shell on the console. The console stands in for the
Termios terminal; panes of a second tmux server in the guest stand in for
more terminals. Killing the runtime process stands in for iOS ending the app.

    ISH=build-arm64-linux/ish FAKEFS=/path/to/fakefs-copy WORK=/path/to/work \\
        python3 -I tools/keep/tests/e2e.py

FAKEFS is changed (tmux is installed), so use a copy. A stand-in "slow
program" sleeps SLOW seconds before printing its prompt, echoes each line
and prints CONTINUED-LAST-SESSION when given --continue.

Every check waits for an event with a generous bound, except the attach
time, which the brief for this tool sets at under a second. Results go to
WORK/results.tsv (works, fails or info); the exit status is 1 when any check
fails. Only processes this script started are signalled.
"""
import fcntl
import os
import pty
import re
import shlex
import signal
import struct
import subprocess
import sys
import termios
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
ISH = os.path.realpath(os.environ.get('ISH', os.path.join(REPO, 'build-arm64-linux', 'ish')))
FAKEFS = os.path.realpath(os.environ.get('FAKEFS', os.path.join(REPO, 'alpine-arm64-fakefs')))
WORK = os.path.realpath(os.environ.get('WORK', os.path.join(REPO, 'keep-work')))
CTL = os.path.join(WORK, 'ctl')
LOGS = os.path.join(WORK, 'logs')
RESULTS = os.path.join(WORK, 'results.tsv')
GUEST_PATH = '/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'
SLOW = 5
STEP = 180
ATTACH_LIMIT = 1.0

ANSI = re.compile(rb'\x1b\[[0-9;?<=>]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[()][A-Za-z0-9]|\x1b[=>78DEHMNOZc]|\r|\x0f|\x0e')
FAILED = []


def log(*args):
    print(time.strftime('%H:%M:%S'), *args, file=sys.stderr, flush=True)


def clean(data):
    return ANSI.sub(b'', data).decode('utf-8', 'replace')


def record(name, result, detail=''):
    if isinstance(result, bool):
        result = 'works' if result else 'fails'
    if result == 'fails':
        FAILED.append(name)
    detail = ' '.join(str(detail).split())[:500].replace('|', '/')
    with open(RESULTS, 'a') as f:
        f.write(f'{name}\t{result}\t{detail}\n')
    log(f'check {name}: {result}  {detail[:200]}')
    return result == 'works'


class Term:
    """A program on a new pseudo-terminal, its output kept and matched."""

    def __init__(self, name, argv, rows=30, cols=100, env=None):
        self.buf = b''
        self.eof = False
        self.status = None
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
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))
        threading.Thread(target=self._read, daemon=True).start()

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
        rx = re.compile(pattern)
        end = time.monotonic() + timeout
        with self.cond:
            while True:
                m = rx.search(clean(self.buf[since:]))
                if m or self.eof:
                    return m
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self.cond.wait(min(left, 0.05))

    def alive(self):
        if self.status is not None:
            return False
        pid, raw = os.waitpid(self.pid, os.WNOHANG)
        if pid:
            self.status = raw
            return False
        return True

    def kill(self):
        if self.alive():
            os.kill(self.pid, signal.SIGKILL)
        end = time.monotonic() + 30
        while self.alive() and time.monotonic() < end:
            time.sleep(0.1)
        try:
            os.close(self.fd)
        except OSError:
            pass


AGENT = r'''#!/bin/sh
n=0
while :; do
    if [ -e "/mnt/ctl/req.$n" ]; then
        timeout -s KILL 120 sh "/mnt/ctl/req.$n" > "/mnt/ctl/res.$n.out" 2>&1 < /dev/null
        echo $? > "/mnt/ctl/res.$n.tmp"
        mv "/mnt/ctl/res.$n.tmp" "/mnt/ctl/res.$n.rc"
        n=$((n + 1))
    else
        sleep 0.2
    fi
done
'''

SLOWPROG = f'''#!/bin/sh
# A stand-in for a program with slow start-up.
sleep {SLOW}
[ "${{1:-}}" = --continue ] && echo CONTINUED-LAST-SESSION
echo "slowprog in $(pwd)"
while printf 'ready> '; IFS= read -r line; do echo "got: $line"; done
'''


class Guest:
    """One run of the runtime, booted with /sbin/init. Killing it is the app
    being ended by iOS: every guest process goes at once."""

    def __init__(self):
        self.console = None
        self.n = 0
        self.boots = 0

    def binds(self):
        return f'/mnt/ctl={CTL}:rw,/mnt/repo={REPO}:ro'

    def once(self, script, timeout=1800):
        env = dict(os.environ, ISH_BIND_MOUNTS=self.binds())
        p = subprocess.run(['timeout', '-k', '10', str(timeout), ISH, '-f', FAKEFS, '/bin/sh', '-c',
                            f'export PATH={GUEST_PATH} HOME=/root; {script}'],
                           env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return p.returncode, p.stdout.decode('utf-8', 'replace')

    def boot(self, attached=None):
        """attached: a pattern the console shows when its login shell resumed
        a kept program by itself (auto resume); it is detached first."""
        for f in os.listdir(CTL):
            if f.startswith(('req.', 'res.')):
                os.unlink(os.path.join(CTL, f))
        self.n = 0
        self.boots += 1
        t0 = time.monotonic()
        self.console = Term(f'console-{self.boots}', [ISH, '-f', FAKEFS, '/sbin/init'],
                            env={'ISH_BIND_MOUNTS': self.binds()})
        rc, out = self.x('echo agent-ready', 120)
        ok = 'agent-ready' in out
        if ok and attached:
            ok = self.console.expect(attached, STEP) is not None
            if ok:
                since = self.console.mark()
                self.console.send(b'\x02d')
                ok = self.console.expect(r'\[detached', 60, since) is not None
        if ok:
            # The login shell on the console, standing in for the app's terminal.
            self.console.send(f'export PATH={GUEST_PATH} HOME=/root TERM=xterm-256color PS1="con$ "\r')
            ok = self.console.expect(r'con\$ ', 60) is not None
        return ok, time.monotonic() - t0

    def x(self, script, timeout=STEP):
        n = self.n
        self.n += 1
        req = os.path.join(CTL, f'req.{n}')
        with open(req + '.tmp', 'w') as f:
            f.write(f'export PATH={GUEST_PATH} HOME=/root TERM=xterm-256color\n{script}\n')
        os.rename(req + '.tmp', req)
        rcfile = os.path.join(CTL, f'res.{n}.rc')
        end = time.monotonic() + timeout + 60
        while not os.path.exists(rcfile):
            if time.monotonic() > end:
                return 124, '(no answer from the guest agent)'
            time.sleep(0.1)
        with open(rcfile) as f:
            rc = int(f.read().strip() or 1)
        with open(os.path.join(CTL, f'res.{n}.out'), errors='replace') as f:
            return rc, f.read()

    def until(self, script, timeout=STEP):
        end = time.monotonic() + timeout
        while True:
            rc, out = self.x(script, 60)
            if rc == 0:
                return True, out
            if time.monotonic() > end:
                return False, out
            time.sleep(0.5)

    def kill(self):
        if self.console is not None:
            self.console.kill()
            self.console = None


G = Guest()
PANE = 'tmux -L termios-keep capture-pane -p -t =demo:'


def con_run(cmd, pattern, timeout=STEP):
    """Type CMD on the console; (seconds until PATTERN appeared, or None)."""
    since = G.console.mark()
    t0 = time.monotonic()
    G.console.send(cmd + '\r')
    m = G.console.expect(pattern, timeout, since)
    return (time.monotonic() - t0) if m else None


def detach():
    since = G.console.mark()
    G.console.send(b'\x02d')
    return G.console.expect(r'\[detached', 60, since) is not None and \
        G.console.expect(r'con\$ ', 60, since) is not None


# ---------------------------------------------------------------------------

def setup():
    ns = '1.1.1.1'
    try:
        with open('/run/systemd/resolve/resolv.conf') as f:
            ns = next((ln.split()[1] for ln in f if ln.startswith('nameserver')), ns)
    except OSError:
        pass
    with open(os.path.join(CTL, 'agent.sh'), 'w') as f:
        f.write(AGENT)
    with open(os.path.join(CTL, 'slowprog'), 'w') as f:
        f.write(SLOWPROG)
    exe = os.path.join(WORK, 'dispatch-script')
    subprocess.run([os.environ.get('CC', 'cc'), '-I' + os.path.join(REPO, 'app'), '-o', exe,
                    os.path.join(REPO, 'tests', 'selftest-script', 'dispatch-script.c')], check=True)
    with open(os.path.join(CTL, 'termios'), 'wb') as f:
        f.write(subprocess.run([exe], check=True, stdout=subprocess.PIPE).stdout)
    overlay = '/mnt/repo/app/RootfsPatch.bundle/files/usr/local/bin/termios-keep'
    profile = '/mnt/repo/app/RootfsPatch.bundle/files/etc/profile.d/termios-setup.sh'
    script = (
        "command -v tmux >/dev/null || { "
        f"echo 'nameserver {ns}' > /etc/resolv.conf && apk update >/dev/null && apk add --no-progress tmux; }} && "
        f"install -m 755 {overlay} /usr/local/bin/termios-keep && "
        f"install -m 644 {profile} /etc/profile.d/termios-setup.sh && "
        "install -m 755 /mnt/ctl/termios /usr/local/bin/termios && "
        "install -m 755 /mnt/ctl/slowprog /usr/local/bin/slowprog && "
        # Alpine's inittab without the gettys (no /dev/ttyN here), plus the
        # test agent and a login shell on the console, with HOME set as the
        # app's login sets it.
        "grep -v getty /etc/inittab > /tmp/inittab && "
        "printf '%s\\n' '::once:/usr/bin/setsid /bin/sh /mnt/ctl/agent.sh' "
        "'::respawn:/usr/bin/env HOME=/root /bin/sh -l' >> /tmp/inittab && "
        "cp /tmp/inittab /etc/inittab && mkdir -p /root/proj && "
        "rm -rf /root/.local/state/termios/keep && tmux -V && cat /etc/inittab")
    rc, out = G.once(script)
    with open(os.path.join(LOGS, 'setup.log'), 'w') as f:
        f.write(out)
    return record('setup', rc == 0 and 'tmux ' in out, out[-300:])


def phase_first_run():
    ok, secs = G.boot()
    if not record('boot', ok, f'{secs:.1f} s to the agent and console'):
        return False
    rc, out = G.x('termios keep status demo; echo rc=$?')
    record('status.unknown', 'rc=2' in out, out)
    # Nothing kept: no hint, no output, no tmux server, and fast.
    record('hint.none-without-records', 'kept:' not in G.console.text(), G.console.text()[-300:])
    rc, out = G.x('termios keep status --brief; echo rc=$?; tmux -L termios-keep ls 2>&1; '
                  'time sh -c "for i in 1 2 3 4 5 6 7 8 9 10; do termios keep status --brief; done" 2>&1; '
                  'time sh -c "for i in 1 2 3 4 5 6 7 8 9 10; do termios-keep status --brief; done" 2>&1')
    times = [int(m) * 60 + float(sec) for m, sec in re.findall(r'real\s+(\d+)m\s*([\d.]+)s', out)]
    record('brief.none', out.startswith('rc=0') and ('no server running' in out or 'error connecting' in out), out)
    record('brief.none-time', 'info' if len(times) == 2 else 'fails',
           f'{times[0] / 10:.3f} s per termios keep status --brief, {times[1] / 10:.3f} s per termios-keep '
           'status --brief, with nothing kept' if len(times) == 2 else out)
    record('brief.none-under-0.1s', len(times) == 2 and times[0] / 10 < 0.1, out)
    G.console.send('cd /root/proj\r')
    cold = con_run("termios keep demo --resume 'slowprog --continue' -- slowprog", r'ready>')
    record('cold-start', 'info' if cold else 'fails',
           f'{cold:.2f} s from typing the command to the prompt (the program sleeps {SLOW} s)' if cold else
           G.console.text()[-300:])
    if cold is None:
        return False
    record('first-attach.hint', G.console.expect(r'Detach: C-b then d', 30) is not None, G.console.text()[-300:])
    since = G.console.mark()
    G.console.send('hello-1\r')
    record('input.first', G.console.expect(r'got: hello-1', 60, since) is not None, G.console.text(since)[-200:])
    record('detach', detach(), G.console.text()[-200:])
    rc, out = G.x('termios keep status demo; echo rc=$?; termios keep list')
    record('status.alive', 'rc=0' in out and re.search(r'demo\s+alive\s', out) is not None, out)

    times = []
    for i in range(3):
        secs = con_run('termios keep demo', r'got: hello-1', 30)
        times.append(secs)
        if secs is None or not detach():
            break
    good = [s for s in times if s is not None]
    record('reattach.time', 'info' if good else 'fails',
           ', '.join(f'{s:.2f} s' for s in good) + ' from typing termios keep demo to the program on screen')
    record('reattach.under-1s', len(good) == 3 and max(good) < ATTACH_LIMIT,
           f'slowest {max(good):.2f} s' if good else 'no attach')

    con_run('termios keep demo', r'got: hello-1', 30)
    since = G.console.mark()
    G.console.send('hello-2\r')
    record('input.after-reattach', G.console.expect(r'got: hello-2', 60, since) is not None,
           G.console.text(since)[-200:])

    # A second terminal: a pane of another tmux server in the guest.
    G.x("tmux -L harness new-session -d -s c2 -x 90 -y 25 'termios keep demo'")
    ok, out = G.until('tmux -L termios-keep list-clients -t =demo | wc -l | grep -qx 2 && echo two', 60)
    record('two-clients.attached', ok, out)
    since = G.console.mark()
    G.console.send('from-console\r')
    ok, out = G.until("tmux -L harness capture-pane -p -t =c2: | grep -q 'got: from-console'", 60)
    record('two-clients.console-to-second', ok, out)
    G.x("tmux -L harness send-keys -t =c2: from-second Enter")
    record('two-clients.second-to-console', G.console.expect(r'got: from-second', 60, since) is not None,
           G.console.text(since)[-200:])
    rc, out = G.x('tmux -L termios-keep show-options -gwv window-size; '
                  "tmux -L termios-keep display-message -p -t =demo: '#{window_width}x#{window_height}'")
    record('two-clients.window-size', 'info', out)
    G.x('tmux -L harness kill-server')

    # Inside a kept shell, termios keep NAME does not nest.
    G.x("cd /root && termios keep sh1 -- sh")
    G.x("tmux -L termios-keep send-keys -t =sh1: 'termios keep sh1' Enter")
    ok, out = G.until("tmux -L termios-keep capture-pane -p -t =sh1: | grep -q 'already inside sh1'", 60)
    record('no-nesting', ok, out)
    # A program that ends by itself is started again with its own command.
    G.x("tmux -L termios-keep send-keys -t =sh1: 'exit 3' Enter")
    ok, out = G.until('termios keep status sh1; [ $? = 1 ]', 60)
    rc, out2 = G.x('termios keep sh1; echo rc=$?; termios keep status sh1; echo status=$?')
    record('ended-by-itself', ok and 'ended by itself (status 3' in out2 and 'status=0' in out2, out + out2)
    G.x('termios keep stop sh1; termios keep forget sh1')

    record('detach.before-stop', detach(), '')
    rc, out = G.x('termios keep list')
    record('list.before-stop', re.search(r'demo\s+alive\s.*/root/proj\s+\'slowprog\'', out) is not None, out)
    return True


def phase_restart():
    G.kill()
    ok, secs = G.boot()
    if not record('reboot', ok, f'{secs:.1f} s'):
        return False
    rc, out = G.x('termios keep status demo; echo rc=$?; termios keep list')
    record('after-restart.stopped', 'rc=1' in out and re.search(r'demo\s+stopped\s', out) is not None, out)
    hint = 'kept: demo was stopped (/root/proj). Resume with: termios keep demo'
    console = G.console.text()
    record('hint.first-shell', console.count(hint) == 1, console[-400:])
    rc, out = G.x('termios keep status --brief; echo rc=$?')
    record('brief.stopped', out == hint + '\nrc=0\n', out)
    rc, out = G.x('env HOME=/root sh -il -c "echo second-shell" < /dev/null 2>&1')
    record('hint.only-once', 'second-shell' in out and 'kept:' not in out, out)
    G.console.send('cd /\r')
    since = G.console.mark()
    secs = con_run('termios keep demo', r'ready>')
    text = G.console.text(since)
    record('after-restart.line', re.search(r"demo was running 'slowprog' in /root/proj, last seen "
                                           r"[0-9-]+ [0-9:]+; continuing with: slowprog --continue", text)
           is not None, text[-400:])
    record('after-restart.resumed', secs is not None and 'CONTINUED-LAST-SESSION' in text and
           'slowprog in /root/proj' in text, text[-300:])
    since = G.console.mark()
    G.console.send('after-restart\r')
    record('after-restart.input', G.console.expect(r'got: after-restart', 60, since) is not None, '')
    detach()
    rc, out = G.x('termios keep status --brief; echo rc=$?')
    record('brief.running', out == 'rc=0\n', out)

    rc, out = G.x('termios keep demo --fresh -- slowprog; echo rc=$?')
    record('fresh.refused-while-running', 'rc=1' in out and 'stop it first' in out, out)
    rc, out = G.x('termios keep stop demo; echo rc=$?; termios keep status demo; echo status=$?; '
                  'termios keep stop demo; echo again=$?')
    record('stop', 'rc=0' in out and 'status=1' in out and 'again=1' in out, out)
    since = G.console.mark()
    secs = con_run("termios keep demo --fresh --resume 'slowprog --continue' -- slowprog", r'ready>')
    text = G.console.text(since)
    record('fresh', secs is not None and 'CONTINUED-LAST-SESSION' not in text and 'continuing' not in text,
           text[-300:])
    detach()
    return True


def phase_auto():
    """Auto resume: the console's login shell resumes the only stopped program."""
    rc, out = G.x('termios keep auto on; termios keep auto status')
    record('auto.on', 'auto resume: on' in out, out)
    G.kill()
    ok, secs = G.boot(attached=r'CONTINUED-LAST-SESSION')
    text = G.console.text()
    record('auto.resumed-in-first-shell', ok and 'auto resume is on, so resuming demo' in text and
           text.count('kept: demo was stopped') == 1, text[-500:])
    rc, out = G.x('termios keep status demo; echo rc=$?; env HOME=/root sh -il -c "echo second-shell" '
                  '< /dev/null 2>&1')
    record('auto.only-first-shell', 'rc=0' in out and 'resuming' not in out and 'kept:' not in out, out)
    rc, out = G.x('termios keep auto off; termios keep auto')
    record('auto.off', 'auto resume: off' in out, out)
    return ok


def phase_warm():
    rc, out = G.x('termios keep warm demo on; echo rc=$?; grep -c termios-keep /etc/inittab')
    record('warm.on', 'rc=0' in out and out.strip().endswith('1'), out)
    G.kill()
    ok, secs = G.boot()
    record('warm.reboot', ok, f'{secs:.1f} s')
    ok, out = G.until('termios keep status demo', 120)
    record('warm.started-at-boot', ok, out)
    ok, out = G.until(f"{PANE} | grep -q 'ready>'", 120)
    rc, pane = G.x(PANE)
    record('warm.resumed-and-ready', ok and 'CONTINUED-LAST-SESSION' in pane, pane)
    secs = con_run('termios keep demo', r'CONTINUED-LAST-SESSION', 30)
    record('warm.attach-time', 'info' if secs else 'fails',
           f'{secs:.2f} s to attach to the program started at boot' if secs else G.console.text()[-300:])
    detach()
    rc, out = G.x('termios keep warm demo off; echo rc=$?; grep -c termios-keep /etc/inittab')
    record('warm.off', 'rc=0' in out and out.strip().endswith('0'), out)
    G.kill()
    ok, secs = G.boot()
    record('cold.reboot', ok, f'{secs:.1f} s with nothing warm')
    # The agent starts from the same inittab after the place the warm line
    # had, so by now a warm start would have begun.
    rc, out = G.x('sleep 3; termios keep status demo; echo rc=$?; tmux -L termios-keep ls 2>&1')
    record('warm.off-not-started', 'rc=1' in out, out)
    return True


def phase_records():
    rc, out = G.x('cd /root/proj && termios keep demo; echo start=$?; termios keep forget demo; echo forget-running=$?; '
                  'termios keep stop demo; echo stop=$?; termios keep forget demo; echo forget=$?; '
                  'termios keep status demo; echo status=$?; termios keep list; termios keep forget demo; echo again=$?; '
                  'termios keep status; echo usage=$?')
    record('records.exit-codes', all(s in out for s in ('start=0', 'forget-running=1', 'stop=0', 'forget=0',
                                                        'status=2', 'Nothing is kept.', 'again=1', 'usage=2')), out)
    rc, out = G.x('ls -la /root/.local/state/termios /root/.local/state/termios/keep')
    record('records.private', re.search(r'drwx------.* keep\n', out) is not None, out)
    # --snapshot with a stand-in for termios-snapshot: taken before the first
    # start only, recorded, and shown by status; a failure stops the start
    # only with =require.
    with open(os.path.join(CTL, 'snapstub'), 'w') as f:
        f.write('#!/bin/sh\necho "$*" >> /mnt/ctl/snapstub.log\n[ -e /mnt/ctl/snapstub.fail ] && exit 1\n'
                'echo "created x"\n')
    stub = 'TERMIOS_KEEP_SNAPSHOT=/mnt/ctl/snapstub'
    rc, out = G.x(f'chmod 755 /mnt/ctl/snapstub; rm -f /mnt/ctl/snapstub.log; cd /root/proj && '
                  f'{stub} termios keep snap1 --snapshot -- sleep 600; echo start=$?; '
                  f'{stub} termios keep status snap1; echo status=$?; cat /mnt/ctl/snapstub.log; '
                  f'termios keep stop snap1; {stub} termios keep snap1 --snapshot; echo restart=$?; '
                  f'wc -l < /mnt/ctl/snapstub.log; termios keep stop snap1; termios keep forget snap1')
    record('snapshot.before-first-start',
           'start=0' in out and 'status=0' in out and re.search(r'snap1: snapshot keep-snap1-\d{8}T\d{6}Z was taken', out)
           is not None and 'create --name=keep-snap1-' in out and 'restart=0' in out and
           re.search(r'^\s*1$', out, re.M) is not None, out)
    rc, out = G.x(f'touch /mnt/ctl/snapstub.fail; cd /root/proj && '
                  f'{stub} termios keep snap2 --snapshot=require -- sleep 600; echo require=$?; '
                  f'termios keep status snap2; echo status=$?; '
                  f'{stub} termios keep snap2 --snapshot -- sleep 600; echo try=$?; termios keep status snap2; '
                  f'echo status2=$?; termios keep stop snap2; termios keep forget snap2; rm -f /mnt/ctl/snapstub.fail')
    record('snapshot.failure', all(s in out for s in ('require=1', 'status=2', 'try=0', 'status2=0',
                                                      'was not started', 'starting snap2 anyway')), out)
    # --detached from a script with no terminal, then send: each line reaches
    # a program reading its terminal; exit codes for a stopped and an
    # unknown program.
    rc, out = G.x('cd /root/proj && termios keep reader --detached -- sh -c '
                  '\'while IFS= read -r l; do echo "<$l>" >> /root/proj/lines; done\'; echo start=$?; '
                  'termios keep reader --detached; echo again=$?; '
                  'termios keep send reader -- "one;" "$(printf \'t\\twO\\033x\')"; echo send=$?; '
                  'printf "a\\nb\\n" | termios keep send reader -; echo stdin=$?; '
                  'i=0; while [ $i -lt 100 ] && ! grep -q "<a b>" /root/proj/lines 2>/dev/null; do sleep 0.2; i=$((i+1)); done; '
                  'cat /root/proj/lines; termios keep stop reader; termios keep send reader hi; echo stopped=$?; '
                  'termios keep send nobody hi; echo unknown=$?; termios keep forget reader')
    record('send.detached-and-lines', all(s in out for s in (
        'start=0', 'again=0', 'already running', 'send=0', 'stdin=0', '<one; t wOx>', '<a b>', 'stopped=1',
        'unknown=2')), out)
    # --prompt reaches this start only; a second detached start exits 3; the
    # screen is read from the program's pane while another window is current.
    rc, out = G.x('cd /root/proj && termios keep args --detached --prompt "one two" -- sh -c '
                  '\'echo "<$*>" > /root/proj/args; echo "shown-$1"; exec sleep 600\' sh first; echo start=$?; '
                  'i=0; while [ $i -lt 50 ] && [ ! -s /root/proj/args ]; do sleep 0.2; i=$((i+1)); done; '
                  'cat /root/proj/args; termios keep args --detached --prompt x; echo again=$?; '
                  'echo inrecord=$(grep -c "one two" /root/.local/state/termios/keep/args.conf); '
                  'tmux -L termios-keep new-window -t =args: "sleep 600"; '
                  'termios keep screen args --lines 3; echo screen=$?; '
                  'termios keep stop args; termios keep forget args')
    record('keep.prompt-and-screen', all(s in out for s in (
        'start=0', '<first one two>', 'again=3', 'inrecord=0', 'shown-first', 'screen=0')), out)
    rc, out = G.x('tmux -L termios-keep kill-server 2>/dev/null; termios help | grep -E "^  keep "')
    record('termios-help-lists-keep', 'termios-keep' in out, out)


def main():
    for d in (CTL, LOGS):
        os.makedirs(d, exist_ok=True)
    open(RESULTS, 'w').close()
    os.environ.update(LANG='C.UTF-8', LC_ALL='C.UTF-8', TERM='xterm-256color')
    if not setup():
        return 1
    try:
        for phase in (phase_first_run, phase_restart, phase_auto, phase_warm, phase_records):
            log(f'phase {phase.__name__}')
            try:
                if phase() is False:
                    break
            except Exception as e:  # a harness error is a failed phase, not a crash
                record(f'{phase.__name__}.harness', False, repr(e))
                break
    finally:
        G.kill()
    if FAILED:
        log('failed: ' + ' '.join(FAILED))
    return 1 if FAILED else 0


if __name__ == '__main__':
    sys.exit(main())
