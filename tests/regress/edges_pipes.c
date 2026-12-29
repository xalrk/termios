// Pipes: opened again by name, their sizes and packets, splice, tee and
// vmsplice.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

// At the start of a page: vmsplice counts the pages it touches.
static char big[200000] __attribute__((aligned(4096))), back[200000];
static volatile sig_atomic_t alarms, broken;
static void on_alarm(int sig) { (void) sig; alarms++; }
static void on_broken(int sig) { (void) sig; broken++; }

static void nap(int ms) {
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&t, NULL);
}

static const char *fd_name(int pid, int fd) {
    static char name[64];
    if (pid == 0)
        snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    else
        snprintf(name, sizeof(name), "/proc/%d/fd/%d", pid, fd);
    return name;
}

static int queued(int fd) {
    int n = -1;
    ioctl(fd, FIONREAD, &n);
    return n;
}

static int ready(int fd, int events) {
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, 0) < 0 ? -1 : p.revents;
}

static int temp_file(const void *data, size_t size) {
    char path[] = "/tmp/edges-pipes-XXXXXX";
    int fd = mkstemp(path);
    unlink(path);
    if (size > 0 && write(fd, data, size) != (ssize_t) size)
        CHECK(0, "write the test file");
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static void reopen(void) {
    int p[2];
    CHECK(pipe(p) == 0, "pipe");
    int w = open(fd_name(0, p[0]), O_WRONLY);
    CHECK(w >= 0, "a write end from the name of a read end");
    CHECK(write(w, "abc", 3) == 3 && read(p[0], back, 10) == 3 && !memcmp(back, "abc", 3), "write through it");
    FAILS(read(w, back, 1), EBADF, "read from it");
    int r = open(fd_name(0, p[1]), O_RDONLY | O_NONBLOCK);
    CHECK(r >= 0, "a read end from the name of a write end");
    FAILS(read(r, back, 1), EAGAIN, "O_NONBLOCK is the new description's");
    CHECK(!(fcntl(p[0], F_GETFL) & O_NONBLOCK) && (fcntl(r, F_GETFL) & O_NONBLOCK), "the flags of each");
    CHECK((fcntl(r, F_GETFL) & O_ACCMODE) == O_RDONLY && (fcntl(w, F_GETFL) & O_ACCMODE) == O_WRONLY, "the access of each");

    struct stat a, b, c;
    CHECK(fstat(p[0], &a) == 0 && fstat(w, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev && S_ISFIFO(b.st_mode), "one inode");
    CHECK(stat(fd_name(0, p[1]), &c) == 0 && c.st_ino == a.st_ino && S_ISFIFO(c.st_mode), "stat of the name");
    char link[64] = "", want[64];
    CHECK(readlink(fd_name(0, r), link, sizeof(link) - 1) > 0, "readlink");
    snprintf(want, sizeof(want), "pipe:[%lu]", (unsigned long) a.st_ino);
    CHECK(!strcmp(link, want), "the text of the link");

    // The end of the file comes when the last writer is gone.
    close(p[1]);
    FAILS(read(r, back, 1), EAGAIN, "a writer is left");
    CHECK(ready(r, POLLIN) == 0, "nothing to poll while a writer is left");
    close(w);
    CHECK(read(r, back, 1) == 0 && ready(r, POLLIN) == POLLHUP, "the end of the file");
    // And a new writer ends that state.
    w = open(fd_name(0, r), O_WRONLY);
    FAILS(read(r, back, 1), EAGAIN, "a new writer");
    close(r);
    CHECK(ready(w, POLLOUT) == POLLOUT, "a reader is left");
    close(p[0]);
    CHECK(ready(w, POLLOUT) == (POLLOUT | POLLERR), "no reader is left");
    broken = 0;
    FAILS(write(w, "x", 1), EPIPE, "write without a reader");
    CHECK(broken == 1, "SIGPIPE");
    close(w);

    CHECK(pipe(p) == 0, "pipe");
    int both = open(fd_name(0, p[0]), O_RDWR);
    CHECK(both >= 0 && write(both, "q", 1) == 1 && read(both, back, 5) == 1, "O_RDWR");
    FAILS(open(fd_name(0, p[0]), O_RDONLY | O_DIRECTORY), ENOTDIR, "O_DIRECTORY");
    FAILS(open(fd_name(0, p[0]), O_RDONLY | O_NOFOLLOW), ELOOP, "O_NOFOLLOW");
    FAILS(open(fd_name(0, p[0]), O_WRONLY | O_CREAT | O_EXCL, 0600), EEXIST, "O_EXCL");
    int same = open(fd_name(0, p[1]), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(same >= 0, "as a shell opens it for >");
    int named = open(fd_name(0, p[0]), O_PATH);
    CHECK(named >= 0, "O_PATH");
    FAILS(read(named, back, 1), EBADF, "read of O_PATH");
    close(both); close(p[1]); close(same);
    CHECK(read(p[0], back, 1) == 0, "O_PATH is no writer");
    close(p[0]);
    int again = open(fd_name(0, named), O_RDONLY | O_NONBLOCK);
    CHECK(again >= 0 && read(again, back, 1) == 0, "opened by an O_PATH descriptor");
    close(again); close(named);

    // The permissions are the pipe's.
    CHECK(pipe(p) == 0 && fchmod(p[0], 0400) == 0 && fstat(p[1], &a) == 0 && (a.st_mode & 07777) == 0400, "one mode");
    pid_t pid = fork();
    if (pid == 0) {
        if (geteuid() == 0 && setresuid(65534, 65534, 65534) < 0)
            _exit(2);
        int fd = open(fd_name(0, p[0]), O_WRONLY);
        _exit(fd < 0 && errno == EACCES ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "EACCES by the mode");
    close(p[0]); close(p[1]);

    int s[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0, "socketpair");
    FAILS(open(fd_name(0, s[0]), O_RDWR), ENXIO, "a socket");
    close(s[0]); close(s[1]);
}

// Another process's, and the /dev names of a child whose standard
// descriptors are pipes.
static void reopen_others(void) {
    int go[2], p[2], out[2], status;
    CHECK(pipe(go) == 0 && pipe(p) == 0 && pipe(out) == 0, "pipes");
    pid_t pid = fork();
    if (pid == 0) {
        close(go[1]);
        dup2(p[0], 100);
        _exit(read(go[0], back, 1) != 1);
    }
    int w = -1;
    for (int i = 0; i < 500 && w < 0; i++, nap(2))
        w = open(fd_name(pid, 100), O_WRONLY);
    CHECK(w >= 0 && write(w, "other", 5) == 5 && read(p[0], back, 10) == 5, "another process's pipe");
    FAILS(open(fd_name(pid, 101), O_WRONLY), ENOENT, "a descriptor it does not have");
    close(w);
    CHECK(write(go[1], "x", 1) == 1 && waitpid(pid, &status, 0) == pid && status == 0, "its end");

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        dup2(p[0], 0); dup2(out[1], 1);
        close(p[0]); close(p[1]); close(out[0]); close(out[1]);
        struct stat st;
        int in = open("/dev/stdin", O_RDONLY), o = open("/dev/stdout", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        int o2 = open("/dev/fd/1", O_WRONLY | O_APPEND);
        ssize_t n = read(in, back, sizeof(back));
        if (n > 0 && (write(o, back, n) != n || write(o2, "!", 1) != 1))
            _exit(3);
        _exit(stat("/dev/stdin", &st) < 0 || !S_ISFIFO(st.st_mode));
    }
    close(p[0]); close(out[1]);
    CHECK(write(p[1], "through", 7) == 7, "write to the child");
    close(p[1]);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0, "/dev/stdin and /dev/stdout");
    CHECK(read(out[0], back, 100) == 8 && !memcmp(back, "through!", 8), "what went through them");
    CHECK(read(out[0], back, 100) == 0, "and their end");
    close(out[0]); close(go[0]); close(go[1]);
}

static void sizes(void) {
    int p[2];
    CHECK(pipe2(p, O_NONBLOCK) == 0, "pipe2");
    CHECK(fcntl(p[0], F_GETPIPE_SZ) == 65536, "the usual size");
    CHECK(write(p[1], big, sizeof(big)) == 65536 && queued(p[0]) == 65536, "a full pipe");
    FAILS(write(p[1], "x", 1), EAGAIN, "one more byte");
    CHECK(ready(p[1], POLLOUT) == 0 && ready(p[0], POLLIN) == POLLIN, "poll of a full pipe");
    CHECK(read(p[0], back, 4095) == 4095 && ready(p[1], POLLOUT) == 0, "no page is free yet");
    CHECK(read(p[0], back + 4095, 1) == 1 && ready(p[1], POLLOUT) == POLLOUT, "a page is free");
    FAILS(fcntl(p[1], F_SETPIPE_SZ, 32768), EBUSY, "smaller than what is in it");
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 100000) == 131072 && fcntl(p[0], F_GETPIPE_SZ) == 131072, "a larger one");
    CHECK(write(p[1], big + 65536, 65536) == 65536, "takes more");
    CHECK(read(p[0], back + 4096, sizeof(back) - 4096) == 126976 && !memcmp(big, back, 131072), "in order");
    CHECK(fcntl(p[0], F_SETPIPE_SZ, 1) == 4096, "the smallest");
    FAILS(fcntl(p[0], F_SETPIPE_SZ, 0x80000001u), EINVAL, "too large a number");
    CHECK(write(p[1], big, 5000) == 4096, "a pipe of one page");
    close(p[0]); close(p[1]);

    pid_t pid = fork();
    if (pid == 0) {
        if (geteuid() == 0 && setresuid(65534, 65534, 65534) < 0)
            _exit(2);
        int q[2];
        _exit(pipe(q) < 0 || fcntl(q[0], F_SETPIPE_SZ, 1 << 20) != 1 << 20 ||
            fcntl(q[0], F_SETPIPE_SZ, (1 << 20) + 1) != -1 || errno != EPERM);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "the limit of an ordinary user");

    CHECK(pipe2(p, O_DIRECT | O_NONBLOCK) == 0, "pipe2 with O_DIRECT");
    CHECK(write(p[1], "abcdef", 6) == 6 && write(p[1], "gh", 2) == 2, "two packets");
    CHECK(read(p[0], back, 3) == 3 && read(p[0], back, 10) == 2 && !memcmp(back, "gh", 2), "read one at a time, the rest dropped");
    CHECK(write(p[1], big, 5000) == 5000 && read(p[0], back, 5000) == 4096 && read(p[0], back, 5000) == 904, "a long one is cut in pages");
    CHECK(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0 && write(p[1], "a", 1) == 1 && write(p[1], "b", 1) == 1 && read(p[0], back, 5) == 2, "without O_DIRECT again");
    close(p[0]); close(p[1]);
    FAILS(pipe2(p, O_APPEND), EINVAL, "pipe2 with a wrong flag");
}

// Writes up to PIPE_BUF are whole, and nothing is lost or doubled, with
// several writers and readers at once.
#define WRITERS 4
#define RECORDS 3000
static int busy[2];
static unsigned char seen[WRITERS][RECORDS];
static void *writer(void *arg) {
    int me = (int) (intptr_t) arg;
    int record[25];
    for (int i = 0; i < RECORDS; i++) {
        for (int j = 0; j < 25; j++)
            record[j] = me << 16 | i;
        if (write(busy[1], record, sizeof(record)) != sizeof(record))
            break;
    }
    return NULL;
}
static void *reader(void *arg) {
    int record[25];
    long bad = 0;
    ssize_t n;
    (void) arg;
    while ((n = read(busy[0], record, sizeof(record))) > 0) {
        for (int j = 1; j < 25; j++)
            bad += record[j] != record[0];
        if (n == sizeof(record) && record[0] >> 16 < WRITERS && (record[0] & 0xffff) < RECORDS)
            __atomic_fetch_add(&seen[record[0] >> 16][record[0] & 0xffff], 1, __ATOMIC_RELAXED);
        else
            bad++;
    }
    return (void *) bad;
}
static void many(void) {
    pthread_t w[WRITERS], r[2];
    void *bad;
    CHECK(pipe(busy) == 0, "pipe");
    // Records do not end where pages do, so one reader keeps them whole.
    for (intptr_t i = 0; i < WRITERS; i++)
        pthread_create(&w[i], NULL, writer, (void *) i);
    pthread_create(&r[0], NULL, reader, NULL);
    for (int i = 0; i < WRITERS; i++)
        pthread_join(w[i], NULL);
    close(busy[1]);
    pthread_join(r[0], &bad);
    close(busy[0]);
    int once = 1;
    for (int i = 0; i < WRITERS; i++)
        for (int j = 0; j < RECORDS; j++)
            once &= seen[i][j] == 1;
    CHECK(bad == NULL && once, "records of four writers");
}

static void splice_errors(void) {
    int p[2], q[2], file = temp_file("0123456789", 10);
    loff_t off = 0;
    CHECK(pipe(p) == 0 && pipe(q) == 0 && write(p[1], "abc", 3) == 3, "pipes");
    CHECK(splice(-1, NULL, -1, NULL, 0, 99) == 0, "splice of nothing");
    FAILS(splice(p[0], NULL, file, NULL, 1, 16), EINVAL, "splice with a wrong flag");
    FAILS(splice(-1, NULL, p[1], NULL, 1, 0), EBADF, "splice from nowhere");
    FAILS(splice(p[1], NULL, file, NULL, 1, 0), EBADF, "splice from a write end");
    FAILS(splice(file, NULL, p[0], NULL, 1, 0), EBADF, "splice into a read end");
    FAILS(splice(file, NULL, file, NULL, 1, 0), EINVAL, "splice without a pipe");
    FAILS(splice(p[0], NULL, p[1], NULL, 1, 0), EINVAL, "splice of a pipe into itself");
    FAILS(splice(p[0], &off, file, NULL, 1, 0), ESPIPE, "an offset of a pipe");
    FAILS(splice(file, NULL, q[1], &off, 1, 0), ESPIPE, "an offset of the other pipe");
    FAILS(splice(file, (loff_t *) 8, q[1], NULL, 1, 0), EFAULT, "a wrong address");
    off = -1;
    FAILS(splice(file, &off, q[1], NULL, 1, 0), EINVAL, "a negative offset");
    int dir = open("/tmp", O_RDONLY | O_DIRECTORY), event = eventfd(5, 0);
    FAILS(splice(dir, NULL, q[1], NULL, 1, 0), EINVAL, "splice from a directory");
    FAILS(splice(p[0], NULL, event, NULL, 3, 0), EINVAL, "splice into an eventfd");
    fcntl(file, F_SETFL, O_APPEND);
    FAILS(splice(p[0], NULL, file, NULL, 3, 0), EINVAL, "splice into a file with O_APPEND");
    fcntl(file, F_SETFL, 0);
    FAILS(splice(q[0], NULL, file, NULL, 1, SPLICE_F_NONBLOCK), EAGAIN, "splice from an empty pipe");
    CHECK(queued(p[0]) == 3, "what failed took nothing");
    int sock[2], alone = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(splice(alone, NULL, q[1], NULL, 1, 0), EINVAL, "splice from a socket without a peer");
    FAILS(splice(p[0], NULL, alone, NULL, 3, 0), ENOTCONN, "splice into one");
    CHECK(queued(p[0]) == 3, "the bytes the socket refused are in the pipe");
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sock) == 0, "socketpair");
    close(sock[1]);
    broken = 0;
    FAILS(splice(p[0], NULL, sock[0], NULL, 3, 0), EPIPE, "splice into a closed socket");
    CHECK(broken == 1 && queued(p[0]) == 3, "SIGPIPE, and the bytes are in the pipe");
    close(sock[0]); close(alone); close(event); close(dir);
    close(q[0]);
    broken = 0;
    FAILS(splice(p[0], NULL, q[1], NULL, 3, 0), EPIPE, "splice into a pipe without a reader");
    CHECK(broken == 1 && queued(p[0]) == 3, "SIGPIPE, and the bytes are in the first pipe");
    close(q[1]); close(p[1]);
    CHECK(splice(p[0], NULL, file, NULL, 100, 0) == 3 && splice(p[0], NULL, file, NULL, 100, 0) == 0, "splice to the end");
    close(p[0]); close(file);
}

