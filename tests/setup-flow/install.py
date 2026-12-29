#!/usr/bin/env python3
"""Tests of the first installation of tools: login-as and termios-setup with a
stand-in apk, in a folder of their own. An installation that is cut off (at
several points, by SIGKILL as when the app is ended, and by Ctrl-C) is
finished by the next session at once, a running one is never started twice,
and a slow network is told apart from none.

SETUP_SHELLS names the shells to test with, separated by commas (default:
sh, and busybox sh where there is a busybox whose shell looks in PATH first;
one that runs its own id and login could not be given the stand-ins)."""
import os
import pty
import re
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SETUP = os.path.join(HERE, '..', '..', 'tools', 'setup')

# apk with a lock and a database as the real one has them: the lock is
# flock's and is not waited for, the files of a package come first, and the
# list of installed packages is renamed into place at the end. At each point
# it notes where it is, and stays there while the file stop-at names it.
APK = r'''#!/bin/sh
at() {
    echo "$1" > "$T/reached"
    echo "$1" >> "$T/points"
    while [ "$(cat "$T/stop-at" 2>/dev/null)" = "$1" ]; do sleep 0.05; done
}
case $1 in
    info) grep -qx "$3" "$T/db/installed"; exit ;;
    update)
        at update
        case $(cat "$T/network") in
            none) exit 1 ;;
            slow) exec sleep 60 ;;
        esac
        exit 0 ;;
    add) ;;
    *) exit 1 ;;
esac
shift
exec 8>"$T/db/lock"
flock -n 8 || { echo "ERROR: Unable to lock database" >&2; exit 99; }
at locked
cat "$T/db/installed" > "$T/db/installed.new"
for p in "$@"; do
    case $p in -*) continue ;; esac
    echo half > "$T/files/$p"
    at "half-$p"
    echo whole > "$T/files/$p"
    echo "$p" >> "$T/db/installed.new"
done
at listed
mv "$T/db/installed.new" "$T/db/installed"
at renamed
'''
LOGIN = r'''#!/bin/sh
echo "$*" >> "$T/logins"
echo "LOGIN $*"
grep SigIgn /proc/self/status
[ ! -t 0 ] || { read -r line; echo "typed $line"; }
'''
PROFILE = '''# termios setup profile
# name: tools
# summary: test tools
# packages: one two
profile_apply() { ts_apk_add three && echo done > "$T/files/applied"; }
'''


class Box:
    """One system: its state folder, its apk, and sessions of it."""

    def __init__(self, shell):
        self.shell = shell
        self.dir = tempfile.mkdtemp(prefix='setup-flow-')
        for name in ('bin', 'state', 'db', 'files', 'profiles', 'home'):
            os.mkdir(self.path(name))
        for name, text in (('apk', APK), ('login', LOGIN), ('id', '#!/bin/sh\necho 0\n'), ('doas', '#!/bin/sh\n'),
                           ('grep', '''#!/bin/sh
[ "$2" = /etc/passwd ] && exit 0
[ "$1" = -q ] && [ "$3" = /etc/passwd ] && exit 0
exec %s "$@"
''' % shutil.which('grep')),
                           ('termios-setup', '#!/bin/sh\necho run >> "$T/setups"\nexec %s %s "$@"\n' % (
                               shell, shlex.quote(os.path.join(SETUP, 'termios-setup'))))):
            self.write('bin/' + name, text)
            os.chmod(self.path('bin/' + name), 0o755)
        self.write('profiles/tools.sh', PROFILE)
        self.write('state/pending-profiles', 'tools\n')
        self.write('db/installed', '')
        self.write('network', 'ok')
        self.env = {'T': self.dir, 'HOME': self.path('home'), 'TMPDIR': self.dir, 'TERM': 'dumb',
                    'TERMIOS_LOGIN_PATH': self.path('bin') + ':' + os.environ['PATH'],
                    'PATH': os.environ['PATH'],
                    'TERMIOS_LOGIN_STATE': self.path('state'), 'TERMIOS_LOGIN_REQUEST': self.path('request'),
                    'TERMIOS_LOGIN_PROGRAM': self.path('bin/login'),
                    'TERMIOS_LOGIN_FIRST_WAIT': '90',
                    'TERMIOS_SETUP_STATE_DIR': self.path('setup-state'),
                    'TERMIOS_SETUP_PROFILES': self.path('profiles')}
        self.command = shlex.split(shell) + [os.path.join(SETUP, 'login-as'), 'someone']
        self.sessions = []

    def path(self, name):
        return os.path.join(self.dir, name)

    def write(self, name, text):
        with open(self.path(name), 'w') as f:
            f.write(text)

    def read(self, name):
        try:
            with open(self.path(name)) as f:
                return f.read()
        except FileNotFoundError:
            return ''

    def start(self, **more):
        out = open(self.path('out-%d' % len(self.sessions)), 'w+')
        p = subprocess.Popen(self.command, env={**self.env, **more}, stdin=subprocess.DEVNULL, stdout=out, stderr=out,
                             start_new_session=True)
        p.out = out
        self.sessions.append(p)
        return p

    def finish(self, p, limit=120):
        p.wait(limit)
        p.out.seek(0)
        return p.out.read()

    def session(self, **more):
        return self.finish(self.start(**more))

    def stop_at(self, point):
        self.write('stop-at', point)
        self.write('reached', '')

    def wait_for(self, point):
        end = time.monotonic() + 90
        while self.read('reached').strip() != point:
            check(time.monotonic() < end, 'the installation never reached ' + point)
            time.sleep(0.02)

    def installed(self):
        return self.read('db/installed').split()

    def complete(self, text, name):
        check('setup finished' in text, name + ': not finished', text)
        check('LOGIN -f someone' in text, name + ': no login', text)
        check(self.installed() == ['one', 'two', 'three'], name + ': packages', self.read('db/installed'))
        check(all(self.read('files/' + p) == 'whole\n' for p in ('one', 'two', 'three')), name + ': files')
        check(self.read('files/applied') == 'done\n', name + ': profile step')
        check(not os.path.exists(self.path('state/pending-profiles')), name + ': still pending')

    def close(self):
        for p in self.sessions:
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGKILL)
                p.wait()
            p.out.close()
        shutil.rmtree(self.dir)


