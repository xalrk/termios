"""Tests for the session journal (journal.sh and termios journal).

    cd tools/session-journal/tests && python3 -m unittest -v test_journal

Drives real interactive shells through a pseudo-terminal. Standard library
only. Shells: bash and zsh when installed, and ash as TJ_ASH (default "sh"
when it is BusyBox; on Ubuntu "busybox sh"). TJ_REPORT names a Markdown
file for the measured per-prompt overhead. TJ_MAX_OVERHEAD_MS (default 5)
is the limit per prompt.
"""

import faulthandler
import json
import os
import pty
import re
import select
import shlex
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
JOURNAL = os.path.join(TOOLS, "termios-journal")
HOOKS = os.path.join(TOOLS, "journal.sh")
REPORT = os.environ.get("TJ_REPORT")
MAX_OVERHEAD_MS = float(os.environ.get("TJ_MAX_OVERHEAD_MS") or 5)
PROMPT = "TJPROMPT> "
OVERHEAD = {}


def ash_command():
    spec = os.environ.get("TJ_ASH")
    if spec:
        argv = shlex.split(spec)
        return argv if shutil.which(argv[0]) else None
    sh = os.path.realpath(shutil.which("sh") or "/bin/sh")
    if os.path.basename(sh) == "busybox":
        return ["sh"]
    if shutil.which("busybox"):
        return ["busybox", "sh"]
    return None


SHELLS = {"bash": ["bash"] if shutil.which("bash") else None,
          "zsh": ["zsh"] if shutil.which("zsh") else None,
          "ash": ash_command()}


class Shell:
    """An interactive shell on a pseudo-terminal."""

    def __init__(self, kind, home, env, journal=True, extra_rc=""):
        self.kind = kind
        rc = os.path.join(home, ".tjrc-" + kind)
        with open(rc, "w") as f:
            f.write("PS1=%s\n" % shlex.quote(PROMPT))
            f.write(extra_rc)
            if journal:
                f.write(". %s\n" % shlex.quote(HOOKS))
        argv = list(SHELLS[kind])
        env = dict(env)
        if kind == "bash":
            argv += ["--noprofile", "--rcfile", rc, "-i"]
        elif kind == "zsh":
            zdot = os.path.join(home, ".zdot")
            os.makedirs(zdot, exist_ok=True)
            with open(os.path.join(zdot, ".zshrc"), "w") as f:
                f.write("unsetopt prompt_sp\n. %s\n" % shlex.quote(rc))
            env["ZDOTDIR"] = zdot
            # No /etc/zsh/zshrc: distributions run compinit there, which
            # stops to ask about directory permissions.
            argv += ["--no-globalrcs", "-i"]
        else:
            env["ENV"] = rc
            env["HISTFILE"] = os.path.join(home, ".ash_history")
            argv += ["-i"]
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(home)
            os.execvpe(argv[0], argv, env)
        self.buf = b""
        self.banner = self.expect_prompt(30)

    def read(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return False
        try:
            data = os.read(self.fd, 65536)
        except OSError:
            data = b""
        if not data:
            raise EOFError(self.buf[-2000:])
        if b"\x1b[6n" in data:  # BusyBox asks where the cursor is
            os.write(self.fd, b"\x1b[1;1R")
        self.buf += data
        return True

    def expect_prompt(self, timeout=30, count=1):
        deadline = time.monotonic() + timeout
        while self.buf.count(PROMPT.encode()) < count:
            left = deadline - time.monotonic()
            if left <= 0:
                raise AssertionError("no prompt from %s; output:\n%s" % (self.kind, self.buf[-3000:].decode(errors="replace")))
            self.read(left)
        idx = 0
        for _ in range(count):
            idx = self.buf.index(PROMPT.encode(), idx) + len(PROMPT)
        out, self.buf = self.buf[:idx], self.buf[idx:]
        return out

    def run(self, line, timeout=60):
        os.write(self.fd, line.encode() + b"\r")
        return self.expect_prompt(timeout)

    def send(self, line):
        os.write(self.fd, line.encode() + b"\r")

    def exit(self):
        try:
            os.write(self.fd, b"exit\r")
        except OSError:
            pass
        return self.wait()

    def wait(self, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                self.read(0.2)
            except EOFError:
                pass
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                os.close(self.fd)
                return status
        os.kill(self.pid, signal.SIGKILL)
        os.waitpid(self.pid, 0)
        os.close(self.fd)
        raise AssertionError("%s did not exit" % self.kind)

    def kill(self):
        """Ends the shell and everything it started at once, the way iOS ends the app."""
        try:
            os.killpg(os.getpgid(self.pid), signal.SIGKILL)
        except OSError:
            os.kill(self.pid, signal.SIGKILL)
        os.waitpid(self.pid, 0)
        os.close(self.fd)


# A test that hangs prints every thread's stack and exits, instead of
# holding the whole run until the CI step times out.
TEST_TIMEOUT = float(os.environ.get("TJ_TEST_TIMEOUT") or 900)


class Base(unittest.TestCase):
    def setUp(self):
        faulthandler.dump_traceback_later(TEST_TIMEOUT, exit=True)
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        self.tmp = tempfile.mkdtemp(prefix="tj-test.")
        self.home = os.path.join(self.tmp, "home")
        os.mkdir(self.home)
        self.jdir = os.path.join(self.tmp, "journal")
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("TERMIOS_", "HIST"))}
        self.env.update({"HOME": self.home, "TERMIOS_JOURNAL_DIR": self.jdir, "TERMIOS_JOURNAL_BIN": JOURNAL,
                         "TERMIOS_GAPS_FILE": os.path.join(self.tmp, "gaps.log"),
                         "TERMIOS_LAST_EXIT_FILE": os.path.join(self.tmp, "last-exit.json"),
                         "TERM": "dumb", "LC_ALL": "C.UTF-8", "SHELL": "/bin/sh",
                         # The text checks need ash's history-file mode.
                         "TERMIOS_JOURNAL_ASH_TEXT": "tail"})

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def journal(self, *args, ok=True):
        r = subprocess.run([JOURNAL] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=self.env)
        if ok and r.returncode != 0:
            self.fail("termios journal %s: %s %s" % (args, r.stdout.decode(errors="replace"),
                                                     r.stderr.decode(errors="replace")))
        return r

    def export(self, *args):
        lines = self.journal("export", *args).stdout.decode("utf-8", "surrogateescape").splitlines()
        return [json.loads(l) for l in lines]

    def raw_log(self):
        data = b""
        for n in sorted(os.listdir(self.jdir)):
            if n.startswith("journal.log"):
                with open(os.path.join(self.jdir, n), "rb") as f:
                    data += f.read()
        return data

    def shell(self, kind, **kw):
        if SHELLS.get(kind) is None:
            self.skipTest("%s is not installed" % kind)
        return Shell(kind, self.home, self.env, **kw)


