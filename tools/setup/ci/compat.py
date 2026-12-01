#!/usr/bin/env python3
"""Run termios setup profiles and everyday-command checks under the emulator
and natively, and record the results as JSON.

  compat.py prepare --ish ISH --work DIR --repo REPO
      fetch the pinned Alpine minirootfs (app/GuestARM64.xcconfig), check its
      SHA-256, build WORK/fakefs with fakefsify and WORK/native as a chroot
      tree, apply the app's rootfs patch files and install termios-setup.
  compat.py run --ish ISH --work DIR --assets DIR --group NAME
      --profiles "base node" --checks "npm-ci-test,..." --out FILE
  compat.py merge OUT IN...

Run as root: the native side uses chroot inside private mount and PID
namespaces. Standard library only.
"""
import argparse
import glob
import hashlib
import json
import os
import platform
import plistlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
SETUP_DIR = os.path.dirname(HERE)
REPO_ROOT = os.path.dirname(os.path.dirname(SETUP_DIR))

GUEST_PATH = '/root/.local/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin'
EMULATOR_PATTERNS = re.compile(
    r'GUEST_FATAL|missing syscall|stub syscall|illegal instruction|FIXME|TODO:|SAFETY-VALVE|page fault|'
    r'HOST CRASH|Assertion failed|halt_system: timeout|unimplemented|NETDIAG|native_offload')
IGNORED_LINES = re.compile(r'^GUEST_SHUTDOWN|^init: failed to chmod /dev/shm')
STATUS_MARK = '__TS_STATUS:'


def log(*args):
    print('>>>', *args, flush=True)


# ------------------------------------------------------------------ helpers

def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def du_kib(path):
    out = subprocess.run(['du', '-sk', path], capture_output=True, text=True, check=True).stdout
    return int(out.split()[0])


def syscall_names():
    """aarch64 uses the generic syscall table."""
    names = {}
    for header in ('/usr/include/asm-generic/unistd.h', '/usr/include/aarch64-linux-gnu/asm/unistd.h'):
        try:
            text = open(header).read()
        except OSError:
            continue
        for name, num in re.findall(r'#define __NR(?:3264)?_(\w+)\s+(\d+)\b', text):
            names.setdefault(int(num), name)
    return names


SYSCALLS = syscall_names()


def describe_emulator_line(line):
    m = re.search(r'(missing|stub) syscall (\d+)', line)
    if m and int(m.group(2)) in SYSCALLS:
        return f'{line} ({SYSCALLS[int(m.group(2))]})'
    return line


def cpu_ticks(pid):
    try:
        fields = open(f'/proc/{pid}/stat').read().rsplit(')', 1)[1].split()
        return int(fields[11]) + int(fields[12])
    except (OSError, IndexError, ValueError):
        return None


def thread_states(pid):
    """Guest tasks run as host threads named comm-pid; report what each does."""
    states = {}
    for task in glob.glob(f'/proc/{pid}/task/*'):
        try:
            comm = open(f'{task}/comm').read().strip()
            state = open(f'{task}/stat').read().rsplit(')', 1)[1].split()[0]
            wchan = open(f'{task}/wchan').read().strip() or '-'
            sc = open(f'{task}/syscall').read().split()[0]
        except (OSError, IndexError):
            continue
        key = f'{comm} state={state} wchan={wchan} syscall={sc}'
        states[key] = states.get(key, 0) + 1
    return [f'{k} x{v}' if v > 1 else k for k, v in sorted(states.items())]


def session_processes(sid):
    procs = []
    for stat in glob.glob('/proc/[0-9]*/stat'):
        try:
            text = open(stat).read()
            comm = text[text.index('(') + 1:text.rindex(')')]
            fields = text.rsplit(')', 1)[1].split()
            if int(fields[3]) == sid:
                wchan = open(stat.replace('/stat', '/wchan')).read().strip() or '-'
                procs.append(f'{comm} state={fields[0]} wchan={wchan}')
        except (OSError, ValueError, IndexError):
            continue
    return sorted(procs)


