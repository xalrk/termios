#!/usr/bin/env python3
"""Tests of tools/setup/shell-integration.sh in real interactive shells on a
pseudo-terminal, started from the files the base profile writes: the marks
and the directory arrive, the text on the screen is the same with and without
them, the user's own hooks and prompt keep working, and nothing is sent
through ssh, tmux, a pipe, or to another terminal.

SHELL_ASH, SHELL_BASH, and SHELL_ZSH name the shells (default: busybox ash,
bash, and zsh from PATH); one that is missing is skipped and named. With
REQUIRE_SHELLS=1 a missing one is a failure."""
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
from urllib.parse import unquote

HERE = os.path.dirname(os.path.abspath(__file__))
SETUP = os.path.abspath(os.path.join(HERE, '..', '..', 'tools', 'setup'))
INSTALLED = '/usr/local/share/termios/setup/shell-integration.sh'
OSC = re.compile(r'\x1b\](\d+);([^\x07\x1b]*)\x07')


def shells():
    found = {}
    for name, default in (('ash', 'busybox ash'), ('bash', 'bash'), ('zsh', 'zsh')):
        command = shlex.split(os.environ.get('SHELL_' + name.upper(), default))
        if shutil.which(command[0]):
            found[name] = command
        elif os.environ.get('REQUIRE_SHELLS') == '1':
            fail(name + ' is not installed')
        else:
            print('shell-marks: no %s here, skipped' % name)
    return found


def fail(what, output=''):
    print('FAIL: ' + what + ('\n--- output\n%r' % output if output else ''), file=sys.stderr)
    raise SystemExit(1)


def write_dotfiles(home, shell):
    """The files the base profile writes, with the marks file of this tree."""
    # The functions of termios-setup without its main part.
    text = open(os.path.join(SETUP, 'termios-setup')).read()
    functions = os.path.join(home, 'functions.sh')
    with open(functions, 'w') as f:
        f.write(text[:text.index('# ---------------------------------------------------------------- main')])
        f.write('ts_as_owner() { shift; "$@"; }\n')
        f.write('. "$SETUP/profiles/base.sh"\n')
        f.write('TS_SHELL=%s TS_EDITOR=nano TS_TMUX=no TS_DRY=0\n' % shell)
        f.write('base_dotfiles "$HOME" root\n')
    subprocess.run(['sh', functions], check=True, stdout=subprocess.DEVNULL,
                   env={'PATH': os.environ['PATH'], 'HOME': home, 'SETUP': SETUP})
    path = os.path.join(home, '.shrc')
    shrc = open(path).read()
    if shrc.count(INSTALLED) != 2:
        fail('~/.shrc does not read ' + INSTALLED, shrc)
    with open(path, 'w') as f:
        f.write(shrc.replace(INSTALLED, os.path.join(SETUP, 'shell-integration.sh')))


class Session:
    def __init__(self, name, command, before='', after='', env=None, wrap=None):
        self.home = os.path.realpath(tempfile.mkdtemp(prefix='shell-marks-'))
        write_dotfiles(self.home, name)
        path = os.path.join(self.home, {'ash': '.shrc', 'bash': '.bashrc', 'zsh': '.zshrc'}[name])
        text = open(path).read()
        with open(path, 'w') as f:
            f.write(before + '\n' + text + '\n' + after + '\n')
        environ = {'PATH': os.environ['PATH'], 'HOME': self.home, 'TERM': 'xterm-256color', 'TERM_PROGRAM': 'Termios',
                   # Ubuntu's zshrc asks about the runner's folders otherwise.
                   'skip_global_compinit': '1',
                   'LANG': 'C.UTF-8', 'HISTFILE': os.path.join(self.home, 'history')}
        environ.update(env or {})
        if name == 'ash':
            environ['ENV'] = path
        self.environ = environ
        argv = list(command) + (['--noprofile', '--rcfile', path] if name == 'bash' else []) + ['-i']
        if wrap:
            argv = wrap(argv)
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(self.home)
            os.execvpe(argv[0], argv, environ)
        self.out = ''
        self.wait()
        self.first = self.out

    def wait(self):
        """Reads until the shell has been silent for a moment."""
        quiet = time.monotonic()
        while time.monotonic() - quiet < 0.4:
            if select.select([self.fd], [], [], 0.05)[0]:
                try:
                    data = os.read(self.fd, 65536)
                except OSError:
                    return
                if b'\x1b[6n' in data:  # BusyBox asks where the cursor is
                    os.write(self.fd, b'\x1b[1;1R')
                self.out += data.decode(errors='replace')
                quiet = time.monotonic()

    def run(self, line):
        """What a command line adds to the output."""
        self.out = ''
        os.write(self.fd, line.encode() + b'\r')
        self.wait()
        return self.out

    def close(self):
        os.kill(self.pid, signal.SIGKILL)
        os.waitpid(self.pid, 0)
        os.close(self.fd)
        # A shell that was started through another program outlives it for a
        # moment, and writes its history as the terminal goes.
        end = time.monotonic() + 30
        while True:
            try:
                return shutil.rmtree(self.home)
            except FileNotFoundError:
                if not os.path.exists(self.home):
                    return
            except OSError:
                if time.monotonic() > end:
                    raise
            time.sleep(0.1)