SECRETS = [
    ("curl -s -H 'Authorization: Bearer abc123SECRET' https://example.invalid/x", "abc123SECRET"),
    ("git clone https://someone:hunter2pw@example.invalid/repo.git /nonexistent/x", "hunter2pw"),
    ("GITHUB_TOKEN=ghp_0123456789abcdefTOKEN true", "ghp_0123456789abcdefTOKEN"),
    ("mysqldump --password=swordfishPW db", "swordfishPW"),
    ("tool --api-key sk-livekeyVALUE --verbose", "sk-livekeyVALUE"),
]


class Recording(Base):
    def check_shell(self, kind):
        work = os.path.join(self.home, "work dir")
        os.mkdir(work)
        sh = self.shell(kind)
        sh.run("cd %s" % shlex.quote(work))
        sh.run("true")
        sh.run("false")
        sh.run("sh -c 'exit 3'")
        sh.run("sleep 0.4")
        for line, _ in SECRETS:
            sh.run(line + " >/dev/null 2>&1")
        sh.run(" echo private-thing-XYZ")
        sh.run("echo visible-output-QQQ")
        status = sh.exit()
        self.assertTrue(os.WIFEXITED(status))
        recs = self.export()
        sessions = [r for r in recs if r["type"] == "session"]
        self.assertEqual(len(sessions), 1, recs)
        self.assertEqual(sessions[0]["shell"], kind)
        self.assertEqual(sessions[0]["end_reason"], "exit")
        cmds = [r for r in recs if r["type"] == "command"]
        if kind == "ash" and not os.path.exists(os.path.join(self.home, ".ash_history")):
            # A BusyBox built without history saving (Ubuntu's) writes no
            # history file, so ash records have no text: check statuses only.
            self.assertIn(1, [c["status"] for c in cmds], cmds)
            self.assertIn(3, [c["status"] for c in cmds], cmds)
            self.assertTrue(all(c["cwd"] == work for c in cmds[1:]), cmds)
            self.assertTrue(all(c["command"] == "(command text not recorded)" for c in cmds), cmds)
            return
        by = {}
        for c in cmds:
            by.setdefault(c["command"].split(" >/dev/null")[0], c)
        self.assertEqual(by["false"]["status"], 1, cmds)
        self.assertEqual(by["true"]["status"], 0)
        self.assertEqual(by["sh -c 'exit 3'"]["status"], 3)
        self.assertEqual(by["true"]["cwd"], work)
        self.assertGreaterEqual(by["sleep 0.4"]["duration"], 0.35)
        if kind != "ash":
            self.assertLess(by["sleep 0.4"]["duration"], 5)
            self.assertFalse(by["sleep 0.4"]["start_is_prompt_time"])
        raw = self.raw_log()
        for _, secret in SECRETS:
            self.assertNotIn(secret.encode(), raw, "secret recorded")
        self.assertIn(b"<redacted>", raw)
        self.assertNotIn(b"private-thing-XYZ", raw)
        self.assertNotIn(b"visible-output-QQQ\r", raw)  # the command is recorded, never its output
        self.assertEqual(raw.count(b"visible-output-QQQ"), 1)
        # Private files.
        self.assertEqual(stat.S_IMODE(os.stat(self.jdir).st_mode), 0o700)
        self.assertEqual(stat.S_IMODE(os.stat(os.path.join(self.jdir, "journal.log")).st_mode), 0o600)
        self.assertIn("exit", self.journal("sessions").stdout.decode())
        shown = self.journal("show").stdout.decode()
        self.assertIn("sleep 0.4", shown)

    def test_bash(self):
        self.check_shell("bash")

    def test_zsh(self):
        self.check_shell("zsh")

    def test_ash(self):
        self.check_shell("ash")