def _drain(fd, sink):
    while True:
        try:
            block = os.read(fd, 65536)
        except OSError:
            break
        if not block:
            break
        sink.append(block)
    os.close(fd)


def execute(argv, env, timeout, inspect_threads, stdout_file=False):
    """Run argv in a new session; return a dict with timing, peak RSS of the
    direct child (and its reaped descendants), output and hang details.

    Output goes through pipes, as it would to the app's terminal; with
    stdout_file the command's stdout is a regular host file instead."""
    out_r, out_w = os.pipe()
    err_r, err_w = os.pipe()
    out_file = tempfile.TemporaryFile() if stdout_file else None
    start = time.monotonic()
    pid = os.fork()
    if pid == 0:
        try:
            os.setsid()
            devnull = os.open('/dev/null', os.O_RDONLY)
            os.dup2(devnull, 0)
            os.dup2(out_file.fileno() if out_file else out_w, 1)
            os.dup2(err_w, 2)
            os.execvpe(argv[0], argv, env)
        finally:
            os._exit(127)
    os.close(out_w)
    os.close(err_w)
    out_chunks, err_chunks = [], []
    readers = [threading.Thread(target=_drain, args=(out_r, out_chunks), daemon=True),
               threading.Thread(target=_drain, args=(err_r, err_chunks), daemon=True)]
    for t in readers:
        t.start()
    samples = []
    timed_out = False
    hang = None
    while True:
        wpid, status, rusage = os.wait4(pid, os.WNOHANG)
        if wpid == pid:
            break
        elapsed = time.monotonic() - start
        ticks = cpu_ticks(pid)
        if ticks is not None:
            samples.append((elapsed, ticks))
            samples = [x for x in samples if elapsed - x[0] <= 30]
        if elapsed > timeout:
            timed_out = True
            hz = os.sysconf('SC_CLK_TCK')
            busy = None
            if len(samples) >= 2 and samples[-1][0] > samples[0][0]:
                busy = (samples[-1][1] - samples[0][1]) / hz / (samples[-1][0] - samples[0][0])
            hang = {
                'cpu_cores_last_30s': None if busy is None else round(busy, 2),
                'threads': thread_states(pid) if inspect_threads else session_processes(pid),
            }
            try:
                os.killpg(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            _, status, rusage = os.wait4(pid, 0)
            break
        time.sleep(0.05)
    seconds = time.monotonic() - start
    # Kill anything the command left behind in its session.
    try:
        os.killpg(pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    for t in readers:
        t.join(10)
    out = b''.join(out_chunks)
    if out_file:
        out_file.seek(0)
        out = out_file.read() + out
    return {
        'seconds': round(seconds, 2),
        'rss_kib': rusage.ru_maxrss,
        'host_status': status,
        'timed_out': timed_out,
        'hang': hang,
        'stdout': out.decode('utf-8', 'replace'),
        'stderr': b''.join(err_chunks).decode('utf-8', 'replace'),
    }


def classify(res, slow_s):
    """Turn raw output into works / slow / fails / timeout / hang."""
    out_lines = res['stdout'].splitlines()
    status_code = None
    kept = []
    for line in out_lines:
        if line.startswith(STATUS_MARK):
            try:
                status_code = int(line[len(STATUS_MARK):])
            except ValueError:
                pass
        else:
            kept.append(line)
    emulator = {}
    errors = []
    for line in res['stderr'].splitlines():
        line = line.rstrip()
        if not line or IGNORED_LINES.search(line):
            continue
        if EMULATOR_PATTERNS.search(line):
            key = re.sub(r'\b(pid=|fd=|^)\d+\b', r'\1N', line)
            key = describe_emulator_line(re.sub(r'comm=[^ ]+( [^ =]+)*? fd=', 'comm=* fd=', key)
                                         if key.startswith('NETDIAG') else key)
            emulator[key] = emulator.get(key, 0) + 1
        else:
            errors.append(line)
    result = {
        'seconds': res['seconds'],
        'rss_kib': res['rss_kib'],
        'exit': status_code,
        'output': '\n'.join(l for l in kept if l.strip())[-1500:],
        'stderr_tail': '\n'.join(errors[-15:])[-1500:],
        'emulator': [f'{k} (x{v})' if v > 1 else k for k, v in sorted(emulator.items(), key=lambda kv: -kv[1])][:20],
    }
    if res['timed_out']:
        busy = (res['hang'] or {}).get('cpu_cores_last_30s')
        result['status'] = 'timeout' if busy is None or busy >= 0.2 else 'hang'
        result['hang'] = res['hang']
    elif status_code == 0:
        result['status'] = 'slow' if res['seconds'] > slow_s else 'works'
    else:
        result['status'] = 'fails'
        if status_code is None:
            result['error'] = 'no exit status (the emulator or the shell stopped early)'
    if result['status'] in ('fails', 'timeout', 'hang') and 'error' not in result:
        tail = [l for l in (errors or kept) if l.strip()]
        # The last line that names a problem, then the final lines.
        named = [l for l in tail if re.search(r'error|fail|denied|not found|cannot|unable|illegal|fault|'
                                              r'killed|abort|panic|unsupported|invalid', l, re.I)]
        pick = named[-2:] + [l for l in tail[-3:] if l not in named[-2:]]
        result['error'] = '\n'.join(pick)[-800:]
    return result


# ------------------------------------------------------------------ sides

class Side:
    def __init__(self, name):
        self.name = name

    def script(self, cmd, env):
        exports = ' '.join(f'{k}={shlex.quote(v)}' for k, v in sorted(env.items()))
        return (f'export HOME=/root USER=root LOGNAME=root PATH={GUEST_PATH} LANG=C.UTF-8 '
                f'TERM=xterm-256color CI=1 CHECK_SIDE={self.name} ASSETS=/mnt/assets {exports}; '
                f'cd /root; {{ {cmd}\n}}; printf "\\n{STATUS_MARK}%s\\n" "$?"')


class Guest(Side):
    def __init__(self, ish, fakefs):
        super().__init__('guest')
        self.ish = ish
        self.fakefs = fakefs

    def run(self, cmd, timeout, env=None, stdout_file=False):
        argv = [self.ish, '-f', self.fakefs, '/bin/sh', '-c', self.script(cmd, env or {})]
        host_env = {'PATH': os.environ.get('PATH', '/usr/bin:/bin'), 'TERM': 'xterm-256color'}
        return execute(argv, host_env, timeout, inspect_threads=True, stdout_file=stdout_file)

    def root(self):
        return self.fakefs


class Native(Side):
    def __init__(self, root):
        super().__init__('native')
        self.rootdir = root

    def run(self, cmd, timeout, env=None, stdout_file=False):
        r = shlex.quote(self.rootdir)
        inner = (f'mount --rbind /dev {r}/dev && mount -t proc proc {r}/proc && '
                 f'mount -t sysfs sys {r}/sys 2>/dev/null; '
                 f'exec chroot {r} /usr/bin/env -i /bin/sh -c {shlex.quote(self.script(cmd, env or {}))}')
        argv = ['unshare', '--mount', '--pid', '--fork', '--propagation', 'private', '/bin/sh', '-c', inner]
        return execute(argv, {'PATH': '/usr/sbin:/usr/bin:/sbin:/bin'}, timeout, inspect_threads=False,
                       stdout_file=stdout_file)

    def root(self):
        return self.rootdir


def restore(snapshot, target):
    if os.path.exists(target):
        shutil.rmtree(target)
    subprocess.run(['cp', '-a', snapshot, target], check=True)


# ------------------------------------------------------------------ prepare

def read_pin(xcconfig):
    text = open(xcconfig).read()
    url = re.search(r'^ROOTFS_URL = (\S+)', text, re.M).group(1)
    sha = re.search(r'^ROOTFS_SHA256 = ([0-9a-f]{64})', text, re.M).group(1)
    return 'https://' + url, sha


def push_tree(side, src, dest):
    """Copy a host directory into the guest or the chroot at dest."""
    if isinstance(side, Native):
        target = os.path.join(side.rootdir, dest.lstrip('/'))
        if os.path.exists(target):
            shutil.rmtree(target)
        subprocess.run(['cp', '-a', src, target], check=True)
        return
    tar = subprocess.Popen(['tar', '-C', src, '--owner=0', '--group=0', '--numeric-owner', '-cf', '-', '.'],
                           stdout=subprocess.PIPE)
    script = f'rm -rf {shlex.quote(dest)} && mkdir -p {shlex.quote(dest)} && tar -xf - -C {shlex.quote(dest)}'
    ish = subprocess.run([side.ish, '-f', side.fakefs, '/bin/sh', '-c', script], stdin=tar.stdout,
                         env={'PATH': os.environ.get('PATH', '/usr/bin:/bin')})
    tar.wait()
    if ish.returncode != 0 or tar.returncode != 0:
        raise SystemExit(f'copying {src} into the guest failed')


def cmd_prepare(args):
    work = os.path.abspath(args.work)
    os.makedirs(work, exist_ok=True)
    url, sha = read_pin(os.path.join(REPO_ROOT, 'app', 'GuestARM64.xcconfig'))
    archive = os.path.join(work, os.path.basename(url))
    if not os.path.exists(archive) or sha256(archive) != sha:
        log('download', url)
        with urllib.request.urlopen(url, timeout=120) as resp, open(archive + '.part', 'wb') as f:
            shutil.copyfileobj(resp, f)
        os.replace(archive + '.part', archive)
    got = sha256(archive)
    if got != sha:
        raise SystemExit(f'minirootfs SHA-256 mismatch: expected {sha}, got {got}')
    log('minirootfs SHA-256 verified', sha)

    fakefs = os.path.join(work, 'fakefs')
    native = os.path.join(work, 'native')
    for path in (fakefs, native):
        if os.path.exists(path):
            shutil.rmtree(path)
    fakefsify = os.path.join(os.path.dirname(args.ish), 'tools', 'fakefsify')
    subprocess.run([fakefsify, archive, fakefs], check=True)
    os.makedirs(native)
    subprocess.run(['tar', '--numeric-owner', '-xpzf', archive, '-C', native], check=True)

    # Apply the app's guest overlay the way FsApplyOverlay does: each
    # manifest entry copied to its destination with its mode. It includes
    # termios-setup itself, so both sides run the copy a new phone gets.
    bundle = os.path.join(REPO_ROOT, 'app', 'RootfsPatch.bundle')
    manifest = plistlib.load(open(os.path.join(bundle, 'manifest.plist'), 'rb'))
    stage = tempfile.mkdtemp()
    tree = os.path.join(stage, 'overlay')
    for e in manifest['files']:
        dst = os.path.join(tree, e['dst'].lstrip('/'))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(bundle, e['src']), dst)
        os.chmod(dst, e.get('mode', 0o644))
    meta_overlay = {'overlay_version': manifest.get('version'), 'overlay_files': len(manifest['files'])}
    guest, nat = Guest(args.ish, fakefs), Native(native)
    for side in (guest, nat):
        push_tree(side, tree, '/tmp/rootfs-overlay')
        res = side.run('cp -a /tmp/rootfs-overlay/. / && rm -rf /tmp/rootfs-overlay && '
                       'mkdir -p /mnt/assets /root/w && termios-setup --version', 300)
        print(res['stdout'], res['stderr'], sep='\n')
        if STATUS_MARK + '0' not in res['stdout']:
            raise SystemExit(f'applying the overlay on the {side.name} side failed')
    shutil.rmtree(stage)
    meta = {'minirootfs_url': url, 'minirootfs_sha256': sha,
            'alpine_release': open(os.path.join(native, 'etc', 'alpine-release')).read().strip(),
            'fakefs_kib': du_kib(fakefs), **meta_overlay}
    json.dump(meta, open(os.path.join(work, 'prepare.json'), 'w'), indent=2)
    log('prepared', json.dumps(meta))


# ------------------------------------------------------------------ run

def load_checks():
    out = subprocess.run(['sh', os.path.join(HERE, 'checks.sh'), 'list'], capture_output=True, text=True, check=True)
    checks = {}
    for line in out.stdout.splitlines():
        cid, profile, timeout, slow, title = line.split('|', 4)
        checks[cid] = {'id': cid, 'profile': profile, 'timeout': int(timeout), 'slow': int(slow), 'title': title}
    return checks


def package_list(side):
    res = side.run('apk info -v 2>/dev/null | sort', 300)
    return sorted(l for l in res['stdout'].splitlines() if l and not l.startswith(STATUS_MARK))


def cmd_run(args):
    work = os.path.abspath(args.work)
    prep = json.load(open(os.path.join(work, 'prepare.json')))
    answers = dict(a.split('=', 1) for a in args.answer)
    profiles = args.profiles.split()
    if not profiles or profiles[0] != 'base':
        profiles.insert(0, 'base')
    all_checks = load_checks()
    wanted = [c for c in args.checks.replace(',', ' ').split() if c]
    unknown = [c for c in wanted if c not in all_checks]
    if unknown:
        raise SystemExit(f'unknown checks: {unknown}')
    sides = []
    if 'guest' in args.sides.split(','):
        sides.append(Guest(os.path.abspath(args.ish), os.path.join(work, 'fakefs')))
    if 'native' in args.sides.split(','):
        sides.append(Native(os.path.join(work, 'native')))

    result = {
        'group': args.group,
        'meta': {
            **prep,
            'commit': os.environ.get('GITHUB_SHA') or subprocess.run(
                ['git', '-C', REPO_ROOT, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip(),
            'date': time.strftime('%Y-%m-%d %H:%M UTC', time.gmtime()),
            'host': platform.platform(),
            'cpu': next((l.split(':', 1)[1].strip() for l in subprocess.run(
                ['lscpu'], capture_output=True, text=True).stdout.splitlines() if l.startswith('Model name')), ''),
            'cpus': os.cpu_count(),
            'mem_mib': int(open('/proc/meminfo').read().split()[1]) // 1024,
            'ish_sha256': sha256(args.ish) if os.path.exists(args.ish) else '',
            'run_url': os.environ.get('RUN_URL', ''),
            'emulator_ref': os.environ.get('EMULATOR_REF', ''),
            'emulator_commit': os.environ.get('EMULATOR_COMMIT', ''),
        },
        'rows': [],
        'packages': {},
    }
    out_path = os.path.abspath(args.out)

    def save():
        with open(out_path + '.part', 'w') as f:
            json.dump(result, f, indent=1)
        os.replace(out_path + '.part', out_path)

    def record(row):
        result['rows'].append(row)
        g = row.get('guest', {})
        n = row.get('native', {})
        log(f"{row['id']}: guest {g.get('status')} {g.get('seconds')}s"
            + (f" / native {n.get('status')} {n.get('seconds')}s" if n else '')
            + (f" | {g.get('error', '')[:200]}" if g.get('status') not in ('works', 'slow') else ''))
        save()

    def install_and_checks(profile, snapshot_ready):
        row_i = {'id': f'install:{profile}', 'kind': 'install', 'profile': profile,
                 'title': f'termios setup apply {profile} --yes', 'slow': args.install_slow}
        row_t = {'id': f'test:{profile}', 'kind': 'test', 'profile': profile,
                 'title': f'termios setup test {profile}', 'slow': 300}
        check_rows = {cid: {'id': cid, 'kind': 'check', 'profile': profile, 'title': all_checks[cid]['title'],
                            'slow': all_checks[cid]['slow']}
                      for cid in wanted if all_checks[cid]['profile'] == profile}
        for side in sides:
            if snapshot_ready:
                restore(side.root() + '.base', side.root())
            before_pk = package_list(side) if side is sides[0] else None
            size_before = du_kib(side.root())
            cmd = 'termios-setup base --yes' if profile == 'base' else f'termios-setup apply {profile} --yes'
            res = side.run(cmd, args.install_timeout, answers)
            row_i[side.name] = classify(res, args.install_slow)
            if side is sides[0]:
                row_i['size_kib'] = du_kib(side.root()) - size_before
                after_pk = package_list(side)
                row_i['packages_added'] = sorted(set(after_pk) - set(before_pk))
                result['packages'][profile] = row_i['packages_added']
            installed = row_i[side.name]['status'] in ('works', 'slow')
            if installed:
                res = side.run(f'termios-setup test {profile}', 900, answers)
                row_t[side.name] = classify(res, 300)
            else:
                row_t[side.name] = {'status': 'skipped', 'error': 'install failed'}
            if profile == 'base' and side is sides[0]:
                result['meta']['base_size_kib'] = du_kib(side.root())
            if profile == 'base' and not snapshot_ready:
                # Copy the inputs in, then keep this state as the base for
                # every other profile.
                push_tree(side, args.assets, '/mnt/assets')
                if os.path.exists(side.root() + '.base'):
                    shutil.rmtree(side.root() + '.base')
                subprocess.run(['cp', '-a', side.root(), side.root() + '.base'], check=True)
            for cid, row in check_rows.items():
                c = all_checks[cid]
                if not installed:
                    row[side.name] = {'status': 'skipped', 'error': 'install failed'}
                    continue
                prep_res = side.run(f'sh /mnt/assets/checks.sh prepare {cid}', 1800, answers)
                if STATUS_MARK + '0' not in prep_res['stdout']:
                    p = classify(prep_res, 1e9)
                    row[side.name] = {'status': 'skipped', 'error': 'prepare failed: ' + p.get('error', '')}
                    continue
                # cli-stdout-file gives the command a regular host file as
                # stdout instead of a pipe.
                res = side.run(f'sh /mnt/assets/checks.sh run {cid}', c['timeout'], answers,
                               stdout_file=(cid == 'cli-stdout-file'))
                row[side.name] = classify(res, c['slow'])
        record(row_i)
        record(row_t)
        for row in check_rows.values():
            record(row)

    for i, profile in enumerate(profiles):
        install_and_checks(profile, snapshot_ready=(i > 0))
    save()
    log('wrote', out_path)


def cmd_merge(args):
    merged = {'groups': [], 'meta': None, 'rows': [], 'packages': {}}
    for path in args.inputs:
        data = json.load(open(path))
        merged['groups'].append(data['group'])
        merged['meta'] = merged['meta'] or data['meta']
        seen = {r['id'] for r in merged['rows']}
        for row in data['rows']:
            if row['id'] in seen:
                # base is installed in every group; keep the first result,
                # which the workflow takes from a group with default answers.
                continue
            row['group'] = data['group']
            merged['rows'].append(row)
        for k, v in data.get('packages', {}).items():
            merged['packages'].setdefault(k, v)
    json.dump(merged, open(args.out, 'w'), indent=1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('prepare')
    p.add_argument('--ish', required=True)
    p.add_argument('--work', required=True)
    p.set_defaults(func=cmd_prepare)
    r = sub.add_parser('run')
    r.add_argument('--ish', required=True)
    r.add_argument('--work', required=True)
    r.add_argument('--assets', required=True)
    r.add_argument('--group', required=True)
    r.add_argument('--profiles', required=True)
    r.add_argument('--checks', default='')
    r.add_argument('--answer', action='append', default=[], help='TERMIOS_SETUP_X=value')
    r.add_argument('--install-timeout', type=int, default=2400)
    r.add_argument('--install-slow', type=int, default=900)
    r.add_argument('--sides', default='guest,native', help='guest, native or both (comma-separated)')
    r.add_argument('--out', required=True)
    r.set_defaults(func=cmd_run)
    m = sub.add_parser('merge')
    m.add_argument('out')
    m.add_argument('inputs', nargs='+')
    m.set_defaults(func=cmd_merge)
    args = ap.parse_args()
    args.func(args)


if __name__ == '__main__':
    main()
