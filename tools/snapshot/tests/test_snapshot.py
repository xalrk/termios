"""Tests for termios snapshot. Standard library only.

    cd tools/snapshot/tests && python3 -m unittest -v test_snapshot

Runs natively and inside the Termios guest. Trees are built under TMPDIR,
which the guest runner points at the guest's own fakefs. TSNAP_REPORT names
a Markdown file for measurements. TSNAP_KILL_ROUNDS sets how many times the
interruption tests kill a process (default 4).
"""

import hashlib
import importlib.machinery
import importlib.util
import json
import os
import random
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(os.path.dirname(HERE), "termios-snapshot")
REPORT = os.environ.get("TSNAP_REPORT")
ROUNDS = int(os.environ.get("TSNAP_KILL_ROUNDS") or 4)
IS_ROOT = os.geteuid() == 0
MEASURE = {}


def load_module():
    loader = importlib.machinery.SourceFileLoader("termios_snapshot", TOOL)
    spec = importlib.util.spec_from_loader("termios_snapshot", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


def sha(data):
    return hashlib.sha256(data).hexdigest()


def fingerprint(root, mtimes=True, skip_git=False):
    """Everything a restore must reproduce, keyed by path bytes."""
    out = {}
    groups = {}
    root_b = os.fsencode(root)
    for dirpath, dirnames, filenames in os.walk(root_b):
        dirnames.sort()
        if skip_git and b".git" in dirnames:
            dirnames.remove(b".git")
        for name in [b""] + sorted(dirnames + filenames) if dirpath == root_b else sorted(dirnames + filenames):
            p = os.path.join(dirpath, name) if name else dirpath
            rel = os.path.relpath(p, root_b)
            st = os.lstat(p)
            rec = {"type": stat.S_IFMT(st.st_mode), "mode": stat.S_IMODE(st.st_mode)}
            if IS_ROOT:
                rec["owner"] = (st.st_uid, st.st_gid)
            if stat.S_ISREG(st.st_mode):
                with open(p, "rb") as f:
                    rec["sha"] = sha(f.read())
                rec["size"] = st.st_size
                if mtimes:
                    rec["mtime"] = st.st_mtime_ns
                if st.st_nlink > 1:
                    groups.setdefault(st.st_ino, []).append(rel)
            elif stat.S_ISLNK(st.st_mode):
                rec["link"] = os.readlink(p)
            elif stat.S_ISDIR(st.st_mode) and mtimes:
                rec["mtime"] = st.st_mtime_ns
            if stat.S_ISLNK(st.st_mode):
                rec.pop("mode")  # symlink modes are not meaningful
            out[rel] = rec
    out[b"<hardlinks>"] = sorted(sorted(g) for g in groups.values() if len(g) > 1)
    return out


def diff_fp(a, b):
    lines = []
    for k in sorted(set(a) | set(b)):
        if a.get(k) != b.get(k):
            lines.append("%r: %r != %r" % (k, a.get(k), b.get(k)))
    return "\n".join(lines[:30])


def write(path, data, mode=None, mtime=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    if mode is not None:
        os.chmod(path, mode)
    if mtime is not None:
        os.utime(path, ns=(mtime, mtime))


def build_odd_tree(root):
    """Symlinks, hard links, odd names, permissions, a large and a sparse file."""
    rb = os.fsencode(root)
    os.makedirs(os.path.join(root, "proj", "src", "deep", "er"))
    write(os.path.join(root, "proj", "README"), b"readme\n", 0o644, 1_500_000_000_123_456_789)
    write(os.path.join(root, "proj", "src", "main.c"), b"int main(void){return 0;}\n", 0o600)
    write(os.path.join(root, "proj", "run.sh"), b"#!/bin/sh\necho hi\n", 0o755)
    write(os.path.join(root, "proj", "with space.txt"), b"space\n")
    write(os.path.join(root, "proj", "new\nline"), b"newline\n")
    write(os.fsdecode(os.path.join(rb, b"proj", b"latin1-\xe9\xff")), b"not utf-8 name\n")
    write(os.path.join(root, "proj", "ünicöde ☃"), b"unicode\n")
    write(os.path.join(root, "proj", "empty"), b"")
    os.mkdir(os.path.join(root, "proj", "emptydir"))
    write(os.path.join(root, "proj", "src", "deep", "er", "leaf"), b"leaf\n")
    os.symlink("README", os.path.join(root, "proj", "link-rel"))
    os.symlink("/nonexistent/target", os.path.join(root, "proj", "link-dangling"))
    os.symlink("src/deep", os.path.join(root, "proj", "link-dir"))
    os.link(os.path.join(root, "proj", "README"), os.path.join(root, "proj", "hard-same-dir"))
    os.link(os.path.join(root, "proj", "README"), os.path.join(root, "proj", "src", "deep", "hard-other-dir"))
    os.mkfifo(os.path.join(root, "proj", "fifo"), 0o640)
    write(os.path.join(root, "proj", "setuid"), b"suid\n", 0o4755)
    os.makedirs(os.path.join(root, "proj", "sticky"))
    os.chmod(os.path.join(root, "proj", "sticky"), 0o1777)
    os.chmod(os.path.join(root, "proj", "src", "deep"), 0o750)
    rnd = random.Random(7)
    write(os.path.join(root, "proj", "large.bin"), bytes(rnd.getrandbits(8) for _ in range(256 * 1024)) * 40)
    with open(os.path.join(root, "proj", "sparse.img"), "wb") as f:
        f.seek(12 << 20)
        f.write(b"tail")
    if IS_ROOT:
        os.chown(os.path.join(root, "proj", "src", "main.c"), 1234, 5678)
        os.lchown(os.path.join(root, "proj", "link-rel"), 4321, 8765)
    # Cache directories that are excluded by default.
    write(os.path.join(root, "proj", "node_modules", "pkg", "index.js"), b"module.exports = 1\n")
    write(os.path.join(root, "proj", "target", "debug", "app"), b"\x7fELF")


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="tsnap-test.")
        self.home = os.path.join(self.tmp, "home")
        os.mkdir(self.home)
        self.store = os.path.join(self.tmp, "store")
        self.env = dict(os.environ)
        self.env.update({"HOME": self.home, "TERMIOS_SNAPSHOT_STORE": self.store,
                         "XDG_CONFIG_HOME": os.path.join(self.tmp, "config"),
                         "XDG_STATE_HOME": os.path.join(self.tmp, "state"), "LC_ALL": "C.UTF-8"})
        self.env.pop("TERMIOS_SNAPSHOT_TEST_DELAY", None)
        self.env.pop("TERMIOS_SNAPSHOT_CONFIG", None)

    def tearDown(self):
        subprocess.run(["chmod", "-R", "u+rwx", self.tmp], stderr=subprocess.DEVNULL)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def snap(self, *args, ok=True, env=None, input=None):
        e = dict(self.env)
        if env:
            e.update(env)
        r = subprocess.run([sys.executable, TOOL] + list(args), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, env=e, cwd=self.home, input=input)
        if ok is True and r.returncode != 0:
            self.fail("termios snapshot %s failed (%d):\n%s\n%s" % (
                " ".join(args), r.returncode, r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")))
        if ok is False and r.returncode == 0:
            self.fail("termios snapshot %s succeeded unexpectedly:\n%s" % (" ".join(args), r.stdout.decode()))
        return r

    def out(self, *args, **kw):
        return self.snap(*args, **kw).stdout.decode(errors="replace")

    def config(self, text):
        os.makedirs(os.path.join(self.tmp, "config", "termios"), exist_ok=True)
        with open(os.path.join(self.tmp, "config", "termios", "snapshot.conf"), "w") as f:
            f.write(text)

    def all_objects_intact(self):
        objdir = os.path.join(self.store, "objects")
        bad = []
        for sub in os.listdir(objdir):
            d = os.path.join(objdir, sub)
            if not os.path.isdir(d):
                continue
            for n in os.listdir(d):
                with open(os.path.join(d, n), "rb") as f:
                    if sha(f.read()) != sub + n:
                        bad.append(sub + n)
        return bad


class RoundTrip(Base):
    def test_odd_tree_round_trip(self):
        build_odd_tree(self.home)
        before = fingerprint(self.home)
        t0 = time.monotonic()
        self.snap("create", "base")
        MEASURE["create, odd tree (%d entries, 10 MiB)" % len(before)] = time.monotonic() - t0
        self.assertIn("base", self.out("list"))
        info = json.loads(self.out("show", "base", "--json"))
        self.assertEqual(info["roots"], [self.home])
        files = self.out("show", "base", "--files")
        self.assertNotIn("node_modules", files)
        self.assertNotIn("proj/target", files)
        self.assertEqual(self.out("diff", "base"), "")
        p = lambda *a: os.path.join(self.home, "proj", *a)
        # Mutate everything that can be mutated.
        with open(p("README"), "ab") as f:
            f.write(b"more\n")
        os.unlink(p("with space.txt"))
        write(p("added file"), b"new\n")
        os.chmod(p("run.sh"), 0o700)
        os.unlink(p("link-rel"))
        os.symlink("elsewhere", p("link-rel"))
        shutil.rmtree(p("src", "deep", "er"))
        write(p("src", "deep", "er"), b"now a file\n")
        os.unlink(p("empty"))
        os.mkdir(p("empty"))
        write(p("empty", "inside"), b"x")
        os.unlink(os.fsdecode(os.path.join(os.fsencode(p()), b"latin1-\xe9\xff")))
        with open(p("large.bin"), "r+b") as f:
            f.seek(5 << 20)
            f.write(b"changed in the middle")
        write(p("node_modules", "pkg", "index.js"), b"module.exports = 2\n")
        changes = self.out("diff", "base")
        for code, name in (("M", "README"), ("D", "with space.txt"), ("A", "added file"), ("m", "run.sh"),
                           ("m", "link-rel"), ("T", "er"), ("T", "empty"), ("M", "large.bin")):
            self.assertTrue(any(l.startswith(code + " ") and l.endswith(name) for l in changes.splitlines()),
                            "%s %s missing in:\n%s" % (code, name, changes))
        self.assertNotIn("node_modules", changes)
        dry = self.out("restore", "base", "--dry-run")
        self.assertIn("would restore", dry)
        self.assertNotEqual(fingerprint(self.home), before)
        t0 = time.monotonic()
        out = self.out("restore", "base")
        MEASURE["restore, odd tree"] = time.monotonic() - t0
        self.assertIn("safety snapshot: pre-restore-", out)
        after = fingerprint(self.home)
        # The excluded cache directory is left as it was.
        nm = b"proj/node_modules/pkg/index.js"
        self.assertNotEqual(after.pop(nm)["sha"], before.pop(nm)["sha"])
        self.assertEqual(before, after, diff_fp(before, after))
        self.assertEqual(self.out("diff", "base"), "")
        self.assertEqual(self.snap("diff", "base", "--quiet").returncode, 0)
        sp = os.stat(p("sparse.img"))
        MEASURE["sparse.img after restore: size / allocated"] = "%d / %d" % (sp.st_size, sp.st_blocks * 512)
        self.assertIn("0 problems", self.out("verify"))
        # The safety snapshot brings the mutated state back.
        safety = [l.split()[0] for l in self.out("list").splitlines() if l.startswith("pre-restore-")][0]
        self.snap("restore", safety, "--no-safety")
        self.assertTrue(os.path.exists(p("added file")))
        with open(p("large.bin"), "rb") as f:
            f.seek(5 << 20)
            self.assertEqual(f.read(21), b"changed in the middle")

    def test_partial_restore_dry_run_and_to(self):
        build_odd_tree(self.home)
        self.snap("create", "s1")
        p = lambda *a: os.path.join(self.home, "proj", *a)
        write(p("src", "main.c"), b"broken\n")
        write(p("README"), b"also changed\n")
        write(p("src", "extra.c"), b"extra\n")
        fp = fingerprint(self.home)
        self.out("restore", "s1", p("src"), "--dry-run")
        self.assertEqual(fingerprint(self.home), fp, "dry run changed files")
        self.snap("restore", "s1", p("src"))
        with open(p("src", "main.c"), "rb") as f:
            self.assertEqual(f.read(), b"int main(void){return 0;}\n")
        self.assertFalse(os.path.exists(p("src", "extra.c")))
        with open(p("README"), "rb") as f:
            self.assertEqual(f.read(), b"also changed\n", "a path outside the selection was restored")
        # --no-delete keeps files the snapshot does not have.
        write(p("src", "extra.c"), b"extra\n")
        self.snap("restore", "s1", p("src"), "--no-delete", "--no-safety")
        self.assertTrue(os.path.exists(p("src", "extra.c")))
        # --to restores into another directory.
        dest = os.path.join(self.tmp, "elsewhere")
        self.snap("restore", "s1", "--to", dest)
        copy = os.path.join(dest, self.home.lstrip("/"), "proj", "README")
        with open(copy, "rb") as f:
            self.assertEqual(f.read(), b"readme\n")

    def test_excludes_and_gitignore(self):
        write(os.path.join(self.home, "p", "keep.txt"), b"k")
        write(os.path.join(self.home, "p", "build", "out.o"), b"o")
        write(os.path.join(self.home, "p", "logs", "a.log"), b"l")
        write(os.path.join(self.home, "p", "logs", "important.log"), b"i")
        write(os.path.join(self.home, "p", "sub", ".gitignore"), b"*.tmp\n")
        write(os.path.join(self.home, "p", "sub", "x.tmp"), b"t")
        write(os.path.join(self.home, "p", "sub", "x.txt"), b"t")
        write(os.path.join(self.home, "p", ".gitignore"), b"/build/\n*.log\n!important.log\n")
        write(os.path.join(self.home, "p", "node_modules", "m.js"), b"m")
        self.snap("create", "gi", "--gitignore", os.path.join(self.home, "p"))
        files = self.out("show", "gi", "--files")
        for present in ("keep.txt", "important.log", "x.txt", ".gitignore"):
            self.assertIn(present, files)
        for absent in ("out.o", "a.log", "x.tmp", "node_modules"):
            self.assertNotIn(absent, files)
        self.snap("create", "plain", os.path.join(self.home, "p"), "--no-default-excludes", "--exclude", "logs")
        files = self.out("show", "plain", "--files")
        self.assertIn("node_modules/m.js", files)
        self.assertIn("out.o", files)
        self.assertNotIn("a.log", files)


class Dedup(Base):
    def test_deduplication(self):
        rnd = random.Random(1)
        for i in range(40):
            write(os.path.join(self.home, "src", "f%02d.txt" % i), bytes(rnd.getrandbits(8) for _ in range(20000)))
        big = bytes(rnd.getrandbits(8) for _ in range(1 << 20)) * 12
        write(os.path.join(self.home, "big.bin"), big)
        # The same content under another name is stored once.
        write(os.path.join(self.home, "copy-of-big.bin"), big)
        self.snap("create", "a")
        ia = json.loads(self.out("show", "a", "--json"))
        self.assertLess(ia["new_bytes"], ia["bytes"] * 0.6, "identical files were stored twice")
        with open(os.path.join(self.home, "src", "f07.txt"), "ab") as f:
            f.write(b"edit")
        with open(os.path.join(self.home, "big.bin"), "r+b") as f:
            f.seek(6 << 20)
            f.write(b"one byte region changed")
        t0 = time.monotonic()
        self.snap("create", "b")
        MEASURE["create, second snapshot with 2 changed files (%d files, %.1f MiB)" % (
            ia["files"], ia["bytes"] / 1048576)] = time.monotonic() - t0
        ib = json.loads(self.out("show", "b", "--json"))
        # One 4 MiB chunk of the big file plus the small file.
        self.assertLessEqual(ib["new_bytes"], (4 << 20) + 30000)
        self.assertEqual(ib["reused"], ia["files"] - 2 - 2)  # all but 2 changed files, the root and src/
        self.snap("create", "c")
        ic = json.loads(self.out("show", "c", "--json"))
        self.assertEqual(ic["new_bytes"], 0)
        logical = ia["bytes"] + ib["bytes"] + ic["bytes"]
        stored = sum(os.path.getsize(os.path.join(dp, n))
                     for dp, _, fn in os.walk(os.path.join(self.store, "objects")) for n in fn)
        ratio = logical / stored
        MEASURE["deduplication ratio, 3 snapshots (logical / stored)"] = "%.2f (%.1f MiB / %.1f MiB)" % (
            ratio, logical / 1048576, stored / 1048576)
        self.assertGreater(ratio, 4.0)


class Interruption(Base):
    def make_tree(self, n, tag):
        for i in range(n):
            write(os.path.join(self.home, "d%d" % (i % 7), "file%03d" % i), (tag * 500) + b"%d" % i)

    def run_killed(self, args, delay, frac, env=None):
        e = dict(self.env)
        e["TERMIOS_SNAPSHOT_TEST_DELAY"] = str(delay)
        if env:
            e.update(env)
        proc = subprocess.Popen([sys.executable, TOOL] + args, env=e, cwd=self.home,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(frac)
        killed = proc.poll() is None
        if killed:
            os.kill(proc.pid, signal.SIGKILL)
        proc.wait()
        return killed

    def timed_run(self, args, delay):
        t0 = time.monotonic()
        self.snap(*args, env={"TERMIOS_SNAPSHOT_TEST_DELAY": str(delay)})
        return time.monotonic() - t0

    def test_interrupted_create(self):
        self.make_tree(150, b"A")
        delay = 0.004
        full = self.timed_run(["create", "full"], delay)
        self.make_tree(150, b"B")  # new content, so the next creates write objects
        rnd = random.Random(11)
        kills = 0
        for r in range(ROUNDS):
            name = "killed%d" % r
            if self.run_killed(["create", name], delay, rnd.uniform(0.1, 0.95) * full):
                kills += 1
            names = [i["name"] for i in map(json.loads, self.out("list", "--json").splitlines())]
            # Visible only when complete: either absent, or complete and valid.
            if name in names:
                self.assertIn("0 problems", self.out("verify", name))
            self.assertEqual(self.all_objects_intact(), [], "a partial object is visible")
            self.assertIn("0 problems", self.out("verify"))
        self.assertGreater(kills, 0, "no create was interrupted; the tree is too small")
        status = self.out("status")
        MEASURE["interrupted creates (kill -9)"] = "%d of %d rounds killed mid-way" % (kills, ROUNDS)
        # The next create finishes, reusing what the killed ones stored.
        self.snap("create", "after")
        info = json.loads(self.out("show", "after", "--json"))
        self.assertLess(info["new_bytes"], 150 * 510, status)
        self.snap("gc")
        self.assertNotIn("leftovers", self.out("status"))
        self.assertIn("0 problems", self.out("verify"))
        self.snap("diff", "after", "--quiet")

    def test_interrupted_restore(self):
        self.make_tree(150, b"A")
        self.snap("create", "a")
        fp_a = fingerprint(self.home, mtimes=False)
        delay = 0.004
        rnd = random.Random(5)
        kills = 0
        for r in range(ROUNDS):
            # State B: every file changed, some deleted, some added.
            self.make_tree(150, b"B")
            for i in range(0, 150, 10):
                p = os.path.join(self.home, "d%d" % (i % 7), "file%03d" % i)
                if os.path.exists(p):
                    os.unlink(p)
            write(os.path.join(self.home, "d1", "added-%d" % r), b"added")
            fp_b = fingerprint(self.home, mtimes=False)
            full = self.timed_run(["restore", "a", "--dry-run"], 0) + 150 * delay
            if self.run_killed(["restore", "a"], delay, rnd.uniform(0.3, 1.0) * full):
                kills += 1
                st = self.out("status")
                if "interrupted restore" not in st:
                    continue  # killed while taking the safety snapshot
                # Every file is the old or the new version, never partial.
                fp = fingerprint(self.home, mtimes=False)
                for k, v in fp.items():
                    if k == b"<hardlinks>":
                        continue
                    self.assertIn(v, (fp_a.get(k), fp_b.get(k)), "partial file %r" % k)
                self.snap("create", "x", ok=False)  # refused until the restore is finished
                self.snap("restore", "--resume")
            else:
                self.snap("restore", "--resume", ok=None)
            self.assertNotIn("interrupted restore", self.out("status"))
            leftovers = [n for _, _, fn in os.walk(self.home) for n in fn if n.startswith(".tsnap-tmp-")]
            self.assertEqual(leftovers, [])
            self.assertEqual(fingerprint(self.home, mtimes=False), fp_a,
                             diff_fp(fingerprint(self.home, mtimes=False), fp_a))
            self.assertEqual(self.snap("diff", "a", "--quiet").returncode, 0)
        MEASURE["interrupted restores (kill -9)"] = "%d of %d rounds killed mid-way" % (kills, ROUNDS)
        self.assertGreater(kills, 0)
        self.assertIn("0 problems", self.out("verify"))


class Locking(Base):
    def test_busy_store(self):
        write(os.path.join(self.home, "f"), b"x")
        self.snap("create", "one")
        import fcntl
        fd = os.open(os.path.join(self.store, "lock"), os.O_RDWR)
        fcntl.flock(fd, fcntl.LOCK_EX)
        try:
            r = self.snap("create", "two", "--wait", "1", ok=False)
            self.assertIn(b"busy", r.stderr)
            # Readers do not need the lock.
            self.assertIn("one", self.out("list"))
        finally:
            os.close(fd)
        self.snap("create", "two")


class Integrity(Base):
    def test_verify_detects_damage(self):
        write(os.path.join(self.home, "f"), b"precious data\n")
        self.snap("create", "s")
        h = sha(b"precious data\n")
        obj = os.path.join(self.store, "objects", h[:2], h[2:])
        os.chmod(obj, 0o644)
        with open(obj, "wb") as f:
            f.write(b"bit rot\n")
        r = self.snap("verify", ok=False)
        self.assertIn(b"damaged", r.stdout)
        write(os.path.join(self.home, "f"), b"current\n")
        self.snap("restore", "s", "--no-safety", ok=False)
        with open(os.path.join(self.home, "f"), "rb") as f:
            self.assertEqual(f.read(), b"current\n", "a damaged object was written over a file")
        self.snap("restore", "--abandon")

    def test_browse_view(self):
        write(os.path.join(self.home, "a", "f"), b"view me\n")
        self.snap("create", "s")
        view = os.path.join(self.tmp, "view")
        out = self.out("browse", "s", view)
        self.assertIn("hard links", out)
        with open(os.path.join(view, self.home.lstrip("/"), "a", "f"), "rb") as f:
            self.assertEqual(f.read(), b"view me\n")


class Retention(Base):
    def test_plan_prune(self):
        mod = load_module()
        now = time.time()
        infos = [{"name": "s%02d" % i, "created": now - i * 1800} for i in range(48)]  # every 30 min, 24 h
        keep = mod.plan_prune(infos, {"keep-last": 3, "keep-hourly": 6, "keep-daily": 0, "keep-weekly": 0})
        self.assertIn("s00", keep)
        self.assertIn("s02", keep)
        self.assertLessEqual(len(keep), 3 + 6)
        self.assertGreaterEqual(len(keep), 6)
        infos.append({"name": "pinned", "created": now - 90 * 86400, "pinned": True})
        keep = mod.plan_prune(infos, {"keep-last": 1, "keep-hourly": 0, "keep-daily": 2, "keep-weekly": 0})
        self.assertIn("pinned", keep)
        self.assertIn("s00", keep)

    def test_prune_and_size_budget(self):
        rnd = random.Random(3)
        for i in range(5):
            write(os.path.join(self.home, "f%d" % i), bytes(rnd.getrandbits(8) for _ in range(100000)))
            self.snap("create", "s%d" % i)
        self.snap("pin", "s0")
        self.snap("prune", "--keep-last", "2", "--keep-hourly", "0", "--keep-daily", "0")
        names = [json.loads(l)["name"] for l in self.out("list", "--json").splitlines()]
        self.assertEqual(names, ["s0", "s3", "s4"])
        self.assertIn("0 problems", self.out("verify"))
        # A size budget below the store size deletes the oldest unpinned
        # snapshots, never the newest.
        self.snap("prune", "--keep-last", "10", "--max-size", "1K")
        names = [json.loads(l)["name"] for l in self.out("list", "--json").splitlines()]
        self.assertEqual(names, ["s0", "s4"])

    def test_auto(self):
        write(os.path.join(self.home, "work", "a"), b"1")
        self.config("auto-keep-last = 2\nauto-keep-hourly = 0\nauto-keep-daily = 0\n")
        self.assertIn("created auto-", self.out("auto", "--reason", "first"))
        self.assertIn("nothing changed", self.out("auto"))
        write(os.path.join(self.home, "work", "a"), b"2")
        self.out("auto")
        write(os.path.join(self.home, "work", "a"), b"3")
        r = self.snap("auto", "--", "sh", "-c", "exit 7", ok=None)
        self.assertEqual(r.returncode, 7)
        names = [json.loads(l)["name"] for l in self.out("list", "--json").splitlines()]
        self.assertEqual(len(names), 2, names)
        self.assertIn("younger than", self.out("auto", "--min-interval", "3600"))


@unittest.skipUnless(shutil.which("git"), "git is not installed")
class GitMode(Base):
    def git(self, *args, check=True):
        r = subprocess.run(["git", "-C", self.repo] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=dict(self.env, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
                                    GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid"))
        if check and r.returncode != 0:
            self.fail("git %s: %s" % (args, r.stderr.decode()))
        return r.stdout

    def state(self):
        with open(os.path.join(self.repo, ".git", "index"), "rb") as f:
            index = sha(f.read())
        return {"index": index, "status": self.git("status", "--porcelain=v1", "-z", "--untracked-files=all"),
                "head": self.git("rev-parse", "HEAD"), "branch": self.git("symbolic-ref", "HEAD"),
                "stash": self.git("stash", "list"), "refs": self.git("for-each-ref", "refs/heads", "refs/tags")}

    def test_git_snapshot_leaves_index_and_tree_alone(self):
        self.repo = os.path.join(self.home, "repo")
        os.mkdir(self.repo)
        self.git("init", "-q", "-b", "main")
        write(os.path.join(self.repo, "tracked.txt"), b"v1\n")
        write(os.path.join(self.repo, "staged.txt"), b"s1\n")
        write(os.path.join(self.repo, ".gitignore"), b"*.ignored\n")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "one")
        write(os.path.join(self.repo, "staged.txt"), b"s2 staged\n")
        self.git("add", "staged.txt")
        write(os.path.join(self.repo, "tracked.txt"), b"v2 unstaged\n")
        write(os.path.join(self.repo, "untracked.txt"), b"untracked\n")
        write(os.path.join(self.repo, "x.ignored"), b"ignored\n")
        before = self.state()
        fp_before = fingerprint(self.repo, mtimes=False, skip_git=True)
        t0 = time.monotonic()
        out = self.out("create", "--git", "g1", self.repo)
        MEASURE["create --git, small repository"] = time.monotonic() - t0
        self.assertIn("git commit", out)
        self.assertEqual(self.state(), before, "git mode changed the index, status, HEAD, branch or stash")
        self.assertEqual(fingerprint(self.repo, mtimes=False, skip_git=True), fp_before)
        commit = self.git("rev-parse", "refs/termios/snapshots/g1").decode().strip()
        tree_files = self.git("ls-tree", "-r", "--name-only", commit).decode().split()
        self.assertIn("untracked.txt", tree_files)
        self.assertNotIn("x.ignored", tree_files)
        # Break the working tree.
        write(os.path.join(self.repo, "tracked.txt"), b"broken\n")
        os.unlink(os.path.join(self.repo, "untracked.txt"))
        write(os.path.join(self.repo, "junk.txt"), b"junk\n")
        os.chmod(os.path.join(self.repo, "staged.txt"), 0o755)
        changes = self.out("diff", "g1")
        self.assertIn("M ", changes)
        self.assertIn("D %s" % os.path.join(self.repo, "untracked.txt"), changes)
        self.assertIn("A %s" % os.path.join(self.repo, "junk.txt"), changes)
        self.out("restore", "g1")
        self.assertEqual(fingerprint(self.repo, mtimes=False, skip_git=True), fp_before)
        st = self.state()
        self.assertEqual(st["status"], before["status"])
        self.assertEqual(st["head"], before["head"])
        self.assertEqual(st["index"], before["index"])
        names = [json.loads(l) for l in self.out("list", "--json").splitlines()]
        self.assertTrue(any(i.get("safety_for") == "g1" for i in names))
        # Deleting the snapshot deletes its ref.
        self.snap("delete", "g1")
        self.assertEqual(self.git("rev-parse", "-q", "--verify", "refs/termios/snapshots/g1", check=False), b"")


def tearDownModule():
    if not REPORT:
        return
    with open(REPORT, "a") as f:
        f.write("## termios snapshot measurements\n\n")
        f.write("Python %s on %s, running as %s.\n\n" % (sys.version.split()[0], os.uname().machine,
                                                        "root" if IS_ROOT else "a user"))
        f.write("| Measurement | Value |\n|---|---|\n")
        for k, v in MEASURE.items():
            f.write("| %s | %s |\n" % (k, ("%.2f s" % v) if isinstance(v, float) else v))
        f.write("\n")


if __name__ == "__main__":
    unittest.main()
