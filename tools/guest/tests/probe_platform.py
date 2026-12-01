# Reports how the kernel under the job spool behaves for the facilities the
# daemon relies on: rename and link atomicity, flock, FIFOs, inotify, timers,
# signals, process groups and resource limits. Prints one JSON object per
# check and a summary. Run natively and inside the TermiOS guest; differences
# point at emulator gaps. Standard library only.
#
#   python3 -I probe_platform.py [WORK_DIR]

import errno
import fcntl
import json
import os
import select
import shutil
import signal
import sys
import tempfile
import time

results = []


def report(name, ok, detail, essential=False):
    rec = {"check": name, "ok": bool(ok), "essential": essential, "detail": detail}
    results.append(rec)
    print(json.dumps(rec, sort_keys=True), flush=True)


def guarded(fn):
    def run(work):
        try:
            fn(work)
        except Exception as e:  # report and continue
            report(fn.__name__[6:], False, "exception: %r" % (e,), essential=True)
    run.__name__ = fn.__name__
    return run


def child_exit(pid):
    _, st = os.waitpid(pid, 0)
    return os.WEXITSTATUS(st) if os.WIFEXITED(st) else -os.WTERMSIG(st)


@guarded
def check_rename_race(work):
    """Two processes rename the same 1000 files into two directories; every
    file must land in exactly one."""
    src, a, b = (os.path.join(work, d) for d in ("src", "a", "b"))
    for d in (src, a, b):
        os.mkdir(d)
    n = 1000
    for i in range(n):
        open(os.path.join(src, str(i)), "w").close()
    r, w = os.pipe()
    pids = []
    for dst in (a, b):
        pid = os.fork()
        if pid == 0:
            os.close(w)
            os.read(r, 1)
            for i in range(n):
                try:
                    os.rename(os.path.join(src, str(i)), os.path.join(dst, str(i)))
                except FileNotFoundError:
                    pass
            os._exit(0)
        pids.append(pid)
    os.close(r)
    os.write(w, b"go")
    os.close(w)
    for p in pids:
        child_exit(p)
    in_a, in_b = set(os.listdir(a)), set(os.listdir(b))
    ok = len(in_a) + len(in_b) == n and not (in_a & in_b) and not os.listdir(src)
    report("rename_race", ok, "a=%d b=%d both=%d left=%d" % (len(in_a), len(in_b), len(in_a & in_b),
                                                              len(os.listdir(src))), essential=True)


@guarded
def check_link_noclobber(work):
    x, y = os.path.join(work, "lx"), os.path.join(work, "ly")
    open(x, "w").close()
    open(y, "w").close()
    try:
        os.link(x, y)
        report("link_noclobber", False, "link over an existing name succeeded")
    except FileExistsError:
        os.link(x, y + "2")
        report("link_noclobber", os.path.samefile(x, y + "2"), "EEXIST on an existing name; new links work")
    except OSError as e:
        report("link_noclobber", False, "link failed: %s (submit falls back to rename)" % e)


@guarded
def check_flock(work):
    path = os.path.join(work, "lock")
    open(path, "w").close()
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        fd = os.open(path, os.O_RDWR)
        fcntl.flock(fd, fcntl.LOCK_EX)
        os.write(w, b"1")
        time.sleep(30)
        os._exit(0)
    os.read(r, 1)
    fd = os.open(path, os.O_RDWR)
    contended = "granted"
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        excl = False
    except OSError as e:
        contended = errno.errorcode.get(e.errno, str(e.errno))
        excl = True
    os.kill(pid, signal.SIGKILL)
    child_exit(pid)
    released = False
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            released = True
            break
        except OSError:
            time.sleep(0.05)
    fd2 = os.open(path, os.O_RDWR)
    try:
        fcntl.flock(fd2, fcntl.LOCK_EX | fcntl.LOCK_NB)
        same_proc = False
    except OSError:
        same_proc = True
    os.close(fd)
    os.close(fd2)
    report("flock", excl and released and same_proc and contended == errno.errorcode[errno.EWOULDBLOCK],
           "contended LOCK_NB fails with %s (Linux: EWOULDBLOCK, also named EAGAIN); released when the holder is killed: %s; "
           "two descriptors in one process exclude: %s" % (contended, released, same_proc), essential=True)


