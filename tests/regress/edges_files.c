// Files, sockets, polling and descriptors at the edges.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

#ifndef SYS_kcmp
#define SYS_kcmp 272
#endif

// A child's descriptors looked at while it ends.
static void ending_children(void) {
    int fine = 1;
    for (int i = 0; i < 100; i++) {
        pid_t pid = fork();
        if (pid == 0)
            _exit(0);
        int process = syscall(SYS_pidfd_open, pid, 0);
        for (int n = 0; n < 50; n++) {
            int copy = syscall(SYS_pidfd_getfd, process, 0, 0);
            if (copy >= 0)
                close(copy);
            else if (errno != ESRCH && errno != EBADF && errno != EPERM)
                fine = 0;
            syscall(SYS_kcmp, getpid(), pid, 0, 0, 0);
        }
        close(process);
        waitpid(pid, NULL, 0);
    }
    CHECK(fine, "descriptors of a child that ends");
}

// Record locks stay across an execve, also while others look at the
// process's descriptors.
static void locks_across_exec(const char *self) {
    char path[] = "/tmp/edges-lock-XXXXXX";
    int fd = mkstemp(path), kept = 0;
    for (int i = 0; i < 40; i++) {
        int ready[2], done[2];
        if (pipe(ready) < 0 || pipe(done) < 0)
            return;
        pid_t pid = fork();
        if (pid == 0) {
            struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
            fcntl(fd, F_SETLK, &lock);
            dup2(done[0], 0), dup2(ready[1], 1);
            close(done[0]), close(done[1]), close(ready[0]), close(ready[1]);
            setenv("EDGES_WAIT", "1", 1);
            execl(self, "edges", (char *) NULL);
            _exit(1);
        }
        close(ready[1]), close(done[0]);
        char name[64], c;
        snprintf(name, sizeof(name), "/proc/%d/fdinfo/0", pid);
        struct pollfd started = {.fd = ready[0], .events = POLLIN};
        while (poll(&started, 1, 0) == 0) {
            int info = open(name, O_RDONLY);
            char text[64];
            if (info >= 0 && read(info, text, sizeof(text)) >= 0)
                close(info);
        }
        struct flock test = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
        if (read(ready[0], &c, 1) == 1 && fcntl(fd, F_GETLK, &test) == 0 && test.l_type == F_WRLCK && test.l_pid == pid)
            kept++;
        close(ready[0]), close(done[1]);
        waitpid(pid, NULL, 0);
    }
    close(fd);
    unlink(path);
    CHECK(kept == 40, "record locks across an execve");
}

static void files(void) {
    char dir[] = "/tmp/edges-XXXXXX", path[64], other[64];
    if (mkdtemp(dir) == NULL)
        return;
    snprintf(path, sizeof(path), "%s/file", dir);
    snprintf(other, sizeof(other), "%s/loop", dir);
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    CHECK(write(fd, "0123456789", 10) == 10, "write");
    // Times by descriptor: of a file, open for reading only, and a directory.
    struct timespec times[2] = {{1000000000, 0}, {1100000000, 0}};
    struct stat st;
    CHECK(futimens(fd, times) == 0 && fstat(fd, &st) == 0 && st.st_mtime == 1100000000, "times of an open file");
    int reader = open(path, O_RDONLY), folder = open(dir, O_RDONLY | O_DIRECTORY), named = open(path, O_PATH);
    times[1].tv_sec++;
    CHECK(futimens(reader, times) == 0 && fstat(fd, &st) == 0 && st.st_mtime == 1100000001, "opened for reading");
    CHECK(futimens(folder, times) == 0 && stat(dir, &st) == 0 && st.st_mtime == 1100000001, "of a directory");
    FAILS(futimens(named, times), EBADF, "through O_PATH");
    struct timespec partly[2] = {{0, UTIME_OMIT}, {0, UTIME_NOW}};
    CHECK(futimens(fd, partly) == 0 && fstat(fd, &st) == 0 && st.st_atime == 1000000000 &&
            st.st_mtime > 1500000000, "one time now, the other left");
    CHECK(utimensat(AT_FDCWD, path, partly, 0) == 0, "the same by name");
    int nameless = syscall(SYS_memfd_create, "times", 0), ends[2];
    CHECK(futimens(nameless, times) == 0 && fstat(nameless, &st) == 0 && st.st_mtime == 1100000001,
            "of a file without a name");
    CHECK(pipe(ends) == 0 && futimens(ends[0], times) == 0, "of a pipe");
    close(nameless), close(ends[0]), close(ends[1]);
    FAILS(syscall(SYS_utimensat, AT_FDCWD, NULL, times, 0), EFAULT, "without a file");
    FAILS(syscall(SYS_utimensat, fd, NULL, times, AT_SYMLINK_NOFOLLOW), EINVAL, "a flag without a name");
    close(reader), close(folder), close(named);
    FAILS(lseek(fd, -1, SEEK_SET), EINVAL, "seek before the start");
    FAILS(ftruncate(fd, -1), EINVAL, "a negative size");
    FAILS(fallocate(fd, 0, 0, 0), EINVAL, "allocate nothing");
    FAILS(mkdir(path, 0700), EEXIST, "a directory in the place of a file");
    FAILS(rmdir(path), ENOTDIR, "rmdir of a file");
    char below[80];
    snprintf(below, sizeof(below), "%s/x", path);
    FAILS(open(below, O_RDONLY), ENOTDIR, "a name below a file");
    if (symlink(other, other) == 0)
        FAILS(open(other, O_RDONLY), ELOOP, "a link to itself");

    // sendfile moves the position of the file it reads, unless told one.
    int pipes[2];
    char text[16];
    if (pipe(pipes) < 0)
        return;
    lseek(fd, 2, SEEK_SET);
    CHECK(sendfile(pipes[1], fd, NULL, 3) == 3 && lseek(fd, 0, SEEK_CUR) == 5, "sendfile moves the position");
    off_t from = 7;
    CHECK(sendfile(pipes[1], fd, &from, 99) == 3 && from == 10 && lseek(fd, 0, SEEK_CUR) == 5,
            "sendfile from a place of its own");
    CHECK(read(pipes[0], text, sizeof(text)) == 6 && memcmp(text, "234789", 6) == 0, "what it sent");

    char info[256], name[64];
    snprintf(name, sizeof(name), "/proc/self/fdinfo/%d", fd);
    int in = open(name, O_RDONLY);
    ssize_t n = read(in, info, sizeof(info) - 1);
    info[n < 0 ? 0 : n] = 0;
    CHECK(strncmp(info, "pos:\t5\n", 7) == 0, "the position in /proc/self/fdinfo");
    close(in);

    // With no descriptor free, open leaves the file as it is.
    struct rlimit old, low;
    getrlimit(RLIMIT_NOFILE, &old);
    low = old;
    low.rlim_cur = 0;
    setrlimit(RLIMIT_NOFILE, &low);
    FAILS(open(path, O_WRONLY | O_TRUNC), EMFILE, "open without a free descriptor");
    setrlimit(RLIMIT_NOFILE, &old);
    CHECK(lseek(fd, 0, SEEK_END) == 10, "and the file keeps its contents");
    close(fd);
    unlink(path);
    unlink(other);
    rmdir(dir);
}

