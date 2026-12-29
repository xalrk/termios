#!/usr/bin/env python3
"""Probe what a filesystem supports, for the snapshot tool's design.

    python3 fscaps.py DIR [DIR...]

Prints one Markdown table per directory. Each row is a capability, "yes",
"no" or "partial", and a short detail. The probe works in a fresh
subdirectory of DIR and removes it afterwards. Standard library only.
"""

import errno
import fcntl
import os
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time

FICLONE = 0x40049409  # _IOW(0x94, 9, int), the same value on arm64 and x86-64


def _err(exc):
    if isinstance(exc, OSError) and exc.errno is not None:
        return errno.errorcode.get(exc.errno, str(exc.errno))
    return type(exc).__name__


def probe(base):
    rows = []

    def row(name, ok, detail=""):
        rows.append((name, {True: "yes", False: "no"}.get(ok, ok), detail))

    work = tempfile.mkdtemp(prefix="fscaps.", dir=base)
    try:
        a = os.path.join(work, "a")
        b = os.path.join(work, "b")
        os.mkdir(a)
        os.mkdir(b)
        src = os.path.join(a, "file")
        with open(src, "wb") as f:
            f.write(b"hello\n")

        # Hard link in the same directory and across directories.
        for label, dst in (("hard link, same directory", os.path.join(a, "link")),
                           ("hard link, across directories", os.path.join(b, "link"))):
            try:
                os.link(src, dst)
                st1, st2 = os.stat(src), os.stat(dst)
                same = st1.st_ino == st2.st_ino and st2.st_nlink == 2 + (label.endswith("directories"))
                with open(dst, "ab") as f:
                    f.write(b"x")
                shared = open(src, "rb").read() == open(dst, "rb").read()
                row(label, same and shared or "partial",
                    "nlink=%d, same inode=%s, data shared=%s" % (st2.st_nlink, st1.st_ino == st2.st_ino, shared))
            except OSError as e:
                row(label, False, _err(e))
        try:
            os.chmod(os.path.join(a, "link"), 0o600)
            row("mode shared between hard links",
                stat.S_IMODE(os.stat(src).st_mode) == 0o600, "chmod one name, read the other")
        except OSError as e:
            row("mode shared between hard links", False, _err(e))

        # Hard link to a symlink (linkat without AT_SYMLINK_FOLLOW).
        sl = os.path.join(a, "sym")
        os.symlink("file", sl)
        try:
            os.link(sl, os.path.join(b, "symlink-hardlink"), follow_symlinks=False)
            row("hard link to a symlink", os.path.islink(os.path.join(b, "symlink-hardlink")), "")
        except (OSError, NotImplementedError) as e:
            row("hard link to a symlink", False, _err(e))

        # Reflink through the FICLONE ioctl.
        clone = os.path.join(b, "clone")
        try:
            with open(src, "rb") as s, open(clone, "wb") as d:
                fcntl.ioctl(d.fileno(), FICLONE, s.fileno())
            row("reflink (FICLONE ioctl)", True, "")
        except OSError as e:
            row("reflink (FICLONE ioctl)", False, _err(e))
        try:
            os.copy_file_range  # noqa: B018
            with open(src, "rb") as s, open(os.path.join(b, "cfr"), "wb") as d:
                n = os.copy_file_range(s.fileno(), d.fileno(), 64)
            row("copy_file_range", n > 0, "%d bytes" % n)
        except (OSError, AttributeError) as e:
            row("copy_file_range", False, _err(e))
        for tool in ("cp",):
            path = shutil.which(tool)
            if not path:
                continue
            r = subprocess.run([path, "--reflink=always", src, os.path.join(b, "cpreflink")],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            row("`cp --reflink=always`", r.returncode == 0,
                r.stdout.decode(errors="replace").strip().rsplit(":", 1)[-1].strip()[:60] if r.stdout else "")

        # Sparse files.
        sp = os.path.join(a, "sparse")
        try:
            with open(sp, "wb") as f:
                f.seek(64 << 20)
                f.write(b"end")
            st = os.stat(sp)
            alloc = st.st_blocks * 512
            row("sparse files (allocation below size)", alloc < st.st_size // 2,
                "size=%d allocated=%d" % (st.st_size, alloc))
        except OSError as e:
            row("sparse files (allocation below size)", False, _err(e))
        try:
            fd = os.open(sp, os.O_RDONLY)
            try:
                data = os.lseek(fd, 0, os.SEEK_DATA)
                hole = os.lseek(fd, 0, os.SEEK_HOLE)
                row("SEEK_DATA / SEEK_HOLE", data > 0 or hole == 0, "first data at %d, first hole at %d" % (data, hole))
            finally:
                os.close(fd)
        except (OSError, AttributeError) as e:
            row("SEEK_DATA / SEEK_HOLE", False, _err(e))

        # Rename.
        r1 = os.path.join(a, "r1")
        r2 = os.path.join(a, "r2")
        with open(r1, "wb") as f:
            f.write(b"new")
        with open(r2, "wb") as f:
            f.write(b"old")
        ino = os.stat(r1).st_ino
        try:
            os.rename(r1, r2)
            ok = open(r2, "rb").read() == b"new" and not os.path.exists(r1)
            row("rename over an existing file", ok, "inode kept=%s" % (os.stat(r2).st_ino == ino))
        except OSError as e:
            row("rename over an existing file", False, _err(e))
        row("rename atomicity under a concurrent reader", *_rename_race(a))
        d1 = os.path.join(work, "d1")
        d2 = os.path.join(work, "d2")
        os.mkdir(d1)
        os.mkdir(d2)
        with open(os.path.join(d1, "f"), "w") as f:
            f.write("x")
        try:
            os.rename(d1, d2)
            row("rename directory over an empty directory", os.path.exists(os.path.join(d2, "f")), "")
        except OSError as e:
            row("rename directory over an empty directory", False, _err(e))
        os.mkdir(d1)
        try:
            os.rename(d1, d2)
            row("rename refuses a non-empty target directory", False, "succeeded")
        except OSError as e:
            row("rename refuses a non-empty target directory",
                e.errno in (errno.ENOTEMPTY, errno.EEXIST), _err(e))

        # fsync.
        try:
            fd = os.open(r2, os.O_RDWR)
            os.fsync(fd)
            os.fdatasync(fd)
            os.close(fd)
            row("fsync / fdatasync on a file", True, "")
        except OSError as e:
            row("fsync / fdatasync on a file", False, _err(e))
        try:
            fd = os.open(a, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
            os.fsync(fd)
            os.close(fd)
            row("fsync on a directory", True, "")
        except OSError as e:
            row("fsync on a directory", False, _err(e))

        # Timestamps.
        ns = 1_600_000_000_123_456_789
        try:
            os.utime(r2, ns=(ns, ns))
            got = os.stat(r2).st_mtime_ns
            row("set mtime with nanoseconds", got == ns,
                "read back %d (lost %d ns)" % (got, ns - got))
        except OSError as e:
            row("set mtime with nanoseconds", False, _err(e))
        try:
            os.utime(sl, ns=(ns, ns), follow_symlinks=False)
            row("set symlink mtime (lutimes)", os.lstat(sl).st_mtime_ns // 1000 == ns // 1000,
                "target mtime changed=%s" % (os.stat(sl).st_mtime_ns == ns))
        except (OSError, NotImplementedError) as e:
            row("set symlink mtime (lutimes)", False, _err(e))

        # Ownership and special files.
        try:
            os.chown(r2, 1234, 5678)
            st = os.stat(r2)
            row("chown to arbitrary ids", (st.st_uid, st.st_gid) == (1234, 5678), "uid=%d gid=%d" % (st.st_uid, st.st_gid))
        except OSError as e:
            row("chown to arbitrary ids", False, _err(e))
        try:
            os.lchown(sl, 4321, 8765)
            st = os.lstat(sl)
            row("lchown on a symlink", (st.st_uid, st.st_gid) == (4321, 8765), "")
        except OSError as e:
            row("lchown on a symlink", False, _err(e))
        try:
            os.chmod(r2, 0o7755)
            row("setuid, setgid and sticky bits", stat.S_IMODE(os.stat(r2).st_mode) == 0o7755,
                oct(stat.S_IMODE(os.stat(r2).st_mode)))
        except OSError as e:
            row("setuid, setgid and sticky bits", False, _err(e))
        fifo = os.path.join(a, "fifo")
        try:
            os.mkfifo(fifo)
            row("mkfifo", stat.S_ISFIFO(os.lstat(fifo).st_mode), "")
        except OSError as e:
            row("mkfifo", False, _err(e))
        dev = os.path.join(a, "dev")
        try:
            os.mknod(dev, 0o600 | stat.S_IFCHR, os.makedev(1, 3))
            st = os.lstat(dev)
            row("mknod character device", stat.S_ISCHR(st.st_mode) and st.st_rdev == os.makedev(1, 3),
                "rdev=%d:%d" % (os.major(st.st_rdev), os.minor(st.st_rdev)))
        except OSError as e:
            row("mknod character device", False, _err(e))
        try:
            import socket
            s = socket.socket(socket.AF_UNIX)
            sp_path = os.path.join(a, "sock")
            cwd = os.getcwd()
            os.chdir(a)
            try:
                s.bind("sock")
            finally:
                os.chdir(cwd)
            row("unix socket file", stat.S_ISSOCK(os.lstat(sp_path).st_mode), "")
            s.close()
        except OSError as e:
            row("unix socket file", False, _err(e))

        # Names.
        odd = [b"with space", b"new\nline", b"\xff\xfe-not-utf8", b"tab\there", "ünïcödé".encode(), b"x" * 255]
        bad = []
        for name in odd:
            p = os.path.join(os.fsencode(a), name)
            try:
                with open(p, "wb") as f:
                    f.write(b"1")
                if name not in os.listdir(os.fsencode(a)):
                    bad.append(repr(name[:12]))
            except OSError as e:
                bad.append("%r:%s" % (name[:12], _err(e)))
        row("odd file names (space, newline, non-UTF-8, 255 bytes)", not bad, ", ".join(bad))

        # Extended attributes.
        try:
            os.setxattr(r2, b"user.termios", b"1")
            row("extended attributes (user.*)", os.getxattr(r2, b"user.termios") == b"1", "")
        except (OSError, AttributeError) as e:
            row("extended attributes (user.*)", False, _err(e))

        # Locks.
        lockf = os.path.join(a, "lock")
        fd = os.open(lockf, os.O_RDWR | os.O_CREAT, 0o600)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            pid = os.fork()
            if pid == 0:
                signal.alarm(30)
                fd2 = os.open(lockf, os.O_RDWR)
                try:
                    fcntl.flock(fd2, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    os._exit(200)
                except OSError as e:
                    os._exit(min(e.errno or 199, 199))
            _, status = os.waitpid(pid, 0)
            code = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -1
            ok = code not in (200, -1)
            expected = code in (errno.EWOULDBLOCK, errno.EAGAIN)
            row("flock excludes another process", ok and (True if expected else "partial"),
                "second LOCK_NB got %s" % ("success" if code == 200 else "no answer" if code == -1
                                           else errno.errorcode.get(code, str(code))))
        except OSError as e:
            row("flock excludes another process", False, _err(e))
        finally:
            os.close(fd)

        # O_TMPFILE.
        try:
            fd = os.open(a, os.O_TMPFILE | os.O_WRONLY, 0o600)
            os.close(fd)
            row("O_TMPFILE", True, "")
        except (OSError, AttributeError) as e:
            row("O_TMPFILE", False, _err(e))

        # Inode numbers stable across rename (used by the stat cache).
        p1 = os.path.join(a, "ino1")
        open(p1, "w").close()
        i1 = os.stat(p1).st_ino
        os.rename(p1, os.path.join(b, "ino2"))
        row("inode number kept across rename", os.stat(os.path.join(b, "ino2")).st_ino == i1, "")

        # Large file write throughput (a rough number).
        big = os.path.join(a, "big")
        chunk = os.urandom(1 << 20)
        t0 = time.monotonic()
        with open(big, "wb") as f:
            for _ in range(16):
                f.write(chunk)
            f.flush()
            os.fsync(f.fileno())
        t1 = time.monotonic()
        row("sequential write, 16 MiB with fsync", True, "%.1f MiB/s" % (16 / max(t1 - t0, 1e-6)))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return rows


def _rename_race(d):
    """A reader opens the name repeatedly while a writer renames new files over it.

    Every read must return a complete old or new content, never ENOENT or a
    partial file."""
    target = os.path.join(d, "race")
    with open(target, "wb") as f:
        f.write(b"A" * 4096)
    pid = os.fork()
    if pid == 0:
        signal.alarm(120)
        try:
            for i in range(300):
                tmp = os.path.join(d, ".race.%d" % i)
                with open(tmp, "wb") as f:
                    f.write((b"B" if i % 2 else b"A") * 4096)
                os.rename(tmp, target)
        finally:
            os._exit(0)
    problems = 0
    reads = 0
    while True:
        done, _ = os.waitpid(pid, os.WNOHANG)
        try:
            with open(target, "rb") as f:
                data = f.read()
            reads += 1
            if len(data) != 4096 or data not in (b"A" * 4096, b"B" * 4096):
                problems += 1
        except FileNotFoundError:
            problems += 1
        if done:
            break
    return (problems == 0), "%d reads, %d missing or partial" % (reads, problems)


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    for base in argv[1:]:
        print("### `%s`\n" % base)
        print("| Capability | Result | Detail |")
        print("|---|---|---|")
        for name, ok, detail in probe(base):
            print("| %s | %s | %s |" % (name, ok, detail.replace("|", "/")))
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