static void splice_files(void) {
    int p[2], in = temp_file(big, sizeof(big)), out = temp_file(NULL, 0);
    CHECK(pipe(p) == 0, "pipe");
    size_t total = 0;
    ssize_t n;
    while ((n = splice(in, NULL, p[1], NULL, sizeof(big), 0)) > 0) {
        CHECK(n <= 65536, "no more than the pipe holds");
        ssize_t put = 0, m;
        while (put < n && (m = splice(p[0], NULL, out, NULL, n - put, 0)) > 0)
            put += m;
        CHECK(put == n, "all of it out again");
        total += n;
    }
    CHECK(n == 0 && total == sizeof(big), "a file through a pipe");
    CHECK(pread(out, back, sizeof(back), 0) == sizeof(big) && !memcmp(big, back, sizeof(big)), "unchanged");
    CHECK(lseek(in, 0, SEEK_CUR) == sizeof(big) && lseek(out, 0, SEEK_CUR) == sizeof(big), "the positions moved");

    loff_t from = 100, to = 7;
    CHECK(splice(in, &from, p[1], NULL, 5000, 0) == 5000 && from == 5100, "from an offset");
    CHECK(splice(p[0], NULL, out, &to, 5000, 0) == 5000 && to == 5007, "to an offset");
    CHECK(lseek(in, 0, SEEK_CUR) == sizeof(big) && lseek(out, 0, SEEK_CUR) == sizeof(big), "the positions stayed");
    CHECK(pread(out, back, 5000, 7) == 5000 && !memcmp(big + 100, back, 5000), "the right bytes");

    // A limit of the file's size stops the write; the bytes stay.
    struct rlimit old, small;
    getrlimit(RLIMIT_FSIZE, &old);
    small = old;
    small.rlim_cur = 1000;
    signal(SIGXFSZ, SIG_IGN);
    CHECK(ftruncate(out, 0) == 0 && write(p[1], big, 3000) == 3000 && setrlimit(RLIMIT_FSIZE, &small) == 0, "a limit");
    to = 0;
    CHECK(splice(p[0], NULL, out, &to, 3000, 0) == 1000 && to == 1000, "splice up to the limit");
    FAILS(splice(p[0], NULL, out, &to, 2000, 0), EFBIG, "splice past the limit");
    setrlimit(RLIMIT_FSIZE, &old);
    CHECK(queued(p[0]) == 2000 && read(p[0], back, 3000) == 2000 && !memcmp(back, big + 1000, 2000), "the rest is in the pipe");

    // A write takes the set-user-ID bit of a program away, also this way.
    if (geteuid() == 0) {
        CHECK(fchown(out, 65534, 65534) == 0 && fchmod(out, 04755) == 0, "a set-user-ID file");
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            struct stat st;
            loff_t at = 0;
            if (setresuid(65534, 65534, 65534) < 0 || write(p[1], "x", 1) != 1)
                _exit(2);
            _exit(splice(p[0], NULL, out, &at, 1, 0) != 1 || fstat(out, &st) < 0 || (st.st_mode & 04000));
        }
        int status;
        waitpid(pid, &status, 0);
        CHECK(status == 0, "the set-user-ID bit after a splice");
    }
    int zero = open("/dev/zero", O_RDONLY), null = open("/dev/null", O_WRONLY);
    CHECK(splice(zero, NULL, p[1], NULL, 300, 0) == 300 && splice(p[0], NULL, null, NULL, 300, 0) == 300, "devices");
    close(zero); close(null); close(p[0]); close(p[1]); close(in); close(out);
}

