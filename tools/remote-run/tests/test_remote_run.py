"""Integration tests for termios-remote against a real sshd.

Environment:
  TRR_SSH_CONFIG   ssh config file with a "trr-test" host (start-sshd.sh writes one)
  TRR_TEST_BASE    remote base directory (default: .termios-remote-test)
  TRR_TEST_IMAGE   container image for the container test (optional)
  TRR_TEST_RUNTIME docker or podman (default docker)
  TRR_REPORT       file to append measurements to (optional)

Run: python3 -m unittest -v tools/remote-run/tests/test_remote_run.py
"""

import json
import os
import pty
import select
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(os.path.dirname(HERE), "termios-remote")
SSH_CONFIG = os.environ.get("TRR_SSH_CONFIG")
HOST = "trr-test"
# Multiplier for wall-clock limits; the guest interpreter sets it higher.
TIME_SCALE = float(os.environ.get("TRR_TIME_SCALE", "1"))
sys.path.insert(0, os.path.dirname(TOOL))
import termios_remote  # noqa: E402


def report(line):
    sys.stderr.write(f"\n[measure] {line}\n")
    path = os.environ.get("TRR_REPORT")
    if path:
        with open(path, "a") as f:
            f.write(line + "\n")


@unittest.skipUnless(SSH_CONFIG, "TRR_SSH_CONFIG is not set")
class RemoteRunTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="trr-test-")
        cls.env = dict(os.environ)
        cls.env.update(
            TERMIOS_REMOTE_CONFIG=os.path.join(cls.tmp, "config"),
            TERMIOS_REMOTE_STATE=os.path.join(cls.tmp, "state"),
            TERMIOS_REMOTE_SHIMS=os.path.join(cls.tmp, "shims"),
        )
        for k in ("TERMIOS_REMOTE_HOST", "TERMIOS_REMOTE_QUIET", "TERMIOS_REMOTE_DEPTH", "TERMIOS_REMOTE_OFF"):
            cls.env.pop(k, None)
        cls.base = os.environ.get("TRR_TEST_BASE", ".termios-remote-test")
        r = subprocess.run([TOOL, "setup", HOST, "--ssh-config", SSH_CONFIG, "--base", cls.base],
                           env=cls.env, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"setup failed: {r.stdout}{r.stderr}")
        sys.stderr.write(r.stdout)
        cls.hosts_toml = os.path.join(cls.tmp, "config", "hosts.toml")

    @classmethod
    def tearDownClass(cls):
        subprocess.run(["ssh", "-F", SSH_CONFIG, HOST, f"rm -rf {cls.base}/p"], capture_output=True)
        shutil.rmtree(cls.tmp, ignore_errors=True)

    # ------------------------------------------------------------ helpers

    def project(self, files=None, git=True, policy=None):
        d = tempfile.mkdtemp(prefix="proj-", dir=self.tmp)
        if git:
            os.mkdir(os.path.join(d, ".git"))
        for name, content in (files or {}).items():
            p = os.path.join(d, name)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            mode = "wb" if isinstance(content, bytes) else "w"
            with open(p, mode) as f:
                f.write(content)
        if policy is not None:
            with open(os.path.join(d, ".termios-remote.toml"), "w") as f:
                f.write(policy)
        return d

    def trr(self, *args, cwd=None, input=None, env=None, timeout=300, text=False):
        e = dict(self.env)
        if env:
            e.update(env)
        return subprocess.run([TOOL, *args], cwd=cwd, input=input, env=e, capture_output=True,
                              timeout=timeout, text=text)

    def run_ok(self, proj, *cmd, extra=(), **kw):
        r = self.trr("run", *extra, "--", *cmd, cwd=proj, **kw)
        self.assertEqual(r.returncode, 0, f"stdout={r.stdout!r} stderr={r.stderr!r}")
        return r

    def remote_sh(self, script):
        return subprocess.run(["ssh", "-F", SSH_CONFIG, HOST, "sh", "-c", self._q(script)],
                              capture_output=True, text=True)

    @staticmethod
    def _q(s):
        return "'" + s.replace("'", "'\\''") + "'"

    def remote_tree(self, proj):
        r = subprocess.run([sys.executable, "-c", textwrap.dedent(f"""
            import sys
            sys.path.insert(0, {os.path.dirname(TOOL)!r})
            import termios_remote
            print(termios_remote.project_id({proj!r}))
        """)], env=self.env, capture_output=True, text=True, check=True)
        return f"{self.base}/p/{r.stdout.strip()}/tree"

    # ------------------------------------------------------------ round trips

    def test_c_project_round_trip(self):
        proj = self.project({
            "Makefile": "hello: main.c util.c\n\t$(CC) -O2 -o hello main.c util.c\n",
            "main.c": '#include <stdio.h>\nint twice(int);\nint main(void){printf("%d\\n", twice(21));return 0;}\n',
            "util.c": "int twice(int x){return 2*x;}\n",
        })
        r = self.run_ok(proj, "make")
        self.assertIn(b"running make on trr-test", r.stderr)
        hello = os.path.join(proj, "hello")
        exe = termios_remote.executable_platform(hello)
        runnable = not termios_remote.platform_mismatch(exe, termios_remote.local_platform())
        if runnable:
            out = subprocess.run([hello], capture_output=True)
            self.assertEqual(out.stdout, b"42\n")
        else:
            self.assertIn(b"hello is a", r.stderr)
            self.assertIn(b"may not run it", r.stderr)
        # Second make: nothing to rebuild remotely, nothing copied back.
        r = self.run_ok(proj, "make")
        self.assertIn(b"up to date", r.stdout)
        self.assertNotIn(b"copied back", r.stderr)
        # Edit a source: the change reaches the remote and the binary updates.
        time.sleep(1.1)
        with open(os.path.join(proj, "util.c"), "w") as f:
            f.write("int twice(int x){return 2*x+1;}\n")
        self.run_ok(proj, "make")
        if runnable:
            out = subprocess.run([hello], capture_output=True)
            self.assertEqual(out.stdout, b"43\n")
        else:
            r = self.run_ok(proj, "./hello", extra=["-q"])
            self.assertEqual(r.stdout, b"43\n")

    def test_python_project_round_trip(self):
        proj = self.project({
            "pkg/__init__.py": "def add(a, b):\n    return a + b\n",
            "tests/__init__.py": "",
            "tests/test_add.py": "import unittest\nfrom pkg import add\n"
                                 "class T(unittest.TestCase):\n    def test(self):\n        self.assertEqual(add(2, 3), 5)\n",
            "gen.py": "import json, os\nos.makedirs('out', exist_ok=True)\n"
                      "json.dump({'n': 5}, open('out/data.json', 'w'))\n",
            ".gitignore": "__pycache__/\n",
        })
        r = self.trr("run", "--", "python3", "-m", "unittest", "-q", cwd=proj)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(b"OK", r.stderr)
        self.run_ok(proj, "python3", "gen.py")
        with open(os.path.join(proj, "out", "data.json")) as f:
            self.assertEqual(json.load(f), {"n": 5})
        self.assertFalse(os.path.exists(os.path.join(proj, "pkg", "__pycache__")))

    def test_node_project_round_trip(self):
        if self.remote_sh("command -v node").returncode != 0:
            self.skipTest("node is not installed on the build host")
        proj = self.project({
            "package.json": '{"name":"t","version":"1.0.0","scripts":{"build":"node build.js"}}\n',
            "src/a.js": "export const a = 1;\n",
            "build.js": "const fs=require('fs');fs.mkdirSync('dist',{recursive:true});"
                        "fs.writeFileSync('dist/bundle.js', fs.readFileSync('src/a.js','utf8').toUpperCase());\n",
        })
        self.run_ok(proj, "node", "build.js")
        with open(os.path.join(proj, "dist", "bundle.js")) as f:
            self.assertEqual(f.read(), "EXPORT CONST A = 1;\n")

    # ------------------------------------------------------------ status and signals

    def test_exit_status(self):
        proj = self.project({"x": "1"})
        for code in (0, 1, 2, 7, 42, 126, 200):
            r = self.trr("run", "-q", "--", "sh", "-c", f"exit {code}", cwd=proj)
            self.assertEqual(r.returncode, code)
        r = self.trr("run", "-q", "--", "sh", "-c", "kill -TERM $$", cwd=proj)
        self.assertEqual(r.returncode, 128 + 15)
        r = self.trr("run", "-q", "--", "no-such-command-xyz", cwd=proj)
        self.assertEqual(r.returncode, 127)

    def test_ctrl_c_stops_remote_process(self):
        proj = self.project({"x": "1"})
        secs = 3000 + os.getpid() % 997
        marker = f"'^sleep {secs}$'"
        p = subprocess.Popen([TOOL, "run", "-q", "--", "sh", "-c", f'echo started; exec sleep {secs}'],
                             cwd=proj, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             start_new_session=True)
        self.assertEqual(p.stdout.readline(), b"started\n")
        self.assertEqual(self.remote_sh(f"pgrep -f {marker} >/dev/null").returncode, 0)
        t0 = time.monotonic()
        os.killpg(p.pid, signal.SIGINT)  # what a terminal does on Ctrl-C
        rc = p.wait(timeout=30)
        elapsed = time.monotonic() - t0
        self.assertIn(rc, (-signal.SIGINT, 130), p.stderr.read())
        self.assertLess(elapsed, 10 * TIME_SCALE)
        time.sleep(0.5)
        self.assertNotEqual(self.remote_sh(f"pgrep -f {marker}").returncode, 0, "remote sleep still running")
        report(f"ctrl-c to remote stop: {elapsed * 1000:.0f} ms")

    def test_sigterm_forwarded_and_trapped(self):
        proj = self.project({"x": "1"})
        p = subprocess.Popen([TOOL, "run", "-q", "--", "sh", "-c",
                              "trap 'echo cleanup; exit 3' TERM; echo ready; while :; do sleep 1; done"],
                             cwd=proj, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(p.stdout.readline(), b"ready\n")
        p.send_signal(signal.SIGTERM)
        rc = p.wait(timeout=30)
        self.assertEqual(p.stdout.read(), b"cleanup\n")
        self.assertEqual(rc, 3)

    def test_tty_mode(self):
        proj = self.project({"x": "1"})
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(proj)
            os.execve(TOOL, [TOOL, "run", "-q", "--tty", "--", "sh", "-c",
                             "stty size; test -t 0 && echo is-a-tty; echo waiting; sleep 300; echo not-reached"],
                      self.env)
        import fcntl, struct, termios
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 33, 101, 0, 0))
        buf = b""
        deadline = time.monotonic() + 30
        while b"waiting" not in buf and time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 1)
            if r:
                try:
                    buf += os.read(fd, 4096)
                except OSError:
                    break
        self.assertIn(b"is-a-tty", buf)
        self.assertIn(b"33 101", buf)
        os.write(fd, b"\x03")  # Ctrl-C typed on the terminal
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 1)
            if r:
                try:
                    chunk = os.read(fd, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                buf += chunk
        _, status = os.waitpid(pid, 0)
        self.assertNotIn(b"not-reached", buf)
        self.assertEqual(os.waitstatus_to_exitcode(status), 130)

    def test_terminal_stdin_without_tty(self):
        """Interactive use without --tty: typed input reaches the command and
        Ctrl-C on the local terminal stops it."""
        proj = self.project({"x": "1"})
        secs = 4000 + os.getpid() % 997
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(proj)
            os.execve(TOOL, [TOOL, "run", "-q", "--", "sh", "-c",
                             f"read line; echo got=$line; echo waiting; exec sleep {secs}"], self.env)
        os.write(fd, b"typed text\n")
        buf = b""
        deadline = time.monotonic() + 30
        while b"waiting" not in buf and time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 1)
            if r:
                try:
                    buf += os.read(fd, 4096)
                except OSError:
                    break
        self.assertIn(b"got=typed text", buf)
        os.write(fd, b"\x03")
        _, status = os.waitpid(pid, 0)
        self.assertIn(os.waitstatus_to_exitcode(status), (-signal.SIGINT, 130))
        time.sleep(0.5)
        self.assertNotEqual(self.remote_sh(f"pgrep -f '^sleep {secs}$'").returncode, 0)

    # ------------------------------------------------------------ data safety

    def test_binary_stdin_stdout_stderr(self):
        proj = self.project({"x": "1"})
        data = bytes(range(256)) * 4096
        r = self.trr("run", "-q", "--", "cat", cwd=proj, input=data)
        self.assertEqual(r.returncode, 0)
        self.assertEqual(r.stdout, data)
        r = self.trr("run", "-q", "--", "sh", "-c", "cat >&2", cwd=proj, input=data)
        self.assertEqual(r.stderr, data)
        self.assertEqual(r.stdout, b"")
        r = self.trr("run", "-q", "--", "sh", "-c", "head -c 10 >/dev/null; cat", cwd=proj, input=data)
        self.assertEqual(r.stdout, data[10:])

    def test_argument_quoting(self):
        proj = self.project({"x": "1"})
        args = [
            "plain", "with space", "  lead and trail  ", "it's", 'dq"in', "back\\slash", "\\", "",
            "new\nline", "\ttab", "-n", "--", "-e", "*", "?", "[ab]", "~", "~root", "$HOME", "${HOME}",
            "$(touch PWNED1)", "`touch PWNED2`", "; touch PWNED3", "&& touch PWNED4", "| touch PWNED5",
            "a'b\"c$d`e\\f", "!", "!!", "#comment", "{a,b}", "%s%n", "\\101", "\x01\x7f",
            "café", "\U0001f600", "x" * 5000,
        ]
        raw = [os.fsencode(a) for a in args] + [b"\xff\xfe\x80"]
        r = subprocess.run([TOOL, "run", "-q", "--", "sh", "-c", 'printf "%s\\0" "$@"', "sh"] + raw,
                           cwd=proj, env=self.env, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.split(b"\0")[:-1], raw)
        for n in range(1, 6):
            self.assertFalse(os.path.exists(os.path.join(proj, f"PWNED{n}")))
        tree = self.remote_tree(proj)
        self.assertNotEqual(self.remote_sh(f"ls {tree}/PWNED* 2>/dev/null").returncode, 0)

    def test_file_name_torture(self):
        names = ["sp ace.txt", "-leading-dash", "--double", "it's.txt", 'dq".txt', "star*.txt", "q?.txt",
                 "br[ack]et", "new\nline.txt", "back\\slash", "café.txt", "dir with space/inner file",
                 "#hash", "semi;colon", "$dollar", "`tick`"]
        proj = self.project({n: f"content of {n}\n" for n in names})
        r = self.run_ok(proj, "sh", "-c", 'find . -type f ! -path "./.git/*" ! -name .termios-remote-gen -print0',
                        extra=["-q"])
        got = sorted(x for x in r.stdout.split(b"\0") if x)
        want = sorted(b"./" + os.fsencode(n) for n in names)
        self.assertEqual(got, want)
        # Remote creates awkward names; they come back intact.
        self.run_ok(proj, "sh", "-c", 'for n in "$@"; do printf "%s" "$n" > "out-$n"; done', "sh",
                    "a b", "-x", "q'q", "n\nl", "*", extra=["-q"])
        for n in ("a b", "-x", "q'q", "n\nl", "*"):
            with open(os.path.join(proj, "out-" + n)) as f:
                self.assertEqual(f.read(), n)

    def test_symlink_outside_root_is_not_followed(self):
        proj = self.project({"x": "1"})
        secret_dir = tempfile.mkdtemp(dir=self.tmp)
        with open(os.path.join(secret_dir, "secret.txt"), "w") as f:
            f.write("do-not-send")
        # Relative, so the same path does not exist on the build host even
        # when the build host is this machine.
        os.symlink(os.path.relpath(os.path.join(secret_dir, "secret.txt"), proj), os.path.join(proj, "link"))
        r = self.run_ok(proj, "sh", "-c", "test -L link && echo is-link; cat link 2>/dev/null || echo unreadable",
                        extra=["-q"])
        self.assertNotIn(b"do-not-send", r.stdout)
        self.assertIn(b"is-link", r.stdout)

    def test_refuses_home_as_project(self):
        h = tempfile.mkdtemp(dir=self.tmp)
        os.mkdir(os.path.join(h, ".git"))
        r = self.trr("run", "--", "true", cwd=h, env={"HOME": h})
        self.assertEqual(r.returncode, 125)
        self.assertIn(b"refusing", r.stderr)

    # ------------------------------------------------------------ sync rules

    def test_sync_back_rules(self):
        proj = self.project({".gitignore": "build/\n*.o\n", "src.c": "int x;\n", "keep.txt": "local\n"})
        # Default: new and changed files come back; ignored ones do not.
        self.run_ok(proj, "sh", "-c", "echo gen > gen.txt; mkdir -p build; echo obj > build/a.o; echo o > b.o",
                    extra=["-q"])
        self.assertTrue(os.path.exists(os.path.join(proj, "gen.txt")))
        self.assertFalse(os.path.exists(os.path.join(proj, "build")))
        self.assertFalse(os.path.exists(os.path.join(proj, "b.o")))
        # Declared outputs, including one inside an ignored directory.
        r = self.run_ok(proj, "sh", "-c", "mkdir -p build; echo app > build/app; echo other > other.txt",
                        extra=["--back", "build/app"])
        with open(os.path.join(proj, "build", "app")) as f:
            self.assertEqual(f.read(), "app\n")
        self.assertFalse(os.path.exists(os.path.join(proj, "other.txt")))
        self.assertIn(b"outside declared outputs", r.stderr)
        self.assertIn(b"other.txt", r.stderr)
        # The undeclared remote file is removed from the mirror on the next sync.
        tree = self.remote_tree(proj)
        self.run_ok(proj, "true", extra=["-q"])
        self.assertNotEqual(self.remote_sh(f"test -e {tree}/other.txt").returncode, 0)
        # Size cap.
        r = self.run_ok(proj, "sh", "-c", "head -c 5000 /dev/zero > big.bin", extra=["--back-max", "1000"])
        self.assertFalse(os.path.exists(os.path.join(proj, "big.bin")))
        self.assertIn(b"copy-back limit", r.stderr)
        # Report only.
        r = self.run_ok(proj, "sh", "-c", "echo r > reported.txt", extra=["--back-report"])
        self.assertFalse(os.path.exists(os.path.join(proj, "reported.txt")))
        self.assertIn(b"would copy back reported.txt", r.stderr)
        # No copy back at all.
        self.run_ok(proj, "sh", "-c", "echo n > nob.txt", extra=["--no-back", "-q"])
        self.assertFalse(os.path.exists(os.path.join(proj, "nob.txt")))
        # Remote deletion is reported, the local file stays.
        r = self.run_ok(proj, "rm", "keep.txt")
        self.assertTrue(os.path.exists(os.path.join(proj, "keep.txt")))
        self.assertIn(b"deleted on the remote", r.stderr)

    def test_conflict_keeps_local_version(self):
        proj = self.project({"shared.txt": "original\n"})
        p = subprocess.Popen([TOOL, "run", "--", "sh", "-c", "echo remote > shared.txt; echo go; sleep 3"],
                             cwd=proj, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(p.stdout.readline(), b"go\n")
        with open(os.path.join(proj, "shared.txt"), "w") as f:
            f.write("phone edit\n")
        _, err = p.communicate(timeout=60)
        self.assertEqual(p.returncode, 0)
        with open(os.path.join(proj, "shared.txt")) as f:
            self.assertEqual(f.read(), "phone edit\n")
        self.assertIn(b"changed on both sides", err)
        r = self.run_ok(proj, "cat", "shared.txt", extra=["-q"])
        self.assertEqual(r.stdout, b"phone edit\n")

    def test_policy_file(self):
        proj = self.project({
            "src/a.c": "int a;\n", "secret.env": "TOKEN=x\n", "data/huge.bin": b"\0" * 100,
            "notes.tmp": "x",
        }, policy=textwrap.dedent("""
            [sync]
            exclude = ["secret.env", "*.tmp", "/data/"]
            back = ["dist/**"]
            [env]
            forward = ["MY_SETTING"]
            never = ["CFLAGS"]
        """))
        r = self.run_ok(proj, "sh", "-c",
                        "ls secret.env notes.tmp data 2>&1; mkdir -p dist/x; echo d > dist/x/out.js; echo u > undeclared.txt;"
                        " echo CFLAGS=${CFLAGS:-unset} MY_SETTING=${MY_SETTING:-unset} MY_TOKEN=${MY_TOKEN:-unset}"
                        " CC=${CC:-unset} TERMIOS_REMOTE=${TERMIOS_REMOTE:-unset}",
                        env={"CFLAGS": "-O3", "MY_SETTING": "on", "MY_TOKEN": "s3cret", "CC": "cc"})
        self.assertNotIn(b"TOKEN=x", r.stdout)
        self.assertEqual(r.stdout.count(b"No such file"), 3, r.stdout)
        self.assertIn(b"CFLAGS=unset MY_SETTING=on MY_TOKEN=unset CC=cc TERMIOS_REMOTE=1", r.stdout)
        self.assertTrue(os.path.exists(os.path.join(proj, "dist", "x", "out.js")))
        self.assertFalse(os.path.exists(os.path.join(proj, "undeclared.txt")))
        r = self.run_ok(proj, "sh", "-c", "echo ${GITHUB_TOKEN:-unset}", extra=["-q"], env={"GITHUB_TOKEN": "t"})
        self.assertEqual(r.stdout, b"unset\n")
        r = self.run_ok(proj, "sh", "-c", "echo ${GITHUB_TOKEN:-unset}", extra=["-q", "--env", "GITHUB_TOKEN"],
                        env={"GITHUB_TOKEN": "t"})
        self.assertEqual(r.stdout, b"t\n")

    def test_absolute_path_arguments_are_mapped(self):
        proj = self.project({"src/in.txt": "hello\n"})
        r = self.run_ok(proj, "cat", os.path.join(proj, "src", "in.txt"), extra=["-q"])
        self.assertEqual(r.stdout, b"hello\n")
        r = self.run_ok(proj, "sh", "-c", 'printf "%s\\n" "$1"', "sh", f"--file={proj}/src/in.txt", extra=["-q"])
        self.assertTrue(r.stdout.decode().endswith("/src/in.txt\n"))
        self.assertNotIn(proj.encode(), r.stdout)

    def test_working_directory_is_mirrored(self):
        proj = self.project({"a/b c/file": "x"})
        r = self.run_ok(proj + "/a/b c", "sh", "-c", "pwd; ls", extra=["-q"])
        lines = r.stdout.decode().splitlines()
        self.assertTrue(lines[0].endswith("/tree/a/b c"), lines)
        self.assertEqual(lines[1], "file")

    def test_platform_warning_for_foreign_executable(self):
        proj = self.project({"x": "1"})
        # A minimal 64-bit little-endian ELF header for RISC-V (e_machine 243).
        hdr = "\\177ELF\\002\\001\\001" + "\\000" * 9 + "\\002\\000\\363\\000"
        r = self.run_ok(proj, "sh", "-c", f"printf '{hdr}' > tool; head -c 64 /dev/zero >> tool; chmod +x tool")
        self.assertIn(b"tool is a riscv64 Linux", r.stderr)

    def test_dry_run(self):
        proj = self.project({"a.txt": "1"})
        r = self.trr("run", "--dry-run", "--", "make", "all", cwd=proj)
        self.assertEqual(r.returncode, 0)
        self.assertIn(b"would run on trr-test", r.stderr)
        self.assertIn(b"a.txt", r.stdout)

    # ------------------------------------------------------------ recovery

    def test_stale_remote_tree_is_resynced(self):
        proj = self.project({"a.txt": "one\n"})
        self.run_ok(proj, "true", extra=["-q"])
        tree = self.remote_tree(proj)
        self.assertEqual(self.remote_sh(f"rm -rf {tree}").returncode, 0)
        r = self.run_ok(proj, "cat", "a.txt", extra=["-q"])
        self.assertEqual(r.stdout, b"one\n")

    def test_missing_helper_is_reinstalled(self):
        proj = self.project({"a.txt": "one\n"})
        self.run_ok(proj, "true", extra=["-q"])
        self.assertEqual(self.remote_sh(f"rm -f {self.base}/lib/helper-*.sh").returncode, 0)
        r = self.run_ok(proj, "cat", "a.txt", extra=["-q"])
        self.assertEqual(r.stdout, b"one\n")

    def test_interrupted_sync_recovers(self):
        proj = self.project({"small.txt": "s\n"})
        with open(os.path.join(proj, "big.bin"), "wb") as f:
            f.write(os.urandom(24 * 1024 * 1024))
        p = subprocess.Popen([TOOL, "run", "-q", "--", "true"], cwd=proj,
                             env=dict(self.env, TERMIOS_REMOTE_RSYNC_ARGS="--bwlimit=2000"),
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
        time.sleep(3)
        os.killpg(p.pid, signal.SIGKILL)
        p.wait()
        r = self.run_ok(proj, "cksum", "big.bin", extra=["-q"])
        local = subprocess.run(["cksum", "big.bin"], cwd=proj, capture_output=True).stdout
        self.assertEqual(r.stdout, local)

    def test_concurrent_invocations(self):
        proj = self.project({"seed.txt": "0\n"})
        procs = []
        for i in range(6):
            # A local change makes every run sync while earlier commands are
            # running or copying back; the sync must not delete their outputs.
            with open(os.path.join(proj, f"trigger-{i}.txt"), "w") as f:
                f.write(f"{i}\n")
            procs.append(subprocess.Popen(
                [TOOL, "run", "-q", "--", "sh", "-c", f"echo {i} > out-{i}.txt; sleep 1; cat seed.txt"],
                cwd=proj, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE))
            time.sleep(0.2 * TIME_SCALE)
        for i, p in enumerate(procs):
            out, err = p.communicate(timeout=120)
            self.assertEqual(p.returncode, 0, err)
            self.assertEqual(out, b"0\n")
        for i in range(6):
            with open(os.path.join(proj, f"out-{i}.txt")) as f:
                self.assertEqual(f.read(), f"{i}\n")

    # ------------------------------------------------------------ fallback

    def test_unreachable_host_falls_back_to_local(self):
        with open(self.hosts_toml) as f:
            original = f.read()
        try:
            with open(self.hosts_toml, "a") as f:
                f.write('\n[hosts.dead]\nssh = "127.0.0.1"\nport = 9\nconnect_timeout = 2\n')
            proj = self.project({"a.txt": "1"})
            t0 = time.monotonic()
            r = self.trr("run", "--host", "dead", "--", "sh", "-c", "echo depth=$TERMIOS_REMOTE_DEPTH", cwd=proj)
            first = time.monotonic() - t0
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout, b"depth=1\n")
            self.assertIn(b"dead unreachable", r.stderr)
            self.assertIn(b"running sh locally", r.stderr)
            t0 = time.monotonic()
            r = self.trr("run", "--host", "dead", "--", "true", cwd=proj)
            cached = time.monotonic() - t0
            self.assertEqual(r.returncode, 0)
            self.assertLess(cached, 2.0 * TIME_SCALE)
            r = self.trr("run", "--host", "dead", "--no-local-fallback", "--", "true", cwd=proj)
            self.assertEqual(r.returncode, 125)
            r = self.trr("run", "-q", "--host", "dead", "--", "true", cwd=proj)
            self.assertEqual(r.stderr, b"")
            report(f"unreachable fallback: first {first * 1000:.0f} ms, cached {cached * 1000:.0f} ms")
        finally:
            with open(self.hosts_toml, "w") as f:
                f.write(original)

    # ------------------------------------------------------------ wrappers

    def test_wrappers(self):
        shims = os.path.join(self.tmp, "shims")
        r = self.trr("wrap", "make", "uname", text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        proj = self.project({"Makefile": "all:\n\t@echo remote=$${TERMIOS_REMOTE:-no}\n"},
                            policy='local = ["uname"]\n')
        env = {"PATH": shims + os.pathsep + self.env["PATH"]}
        r = subprocess.run(["make"], cwd=proj, env=dict(self.env, **env), capture_output=True)
        self.assertEqual(r.stdout, b"remote=1\n", r.stderr)
        r = subprocess.run(["sh", "-c", "uname -s"], cwd=proj, env=dict(self.env, **env), capture_output=True)
        self.assertEqual(r.stdout, os.uname().sysname.encode() + b"\n")
        r = subprocess.run(["make"], cwd=proj, env=dict(self.env, TERMIOS_REMOTE_OFF="1", **env),
                           capture_output=True)
        self.assertEqual(r.stdout, b"remote=no\n")
        outside = tempfile.mkdtemp(dir=self.tmp)
        with open(os.path.join(outside, "Makefile"), "w") as f:
            f.write("all:\n\t@echo remote=$${TERMIOS_REMOTE:-no}\n")
        r = subprocess.run(["make"], cwd=outside, env=dict(self.env, **env), capture_output=True)
        self.assertEqual(r.stdout, b"remote=no\n")
        r = self.trr("unwrap", "make", text=True)
        self.assertFalse(os.path.exists(os.path.join(shims, "make")))
        self.assertTrue(os.path.exists(os.path.join(shims, "uname")))
        self.trr("unwrap")
        self.assertFalse(os.path.exists(os.path.join(shims, "uname")))

    def test_shim_fallback_does_not_recurse(self):
        shims = os.path.join(self.tmp, "shims")
        self.trr("wrap", "make", "cc")
        try:
            with open(self.hosts_toml) as f:
                original = f.read()
            with open(self.hosts_toml, "a") as f:
                f.write('\n[hosts.dead2]\nssh = "127.0.0.1"\nport = 9\nconnect_timeout = 1\n')
            proj = self.project({"Makefile": "all:\n\t@cc --version >/dev/null && echo cc-ran-locally\n"},
                                policy='host = "dead2"\n')
            env = dict(self.env, PATH=shims + os.pathsep + self.env["PATH"])
            r = subprocess.run(["make"], cwd=proj, env=env, capture_output=True, timeout=60)
            self.assertEqual(r.stdout, b"cc-ran-locally\n", r.stderr)
            self.assertEqual(r.stderr.count(b"unreachable"), 1, r.stderr)
        finally:
            with open(self.hosts_toml, "w") as f:
                f.write(original)
            self.trr("unwrap")

    # ------------------------------------------------------------ measurements

    def test_no_change_overhead(self):
        proj = self.project({f"src/f{i}.c": f"int f{i};\n" for i in range(200)})
        self.run_ok(proj, "true", extra=["-q"])
        self.run_ok(proj, "true", extra=["-q"])
        samples = []
        for _ in range(10):
            t0 = time.monotonic()
            self.run_ok(proj, "true", extra=["-q"])
            samples.append(time.monotonic() - t0)
        r = self.run_ok(proj, "true", extra=["-q", "--timings"])
        timings = r.stderr.decode().strip().splitlines()[-1]
        t0 = time.monotonic()
        subprocess.run(["ssh", "-F", SSH_CONFIG, HOST, "true"], check=True)
        plain_ssh = time.monotonic() - t0
        med = statistics.median(samples)
        report(f"no-change overhead (200 files, {os.uname().machine}): median {med * 1000:.0f} ms, "
               f"min {min(samples) * 1000:.0f} ms, max {max(samples) * 1000:.0f} ms; "
               f"plain ssh without multiplexing {plain_ssh * 1000:.0f} ms; {timings}")
        self.assertLess(med, float(os.environ.get("TRR_OVERHEAD_LIMIT", "1.0")))

    # ------------------------------------------------------------ container

    def test_container_mode(self):
        image = os.environ.get("TRR_TEST_IMAGE")
        if not image:
            self.skipTest("TRR_TEST_IMAGE is not set")
        runtime = os.environ.get("TRR_TEST_RUNTIME", "docker")
        proj = self.project({"in.txt": "x\n"}, policy=f'[container]\nimage = "{image}"\nruntime = "{runtime}"\n')
        r = self.run_ok(proj + "", "sh", "-c", "pwd; cat /etc/alpine-release >/dev/null && echo alpine; "
                        "echo made > made.txt; cat in.txt", extra=["-q"], env={"CFLAGS": "-Ofast"})
        lines = r.stdout.decode().splitlines()
        self.assertEqual(lines[0], proj)
        self.assertEqual(lines[1:], ["alpine", "x"])
        with open(os.path.join(proj, "made.txt")) as f:
            self.assertEqual(f.read(), "made\n")
        r = self.run_ok(proj, "sh", "-c", "echo $CFLAGS; id -u", extra=["-q"], env={"CFLAGS": "-Ofast"})
        self.assertEqual(r.stdout.decode().splitlines()[0], "-Ofast")
        r = self.trr("run", "-q", "--", "sh", "-c", "exit 9", cwd=proj)
        self.assertEqual(r.returncode, 9)
        data = bytes(range(256)) * 512
        r = self.trr("run", "-q", "--", "cat", cwd=proj, input=data)
        self.assertEqual(r.stdout, data)
        r = self.trr("doctor", cwd=proj, text=True)
        self.assertIn(f"container runtime {runtime}", r.stdout)

    # ------------------------------------------------------------ jobs

    def _wait_state(self, proj, job, want, timeout=60):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r = self.trr("jobs", cwd=proj, text=True)
            for ln in r.stdout.splitlines():
                f = ln.split("\t")
                if f[0] == job and f[1].startswith(want):
                    return f[1]
            time.sleep(0.5)
        self.fail(f"job {job} never reached {want}: {r.stdout} {r.stderr}")

    def _jobs(self, backend):
        if backend == "tmux" and self.remote_sh("command -v tmux").returncode != 0:
            self.skipTest("tmux is not installed on the build host")
        proj = self.project({"in.txt": "x\n"}, policy=textwrap.dedent("""
            [jobs]
            notify = ["sh", "-c", "echo $TERMIOS_REMOTE_JOB:$TERMIOS_REMOTE_STATUS > notified.txt"]
        """))
        r = self.trr("start", "--name", "build1", "--backend", backend, "--", "sh", "-c",
                     "echo begin; sleep 2; echo done > job-out.txt; echo end; exit 5", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("job build1 started", r.stderr)
        # A slow client may first see the job after it ended.
        self._wait_state(proj, "build1", "", 10 * TIME_SCALE)
        r = self.trr("wait", "build1", "--pull", cwd=proj, text=True, timeout=120)
        self.assertEqual(r.returncode, 5, r.stderr)
        self.assertIn("exited 5", r.stdout)
        with open(os.path.join(proj, "job-out.txt")) as f:
            self.assertEqual(f.read(), "done\n")
        with open(os.path.join(proj, "notified.txt")) as f:
            self.assertEqual(f.read(), "build1:5\n")
        r = self.trr("logs", "build1", cwd=proj)
        self.assertIn(b"begin", r.stdout)
        self.assertIn(b"end", r.stdout)
        # A long job survives the client going away and can be stopped.
        r = self.trr("start", "--name", "long", "--backend", backend, "--", "sh", "-c",
                     "echo tick; sleep 600", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self._wait_state(proj, "long", "running", 10 * TIME_SCALE)
        subprocess.run(["ssh", "-F", SSH_CONFIG, "-o", f"ControlPath={self.tmp}/none", HOST, "true"])
        r = self.trr("stop", "long", cwd=proj, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        state = self._wait_state(proj, "long", "exited", 30 * TIME_SCALE)
        self.assertIn(state, ("exited 130", "exited 143", "exited 137"))
        # logs -f on a finished job ends by itself.
        r = self.trr("logs", "-f", "build1", cwd=proj, timeout=30)
        self.assertIn(b"end", r.stdout)
        # attach without a terminal follows the log of a finished job.
        r = self.trr("attach", "build1", cwd=proj, timeout=30)
        self.assertEqual(r.returncode, 0)
        self.assertIn(b"begin", r.stdout)
        r = self.trr("status", cwd=proj, text=True)
        self.assertIn("job       build1  exited 5", r.stdout)

    def test_jobs_nohup(self):
        self._jobs("nohup")

    def test_jobs_tmux(self):
        self._jobs("tmux")

    def test_tmux_attach(self):
        if self.remote_sh("command -v tmux").returncode != 0:
            self.skipTest("tmux is not installed on the build host")
        proj = self.project({"x": "1"})
        r = self.trr("start", "--name", "shell", "--backend", "tmux", "--", "sh", "-c",
                     "echo attached-ok; sleep 600", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self._wait_state(proj, "shell", "running", 10)
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(proj)
            os.execve(TOOL, [TOOL, "attach", "shell"], dict(self.env, TERM="xterm"))
        buf = b""
        deadline = time.monotonic() + 30
        while b"attached-ok" not in buf and time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 1)
            if r:
                try:
                    buf += os.read(fd, 65536)
                except OSError:
                    break
        self.assertIn(b"attached-ok", buf)
        os.write(fd, b"\x02d")  # tmux prefix, detach
        _, status = os.waitpid(pid, 0)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0)
        self.assertEqual(self.trr("stop", "shell", "--remove", cwd=proj).returncode, 0)

    # ------------------------------------------------------------ diagnostics

    def test_status_doctor_hosts_clean(self):
        proj = self.project({"a": "1"})
        self.run_ok(proj, "true", extra=["-q"])
        r = self.trr("status", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("reachable yes", r.stdout)
        r = self.trr("doctor", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("[ok] remote helper", r.stdout)
        r = self.trr("hosts", text=True)
        self.assertIn("* trr-test", r.stdout)
        tree = self.remote_tree(proj)
        r = self.trr("clean", cwd=proj, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotEqual(self.remote_sh(f"test -d {tree}").returncode, 0)
        self.run_ok(proj, "test", "-f", "a", extra=["-q"])


if __name__ == "__main__":
    unittest.main()
