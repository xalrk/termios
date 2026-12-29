// Short reads must write only the bytes read. Each case fills a large buffer
// with a pattern, reads a few bytes from a pipe, a file, a socket or a pty
// through read, readv, preadv, recvfrom or recvmsg, and checks that every
// byte past the returned count (and past msg_namelen and msg_controllen) kept
// the pattern. Then structures the kernel fills: getrusage must fill all of
// struct rusage, wait4 must not hand back stack bytes for a stopped child,
// sigaltstack must zero the padding of stack_t, and syslog must not return
// more than the log holds. And requests far larger than the data: pread and
// readlink with huge counts, getsockopt with a huge length.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define BIG (1 << 20)
#define PAT 0xa5
static unsigned char *buf;
static int failures;

#define FAIL(...) do { failures++; printf("FAIL %s: ", __func__); printf(__VA_ARGS__); printf("\n"); } while (0)

static void fill(void) {
    memset(buf, PAT, BIG);
}

// The first n bytes must be want (when given), every other byte the pattern.
static void check(const char *what, ssize_t got, ssize_t n, const char *want) {
    if (got != n) {
        FAIL("%s: returned %zd, want %zd (errno %d)", what, got, n, errno);
        return;
    }
    if (want != NULL && memcmp(buf, want, n) != 0)
        FAIL("%s: wrong data", what);
    for (size_t i = n; i < BIG; i++) {
        if (buf[i] != PAT) {
            FAIL("%s: byte %zu past the %zd read changed to %#x", what, i, n, buf[i]);
            return;
        }
    }
    printf("%-34s ok\n", what);
}

// Two iovecs: 8 bytes, then the rest of the buffer.
static ssize_t do_readv(int fd) {
    struct iovec iov[3] = {{buf, 8}, {buf + 8, 8}, {buf + 16, BIG - 16}};
    return readv(fd, iov, 3);
}

static void source(const char *name, int rd, int wr) {
    char what[64];
    const char *data = "0123456789abcdefghij"; // 20 bytes, over three iovecs
    if (write(wr, "x", 1) != 1)
        FAIL("%s: write", name);
    fill();
    snprintf(what, sizeof(what), "%s read 1 byte", name);
    check(what, read(rd, buf, BIG), 1, "x");
    if (write(wr, "y", 1) != 1)
        FAIL("%s: write", name);
    fill();
    snprintf(what, sizeof(what), "%s readv 1 byte", name);
    check(what, do_readv(rd), 1, "y");
    if (write(wr, data, 20) != 20)
        FAIL("%s: write", name);
    fill();
    snprintf(what, sizeof(what), "%s readv 20 bytes", name);
    // A stream may hand the 20 bytes over in parts: check what came.
    ssize_t got = do_readv(rd);
    check(what, got, got > 0 && got <= 20 ? got : 20, data);
    char rest[20];
    while (got > 0 && got < 20) {
        ssize_t more = read(rd, rest, 20 - got);
        if (more <= 0)
            break;
        got += more;
    }
}

static void pipes(void) {
    int p[2];
    if (pipe(p) < 0) { FAIL("pipe"); return; }
    source("pipe", p[0], p[1]);
    close(p[0]);
    close(p[1]);
}

static void sockets(void) {
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) < 0) { FAIL("socketpair"); return; }
    source("socket", s[0], s[1]);
    if (write(s[1], "abc", 3) != 3)
        FAIL("write");
    fill();
    struct sockaddr_storage from;
    memset(&from, PAT, sizeof(from));
    socklen_t from_len = sizeof(from);
    ssize_t n = recvfrom(s[0], buf, BIG, 0, (struct sockaddr *) &from, &from_len);
    check("socket recvfrom 3 bytes", n, 3, "abc");
    for (size_t i = from_len; i < sizeof(from); i++)
        if (((unsigned char *) &from)[i] != PAT) {
            FAIL("recvfrom address byte %zu past %u changed", i, (unsigned) from_len);
            break;
        }
    close(s[0]);
    close(s[1]);

    int d[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, d) < 0) { FAIL("socketpair"); return; }
    if (write(d[1], "dgram", 5) != 5)
        FAIL("write");
    fill();
    unsigned char name[128], control[256];
    memset(name, PAT, sizeof(name));
    memset(control, PAT, sizeof(control));
    struct iovec iov[2] = {{buf, 3}, {buf + 3, BIG - 3}};
    struct msghdr msg = {.msg_name = name, .msg_namelen = sizeof(name), .msg_iov = iov, .msg_iovlen = 2,
                         .msg_control = control, .msg_controllen = sizeof(control)};
    n = recvmsg(d[0], &msg, 0);
    check("dgram recvmsg 5 bytes", n, 5, "dgram");
    for (size_t i = msg.msg_namelen; i < sizeof(name); i++)
        if (name[i] != PAT) {
            FAIL("recvmsg name byte %zu past %u changed", i, (unsigned) msg.msg_namelen);
            break;
        }
    for (size_t i = msg.msg_controllen; i < sizeof(control); i++)
        if (control[i] != PAT) {
            FAIL("recvmsg control byte %zu past %zu changed", i, (size_t) msg.msg_controllen);
            break;
        }
    printf("%-34s namelen %s, controllen %zu\n", "dgram recvmsg header", msg.msg_namelen <= sizeof(name) ? "bounded" : "too big",
           (size_t) msg.msg_controllen);
    close(d[0]);
    close(d[1]);
}