static void splice_sockets(void) {
    int p[2], s[2];
    CHECK(pipe(p) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0, "a pipe and sockets");
    CHECK(write(p[1], "to the socket", 13) == 13 && splice(p[0], NULL, s[0], NULL, 100, 0) == 13, "into a socket");
    CHECK(splice(s[1], NULL, p[1], NULL, 100, 0) == 13 && read(p[0], back, 100) == 13 && !memcmp(back, "to the socket", 13), "and out of it");
    fcntl(s[1], F_SETFL, O_NONBLOCK);
    FAILS(splice(s[1], NULL, p[1], NULL, 100, 0), EAGAIN, "a socket with nothing");
    // A full socket takes a part or nothing; no byte is lost.
    fcntl(s[0], F_SETFL, O_NONBLOCK);
    size_t in = 0, moved = 0, got = 0;
    ssize_t n;
    int same = 1;
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    for (int full = 0; !full && in < 50000000;) {
        size_t at = in % 100000;
        n = write(p[1], big + at, 100000 - at);
        in += n > 0 ? n : 0;
        n = splice(p[0], NULL, s[0], NULL, 65536, 0);
        if (n > 0)
            moved += n;
        else
            full = n < 0 && errno == EAGAIN;
    }
    CHECK((size_t) queued(p[0]) == in - moved, "what the socket did not take is in the pipe");
    while ((n = read(s[1], back, 777)) > 0) {
        for (ssize_t i = 0; i < n; i++)
            same &= back[i] == big[(got + i) % 100000];
        got += n;
    }
    CHECK(got == moved, "the socket has the rest");
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    while ((n = read(p[0], back, 777)) > 0) {
        for (ssize_t i = 0; i < n; i++)
            same &= back[i] == big[(got + i) % 100000];
        got += n;
    }
    CHECK(got == in && same, "every byte, once and in order");
    close(s[0]);
    fcntl(s[1], F_SETFL, 0);
    CHECK(splice(s[1], NULL, p[1], NULL, 100, 0) == 0, "the end of a socket");
    close(s[1]); close(p[0]); close(p[1]);
}