@guarded
def check_fifo(work):
    path = os.path.join(work, "fifo")
    os.mkfifo(path, 0o600)
    rfd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    wfd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
    quiet, _, _ = select.select([rfd], [], [], 0.2)
    pid = os.fork()
    if pid == 0:
        fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        os.write(fd, b"x")
        os.close(fd)
        os._exit(0)
    child_exit(pid)
    t0 = time.monotonic()
    ready, _, _ = select.select([rfd], [], [], 2.0)
    took = time.monotonic() - t0
    data = os.read(rfd, 10) if ready else b""
    after, _, _ = select.select([rfd], [], [], 0.2)
    os.close(wfd)
    try:
        os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        noreader = "opened"
    except OSError as e:
        noreader = errno.errorcode.get(e.errno, str(e.errno))
    os.close(rfd)
    try:
        os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        noreader = "opened without a reader"
    except OSError as e:
        noreader = errno.errorcode.get(e.errno, str(e.errno))
    ok = not quiet and bool(ready) and data == b"x" and not after
    report("fifo_wake", ok, "idle readable: %s; readable after a write: %s in %.3f s; readable again after the read: %s; "
           "writer open without reader: %s" % (bool(quiet), bool(ready), took, bool(after), noreader))


@guarded
def check_inotify(work):
    exe = shutil.which("inotifyd")
    argv = [exe] if exe else ([shutil.which("busybox"), "inotifyd"] if shutil.which("busybox") else None)
    if not argv:
        report("inotify", False, "no inotifyd")
        return
    d = os.path.join(work, "watched")
    os.mkdir(d)
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.dup2(w, 1)
        os.execv(argv[0], argv + ["-", d + ":nmyd"])
    os.close(w)
    time.sleep(0.5)
    open(os.path.join(d, "f"), "w").close()
    ready, _, _ = select.select([r], [], [], 2.0)
    data = os.read(r, 200) if ready else b""
    os.kill(pid, signal.SIGKILL)
    child_exit(pid)
    report("inotify", bool(data), "inotifyd event within 2 s: %r" % data.decode(errors="replace")[:80])


@guarded
def check_timers(work):
    worst = 0.0
    for t in (0.05, 0.2, 0.5, 1.0):
        m0 = time.monotonic()
        select.select([], [], [], t)
        worst = max(worst, time.monotonic() - m0 - t)
    early = False
    m0, w0 = time.monotonic(), time.time()
    time.sleep(0.3)
    dm, dw = time.monotonic() - m0, time.time() - w0
    early = dm < 0.29
    report("timers", worst < 0.5 and not early,
           "worst select lateness %.3f s; sleep 0.3 s took %.3f s monotonic, %.3f s wall" % (worst, dm, dw), essential=True)


@guarded
def check_wakeup_fd(work):
    r, w = os.pipe()
    os.set_blocking(r, False)
    os.set_blocking(w, False)
    old = signal.set_wakeup_fd(w)
    signal.signal(signal.SIGCHLD, lambda *a: None)
    pid = os.fork()
    if pid == 0:
        os._exit(7)
    ready, _, _ = select.select([r], [], [], 3.0)
    code = child_exit(pid)
    signal.set_wakeup_fd(old)
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    report("sigchld_wakeup", bool(ready) and code == 7, "select woke on SIGCHLD: %s; exit status %d" % (bool(ready), code),
           essential=True)


@guarded
def check_process_group(work):
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.setsid()
        gpid = os.fork()
        if gpid == 0:
            os.write(w, str(os.getpid()).encode() + b"\n")
            time.sleep(60)
            os._exit(0)
        time.sleep(60)
        os._exit(0)
    os.close(w)
    grandchild = int(os.read(r, 20).split()[0])
    sid_ok = os.getpgid(pid) == pid
    os.killpg(pid, signal.SIGTERM)
    code = child_exit(pid)
    deadline = time.monotonic() + 3
    gone = False
    while time.monotonic() < deadline:
        try:
            with open("/proc/%d/stat" % grandchild) as f:
                if f.read().rsplit(")", 1)[1].split()[0] == "Z":
                    gone = True
                    break
        except OSError:
            gone = True
            break
        try:
            os.kill(grandchild, 0)
        except ProcessLookupError:
            gone = True
            break
        time.sleep(0.05)
    report("process_group", sid_ok and code == -signal.SIGTERM and gone,
           "setsid group id: %s; leader killed by SIGTERM: %s; grandchild gone: %s" % (sid_ok, code == -signal.SIGTERM, gone),
           essential=True)