static void files(void) {
    char path[] = "/tmp/short-read-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { FAIL("mkstemp"); return; }
    unlink(path);
    if (write(fd, "hello", 5) != 5)
        FAIL("write");
    fill();
    lseek(fd, 0, SEEK_SET);
    check("file read 5 of 1 MiB", read(fd, buf, BIG), 5, "hello");
    fill();
    lseek(fd, 0, SEEK_SET);
    check("file readv 5", do_readv(fd), 5, "hello");
    fill();
    struct iovec iov[2] = {{buf, 2}, {buf + 2, BIG - 2}};
    check("file preadv 3 at 2", preadv(fd, iov, 2, 2), 3, "llo");
    fill();
    check("file preadv2 at -1 (EOF)", preadv2(fd, iov, 2, -1, 0), 0, NULL);
    fill();
    // A count far beyond the buffer: only the file's bytes are written.
    check("file pread count 0xffffffff", pread(fd, buf, 0xffffffffu, 0), 5, "hello");
    close(fd);
}

static void ptys(void) {
    int master, slave;
    if (openpty(&master, &slave, NULL, NULL, NULL) < 0) { FAIL("openpty"); return; }
    struct termios t;
    tcgetattr(slave, &t);
    cfmakeraw(&t);
    tcsetattr(slave, TCSANOW, &t);
    source("pty", slave, master);
    close(master);
    close(slave);
}

static void structures(void) {
    struct rusage ru;
    memset(&ru, PAT, sizeof(ru));
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        FAIL("getrusage");
    long *fields = &ru.ru_maxrss;
    for (int i = 0; i < 14; i++) {
        unsigned char *b = (unsigned char *) &fields[i];
        int untouched = 1;
        for (size_t j = 0; j < sizeof(long); j++)
            untouched &= b[j] == PAT;
        if (untouched)
            FAIL("getrusage left counter %d unwritten", i);
    }
    printf("%-34s ok\n", "getrusage fills struct rusage");

    char path[] = "/tmp/short-read-link-XXXXXX";
    int fd = mkstemp(path);
    if (fd >= 0) {
        close(fd);
        unlink(path);
        if (symlink("target-of-the-link", path) == 0) {
            fill();
            check("readlink with a 1 GiB size", readlink(path, (char *) buf, 1u << 30), 18, "target-of-the-link");
            unlink(path);
        }
    }

    int s = socket(AF_INET, SOCK_STREAM, 0);
    fill();
    socklen_t len = 1 << 20;
    int r = getsockopt(s, SOL_SOCKET, SO_RCVBUF, buf, &len);
    if (r != 0 || len != sizeof(int))
        FAIL("getsockopt SO_RCVBUF with a 1 MiB length: %d, len %u", r, (unsigned) len);
    else
        check("getsockopt SO_RCVBUF 1 MiB length", (ssize_t) len, sizeof(int), NULL);
    close(s);
}

// Fills the emulator's own stack with 0x41: system calls that copy a long
// path and a long link target into stack buffers, so that a structure left
// uninitialised on that stack shows the bytes instead of whatever zeros
// happened to be there. (Natively it fills the kernel stack the same way,
// and a correct kernel shows nothing either.)
static char dirty_link[] = "/tmp/short-read-dirty-XXXXXX";
static int dirty_made;
static void dirty_host_stack(void) {
    static char target[4000];
    char *link_path = dirty_link;
    int made = dirty_made;
    if (!made) {
        memset(target, 'A', sizeof(target) - 1);
        int fd = mkstemp(link_path);
        if (fd >= 0) {
            close(fd);
            unlink(link_path);
            dirty_made = made = symlink(target, link_path) == 0;
        }
    }
    char buf[4096];
    struct stat st;
    for (int i = 0; i < 4; i++) {
        if (made && readlink(link_path, buf, sizeof(buf)) < 0)
            FAIL("readlink");
        stat(target, &st);
    }
}