static void pipes_to_pipes(void) {
    int a[2], b[2];
    CHECK(pipe2(a, O_NONBLOCK) == 0 && pipe2(b, O_NONBLOCK) == 0, "pipes");
    FAILS(tee(a[0], b[1], 1, 16), EINVAL, "tee with a wrong flag");
    FAILS(tee(a[1], b[1], 1, 0), EBADF, "tee from a write end");
    FAILS(tee(a[0], a[1], 1, 0), EINVAL, "tee of a pipe into itself");
    int file = temp_file("x", 1);
    FAILS(tee(a[0], file, 1, 0), EINVAL, "tee into a file");
    close(file);
    FAILS(tee(a[0], b[1], 1, 0), EAGAIN, "tee of an empty pipe");
    CHECK(write(a[1], "one", 3) == 3 && tee(a[0], b[1], 100, 0) == 3 && tee(a[0], b[1], 2, 0) == 2, "tee");
    // The pages are shared; a write after it goes into one pipe only.
    CHECK(write(a[1], "A", 1) == 1 && write(b[1], "B", 1) == 1, "a write into each");
    CHECK(read(a[0], back, 100) == 4 && !memcmp(back, "oneA", 4), "the first is as it was");
    CHECK(read(b[0], back, 100) == 6 && !memcmp(back, "oneonB", 6), "the second has the copies");

    CHECK(write(a[1], big, 65536) == 65536 && write(b[1], big, 60000) == 60000, "nearly full");
    ssize_t n = splice(a[0], NULL, b[1], NULL, 65536, 0);
    CHECK(n > 0 && n <= 8192 && queued(a[0]) == 65536 - n && queued(b[0]) == 60000 + n, "no more moves than fits");
    FAILS(splice(a[0], NULL, b[1], NULL, 65536, 0), EAGAIN, "into a full pipe");
    CHECK(read(b[0], back, 60000) == 60000 && read(b[0], back, 60000) == n && !memcmp(back, big, n), "what moved");
    CHECK(read(a[0], back, 65536) == 65536 - n && !memcmp(back, big + n, 65536 - n), "what stayed");
    close(a[1]);
    CHECK(tee(a[0], b[1], 1, 0) == 0 && splice(a[0], NULL, b[1], NULL, 1, 0) == 0, "the end of the file");
    close(a[0]); close(b[0]); close(b[1]);
}