@guarded
def check_stop_cont(work):
    pid = os.fork()
    if pid == 0:
        time.sleep(1)
        os._exit(0)
    os.kill(pid, signal.SIGSTOP)
    _, st = os.waitpid(pid, os.WUNTRACED)
    stopped = os.WIFSTOPPED(st)
    time.sleep(1.5)
    os.kill(pid, signal.SIGCONT)
    code = child_exit(pid)
    report("stop_cont", stopped and code == 0, "WIFSTOPPED after SIGSTOP: %s; exit after SIGCONT: %d" % (stopped, code))


@guarded
def check_stop_freezes(work):
    """A process waiting in select, as the daemon does, is stopped for 3 s.
    It must not run meanwhile and must see the lateness itself."""
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        end = time.monotonic() + 8
        worst = 0.0
        last = time.monotonic()
        while time.monotonic() < end:
            m0 = time.monotonic()
            select.select([], [], [], 0.25)
            worst = max(worst, time.monotonic() - m0 - 0.25)
            now = time.monotonic()
            os.write(w, b"%.3f\n" % now)
            last = now
        os.write(w, b"late %.3f\n" % worst)
        os._exit(0)
    os.close(w)
    time.sleep(2)
    t_stop = time.monotonic()
    os.kill(pid, signal.SIGSTOP)
    time.sleep(3)
    os.kill(pid, signal.SIGCONT)
    t_cont = time.monotonic()
    data = b""
    while True:
        b = os.read(r, 65536)
        if not b:
            break
        data += b
    child_exit(pid)
    stamps = [float(x) for x in data.split() if not x.startswith(b"late") and x.replace(b".", b"").isdigit()]
    late = [float(l.split()[1]) for l in data.splitlines() if l.startswith(b"late")]
    during = [t for t in stamps if t_stop + 0.3 < t < t_cont - 0.3]
    gaps = [b - a for a, b in zip(stamps, stamps[1:])]
    seen = late[0] if late else -1
    report("stop_freezes", not during and max(gaps or [0]) >= 2.5 and seen >= 2.5,
           "ticks while stopped: %d; longest gap between ticks %.2f s; lateness seen by the process %.2f s" % (
               len(during), max(gaps or [0]), seen), essential=True)


@guarded
def check_stop_daemon_like(work):
    """As check_stop_freezes, but the stopped process looks like termios-jobd:
    a SIGCHLD handler, a wakeup fd in its select set, and a child in its own
    session that is stopped too (the job), stopped after the parent."""
    r, w = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(r)
        sr, sw = os.pipe()
        os.set_blocking(sr, False)
        os.set_blocking(sw, False)
        signal.set_wakeup_fd(sw)
        signal.signal(signal.SIGCHLD, lambda *a: None)
        job = os.fork()
        if job == 0:
            os.setsid()
            time.sleep(30)
            os._exit(0)
        os.write(w, b"job %d\n" % job)
        end = time.monotonic() + 9
        worst = 0.0
        while time.monotonic() < end:
            m0 = time.monotonic()
            ready, _, _ = select.select([sr], [], [], 1.0)
            if ready:
                try:
                    os.read(sr, 512)
                except BlockingIOError:
                    pass
            else:
                worst = max(worst, time.monotonic() - m0 - 1.0)
            os.write(w, b"%.3f\n" % time.monotonic())
        os.kill(job, signal.SIGKILL)
        os.write(w, b"late %.3f\n" % worst)
        os._exit(0)
    os.close(w)
    first = os.read(r, 64)
    job = int(first.split()[1])
    time.sleep(2)
    t_stop = time.monotonic()
    os.kill(pid, signal.SIGSTOP)
    os.killpg(job, signal.SIGSTOP)
    time.sleep(4)
    os.killpg(job, signal.SIGCONT)
    os.kill(pid, signal.SIGCONT)
    t_cont = time.monotonic()
    data = first
    while True:
        b = os.read(r, 65536)
        if not b:
            break
        data += b
    child_exit(pid)
    lines = data.splitlines()
    stamps = [float(l) for l in lines if l and l[:1].isdigit()]
    late = [float(l.split()[1]) for l in lines if l.startswith(b"late")]
    during = [t for t in stamps if t_stop + 0.5 < t < t_cont - 0.5]
    seen = late[0] if late else -1
    report("stop_daemon_like", not during and seen >= 2.5,
           "ticks while stopped: %d; lateness seen by the process %.2f s (stopped for 4 s)" % (len(during), seen),
           essential=True)


