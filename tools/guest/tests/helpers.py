# Shared helpers for the job spool tests. Standard library only.
#
# JOBSPOOL_TEST_SCALE multiplies every wait and deadline (default 1); the run
# inside the Termios guest sets it higher because the interpreter is slower.

import importlib.machinery
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
JOBD = os.path.join(TOOLS, "termios-jobd")
JOB = os.path.join(TOOLS, "termios-job")
SERVICE = os.path.join(TOOLS, "termios-service")
PY = sys.executable or "/usr/bin/python3"
SCALE = float(os.environ.get("JOBSPOOL_TEST_SCALE", "1"))
DEFAULT_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

_module = None


def jobd_module():
    global _module
    if _module is None:
        sys.dont_write_bytecode = True
        loader = importlib.machinery.SourceFileLoader("termios_jobd", JOBD)
        spec = importlib.util.spec_from_loader("termios_jobd", loader)
        _module = importlib.util.module_from_spec(spec)
        loader.exec_module(_module)
    return _module


def load_json(path):
    with open(path) as f:
        return json.load(f)


def read_text(path):
    with open(path) as f:
        return f.read()


def scaled(seconds):
    return seconds * SCALE


class SpoolTest(unittest.TestCase):
    """A fresh spool, configuration, fake clock and bin directory per test."""

    base_config = ""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="jobspool-")
        self.spool = os.path.join(self.dir, "spool")
        self.conf = os.path.join(self.dir, "jobs.conf")
        self.clock_file = os.path.join(self.dir, "clock")
        self.bin = os.path.join(self.dir, "bin")
        self.gap_log = os.path.join(self.dir, "gaps.log")
        self.launch_file = os.path.join(self.dir, "launch-id")
        os.mkdir(self.bin)
        with open(self.clock_file, "w") as f:
            f.write("0")
        self.env = dict(os.environ)
        for k in list(self.env):
            if k.startswith(("TERMIOS_", "PYTHON")):
                del self.env[k]
        self.env.update({
            "TERMIOS_SPOOL": self.spool, "TERMIOS_JOBS_CONF": self.conf,
            "TERMIOS_JOBD_TEST_CLOCK": self.clock_file, "HOME": self.dir,
            "TERMIOS_SERVICE_DIR": os.path.join(self.dir, "services"),
            "TERMIOS_SERVICE_PROFILE": os.path.join(self.dir, "profile"),
            "TERMIOS_SERVICE_INITTAB": os.path.join(self.dir, "inittab"),
            "TERMIOS_SERVICE_LAUNCH": self.launch_file,
        })
        self.daemons = []
        self.config()

    def tearDown(self):
        for p in self.daemons:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
                try:
                    p.wait(scaled(15))
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        running = os.path.join(self.spool, "running")
        if os.path.isdir(running):
            for n in os.listdir(running):
                if n.endswith(".owner"):
                    try:
                        with open(os.path.join(running, n)) as f:
                            pgid = json.load(f).get("pgid")
                        if pgid:
                            os.killpg(pgid, signal.SIGKILL)
                    except (OSError, ValueError):
                        pass
        shutil.rmtree(self.dir, ignore_errors=True)

    # ---- configuration and clock

    def config(self, extra="", poll=None):
        poll = poll if poll is not None else scaled(1)
        text = (
            "pointer_file =\n"
            "app_gap_log = %s\n"
            "app_launch_id = %s\n"
            "path = %s:%s\n"
            "poll_interval = %g\n"
            "fallback_poll_interval = %g\n"
            "gap_threshold = %g\n"
            "accept_burst = 1000\n"
            "accept_rate = 1000\n"
            "max_running = 4\n"
            % (self.gap_log, self.launch_file, self.bin, DEFAULT_PATH, poll, poll, max(2.0, scaled(1.5)))
        ) + self.base_config + extra
        with open(self.conf, "w") as f:
            f.write(text)

    def jump(self, seconds):
        """Move the daemon's clocks forward, as if the guest had been frozen."""
        with open(self.clock_file) as f:
            cur = float(f.read().strip() or "0")
        tmp = self.clock_file + ".tmp"
        with open(tmp, "w") as f:
            f.write(repr(cur + seconds))
        os.rename(tmp, self.clock_file)

    def fake_command(self, name, body):
        path = os.path.join(self.bin, name)
        with open(path, "w") as f:
            f.write("#!/bin/sh\n" + body + "\n")
        os.chmod(path, 0o755)
        return path

    # ---- running the programs

    def job(self, *args, expect=0, stdin=None, timeout=None):
        p = subprocess.run([PY, "-I", JOB] + list(args), env=self.env, input=stdin, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=timeout or scaled(60))
        if expect is not None and p.returncode != expect:
            self.fail("termios job %s exited %d, expected %d\nstdout: %s\nstderr: %s" % (
                " ".join(args), p.returncode, expect, p.stdout.decode(errors="replace"),
                p.stderr.decode(errors="replace")))
        return p

    def add(self, *args):
        return self.job("add", *args).stdout.decode().strip()

    def once(self, *extra, expect=0, timeout=None):
        p = subprocess.run([PY, "-I", JOBD, "--once"] + list(extra), env=self.env, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=timeout or scaled(120))
        if expect is not None and p.returncode != expect:
            self.fail("termios jobd --once exited %d\n%s" % (p.returncode, p.stderr.decode(errors="replace")))
        return p

    def start_daemon(self, *extra, wait=True):
        log = open(os.path.join(self.dir, "daemon-%d.log" % len(self.daemons)), "wb")
        p = subprocess.Popen([PY, "-I", JOBD, "--verbose"] + list(extra), env=self.env, stdout=log, stderr=log)
        log.close()
        self.daemons.append(p)
        if wait and "--no-instance-lock" not in extra:
            self.wait_until(lambda: (self.status_file() or {}).get("pid") == p.pid, scaled(30),
                            "daemon did not start")
        elif wait:
            self.wait_until(lambda: self.daemon_log_has(p, "started"), scaled(30), "daemon did not start")
        return p

    def daemon_log_has(self, p, text):
        i = self.daemons.index(p)
        try:
            with open(os.path.join(self.dir, "daemon-%d.log" % i), "rb") as f:
                return text.encode() in f.read()
        except OSError:
            return False

    def daemon_output(self, p):
        i = self.daemons.index(p)
        with open(os.path.join(self.dir, "daemon-%d.log" % i), "rb") as f:
            return f.read().decode(errors="replace")

    def status_file(self):
        try:
            with open(os.path.join(self.spool, "jobd.json")) as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def wait_until(self, pred, timeout, message="condition not reached"):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if pred():
                return
            time.sleep(0.1)
        if pred():
            return
        self.fail(message)

    # ---- reading the spool

    def place(self, jid):
        for place in ("running", "incoming", "done", "failed"):
            if os.path.lexists(os.path.join(self.spool, place, jid + ".job")):
                return place
        if os.path.lexists(os.path.join(self.spool, "scheduled", jid + ".json")):
            return "scheduled"
        return None

    def result(self, jid):
        for place in ("done", "failed"):
            path = os.path.join(self.spool, place, jid + ".result")
            if os.path.exists(path):
                with open(path) as f:
                    return json.load(f)
        return None

    def finished(self, jid):
        return self.result(jid) is not None

    def wait_finished(self, jid, timeout=30):
        self.wait_until(lambda: self.finished(jid), scaled(timeout), "job %s did not finish" % jid)
        return self.result(jid)

    def status(self, jid):
        return json.loads(self.job("status", jid, "--json").stdout)

    def read_log(self, jid, stream="out"):
        try:
            with open(os.path.join(self.spool, "logs", "%s.%s" % (jid, stream)), "rb") as f:
                return f.read()
        except OSError:
            return b""

    def audit(self):
        out = []
        path = os.path.join(self.spool, "logs", "audit.log")
        if os.path.exists(path):
            with open(path) as f:
                out = [json.loads(line) for line in f if line.strip()]
        return out

    def drop(self, name, content):
        """Write a file into incoming/ the way a producer must: temporary name,
        then rename."""
        d = os.path.join(self.spool, "incoming")
        os.makedirs(d, mode=0o700, exist_ok=True)
        os.chmod(self.spool, 0o700)
        tmp = os.path.join(d, ".drop-%s.tmp" % os.urandom(4).hex())
        with open(tmp, "wb") as f:
            f.write(content if isinstance(content, bytes) else content.encode())
        os.rename(tmp, os.path.join(d, name))

    def job_json(self, jid, **fields):
        obj = {"format": "termios-job/1", "id": jid}
        obj.update(fields)
        return json.dumps(obj)