static void vectors(void) {
    int p[2];
    CHECK(pipe(p) == 0, "pipe");
    struct iovec iov[3] = {{"abc", 3}, {NULL, 0}, {"defgh", 5}};
    FAILS(vmsplice(p[1], iov, 3, 16), EINVAL, "vmsplice with a wrong flag");
    FAILS(vmsplice(-1, iov, 3, 0), EBADF, "vmsplice of no file");
    FAILS(vmsplice(p[1], iov, 1025, 0), EINVAL, "too many parts");
    int file = temp_file("x", 1);
    FAILS(vmsplice(file, iov, 3, 0), EBADF, "vmsplice of a file");
    close(file);
    CHECK(vmsplice(p[1], iov, 3, 0) == 8 && queued(p[0]) == 8, "memory into a pipe");
    char x[3], y[10];
    struct iovec to[2] = {{x, 3}, {y, 10}};
    CHECK(vmsplice(p[0], to, 2, 0) == 8 && !memcmp(x, "abc", 3) && !memcmp(y, "defgh", 5), "and out of it");
    FAILS(vmsplice(p[0], to, 2, SPLICE_F_NONBLOCK), EAGAIN, "an empty pipe");
    struct iovec wrong = {(void *) 8, 5};
    FAILS(vmsplice(p[1], &wrong, 1, 0), EFAULT, "a wrong address");
    CHECK(queued(p[0]) == 0 && ready(p[1], POLLOUT) == POLLOUT, "put nothing in");
    struct iovec all = {big, sizeof(big)};
    CHECK(vmsplice(p[1], &all, 1, SPLICE_F_NONBLOCK) == 65536, "as much as fits");
    FAILS(vmsplice(p[1], &all, 1, SPLICE_F_NONBLOCK), EAGAIN, "a full pipe");
    CHECK(read(p[0], back, 65536) == 65536 && !memcmp(back, big, 65536), "the right bytes");
    close(p[0]); close(p[1]);
}