// A stopped child reported by wait4(WUNTRACED): Linux fills struct rusage
// with the child's usage. Every field must be written, and every value must
// be a plausible count or time (host stack bytes are pointers and junk).
static void stopped_child(void) {
    pid_t pid = fork();
    if (pid < 0) { FAIL("fork"); return; }
    if (pid == 0) {
        for (;;)
            pause();
    }
    kill(pid, SIGSTOP);
    struct rusage ru;
    memset(&ru, PAT, sizeof(ru));
    int st = 0;
    usleep(100000); // let the stop land, so wait4 does not block
    dirty_host_stack();
    pid_t got = wait4(pid, &st, WUNTRACED, &ru);
    if (got != pid || !WIFSTOPPED(st)) {
        FAIL("wait4 WUNTRACED: %d, status %#x (errno %d)", (int) got, st, errno);
    } else {
        long *f = (long *) &ru;
        size_t n = sizeof(ru) / sizeof(long);
        int bad = 0;
        for (size_t i = 0; i < n; i++) {
            unsigned char *b = (unsigned char *) &f[i];
            int untouched = 1;
            for (size_t j = 0; j < sizeof(long); j++)
                untouched &= b[j] == PAT;
            if (untouched || f[i] < 0 || f[i] > (1L << 32)) {
                FAIL("wait4 rusage word %zu is %#lx", i, (unsigned long) f[i]);
                bad = 1;
            }
        }
        if (!bad)
            printf("%-34s ok\n", "wait4 WUNTRACED rusage");
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static void altstack(void) {
    stack_t old;
    memset(&old, PAT, sizeof(old));
    dirty_host_stack();
    if (sigaltstack(NULL, &old) != 0) { FAIL("sigaltstack"); return; }
    unsigned char *b = (unsigned char *) &old;
    size_t pad = offsetof(stack_t, ss_flags) + sizeof(old.ss_flags);
    for (size_t i = pad; i < offsetof(stack_t, ss_size); i++)
        if (b[i] != 0) {
            FAIL("sigaltstack padding byte %zu is %#x", i, b[i]);
            return;
        }
    printf("%-34s ok\n", "sigaltstack zeroes the padding");
}

// SYSLOG_ACTION_READ with a large count: at most the unread bytes come back.
// Linux needs CAP_SYSLOG (and blocks on an empty log): skip it there.
static void syslog_read(void) {
    long unread = syscall(SYS_syslog, 9, NULL, 0);
    if (unread < 0) {
        printf("%-34s skipped (errno %d)\n", "syslog read", errno);
        return;
    }
    if (unread > 0) {
        fill();
        long got = syscall(SYS_syslog, 2, (char *) buf, BIG);
        if (got > unread)
            FAIL("syslog read returned %ld with %ld unread", got, unread);
        else
            check("syslog read 1 MiB", got, got, NULL);
    }
    // Now nothing is unread: a second read must not return a full buffer.
    fill();
    long again = syscall(SYS_syslog, 2, (char *) buf, BIG);
    if (again != 0)
        FAIL("syslog read of an empty log returned %ld", again);
    else
        check("syslog read of an empty log", again, 0, NULL);
}

// A 1 GiB read: into a mapped buffer it returns the whole count; into one
// whose first 64 KiB are mapped it returns 64 KiB (Linux copies until the
// fault); into an unmapped one EFAULT. A write from such a buffer to a file
// writes the 64 KiB. None of this may need a 1 GiB host buffer.
static void huge(void) {
    const size_t gib = 1u << 30, part = 64 << 10;
    int zero = open("/dev/zero", O_RDONLY);
    char *p = mmap(NULL, gib, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (zero < 0 || p == MAP_FAILED) { FAIL("setup"); return; }
    ssize_t n = read(zero, p, gib);
    if (n != (ssize_t) gib)
        FAIL("read 1 GiB from /dev/zero into a mapped buffer: %zd (errno %d)", n, errno);
    else
        printf("%-34s ok\n", "read 1 GiB from /dev/zero");
    munmap(p + part, gib - part);
    n = read(zero, p, gib);
    if (n != (ssize_t) part)
        FAIL("read 1 GiB into 64 KiB mapped: %zd, want %zu (errno %d)", n, part, errno);
    else
        printf("%-34s ok\n", "read 1 GiB, 64 KiB mapped");
    errno = 0;
    n = read(zero, p + part, gib);
    if (n != -1 || errno != EFAULT)
        FAIL("read 1 GiB into an unmapped buffer: %zd (errno %d)", n, errno);
    else
        printf("%-34s ok\n", "read 1 GiB, unmapped: EFAULT");
    char path[] = "/tmp/short-read-huge-XXXXXX";
    int fd = mkstemp(path);
    if (fd >= 0) {
        unlink(path);
        memset(p, 'w', part);
        n = write(fd, p, gib);
        if (n != (ssize_t) part)
            FAIL("write 1 GiB from 64 KiB mapped: %zd, want %zu (errno %d)", n, part, errno);
        else
            printf("%-34s ok\n", "write 1 GiB, 64 KiB mapped");
        close(fd);
    }
    munmap(p, part);
    close(zero);
}

// A shared file mapping longer than its file: a system call copying into a
// page wholly past the end fails with EFAULT (it ended the app on the host's
// SIGBUS), also after the file shrinks under a mapping.
static void past_eof(void) {
    char path[] = "/tmp/short-read-eof-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { FAIL("mkstemp"); return; }
    unlink(path);
    if (write(fd, "x", 1) != 1) { FAIL("write"); close(fd); return; }
    char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { FAIL("mmap"); close(fd); return; }
    int zero = open("/dev/zero", O_RDONLY);
    errno = 0;
    ssize_t n = read(zero, p + 32768, 1);
    if (n != -1 || errno != EFAULT)
        FAIL("read into a mapped page past the end: %zd (errno %d)", n, errno);
    else
        printf("%-34s ok\n", "read into a page past EOF: EFAULT");
    errno = 0;
    n = write(fd, p + 32768, 1);
    if (n != -1 || errno != EFAULT)
        FAIL("write from a mapped page past the end: %zd (errno %d)", n, errno);
    else
        printf("%-34s ok\n", "write from a page past EOF: EFAULT");
    // A futex word there: EFAULT, as Linux answers (it used to end the app).
    struct timespec soon = {0, 10 * 1000 * 1000};
    errno = 0;
    long r = syscall(SYS_futex, p + 32768, FUTEX_WAIT, 0, &soon, NULL, 0);
    if (r != -1 || errno != EFAULT)
        FAIL("futex wait on a page past EOF: %ld (errno %d)", r, errno);
    else
        printf("%-34s ok\n", "futex wait past EOF: EFAULT");
    int word = 0;
    errno = 0;
    r = syscall(SYS_futex, &word, FUTEX_WAKE_OP, 1, (void *) 1, p + 32768, FUTEX_OP(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_EQ, 0));
    if (r != -1 || errno != EFAULT)
        FAIL("futex wake-op on a page past EOF: %ld (errno %d)", r, errno);
    else
        printf("%-34s ok\n", "futex wake-op past EOF: EFAULT");
    munmap(p, 65536);
    if (ftruncate(fd, 65536) == 0 && (p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) != MAP_FAILED) {
        p[40000] = 1;
        if (ftruncate(fd, 0) != 0)
            FAIL("ftruncate");
        errno = 0;
        n = read(zero, p + 40000, 1);
        if (n != -1 || errno != EFAULT)
            FAIL("read into a mapping of a shrunk file: %zd (errno %d)", n, errno);
        else
            printf("%-34s ok\n", "read into a shrunk mapping: EFAULT");
        munmap(p, 65536);
    }
    close(zero);
    close(fd);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    // Low in memory: Linux refuses a count whose end lies past the top of the
    // address space, and malloc's place can be less than 4 GiB below it.
    buf = mmap((void *) 0x200000000, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        perror("a buffer");
        return 1;
    }
    pipes();
    sockets();
    files();
    ptys();
    structures();
    stopped_child();
    altstack();
    syslog_read();
    huge();
    past_eof();
    if (dirty_made)
        unlink(dirty_link);
    if (failures) {
        printf("short-read-failed %d\n", failures);
        return 1;
    }
    printf("short-read-ok\n");
    return 0;
}
