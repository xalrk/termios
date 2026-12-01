#!/usr/bin/env python3
"""Summarise failing system calls in an ISH_SYSTRACE=1 log.

Usage: systrace-errors.py LOG   (- reads standard input)

Prints one line per (syscall, errno) pair with its count, plus the
"missing syscall" and "stub syscall" lines the kernel prints, so the first
unsupported call a program hits is easy to find. Standard library only.
"""
import collections
import errno
import io
import re
import sys

# AArch64 Linux syscall numbers for the calls these programs commonly make.
NAMES = {
    17: 'getcwd', 19: 'eventfd2', 20: 'epoll_create1', 21: 'epoll_ctl', 22: 'epoll_pwait',
    23: 'dup', 24: 'dup3', 25: 'fcntl', 26: 'inotify_init1', 29: 'ioctl', 32: 'flock',
    33: 'mknodat', 34: 'mkdirat', 35: 'unlinkat', 37: 'linkat', 38: 'renameat', 43: 'statfs',
    46: 'ftruncate', 48: 'faccessat', 49: 'chdir', 51: 'chroot', 52: 'fchmod', 53: 'fchmodat',
    54: 'fchownat', 55: 'fchown', 56: 'openat', 57: 'close', 59: 'pipe2', 61: 'getdents64',
    62: 'lseek', 63: 'read', 64: 'write', 65: 'readv', 66: 'writev', 67: 'pread64',
    71: 'sendfile', 72: 'pselect6', 73: 'ppoll', 76: 'splice', 78: 'readlinkat',
    79: 'newfstatat', 80: 'fstat', 82: 'fsync', 88: 'utimensat', 90: 'capget', 91: 'capset',
    93: 'exit', 94: 'exit_group', 96: 'set_tid_address', 98: 'futex', 99: 'set_robust_list',
    101: 'nanosleep', 103: 'setitimer', 107: 'timer_create', 113: 'clock_gettime',
    115: 'clock_nanosleep', 117: 'ptrace', 122: 'sched_setaffinity', 123: 'sched_getaffinity',
    124: 'sched_yield', 129: 'kill', 130: 'tkill', 131: 'tgkill', 132: 'sigaltstack',
    134: 'rt_sigaction', 135: 'rt_sigprocmask', 137: 'rt_sigtimedwait', 139: 'rt_sigreturn',
    140: 'setpriority', 143: 'setregid', 144: 'setgid', 145: 'setreuid', 146: 'setuid',
    147: 'setresuid', 149: 'setresgid', 153: 'times', 154: 'setpgid', 155: 'getpgid',
    156: 'getsid', 157: 'setsid', 158: 'getgroups', 159: 'setgroups', 160: 'uname',
    163: 'getrlimit', 164: 'setrlimit', 165: 'getrusage', 166: 'umask', 167: 'prctl',
    169: 'gettimeofday', 172: 'getpid', 173: 'getppid', 174: 'getuid', 178: 'gettid',
    179: 'sysinfo', 198: 'socket', 199: 'socketpair', 200: 'bind', 201: 'listen',
    202: 'accept', 203: 'connect', 204: 'getsockname', 205: 'getpeername', 206: 'sendto',
    207: 'recvfrom', 208: 'setsockopt', 209: 'getsockopt', 210: 'shutdown', 211: 'sendmsg',
    212: 'recvmsg', 214: 'brk', 215: 'munmap', 216: 'mremap', 220: 'clone', 221: 'execve',
    222: 'mmap', 226: 'mprotect', 227: 'msync', 233: 'madvise', 242: 'accept4',
    243: 'recvmmsg', 260: 'wait4', 261: 'prlimit64', 269: 'sendmmsg', 276: 'renameat2',
    278: 'getrandom', 279: 'memfd_create', 281: 'execveat', 291: 'statx', 293: 'rseq',
    435: 'clone3', 436: 'close_range', 439: 'faccessat2', 441: 'epoll_pwait2',
}

LINE = re.compile(r'\[sc\] \S+ pid=(\d+) n=(\d+)\(([^)]*)\) = 0x([0-9a-f]+)')


def main(argv):
    if len(argv) < 2:
        sys.stderr.write(__doc__)
        return 2
    counts = collections.Counter()
    first = {}
    notes = []
    src = (io.TextIOWrapper(sys.stdin.buffer, errors='replace') if argv[1] == '-'
           else open(argv[1], errors='replace'))
    with src as f:
        for raw in f:
            if 'missing syscall' in raw or 'stub syscall' in raw:
                if raw.strip() not in notes:
                    notes.append(raw.strip())
                continue
            m = LINE.search(raw)
            if not m:
                continue
            value = int(m.group(4), 16)
            if value < (1 << 64) - 4095:
                continue
            err = (1 << 64) - value
            nr = int(m.group(2))
            key = (nr, err)
            counts[key] += 1
            first.setdefault(key, 'pid %s args (%s)' % (m.group(1), m.group(3)))
    for line in notes:
        print(line)
    for (nr, err), n in counts.most_common():
        name = NAMES.get(nr, 'syscall %d' % nr)
        code = errno.errorcode.get(err, str(err))
        print('%-18s %-12s x%-5d first: %s' % (name, code, n, first[(nr, err)]))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