// Each waits for what another thread does, and ends on a signal without
// having taken anything.
static int late[2];
static void *later(void *arg) {
    nap(50);
    if (arg != NULL)
        CHECK(write(late[1], arg, strlen(arg)) > 0, "the late write");
    else
        CHECK(read(late[0], back, 65536) > 0, "the late read");
    return NULL;
}
static void soon(void) {
    struct itimerval once = {.it_value = {0, 50000}};
    alarms = 0;
    setitimer(ITIMER_REAL, &once, NULL);
}
static void waits(void) {
    int q[2];
    pthread_t t;
    CHECK(pipe(late) == 0 && pipe(q) == 0, "pipes");
    int file = temp_file(NULL, 0);
    pthread_create(&t, NULL, later, "late");
    CHECK(splice(late[0], NULL, file, NULL, 100, 0) == 4, "splice waits for data");
    pthread_join(t, NULL);
    pthread_create(&t, NULL, later, "late");
    CHECK(tee(late[0], q[1], 100, 0) == 4 && queued(late[0]) == 4, "tee waits for data");
    pthread_join(t, NULL);
    CHECK(read(late[0], back, 100) == 4 && read(q[0], back, 100) == 4, "both have it");
    pthread_create(&t, NULL, later, "late");
    struct iovec to = {back, 100};
    CHECK(vmsplice(late[0], &to, 1, 0) == 4, "vmsplice waits for data");
    pthread_join(t, NULL);
    CHECK(write(late[1], big, 65536) == 65536 && write(q[1], "in", 2) == 2, "a full pipe");
    pthread_create(&t, NULL, later, NULL);
    CHECK(splice(q[0], NULL, late[1], NULL, 100, 0) == 2, "splice waits for room");
    pthread_join(t, NULL);
    CHECK(read(late[0], back, 100) == 2, "what it moved");

    struct sigaction act = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &act, NULL);
    soon();
    FAILS(splice(late[0], NULL, file, NULL, 100, 0), EINTR, "splice and a signal");
    soon();
    FAILS(tee(late[0], q[1], 100, 0), EINTR, "tee and a signal");
    CHECK(write(late[1], big, 65536) == 65536 && write(q[1], "in", 2) == 2, "a full pipe");
    soon();
    FAILS(splice(q[0], NULL, late[1], NULL, 100, 0), EINTR, "splice into a full pipe and a signal");
    CHECK(queued(q[0]) == 2 && queued(late[0]) == 65536, "nothing moved");
    soon();
    // The part beyond whole pages went behind the two bytes, then 15 pages.
    CHECK(write(q[1], big, 100000) == 63136 && queued(q[0]) == 63138, "a write and a signal");
    close(q[0]); close(q[1]); close(file); close(late[0]); close(late[1]);

    // With SA_RESTART they go on.
    act.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &act, NULL);
    CHECK(pipe(late) == 0 && pipe(q) == 0, "pipes");
    pthread_create(&t, NULL, later, "late");
    struct itimerval once = {.it_value = {0, 10000}};
    alarms = 0;
    setitimer(ITIMER_REAL, &once, NULL);
    CHECK(splice(late[0], NULL, q[1], NULL, 100, 0) == 4 && alarms == 1, "splice restarts");
    pthread_join(t, NULL);
    close(q[0]); close(q[1]); close(late[0]); close(late[1]);
}