def check(ok, what, output=''):
    if not ok:
        print('FAIL: ' + what + ('\n--- output\n' + output if output else ''), file=sys.stderr)
        raise SystemExit(1)


def cut_off(box):
    """The app is ended (SIGKILL for all) at each point, one after another."""
    for point in ('update', 'locked', 'half-one', 'half-two', 'listed', 'renamed', 'half-three'):
        box.stop_at(point)
        p = box.start()
        box.wait_for(point)
        os.killpg(p.pid, signal.SIGKILL)
        p.wait()
        check(os.path.exists(box.path('state/pending-profiles')), 'nothing pending after a cut at ' + point)
    box.stop_at('')
    box.complete(box.session(), 'after seven cuts')
    text = box.session()
    check(text.startswith('LOGIN'), 'a later session does more than log in', text)


def cut_each(box_of):
    """The same, each point alone, so that each is met by a fresh system."""
    for point in ('update', 'locked', 'half-one', 'listed', 'renamed', 'half-three'):
        box = box_of()
        try:
            box.stop_at(point)
            p = box.start()
            box.wait_for(point)
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
            box.stop_at('')
            box.complete(box.session(), 'after a cut at ' + point)
        finally:
            box.close()


def second_session(box):
    box.stop_at('half-two')
    first = box.start()
    box.wait_for('half-two')
    text = box.session()
    check('another session is installing the chosen tools (tools)' in text, 'second session: no word', text)
    check('LOGIN -f someone' in text, 'second session: no login', text)
    check(first.poll() is None, 'the first session ended')
    # The script alone is gone, and what it started goes on: still one.
    os.kill(first.pid, signal.SIGKILL)
    first.wait()
    text = box.session()
    check('another session is installing' in text, 'an orphan was not seen', text)
    check(len(box.read('setups').split()) == 1, 'started twice')
    box.stop_at('')
    end = time.monotonic() + 90
    while box.read('files/applied') == '' and time.monotonic() < end:
        time.sleep(0.05)
    time.sleep(0.3)
    box.complete(box.session(), 'after an orphan')


def left_running(box):
    """What a failed installation leaves running does not count as one."""
    box.write('profiles/tools.sh', PROFILE.replace(
        'ts_apk_add three', '{ sleep 300 & echo $! > "$T/left"; } && ts_apk_add three && false'))
    text = box.session()
    left = int(box.read('left'))
    try:
        check('some tools did not install' in text, 'the failure is not said', text)
        check(os.path.exists(box.path('state/pending-profiles')), 'nothing pending after a failure')
        os.kill(left, 0)
        box.write('profiles/tools.sh', PROFILE)
        box.complete(box.session(), 'beside a program left running')
        os.kill(left, 0)
    finally:
        os.kill(left, signal.SIGKILL)


def many(box):
    """Eight sessions at once, as when Termios opens the tabs of last time."""
    box.stop_at('half-one')
    p = box.start()
    box.wait_for('half-one')
    os.killpg(p.pid, signal.SIGKILL)
    p.wait()
    os.unlink(box.path('setups'))
    box.stop_at('half-one')
    all_of_them = [box.start() for _ in range(8)]
    box.wait_for('half-one')
    end = time.monotonic() + 90
    while sum(p.poll() is None for p in all_of_them) > 1:
        check(time.monotonic() < end, 'more than one session installs or waits')
        time.sleep(0.02)
    box.stop_at('')
    texts = [box.finish(p) for p in all_of_them]
    check(len(box.read('setups').split()) == 1, 'eight sessions: not exactly one installs')
    check(sum('another session is installing' in t for t in texts) == 7, 'eight sessions: messages', ''.join(texts))
    box.complete(next(t for t in texts if 'setup finished' in t), 'eight sessions')