def marks(text, kind=None):
    return [v if kind else (int(n), v) for n, v in OSC.findall(text) if kind in (None, int(n))]


def decoded(value):
    """As the terminal page reads OSC 7 (parseOsc7)."""
    m = re.fullmatch(r'file://[^/]*(/.*)', value)
    return unquote(m.group(1), errors='strict') if m else None


def everyday(name, command):
    s = Session(name, command)
    try:
        if [decoded(v) for v in marks(s.first, 7)][-1:] != [s.home]:
            fail(name + ': the first prompt does not tell the directory', s.first)
        out = s.run('echo out; (exit 3)')
        if name == 'ash':
            if marks(out, 133):
                fail('ash sends prompt marks without the one for output', out)
        else:
            if marks(out, 133) != ['C', 'D;3', 'A']:
                fail(name + ': marks', out)
            if '\r\n' not in out[:out.index('\x1b]133;C')] or not re.search(r'\x1b\]133;C\x07out\r\n', out):
                fail(name + ': the output mark is not where the output starts', out)
        s.run('(exit 4)')
        if 'st=4' not in s.run('echo st=$?'):
            fail(name + ': $? is changed by the prompt', s.out)
        if 'C' in marks(s.run(''), 133):
            fail(name + ': an empty line marks output', s.out)
        for folder in ('plain', 'with space', 'gr\u00fc\u00dfe \u65e5\u672c', '100%', '50%25 off', 'back\\slash',
                       'quote\'"$HOME', 'a;b?c#d'):
            path = os.path.join(s.home, folder)
            os.mkdir(path)
            out = s.run('cd ' + shlex.quote(path))
            told = decoded(marks(out, 7)[-1])
            if name == 'ash' and re.search(r'[%\\]', folder):
                if told is not None:
                    fail('ash tells a wrong directory for ' + folder, out)
            elif told != path:
                fail('%s: the directory %r is told as %r' % (name, path, told), out)
        # A folder name with an escape sequence in it cannot send one here.
        path = os.path.join(s.home, 'x\x07\x1b]0;title\x07y')
        os.mkdir(path)
        s.run('cd ' + shlex.quote(s.home))
        out = s.run('cd x*')
        told = [decoded(v) for v in marks(out, 7)]
        if told not in ([None], [path]):
            fail(name + ': a folder name breaks out of the mark', out)
    finally:
        s.close()


def same_screen(name, command):
    """The text, prompts included, is what it is without the marks."""
    texts = []
    for value in ('on', 'off'):
        s = Session(name, command, env={'TERMIOS_SHELL_INTEGRATION': value})
        try:
            text = s.first + ''.join(s.run(c) for c in ('echo one', 'printf no-newline', 'cd /', 'false', '', 'ls -d /'))
            if (value == 'off') == bool(marks(text)):
                fail('%s: %s, marks: %r' % (name, value, marks(text)), text)
            texts.append(OSC.sub('', text).replace(os.path.basename(s.home), 'HOME'))
        finally:
            s.close()
    if texts[0] != texts[1]:
        fail(name + ': the screen differs', '\n'.join(texts))