// A chain of pipes and a tee, moved by threads that race.
static int chain[3][2];
static void *mover(void *arg) {
    int i = (int) (intptr_t) arg;
    while (splice(chain[i][0], NULL, chain[i + 1][1], NULL, 5000 + i, 0) > 0);
    close(chain[i + 1][1]);
    return NULL;
}
static void *source(void *arg) {
    (void) arg;
    for (int i = 0; i < 20; i++)
        for (size_t at = 0; at < sizeof(big); at += 1777) {
            size_t n = sizeof(big) - at < 1777 ? sizeof(big) - at : 1777;
            if (write(chain[0][1], big + at, n) != (ssize_t) n)
                CHECK(0, "write into the chain");
        }
    close(chain[0][1]);
    return NULL;
}
static void chains(void) {
    pthread_t t[3];
    for (int i = 0; i < 3; i++)
        CHECK(pipe(chain[i]) == 0, "pipe");
    pthread_create(&t[0], NULL, source, NULL);
    pthread_create(&t[1], NULL, mover, (void *) 0);
    pthread_create(&t[2], NULL, mover, (void *) 1);
    size_t got = 0;
    ssize_t n;
    int same = 1;
    while ((n = read(chain[2][0], back, 6000)) > 0) {
        for (ssize_t i = 0; i < n; i++)
            same &= back[i] == big[(got + i) % sizeof(big)];
        got += n;
    }
    for (int i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
        close(chain[i][0]);
    }
    CHECK(got == 20 * sizeof(big) && same, "a chain of pipes keeps every byte");
}