def interrupted(box):
    """Ctrl-C at the wait and in the installation leads to the login."""
    for point, word in (('update', 'skipped: '), ('half-one', 'stopped: ')):
        box.stop_at(point)
        pid, fd = pty.fork()
        if pid == 0:
            os.execvpe(box.command[0], box.command, box.env)
        box.wait_for(point)
        time.sleep(0.1)
        os.write(fd, b'\x03')
        text = read_until(fd, 'SigIgn')
        check(word in text, 'Ctrl-C at %s: no word' % point, text)
        check('LOGIN -f someone' in text, 'Ctrl-C at %s: no login' % point, text)
        os.write(fd, b'hello\n')
        text += read_until(fd, 'typed hello')
        ignored = int(re.search(r'SigIgn:\s*([0-9a-f]+)', text).group(1), 16)
        check(not ignored & (1 << (signal.SIGINT - 1)), 'the login ignores Ctrl-C', text)
        os.waitpid(pid, 0)
        os.close(fd)
    box.stop_at('')
    box.complete(box.session(), 'after Ctrl-C')


def read_until(fd, word):
    text = ''
    end = time.monotonic() + 90
    while not re.search(re.escape(word) + r'.*\n', text):
        check(time.monotonic() < end, 'the terminal never showed ' + word, text)
        if select.select([fd], [], [], 0.2)[0]:
            try:
                text += os.read(fd, 4096).decode(errors='replace')
            except OSError:
                check(False, 'the session ended before ' + word, text)
    return text


def slow_network(box):
    def timed(**more):
        begin = time.monotonic()
        limits = {'TERMIOS_LOGIN_FIRST_WAIT': '3', 'TERMIOS_LOGIN_ONLINE_WAIT': '1', **more}
        return box.session(**limits), time.monotonic() - begin

    box.write('network', 'none')
    for _ in range(2):  # no connection: said at once, and tried every time
        text, _ = timed(TERMIOS_LOGIN_FIRST_WAIT='25')
        check('cannot be reached' in text, 'no network', text)
    box.write('network', 'slow')
    text, took = timed()
    check('waiting for the package server, up to 3 seconds' in text, 'the wait is not announced', text)
    check('did not answer within 3 seconds' in text and 'no network' not in text, 'slow network', text)
    check(2.5 < took < 30, 'the first wait took %.1f s' % took)
    box.write('points', '')
    text, _ = timed()
    check('not installed yet' in text and 'sudo termios setup apply tools' in text, 'the next session', text)
    check('LOGIN' in text and box.read('points') == '', 'the next session was held up', text)
    os.utime(box.path('state/slow-network'), (time.time() - 700,) * 2)
    text, _ = timed()
    check('did not answer within 1 seconds' in text, 'a later session', text)
    # Dated ahead of the clock: not a reason to wait for that day.
    os.utime(box.path('state/slow-network'), (time.time() + 9000,) * 2)
    box.write('network', 'ok')
    box.complete(timed(TERMIOS_LOGIN_ONLINE_WAIT='25')[0], 'when the network answers')
    check(not os.path.exists(box.path('state/slow-network')), 'the slow network is still remembered')


def leftovers(box):
    """The lock folder of earlier versions, and a lock that cannot be made."""
    os.mkdir(box.path('state/install.lock'))
    text = box.session()
    check('cannot be made' in text and 'LOGIN' in text, 'no lock', text)
    os.rmdir(box.path('state/install.lock'))
    os.mkdir(box.path('state/applying'))
    box.complete(box.session(), 'with the lock of an earlier version')
    check(not os.path.exists(box.path('state/applying')), 'the old lock stays')


def looks_in_path(busybox):
    if not shutil.which(busybox):
        return False
    found = subprocess.run([busybox, 'sh', '-c', 'command -v id'], stdout=subprocess.PIPE, universal_newlines=True)
    return found.stdout.startswith('/')


def main():
    shells = [s for s in os.environ.get('SETUP_SHELLS', '').split(',') if s]
    if not shells:
        shells = ['sh'] + (['busybox sh'] if looks_in_path('busybox') else [])
    for shell in shells:
        for test in (cut_off, second_session, left_running, many, interrupted, slow_network, leftovers):
            box = Box(shell)
            try:
                test(box)
            finally:
                box.close()
        cut_each(lambda: Box(shell))
        print('setup-flow-install-ok (%s)' % shell)


if __name__ == '__main__':
    main()