static void polling(void) {
    // One epoll inside another passes readiness on.
    int inner = epoll_create1(0), outer = epoll_create1(0), counter = eventfd(0, EFD_SEMAPHORE);
    struct epoll_event event = {.events = EPOLLIN}, got;
    epoll_ctl(inner, EPOLL_CTL_ADD, counter, &event);
    CHECK(epoll_ctl(outer, EPOLL_CTL_ADD, inner, &event) == 0, "an epoll in an epoll");
    FAILS(epoll_ctl(inner, EPOLL_CTL_ADD, outer, &event), ELOOP, "a circle of them");
    CHECK(epoll_wait(outer, &got, 1, 0) == 0, "nothing ready");
    uint64_t value = 2;
    CHECK(write(counter, &value, 8) == 8 && epoll_wait(outer, &got, 1, 2000) == 1, "ready through both");
    CHECK(read(counter, &value, 8) == 8 && value == 1, "an eventfd that counts down by one");
    FAILS(epoll_wait(outer, &got, 0, 0), EINVAL, "room for no events");
    close(inner), close(outer), close(counter);
}

static void sockets(void) {
    FAILS(bind(0x7fff, NULL, 0), EBADF, "bind of no descriptor");
    int null = open("/dev/null", O_RDWR);
    FAILS(listen(null, 1), ENOTSOCK, "listen on a file");
    FAILS(socket(AF_INET, SOCK_STREAM, IPPROTO_UDP), EPROTONOSUPPORT, "a stream of UDP");
    int stream = socket(AF_INET, SOCK_STREAM, 0), datagram = socket(AF_INET, SOCK_DGRAM, 0);
    FAILS(accept(datagram, NULL, NULL), EOPNOTSUPP, "accept on datagrams");
    FAILS(accept(stream, NULL, NULL), EINVAL, "accept without listen");
    FAILS(send(stream, "x", 1, MSG_NOSIGNAL), EPIPE, "send without a peer");
    close(stream), close(datagram), close(null);

    // An abstract name is all of its bytes, and free once closed.
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int size = snprintf(address.sun_path + 1, 60, "edges-%d", getpid());
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + 1 + size;
    for (int i = 0; i < 2; i++) {
        int a = socket(AF_UNIX, SOCK_STREAM, 0), b = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(bind(a, (void *) &address, length) == 0, "bind an abstract name");
        CHECK(bind(b, (void *) &address, length + 1) == 0, "and one with another zero at its end");
        close(b);
        b = socket(AF_UNIX, SOCK_STREAM, 0);
        FAILS(bind(b, (void *) &address, length), EADDRINUSE, "bind it twice");
        close(a), close(b);
    }

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
        return;
    if (fork() == 0) {
        for (int i = 0; i < 4; i++) {
            if (write(pair[1], "abcd", 4) != 4)
                _exit(1);
            usleep(20000);
        }
        _exit(0);
    }
    char text[16];
    CHECK(recv(pair[0], text, 16, MSG_WAITALL) == 16, "MSG_WAITALL waits for all of it");
    wait(NULL);
    CHECK(recv(pair[0], text, 16, MSG_DONTWAIT) == -1 && errno == EAGAIN, "and leaves nothing");
    close(pair[0]), close(pair[1]);
}

int main(void) {
    if (getenv("EDGES_WAIT") != NULL) {
        char c = 'x';
        return write(1, &c, 1) != 1 || read(0, &c, 1) != 0;
    }
    files();
    ending_children();
    locks_across_exec("/proc/self/exe");
    polling();
    sockets();
    if (failures == 0)
        printf("edges_files: ok\n");
    return failures != 0;
}