def own_hooks(name, command):
    """The user's prompt and hooks, set before the block and after it."""
    if name == 'bash':
        cases = [('', 'PROMPT_COMMAND="echo hook-\\$?${PROMPT_COMMAND:+; $PROMPT_COMMAND}"', 'hook-5', True),
                 ('PROMPT_COMMAND="echo hook-\\$?"', '', 'hook-5', True),
                 ('PROMPT_COMMAND=("echo hook-\\$?" "echo second-\\$?")', '', 'second-5', True),
                 ('PS0="before-"', '', 'before-', True),
                 ('', 'PROMPT_COMMAND="echo hook-\\$?"', 'hook-5', False),
                 ('', "PS1='mine-$? '", 'mine-5 ', True)]
    elif name == 'zsh':
        cases = [('precmd() { print hook-$?; }', '', 'hook-5', True),
                 ('', 'precmd() { print hook-$?; }', 'hook-5', True),
                 ('', 'preexec() { print before-; }', 'before-', True),
                 ('', "setopt promptsubst; PROMPT='mine-$? '", 'mine-5 ', True)]
    else:
        cases = [('', "PS1='mine-$? '", 'mine-5 ', False),
                 ('', "PS1='mine-$? '\"$PS1\"", 'mine-5 ', None)]
    for before, after, expected, marked in cases:
        s = Session(name, command, before=before, after=after)
        try:
            out = s.run('(exit 5)')
            if expected not in out:
                fail('%s: the user\'s %r does not work' % (name, before or after), out)
            if marked and [v for v in marks(out, 133)] not in (['C', 'D;5', 'A'], ['C', 'D;0', 'A']):
                fail('%s: marks with %r' % (name, before or after), out)
            if marked is False and marks(out):
                fail('%s: half of the marks with %r' % (name, before or after), out)
        finally:
            s.close()
    # Read twice, as after ". ~/.profile": still one of each.
    s = Session(name, command)
    try:
        s.run('. ~/.shrc')
        out = s.run('(exit 5)')
        if len(marks(out)) != (1 if name == 'ash' else 4):
            fail(name + ': more marks after reading the file again', out)
    finally:
        s.close()


def elsewhere(name, command):
    """Nothing is sent where the terminal is not Termios's own."""
    # A program named sshd above the shell: what sudo -i in an ssh login has.
    fake = tempfile.mkdtemp(prefix='shell-marks-')
    sshd = os.path.join(fake, 'sshd')
    shutil.copy(os.path.realpath(shutil.which('bash')), sshd)
    cases = [({'SSH_CONNECTION': '1 2 3 4'}, None), ({'SSH_TTY': '/dev/pts/9'}, None),
             ({'TMUX': '/tmp/x,1,0'}, None), ({'STY': '1.x'}, None), ({'TERM': 'tmux-256color'}, None),
             ({'TERM': 'screen'}, None), ({'TERM': 'dumb'}, None), ({'TERM_PROGRAM': 'other'}, None),
             ({'TERM_PROGRAM': ''}, None), ({'VIM_TERMINAL': '900'}, None),
             ({}, lambda argv: [sshd, '-c', '"$@"; exit', 'sshd'] + argv)]
    try:
        for env, wrap in cases:
            s = Session(name, command, env=env, wrap=wrap)
            try:
                text = s.first + s.run('echo he""re')
                if 'here' not in text:
                    fail('%s with %r: no shell' % (name, env), text)
                if marks(text):
                    fail('%s with %r: marks are sent' % (name, env or 'sshd above it'), text)
            finally:
                s.close()
    finally:
        shutil.rmtree(fake)
    # A script that reads the file, and an interactive shell without a
    # terminal.
    s = Session(name, command)
    try:
        for args in (['-c', '. ~/.shrc; echo done'], ['-i']):
            done = subprocess.run(list(command) + args, env=s.environ, input=b'echo done\n', timeout=20,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
            if b'done' not in done.stdout or b'\x1b]' in done.stdout:
                fail('%s %s: marks outside a terminal' % (name, args[0]), done.stdout.decode(errors='replace'))
    finally:
        s.close()


def main():
    for name, command in shells().items():
        for test in (everyday, same_screen, own_hooks, elsewhere):
            test(name, command)
        print('shell-marks-ok (%s)' % name)


if __name__ == '__main__':
    main()
