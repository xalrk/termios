# Tests of termios service, run with /bin/sh (dash on Ubuntu, BusyBox ash in
# the Termios guest).

import os
import subprocess
import time
import unittest

from helpers import SERVICE, SpoolTest, read_text, scaled

# A single path; CI points it at an "ash" link to BusyBox for a second run.
SH = os.environ.get("JOBSPOOL_TEST_SH", "/bin/sh")


def gone(pid):
    """The process has exited: no /proc entry, or a zombie. Under the guest,
    reading the stat file of a process that just exited fails with ESRCH."""
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[0] == "Z"
    except OSError:
        return True


class Service(SpoolTest):
    def setUp(self):
        SpoolTest.setUp(self)
        self.env["TERMIOS_SERVICE_SHELL"] = SH

    def svc(self, *args, expect=0):
        p = subprocess.run([SH, SERVICE] + list(args), env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=scaled(120))
        if expect is not None and p.returncode != expect:
            self.fail("termios service %s exited %d, expected %d\n%s%s" % (
                " ".join(args), p.returncode, expect, p.stdout.decode(), p.stderr.decode()))
        return p.stdout.decode()

    def sdir(self, name):
        return os.path.join(self.dir, "services", name)

    def pid_of(self, name, what="supervisor"):
        try:
            with open(os.path.join(self.sdir(name), what + ".pid")) as f:
                return int(f.read())
        except (OSError, ValueError):
            return None

    def tearDown(self):
        base = os.path.join(self.dir, "services")
        if os.path.isdir(base):
            for name in os.listdir(base):
                self.svc("stop", name, expect=None)
        SpoolTest.tearDown(self)

    def test_start_stop_status_idempotent(self):
        marker = os.path.join(self.dir, "term")
        self.svc("add", "echoer", "--env", "GREETING=hi there", "--stop-timeout", "5", "--", "sh", "-c",
                 'trap "echo stopping; touch %s; exit 0" TERM; echo "$GREETING"; while :; do sleep 1; done' % marker)
        self.svc("status", "echoer", expect=3)
        self.assertIn("started", self.svc("start", "echoer"))
        first = self.pid_of("echoer")
        self.assertIn("is running", self.svc("start", "echoer"))
        self.assertEqual(self.pid_of("echoer"), first)
        self.wait_until(lambda: "hi there" in self.svc("logs", "echoer"), scaled(10), "no output")
        self.assertIn("running", self.svc("status", "echoer"))
        self.svc("stop", "echoer")
        self.assertTrue(os.path.exists(marker), "the service did not get SIGTERM")
        self.svc("status", "echoer", expect=3)
        self.assertIn("not running", self.svc("stop", "echoer"))

    def test_restart_on_failure_with_backoff(self):
        count = os.path.join(self.dir, "count")
        self.svc("add", "flaky", "--backoff-min", "1", "--backoff-max", "2", "--", "sh", "-c",
                 "date +%%s >> %s; exit 1" % count)
        self.svc("start", "flaky")
        time.sleep(scaled(1) + 6)
        self.svc("stop", "flaky")
        with open(count) as f:
            times = [int(x) for x in f.read().split()]
        self.assertGreaterEqual(len(times), 3)
        gaps = [b - a for a, b in zip(times, times[1:])]
        self.assertGreaterEqual(min(gaps), 1, "restarted without waiting")
        self.assertGreaterEqual(max(gaps), 2, "the wait did not grow")

    def test_on_failure_stops_after_success(self):
        self.svc("add", "oneshot", "--", "true")
        self.svc("start", "oneshot", expect=None)
        self.wait_until(lambda: "exited with status 0" in self.svc("logs", "oneshot"), scaled(10), "did not run")
        self.wait_until(lambda: self.svc("status", "oneshot", expect=None).find("stopped") >= 0, scaled(10),
                        "supervisor kept running")

    def test_log_of_a_running_service_is_kept_small(self):
        self.env["TERMIOS_SERVICE_LOG_CHECK"] = "1"
        self.svc("add", "chatty", "--log-max", "4096", "--", "sh", "-c",
                 'i=0; while :; do i=$((i + 1)); echo "line $i of a service that keeps writing"; sleep 0.01; done')
        self.svc("start", "chatty")
        log = os.path.join(self.sdir("chatty"), "log")
        self.wait_until(lambda: os.path.exists(log + ".1"), scaled(30), "the log was not rotated while running")
        child = self.pid_of("chatty", "child")
        deadline = time.monotonic() + scaled(4)
        while time.monotonic() < deadline:
            # The check runs every second; the program writes about 4 KiB in that time.
            self.assertLess(os.path.getsize(log), 4096 * 4)
            time.sleep(0.2)
        self.assertEqual(self.pid_of("chatty", "child"), child, "the program was restarted")
        # The log is empty for a moment each time it is cut.
        self.wait_until(lambda: "of a service that keeps writing" in read_text(log), scaled(10),
                        "nothing was written to the log after it was cut")
        self.svc("stop", "chatty")

    def test_restart_always(self):
        count = os.path.join(self.dir, "count")
        self.svc("add", "always", "--restart", "always", "--backoff-min", "1", "--", "sh", "-c",
                 "echo x >> %s; exit 0" % count)
        self.svc("start", "always")
        self.wait_until(lambda: os.path.exists(count) and len(read_text(count).split()) >= 2, scaled(15),
                        "not restarted after a clean exit")
        self.svc("stop", "always")

    def test_stale_pid_file_is_ignored(self):
        self.svc("add", "sleeper", "--", "sleep", "300")
        os.makedirs(self.sdir("sleeper"), exist_ok=True)
        with open(os.path.join(self.sdir("sleeper"), "supervisor.pid"), "w") as f:
            f.write("%d\n" % os.getpid())
        self.svc("status", "sleeper", expect=3)
        self.assertIn("started", self.svc("start", "sleeper"))
        self.assertNotEqual(self.pid_of("sleeper"), os.getpid())
        self.svc("stop", "sleeper")

    def test_stubborn_service_is_killed(self):
        self.svc("add", "stubborn", "--stop-timeout", "1", "--", "sh", "-c", 'trap "" TERM; while :; do sleep 1; done')
        self.svc("start", "stubborn")
        self.wait_until(lambda: self.pid_of("stubborn", "child"), scaled(10), "no child")
        child = self.pid_of("stubborn", "child")
        self.svc("stop", "stubborn")
        self.wait_until(lambda: not os.path.exists("/proc/%d" % child) or
                        open("/proc/%d/stat" % child).read().rsplit(")", 1)[1].split()[0] == "Z",
                        scaled(10), "child survived")

    def test_enable_autostart_and_hook(self):
        profile = os.path.join(self.dir, "profile")
        with open(profile, "w") as f:
            f.write("export EDITOR=vi\n")
        self.svc("add", "daemon", "--", "sleep", "300")
        self.svc("add", "manual", "--", "sleep", "300")
        self.svc("enable", "daemon")
        self.svc("enable", "daemon")
        with open(profile) as f:
            text = f.read()
        self.assertEqual(text.count("termios-service autostart"), 1)
        self.assertTrue(text.startswith("export EDITOR=vi\n"))
        self.svc("autostart")
        first = self.pid_of("daemon")
        self.svc("autostart")
        self.assertEqual(self.pid_of("daemon"), first)
        self.svc("status", "manual", expect=3)
        self.assertIn("daemon: running", self.svc("list"))
        self.svc("hook", "remove")
        self.svc("hook", "status", expect=3)
        with open(profile) as f:
            self.assertEqual(f.read(), "export EDITOR=vi\n")

    def test_enable_adds_the_boot_line_until_the_last_is_disabled(self):
        inittab = os.path.join(self.dir, "inittab")
        with open(inittab, "w") as f:
            f.write("::sysinit:/sbin/openrc sysinit\n::wait:/sbin/openrc default\n")
        self.svc("add", "first", "--", "sleep", "300")
        self.svc("add", "second", "--", "sleep", "300")
        self.assertIn("when Linux starts", self.svc("enable", "first"))
        self.svc("enable", "first")
        self.svc("enable", "second")
        lines = read_text(inittab).splitlines()
        boot = [l for l in lines if l.startswith("::once:")]
        self.assertEqual(len(boot), 1, lines)
        self.assertEqual(boot[0], "::once:%s _boot %s %s" % (SERVICE, os.path.join(self.dir, "services"), self.dir))
        self.assertIn("started when Linux starts", self.svc("hook", "status"))
        self.svc("disable", "first")
        self.assertIn(boot[0], read_text(inittab).splitlines())
        # What init runs at the next start: HOME=/ and nothing else set.
        env = {"PATH": self.env["PATH"], "HOME": "/", "TERMIOS_SERVICE_SHELL": SH}
        args = boot[0][len("::once:"):].split()
        p = subprocess.run([SH] + args, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=scaled(120))
        self.assertEqual(p.returncode, 0, p.stdout)
        self.wait_until(lambda: self.pid_of("second") is not None, scaled(30), "the boot line did not start second")
        self.svc("status", "second")
        self.svc("status", "first", expect=3)
        self.svc("disable", "second")
        self.assertEqual(read_text(inittab), "::sysinit:/sbin/openrc sysinit\n::wait:/sbin/openrc default\n")
        self.assertIn("not started when Linux starts", self.svc("hook", "status", expect=None))

    def boot(self, extra=None):
        line = [l for l in read_text(os.path.join(self.dir, "inittab")).splitlines() if l.startswith("::once:")][0]
        # What BusyBox init passes: HOME=/ and its own PATH, without TZ.
        env = {"PATH": "/sbin:/usr/sbin:/bin:/usr/bin", "HOME": "/", "TERMIOS_SERVICE_SHELL": SH,
               "TERMIOS_SESSION_DIR": os.path.join(self.dir, "sessions")}
        env.update(extra or {})
        p = subprocess.run([SH] + line[len("::once:"):].split(), env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=scaled(120))
        self.assertEqual(p.returncode, 0, p.stdout)

    def test_boot_start_gets_the_session_zone_and_path(self):
        self.svc("add", "clock", "--", "sh", "-c", 'echo "zone=$TZ path=$PATH"; exec sleep 300')
        self.env["TZ"] = "Europe/Berlin"
        self.svc("enable", "clock")
        del self.env["TZ"]
        self.boot()
        self.wait_until(lambda: "zone=" in self.svc("logs", "clock"), scaled(30), "the boot line did not start it")
        log = self.svc("logs", "clock")
        self.assertIn("zone=Europe/Berlin ", log)
        self.assertIn("/usr/local/bin", log.split("path=", 1)[1].split()[0])
        self.svc("stop", "clock")
        # A session of the current launch has a newer zone: it wins.
        os.mkdir(os.path.join(self.dir, "sessions"))
        with open(os.path.join(self.dir, "sessions", "session-4242"), "w") as f:
            f.write("TZ=Asia/Tokyo\nTERM_PROGRAM_VERSION=1.0\n")
        self.boot()
        self.wait_until(lambda: "zone=Asia/Tokyo " in self.svc("logs", "clock"), scaled(30), "session zone not used")
        self.assertEqual(read_text(os.path.join(self.dir, "services", ".tz")), "Asia/Tokyo\n")

    def test_boot_start_ignores_stale_or_path_zones(self):
        self.svc("add", "clock", "--", "sh", "-c", 'echo "zone=$TZ"; exec sleep 300')
        self.env["TZ"] = "Europe/Berlin"
        self.svc("enable", "clock")
        del self.env["TZ"]
        sessions = os.path.join(self.dir, "sessions")
        os.mkdir(sessions)
        # A path to a zone file is not a zone, with or without a ':' first.
        with open(os.path.join(sessions, "session-0"), "w") as f:
            f.write("TZ=:/tmp/zone\n")
        with open(os.path.join(sessions, "session-1"), "w") as f:
            f.write("TZ=/tmp/zone\n")
        # A file older than the launch was left by an earlier one.
        with open(os.path.join(sessions, "session-2"), "w") as f:
            f.write("TZ=Asia/Tokyo\n")
        os.utime(os.path.join(sessions, "session-2"), (1000000000, 1000000000))
        launch = os.path.join(self.dir, "launch-now")
        with open(launch, "w") as f:
            f.write("L\n")
        self.boot({"TERMIOS_SERVICE_LAUNCH": launch})
        self.wait_until(lambda: "zone=" in self.svc("logs", "clock"), scaled(30), "the boot line did not start it")
        self.assertIn("zone=Europe/Berlin", self.svc("logs", "clock"))
        self.assertEqual(read_text(os.path.join(self.dir, "services", ".tz")), "Europe/Berlin\n")

    def test_inittab_edits_keep_the_file(self):
        inittab = os.path.join(self.dir, "inittab")
        self.svc("add", "daemon", "--", "sleep", "300")
        # A last line without a newline stays a line of its own.
        with open(inittab, "w") as f:
            f.write("::sysinit:/sbin/openrc sysinit")
        lock = inittab + ".termios-lock"
        os.mkdir(lock)
        os.utime(lock, (1000000000, 1000000000))
        self.assertIn("when Linux starts", self.svc("enable", "daemon"))
        lines = read_text(inittab).splitlines()
        self.assertEqual(lines[0], "::sysinit:/sbin/openrc sysinit")
        self.assertEqual(len([l for l in lines if l.startswith("::once:")]), 1)
        self.assertFalse(os.path.exists(lock), "a stale lock was not broken")
        self.svc("disable", "daemon")
        self.assertEqual(read_text(inittab), "::sysinit:/sbin/openrc sysinit\n")
        if os.geteuid() != 0:
            # A copy that fails leaves the file as it was.
            os.chmod(inittab, 0)
            self.assertIn("not writable", self.svc("enable", "daemon"))
            os.chmod(inittab, 0o644)
            self.assertEqual(read_text(inittab), "::sysinit:/sbin/openrc sysinit\n")

    def lock_held_by(self, pid, launch=""):
        lock = os.path.join(self.dir, "inittab.termios-lock")
        os.mkdir(lock)
        with open(os.path.join(lock, "pid"), "w") as f:
            f.write("%d %s\n" % (pid, launch))
        return lock

    def boot_lines(self):
        path = os.path.join(self.dir, "inittab")
        text = read_text(path) if os.path.exists(path) else ""
        return [l for l in text.splitlines() if l.startswith("::once:")]

    def test_inittab_lock_of_an_exited_editor_is_broken_at_once(self):
        self.svc("add", "daemon", "--", "sleep", "300")
        gone = subprocess.Popen(["true"])
        gone.wait()
        lock = self.lock_held_by(gone.pid)
        began = time.monotonic()
        self.assertIn("when Linux starts", self.svc("enable", "daemon"))
        self.assertLess(time.monotonic() - began, scaled(10), "waited for a lock whose editor is gone")
        self.assertFalse(os.path.exists(lock))
        self.assertEqual(len(self.boot_lines()), 1)

    def test_inittab_lock_dated_in_the_future_is_broken(self):
        self.svc("add", "daemon", "--", "sleep", "300")
        lock = os.path.join(self.dir, "inittab.termios-lock")
        os.mkdir(lock)
        os.utime(lock, (4000000000, 4000000000))
        self.assertIn("when Linux starts", self.svc("enable", "daemon"))
        self.assertFalse(os.path.exists(lock))

    def test_inittab_lock_of_a_live_editor_is_kept(self):
        self.svc("add", "daemon", "--", "sleep", "300")
        holder = subprocess.Popen(["sh", "-c", "while :; do sleep 1; done", "termios-service"])
        try:
            lock = self.lock_held_by(holder.pid)
            out = self.svc("enable", "daemon")
            self.assertIn("another edit", out)
            self.assertTrue(os.path.isdir(lock))
            self.assertEqual(self.boot_lines(), [])
            # The same process ID in an earlier app launch is another process.
            with open(self.launch_file, "w") as f:
                f.write("B\n")
            with open(os.path.join(lock, "pid"), "w") as f:
                f.write("%d A\n" % holder.pid)
            self.assertIn("when Linux starts", self.svc("enable", "daemon"))
            self.assertFalse(os.path.exists(lock))
        finally:
            holder.kill()
            holder.wait()

    def test_stale_inittab_lock_that_cannot_be_removed_ends_the_wait(self):
        if os.geteuid() == 0:
            self.skipTest("root can remove any lock")
        self.svc("add", "daemon", "--", "sleep", "300")
        gone = subprocess.Popen(["true"])
        gone.wait()
        lock = self.lock_held_by(gone.pid)
        stuck = os.path.join(lock, "stuck")
        os.mkdir(stuck)
        open(os.path.join(stuck, "file"), "w").close()
        os.chmod(stuck, 0o555)
        try:
            began = time.monotonic()
            cpu = os.times()
            out = self.svc("enable", "daemon")
            used = os.times()
            self.assertIn("another edit", out)
            self.assertLess(time.monotonic() - began, scaled(60))
            # Waiting, not breaking the same lock again in a loop.
            self.assertLess((used.children_user + used.children_system) -
                            (cpu.children_user + cpu.children_system), scaled(10))
            self.assertEqual(self.boot_lines(), [])
        finally:
            os.chmod(stuck, 0o755)

    def test_concurrent_inittab_edits_keep_every_line(self):
        # Several editors, each for its own services directory, start
        # together while a lock of an exited editor is in place.
        gone = subprocess.Popen(["true"])
        gone.wait()
        self.lock_held_by(gone.pid)
        procs = []
        for k in range(4):
            env = dict(self.env, TERMIOS_SERVICE_DIR=os.path.join(self.dir, "services%d" % k))
            subprocess.run([SH, SERVICE, "add", "daemon", "--", "sleep", "300"], env=env, check=True,
                           stdout=subprocess.DEVNULL, timeout=scaled(60))
            procs.append(subprocess.Popen([SH, SERVICE, "enable", "daemon"], env=env, stdout=subprocess.PIPE))
        for p in procs:
            out = p.communicate(timeout=scaled(120))[0].decode()
            self.assertIn("when Linux starts", out)
        self.assertEqual(len(self.boot_lines()), 4)
        self.assertFalse(os.path.exists(os.path.join(self.dir, "inittab.termios-lock")))

    def test_enable_without_a_writable_inittab(self):
        self.env["TERMIOS_SERVICE_INITTAB"] = os.path.join(self.dir, "missing", "inittab")
        self.svc("add", "daemon", "--", "sleep", "300")
        self.assertIn("not writable", self.svc("enable", "daemon"))
        self.svc("disable", "daemon", expect=0)

    def test_concurrent_autostart_starts_once(self):
        self.svc("add", "single", "--", "sleep", "300")
        self.svc("enable", "single")
        procs = [subprocess.Popen([SH, SERVICE, "autostart"], env=self.env, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL) for _ in range(4)]
        for p in procs:
            p.wait(scaled(60))
        time.sleep(0.5)
        # Count supervisors whose parent is not a supervisor: a subshell the
        # supervisor forks carries its command line until it execs.
        out = subprocess.run(["ps", "-eo", "pid=,ppid=,args="], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL).stdout.decode()
        procs = {}
        for line in out.splitlines():
            parts = line.split(None, 2)
            if len(parts) == 3 and parts[2].endswith("%s __supervise single" % SERVICE):
                procs[parts[0]] = parts[1]
        if out:
            self.assertEqual(sum(1 for pid, ppid in procs.items() if ppid not in procs), 1, out)
        self.assertEqual(self.svc("status", "single").count("running"), 1)

    def supervise(self, name):
        return subprocess.Popen([SH, SERVICE, "__supervise", name], env=self.env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)

    def test_second_supervisor_exits(self):
        # Two starters that both found the service stopped each launch a
        # supervisor; only the first may run the program.
        self.svc("add", "single", "--", "sleep", "300")
        first = self.supervise("single")
        self.wait_until(lambda: self.pid_of("single") == first.pid, scaled(30), "first supervisor did not start")
        second = self.supervise("single")
        try:
            self.assertEqual(second.wait(scaled(30)), 0)
        except subprocess.TimeoutExpired:
            second.kill()
            second.wait()
            self.fail("a second supervisor kept running")
        finally:
            self.svc("stop", "single")
            first.wait(scaled(30))
        self.assertEqual(read_text(os.path.join(self.sdir("single"), "log")).count("single starting"), 1)

    def test_start_after_a_killed_supervisor(self):
        # A supervisor killed with SIGKILL (the app terminated) and a lock left
        # by a starter whose process ID now belongs to a live process must not
        # hold up the next start.
        self.svc("add", "crashy", "--", "sleep", "300")
        self.svc("start", "crashy")
        spid = self.pid_of("crashy")
        self.wait_until(lambda: self.pid_of("crashy", "child"), scaled(10), "no child")
        child = self.pid_of("crashy", "child")
        os.kill(spid, 9)
        os.kill(child, 9)
        self.wait_until(lambda: gone(spid), scaled(10), "supervisor survived SIGKILL")
        os.mkdir(os.path.join(self.sdir("crashy"), "lock"))
        with open(os.path.join(self.sdir("crashy"), "lock", "pid"), "w") as f:
            f.write("%d\n" % os.getpid())
        began = time.monotonic()
        self.assertIn("started", self.svc("start", "crashy"))
        self.assertLess(time.monotonic() - began, scaled(20), "start waited for a stale lock")
        self.assertNotEqual(self.pid_of("crashy"), spid)
        self.svc("stop", "crashy")

    def path_without_flock(self):
        """A PATH directory with every program of PATH except flock."""
        nolock = os.path.join(self.dir, "noflock")
        os.mkdir(nolock)
        for d in reversed(self.env.get("PATH", "/usr/bin:/bin").split(":")):
            try:
                names = os.listdir(d)
            except OSError:
                continue
            for n in names:
                if n != "flock" and not n.startswith("."):
                    link = os.path.join(nolock, n)
                    if os.path.lexists(link):
                        os.unlink(link)
                    os.symlink(os.path.join(d, n), link)
        return nolock

    def jobd_pids(self):
        """Process IDs of termios jobd running on this test's spool."""
        found = []
        for name in os.listdir("/proc"):
            if name.isdigit() and not gone(int(name)):
                try:
                    with open("/proc/%s/cmdline" % name, "rb") as f:
                        cmd = f.read().split(b"\0")
                except OSError:
                    continue
                if any(a.endswith(b"termios-jobd") for a in cmd) and self.spool.encode() in cmd:
                    found.append(int(name))
        return found

    def concurrent_starts(self, env):
        from helpers import JOBD, PY
        self.svc("add", "jobd", "--", PY, "-I", JOBD, "--spool", self.spool)
        starts = [subprocess.Popen([SH, SERVICE, "start", "jobd"], env=env, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL) for _ in range(2)]
        for p in starts:
            self.assertEqual(p.wait(scaled(120)), 0)
        self.wait_until(lambda: self.status_file() is not None, scaled(30), "termios jobd did not start")
        time.sleep(scaled(3))
        self.assertEqual(len(self.jobd_pids()), 1, "two starts close together left %d daemons" % len(self.jobd_pids()))
        self.assertEqual(read_text(os.path.join(self.sdir("jobd"), "log")).count("jobd starting"), 1)
        self.svc("stop", "jobd")
        self.wait_until(lambda: not self.jobd_pids(), scaled(30), "termios jobd did not stop")

    def test_concurrent_starts_leave_one_daemon(self):
        self.concurrent_starts(self.env)

    def test_concurrent_starts_without_flock(self):
        env = dict(self.env, PATH=self.path_without_flock())
        # A lock directory left by a starter that is gone: both starters see
        # it stale, only one may remove it and start the service.
        os.makedirs(os.path.join(self.sdir("jobd"), "lock"))
        with open(os.path.join(self.sdir("jobd"), "lock", "pid"), "w") as f:
            f.write("999999\n")
        self.concurrent_starts(env)

    def test_manages_the_job_daemon(self):
        from helpers import JOBD, PY
        self.svc("add", "jobd", "--", PY, "-I", JOBD)
        self.svc("start", "jobd")
        self.wait_until(lambda: self.status_file() is not None, scaled(30), "termios jobd did not start")
        jid = self.add("--", "true")
        self.wait_finished(jid)
        self.svc("stop", "jobd")
        self.assertIsNone(self.status_file())

    def test_usage_errors(self):
        self.svc("add", "../evil", "--", "true", expect=2)
        self.svc("add", "x", expect=2)
        self.svc("add", "x", "--", "-rf", expect=2)
        self.svc("add", "x", "--env", "1BAD=x", "--", "true", expect=2)
        self.svc("start", "missing", expect=4)
        self.svc("bogus", expect=2)


if __name__ == "__main__":
    unittest.main()