class CrashRecovery(Base):
    def check_kill(self, kind):
        sh = self.shell(kind)
        sh.run("cd %s" % shlex.quote(self.home))
        sh.run("echo before")
        sh.send("sleep 300")
        time.sleep(1.5)
        started = time.time()
        # The app is suspended once and then killed by the system.
        with open(self.env["TERMIOS_GAPS_FILE"], "w") as f:
            f.write("%s 754.2 s (asleep 700.0 s) background mode=auto\n" %
                    time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(started)))
        with open(self.env["TERMIOS_LAST_EXIT_FILE"], "w") as f:
            json.dump({"reason": "memory limit (inferred)", "lastSeen": started}, f)
        sh.kill()
        # The next session reports what was cut off, once.
        sh2 = self.shell(kind)
        banner = sh2.banner.decode(errors="replace")
        sh2.exit()
        self.assertIn("ended without exiting", banner)
        if kind != "ash" or os.path.exists(os.path.join(self.home, ".ash_history")):
            self.assertIn("sleep 300", banner)
        self.assertIn("suspended 1 time", banner)
        self.assertIn("memory limit", banner)
        self.assertIn("no sessions ended without exiting", self.journal("report").stdout.decode())
        recs = self.export()
        first = [r for r in recs if r["type"] == "session"][0]
        self.assertEqual(first["end_reason"], "cut-off")
        if kind != "ash":
            running = [r for r in recs if r["type"] == "command" and r["end"] is None]
            self.assertEqual([r["command"] for r in running], ["sleep 300"])
            out = self.journal("resume", first["session"]).stdout.decode()
            self.assertIn("sleep 300", out)
            self.assertIn("cd '%s' && sleep 300" % self.home, out)

    def test_bash(self):
        self.check_kill("bash")

    def test_zsh(self):
        self.check_kill("zsh")

    def test_ash(self):
        self.check_kill("ash")

    def test_resume_variants(self):
        os.makedirs(self.jdir, mode=0o700)
        sid = "4242-1700000000"
        with open(os.path.join(self.jdir, "journal.log"), "w") as f:
            f.write("# termios-journal 1\n")
            f.write("S\t%s\t1700000000\t0\t4242\tbash\t-\t/root\t\n" % sid)
            f.write("B\t%s\t1700000001.5\t1\t/root/dl\tcurl -L -o big.iso https://example.invalid/big.iso\n" % sid)
        out = self.journal("resume", sid).stdout.decode()
        self.assertIn("curl -C - -L -o big.iso", out)
        with open(os.path.join(self.jdir, "journal.log"), "a") as f:
            f.write("E\t%s\t1700000002\t1\t0\t0.5\n" % sid)
            f.write("B\t%s\t1700000003\t2\t/root/dl\twget https://example.invalid/a.tar\n" % sid)
        self.assertIn("wget -c https", self.journal("resume").stdout.decode())
        r = subprocess.run([JOURNAL, "resume", sid, "--run"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=dict(self.env, SHELL="/bin/echo"))
        self.assertIn(b"cannot enter /root/dl", r.stderr)


class Rotation(Base):
    def test_rotation_keeps_a_ring(self):
        self.env["TERMIOS_JOURNAL_MAX_BYTES"] = "3000"
        self.env["TERMIOS_JOURNAL_FILES"] = "3"
        for round_ in range(12):
            out = self.journal("start", "--shell", "sh", "--pid", str(os.getpid())).stdout.decode()
            sid = re.search(r"_tj_sid='([^']+)'", out).group(1)
            with open(os.path.join(self.jdir, "journal.log"), "a") as f:
                for i in range(20):
                    f.write("B\t%s\t%d\t%d\t/x\tcommand number %d of round %d\n" % (sid, 1700000000 + i, i, i, round_))
                    f.write("E\t%s\t%d\t%d\t0\t0.1\n" % (sid, 1700000000 + i, i))
            self.journal("end", sid, "exit")
            self.journal("rotate", "--if-needed")
        names = sorted(n for n in os.listdir(self.jdir) if n.startswith("journal.log"))
        self.assertEqual(names, ["journal.log", "journal.log.1", "journal.log.2", "journal.log.3"])
        for n in names:
            self.assertLess(os.path.getsize(os.path.join(self.jdir, n)), 3000 + 2500)
            self.assertEqual(stat.S_IMODE(os.stat(os.path.join(self.jdir, n)).st_mode), 0o600)
        recs = self.export()
        self.assertTrue(any("round 11" in r.get("command", "") for r in recs))
        self.assertFalse(any("round 0 " in r.get("command", "") for r in recs))


class Projects(Base):
    def test_project_journal(self):
        if SHELLS["bash"] is None:
            self.skipTest("bash is not installed")
        proj = os.path.join(self.home, "proj")
        os.makedirs(os.path.join(proj, "sub"))
        self.journal("project", "init", proj)
        sh = self.shell("bash")
        sh.run("cd %s/sub" % shlex.quote(proj))
        sh.run("echo in-project")
        sh.run("cd /")
        sh.run("echo outside")
        sh.exit()
        with open(os.path.join(proj, ".termios-journal", "journal.log"), "rb") as f:
            data = f.read()
        self.assertIn(b"echo in-project", data)
        self.assertNotIn(b"echo outside", data)
        self.assertEqual(stat.S_IMODE(os.stat(os.path.join(proj, ".termios-journal", "journal.log")).st_mode), 0o600)


class Overhead(Base):
    N = int(os.environ.get("TJ_OVERHEAD_PROMPTS") or 60)

    def per_prompt(self, kind, journal):
        sh = self.shell(kind, journal=journal)
        sh.run(":")
        best = None
        for _ in range(3):
            t0 = time.monotonic()
            os.write(sh.fd, b":\r" * self.N)
            sh.expect_prompt(300, count=self.N)
            dt = (time.monotonic() - t0) / self.N
            best = dt if best is None else min(best, dt)
        sh.exit()
        return best * 1000

    def check(self, kind, limit=True, label=None):
        if SHELLS.get(kind) is None:
            self.skipTest("%s is not installed" % kind)
        without = self.per_prompt(kind, False)
        with_j = self.per_prompt(kind, True)
        extra = with_j - without
        OVERHEAD[label or kind] = (without, with_j, extra)
        if limit:
            self.assertLess(extra, MAX_OVERHEAD_MS, "%s: %.2f ms per prompt with the journal (%.2f without)" % (
                kind, with_j, without))

    def test_bash(self):
        self.check("bash")

    def test_zsh(self):
        self.check("zsh")

    def test_ash(self):
        self.env["TERMIOS_JOURNAL_ASH_TEXT"] = "none"  # the default
        self.check("ash")

    def test_ash_with_text(self):
        # Opt-in mode: measured and reported, not held to the limit.
        self.check("ash", limit=False, label="ash, TERMIOS_JOURNAL_ASH_TEXT=tail")


def tearDownModule():
    if not REPORT or not OVERHEAD:
        return
    with open(REPORT, "a") as f:
        f.write("## Session journal: cost per prompt\n\n")
        f.write("Best of three runs of %d empty commands (`:`) on a pseudo-terminal, %s.\n\n" % (
            Overhead.N, os.uname().machine))
        f.write("| Shell | Without journal (ms per prompt) | With journal | Added by the journal |\n|---|---|---|---|\n")
        for kind, (a, b, c) in sorted(OVERHEAD.items()):
            f.write("| %s | %.2f | %.2f | %.2f |\n" % (kind, a, b, c))
        f.write("\n")


if __name__ == "__main__":
    unittest.main()
