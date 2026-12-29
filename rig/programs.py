#!/usr/bin/env python3
"""Runs the same commands on the host's kernel and in Termios, each in a Debian
root, and writes what differs. Usage: programs.py ROOT ISH FAKEFS... -- LOGS"""
import concurrent.futures, os, queue, re, subprocess, sys, time

args = sys.argv[1:]
cut = args.index('--')
root, ish, *fakes = args[:cut]
logs = args[cut + 1]
os.makedirs(logs, exist_ok=True)
free = queue.Queue()
for fake in fakes:
    free.put(fake)

ENV = ('export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root LC_ALL=C.UTF-8 TERM=xterm '
       'PYTHONDONTWRITEBYTECODE=1 SOURCE_DATE_EPOCH=1700000000; umask 022; [ -e /proc/self ] || mount -t proc proc /proc; '
       '[ -d /dev/shm ] || mkdir -m 1777 /dev/shm; ')
MODULES = '''test_os test_posix test_posixpath test_subprocess test_socket test_select test_selectors test_epoll test_signal
test_fcntl test_mmap test_pty test_tty test_termios test_openpty test_shutil test_tempfile test_pathlib test_file test_io test_fileio
test_sqlite3 test_dbm test_dbm_dumb test_resource test_time test_thread test_threading test_threadsignals test_fork1 test_wait3 test_wait4
test_popen test_poll test_eintr test_ioctl test_glob test_stat test_getpass test_readline test_socketserver test_largefile test_mailbox
test_asyncio.test_unix_events test_asyncio.test_events test_asyncio.test_subprocess test_asyncio.test_sock_lowlevel
test_asyncio.test_streams test_asyncio.test_server test_multiprocessing_fork.test_processes test_multiprocessing_forkserver.test_misc
test_multiprocessing_spawn.test_misc test_filecmp test_tarfile test_zipfile test_pwd test_grp test_platform test_sys test_faulthandler
test_ftplib test_urllib2_localnet test_httpservers test_xmlrpc test_curses test_syslog test_venv test_cmd_line
test_logging test_fnmatch test_shelve test_uuid test_locale test_pyrepl test_ssl test_multiprocessing_main_handling'''.split()
SHELL = {}
for name in sorted(os.listdir('rig/programs')):
    SHELL[name] = open('rig/programs/' + name).read()

def lane(kind, script, limit):
    if kind == 'native':
        return run(['sudo', 'timeout', '-k', '5', str(limit), 'unshare', '-p', '-f', '--kill-child', '--mount-proc=' + root + '/proc',
                    'chroot', root, '/bin/sh', '-c', ENV + script], limit)
    fake = free.get()
    try:
        return run(['timeout', '-k', '5', str(limit), ish, '-f', fake, '/bin/sh', '-c', ENV + script], limit)
    finally:
        free.put(fake)

def run(command, limit):
    start = time.time()
    done = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return done.returncode, done.stdout.decode(errors='replace'), time.time() - start

def results(text):
    out = {}
    for line in re.finditer(r'^(\w+) \(([\w.]+)(?: \[?[^)]*)?\)(?:\n.*?)?? \.\.\. (?:.*?)(ok|FAIL|ERROR|skipped.*|expected failure)$', text, re.M):
        out[line[2] if line[2].endswith(line[1]) else line[2] + '.' + line[1]] = line[3].split()[0]
    return out

def compare(name, script, limit, tests):
    lines = []
    status, got = {}, {}
    for kind in ('native', 'guest'):
        code, text, took = lane(kind, script, limit)
        open(f'{logs}/{name}.{kind}', 'w').write(text)
        status[kind], got[kind] = code, text
        lines.append(f'{kind} exit {code} in {took:.0f} s')
    head = f'== {name}: ' + ', '.join(lines)
    if not tests:
        return head + (' same' if status['native'] == status['guest'] and got['native'] == got['guest'] else ' DIFFERS')
    a, b = results(got['native']), results(got['guest'])
    bad = [f'   {t}: {a[t]} -> {b.get(t, "missing")}' for t in a if a[t] in ('ok', 'skipped') and b.get(t) != a[t]]
    return '\n'.join([f'{head}; {sum(v == "ok" for v in a.values())} ok natively, {len(bad)} differ'] + bad)

jobs = [(n, s, 600, False) for n, s in SHELL.items()]
only = os.environ.get('MODULES', '').split() or MODULES
jobs += [('py-' + m, f'cd /tmp && exec python3 -m test -u network -v --timeout 200 {m}', 900, True) for m in only if m != 'none']
with concurrent.futures.ThreadPoolExecutor(len(fakes)) as pool:
    for line in pool.map(lambda job: compare(*job), jobs):
        print(line, flush=True)