static void epolls(void) {
    int p[2], ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLET}, got;
    CHECK(pipe2(p, O_NONBLOCK) == 0, "pipe2");
    int r = open(fd_name(0, p[1]), O_RDONLY | O_NONBLOCK);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, r, &ev) == 0 && epoll_wait(ep, &got, 1, 0) == 0, "an epoll of an opened pipe");
    CHECK(write(p[1], "x", 1) == 1 && epoll_wait(ep, &got, 1, 1000) == 1 && got.events == EPOLLIN, "a write is an edge");
    CHECK(epoll_wait(ep, &got, 1, 0) == 0, "once");
    CHECK(write(p[1], "x", 1) == 1 && epoll_wait(ep, &got, 1, 1000) == 1, "another write is another");
    close(p[1]);
    CHECK(epoll_wait(ep, &got, 1, 1000) == 1 && got.events == (EPOLLIN | EPOLLHUP), "and the last writer's close");
    close(p[0]); close(r); close(ep);
}

// FIFOs with a name work as before, and with splice from a pipe.
static void fifos(void) {
    char dir[] = "/tmp/edges-pipes-XXXXXX", path[64];
    CHECK(mkdtemp(dir) != NULL, "a folder");
    snprintf(path, sizeof(path), "%s/fifo", dir);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    FAILS(open(path, O_WRONLY | O_NONBLOCK), ENXIO, "a FIFO without a reader");
    int r = open(path, O_RDONLY | O_NONBLOCK), w = open(path, O_WRONLY), p[2];
    CHECK(r >= 0 && w >= 0 && pipe(p) == 0, "both its ends");
    CHECK(write(p[1], "fifo", 4) == 4 && splice(p[0], NULL, w, NULL, 10, 0) == 4 && read(r, back, 10) == 4, "splice into a FIFO");
    CHECK(write(w, "ofif", 4) == 4 && splice(r, NULL, p[1], NULL, 10, 0) == 4 && read(p[0], back, 10) == 4 && !memcmp(back, "ofif", 4), "and from it");
    CHECK(fcntl(r, F_GETPIPE_SZ) == 65536, "the size of a FIFO");
    int again = open(fd_name(0, r), O_WRONLY | O_NONBLOCK);
    CHECK(again >= 0 && write(again, "z", 1) == 1 && read(r, back, 10) == 1, "a FIFO opened again");
    close(again); close(r); close(w); close(p[0]); close(p[1]);
    unlink(path);
    rmdir(dir);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, on_broken);
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char) (i * 7 + i / 251);
    static void (*const parts[])(void) = {
        reopen, reopen_others, sizes, many, splice_errors, splice_files, splice_sockets,
        pipes_to_pipes, vectors, waits, chains, epolls, fifos,
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(*parts); i++)
        parts[i]();
    if (failures == 0)
        puts("edges_pipes: ok");
    return failures != 0;
}