def limited(fn, res, value):
    import resource
    pid = os.fork()
    if pid == 0:
        try:
            resource.setrlimit(res, (value, resource.getrlimit(res)[1]))
            fn()
        except BaseException:
            os._exit(3)
        os._exit(0)
    return child_exit(pid)


@guarded
def check_rlimits(work):
    import resource
    path = os.path.join(work, "big")

    def write_big():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        with open(path, "wb") as f:
            f.write(b"x" * 8192)

    def many_files():
        fds = [os.open(os.devnull, os.O_RDONLY) for _ in range(40)]
        del fds

    def spin():
        end = time.monotonic() + 8
        while time.monotonic() < end:
            pass

    fsize = limited(write_big, resource.RLIMIT_FSIZE, 1024)
    nofile = limited(many_files, resource.RLIMIT_NOFILE, 16)
    t0 = time.monotonic()
    cpu = limited(spin, resource.RLIMIT_CPU, 1)
    took = time.monotonic() - t0
    size = os.path.getsize(path) if os.path.exists(path) else -1
    report("rlimits", fsize == 3 and nofile == 3 and cpu in (-signal.SIGXCPU, -signal.SIGKILL),
           "FSIZE enforced: %s (file %d bytes); NOFILE enforced: %s; CPU enforced: %s (status %d after %.1f s)" % (
               fsize == 3, size, nofile == 3, cpu in (-signal.SIGXCPU, -signal.SIGKILL), cpu, took))


@guarded
def check_proc_start_time(work):
    pid = os.fork()
    if pid == 0:
        time.sleep(5)
        os._exit(0)
    vals = []
    for _ in range(2):
        try:
            with open("/proc/%d/stat" % pid, "rb") as f:
                data = f.read()
            vals.append(int(data[data.rindex(b")") + 2:].split()[19]))
        except (OSError, ValueError, IndexError) as e:
            vals.append(repr(e))
        time.sleep(0.2)
    os.kill(pid, signal.SIGKILL)
    child_exit(pid)
    ok = isinstance(vals[0], int) and vals[0] == vals[1]
    report("proc_start_time", ok, "field 22 of /proc/PID/stat: %r (stable: %s)" % (vals, ok))


@guarded
def check_nofollow(work):
    t = os.path.join(work, "target")
    open(t, "w").close()
    link = os.path.join(work, "link")
    os.symlink(t, link)
    try:
        os.close(os.open(link, os.O_RDONLY | os.O_NOFOLLOW))
        report("o_nofollow", False, "a symbolic link was opened", essential=True)
    except OSError as e:
        report("o_nofollow", e.errno == errno.ELOOP, "open of a link with O_NOFOLLOW: %s" % errno.errorcode.get(e.errno),
               essential=True)


def main():
    args = [a for a in sys.argv[1:] if a != "--strict"]
    base = args[0] if args else None
    work = tempfile.mkdtemp(prefix="jobspool-probe-", dir=base)
    try:
        for fn in (check_rename_race, check_link_noclobber, check_flock, check_fifo, check_inotify, check_timers,
                   check_wakeup_fd, check_process_group, check_stop_cont, check_stop_freezes, check_stop_daemon_like, check_rlimits, check_proc_start_time,
                   check_nofollow):
            sub = os.path.join(work, fn.__name__)
            os.mkdir(sub)
            fn(sub)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    failed = [r["check"] for r in results if not r["ok"]]
    essential = [r["check"] for r in results if not r["ok"] and r["essential"]]
    print(json.dumps({"summary": True, "python": sys.version.split()[0], "platform": os.uname().release,
                      "failed": failed, "essential_failed": essential}, sort_keys=True))
    # A report, not a gate: the tests decide. --strict makes failures of
    # essential checks an error.
    return 1 if essential and "--strict" in sys.argv else 0


if __name__ == "__main__":
    sys.exit(main())
