// Edges at which a Darwin host answers otherwise than Linux, or has larger
// pages: what the kernel must make good itself.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static volatile sig_atomic_t signals;
static void count_signal(int sig) {
    (void) sig;
    signals++;
}

static long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int listening(int fd) {
    int value = -1;
    socklen_t len = sizeof(value);
    return getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &value, &len) == 0 ? value : -1;
}

static void sockets(void) {
    struct sockaddr_in name = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(name);
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listening(listener) == 0, "SO_ACCEPTCONN before listen");
    signal(SIGPIPE, count_signal);
    signals = 0;
    FAILS(write(client, "x", 1), EPIPE, "write without a peer");
    CHECK(signals == 1, "SIGPIPE for it");
    CHECK(bind(listener, (struct sockaddr *) &name, len) == 0 && listen(listener, 5) == 0 &&
            getsockname(listener, (struct sockaddr *) &name, &len) == 0 &&
            connect(client, (struct sockaddr *) &name, len) == 0, "a connection");
    int served = accept(listener, NULL, NULL);
    CHECK(listening(listener) == 1 && listening(served) == 0, "SO_ACCEPTCONN");

    // An urgent byte alone wakes a waiter for it at once.
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLPRI};
    CHECK(epoll_ctl(epoll, EPOLL_CTL_ADD, served, &event) == 0, "a watch for urgent data");
    CHECK(send(client, "a", 1, 0) == 1 && epoll_wait(epoll, &event, 1, 100) == 0, "plain data is not urgent");
    pid_t pid = fork();
    if (pid == 0) {
        usleep(100000);
        _exit(send(client, "!", 1, MSG_OOB) != 1);
    }
    long start = now_ms();
    CHECK(epoll_wait(epoll, &event, 1, 5000) == 1 && event.events == EPOLLPRI, "urgent data in an epoll");
    CHECK(now_ms() - start < 600, "without delay");
    waitpid(pid, NULL, 0);
    char data[8];
    CHECK(recv(served, data, 1, MSG_OOB) == 1 && data[0] == '!' && read(served, data, 8) == 1, "both bytes");

    // One SIGURG for one urgent byte, whatever comes behind it.
    signal(SIGURG, count_signal);
    CHECK(fcntl(served, F_SETOWN, getpid()) == 0, "an owner");
    signals = 0;
    // Behind a plain one: Darwin forgets an urgent byte that is the next to be
    // read when more comes after it (docs/LIMITATIONS.md).
    CHECK(send(client, "a", 1, 0) == 1 && send(client, "!", 1, MSG_OOB) == 1, "an urgent byte");
    for (int i = 0; i < 2000 && signals == 0; i++)
        usleep(1000);
    usleep(20000);
    int once = signals;
    CHECK(once >= 1, "SIGURG");
    for (int i = 0; i < 5; i++) {
        CHECK(send(client, "b", 1, 0) == 1, "data behind it");
        usleep(5000);
    }
    CHECK(signals == once, "no SIGURG for what comes behind it");
    CHECK(recv(served, data, 1, MSG_OOB) == 1 && read(served, data, 8) == 1 && read(served, data, 8) == 5,
            "the data");
    CHECK(send(client, "?", 1, MSG_OOB) == 1, "a second urgent byte");
    for (int i = 0; i < 2000 && signals == once; i++)
        usleep(1000);
    CHECK(signals > once, "SIGURG for it");
    close(epoll);
    close(served);
    close(client);
    close(listener);
}

static sigjmp_buf back;
static volatile sig_atomic_t fault_signal, fault_code;
static void fault(int sig, siginfo_t *info, void *context) {
    (void) context;
    fault_signal = sig;
    fault_code = info->si_code;
    siglongjmp(back, 1);
}

// The signal that a read (or a write of the byte there) at p brings; 0: none.
static int touch(volatile char *p, int writing) {
    fault_signal = 0;
    if (sigsetjmp(back, 1) == 0) {
        char c = *p;
        if (writing)
            *p = c;
    }
    return fault_signal;
}

// Protection is for each page of 4 KB, also where a host page holds four.
static void small_pages(void) {
    enum { PAGES = 12, SIZE = 4096 };
    struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO}, old[2];
    sigaction(SIGSEGV, &action, &old[0]);
    sigaction(SIGBUS, &action, &old[1]);
    char *map = mmap(NULL, PAGES * SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(map, 7, PAGES * SIZE);
    // By turns: none, read only, all, over whole host pages and parts of them.
    for (int i = 0; i < PAGES; i++)
        CHECK(mprotect(map + i * SIZE, SIZE, i % 3 == 0 ? PROT_NONE : i % 3 == 1 ? PROT_READ : PROT_READ | PROT_WRITE)
                == 0, "protect a page");
    int wrong = 0;
    for (int i = 0; i < PAGES; i++) {
        char *p = map + i * SIZE + 100;
        wrong += touch(p, 0) != (i % 3 == 0 ? SIGSEGV : 0);
        wrong += touch(p, 1) != (i % 3 == 2 ? 0 : SIGSEGV);
    }
    CHECK(wrong == 0, "each page has its own protection");
    for (int i = 0; i < PAGES; i += 3)
        CHECK(mprotect(map + i * SIZE, SIZE, PROT_READ) == 0 && map[i * SIZE + 100] == 7, "what was in it is back");
    // Unmapped pages between mapped ones, and one mapped into the gap.
    CHECK(munmap(map + 5 * SIZE, SIZE) == 0 && map[4 * SIZE] == 7 && map[6 * SIZE] == 7, "neighbours of a gap");
    CHECK(mmap(map + 5 * SIZE, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
            map + 5 * SIZE && map[5 * SIZE] == 0 && map[4 * SIZE] == 7 && map[6 * SIZE] == 7, "a page put in it");
    munmap(map, PAGES * SIZE);

    // Pages of a file at offsets that are no multiple of a host page.
    char path[] = "/tmp/edges-darwin-XXXXXX";
    int fd = mkstemp(path);
    unlink(path);
    static char page[SIZE];
    for (int i = 0; i < 8; i++) {
        memset(page, 'a' + i, SIZE);
        CHECK(write(fd, page, SIZE) == SIZE, "a file");
    }
    char *one = mmap(NULL, 2 * SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 3 * SIZE);
    char *two = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 4 * SIZE);
    char *mine = mmap(NULL, 3 * SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 5 * SIZE);
    CHECK(one != MAP_FAILED && two != MAP_FAILED && mine != MAP_FAILED, "pages of it mapped");
    CHECK(one[0] == 'd' && one[SIZE] == 'e' && two[0] == 'e' && mine[0] == 'f' && mine[2 * SIZE] == 'h',
            "each at its offset");
    one[SIZE + 1] = 'X';
    CHECK(two[1] == 'X' && pread(fd, page, 1, 4 * SIZE + 1) == 1 && page[0] == 'X', "a shared write is seen");
    mine[1] = 'Y';
    CHECK(pread(fd, page, 1, 5 * SIZE + 1) == 1 && page[0] == 'f', "a private one is not");
    CHECK(pwrite(fd, "Z", 1, 3 * SIZE + 2) == 1 && one[2] == 'Z', "a write to the file is seen");
    CHECK(msync(one, 2 * SIZE, MS_SYNC) == 0 && msync(one + SIZE, SIZE, MS_SYNC) == 0, "msync of either page");
    FAILS(mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 100), EINVAL, "an offset inside a page");
    close(fd);
    munmap(one, 2 * SIZE);
    munmap(two, SIZE);
    munmap(mine, 3 * SIZE);
    sigaction(SIGSEGV, &old[0], NULL);
    sigaction(SIGBUS, &old[1], NULL);
}

static long futex(atomic_int *word, int op, int value, struct timespec *timeout) {
    return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

// A futex in memory that two processes share, in a page that is not the first
// of its host page, and mapped at two addresses.
static void shared_futex(void) {
    char path[] = "/tmp/edges-darwin-XXXXXX";
    int fd = mkstemp(path);
    unlink(path);
    CHECK(ftruncate(fd, 8 * 4096) == 0, "a file to share");
    atomic_int *words = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 5 * 4096);
    pid_t pid = fork();
    if (pid == 0) {
        atomic_int *mine = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4 * 4096);
        if (mine == MAP_FAILED)
            _exit(1);
        mine += 4096 / sizeof(*mine);
        for (int i = 0; i < 500; i++) {
            struct timespec limit = {5, 0};
            while (atomic_load(mine) != 2 * i + 1)
                if (futex(mine, 0 /* FUTEX_WAIT */, 2 * i, &limit) < 0 && errno == ETIMEDOUT)
                    _exit(2);
            atomic_store(mine, 2 * i + 2);
            futex(mine, 1 /* FUTEX_WAKE */, 1, NULL);
        }
        _exit(0);
    }
    for (int i = 0; i < 500; i++) {
        atomic_store(words, 2 * i + 1);
        futex(words, 1, 1, NULL);
        struct timespec limit = {5, 0};
        int late = 0;
        while (!late && atomic_load(words) != 2 * i + 2)
            late = futex(words, 0, 2 * i + 1, &limit) < 0 && errno == ETIMEDOUT;
        if (late) {
            CHECK(0, "a wake from the other process");
            break;
        }
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a futex between processes");
    munmap(words, 4096);
    close(fd);
}

// A socket node takes no name that is there, and follows no link.
static void socket_nodes(void) {
    char dir[] = "/tmp/edges-darwin-XXXXXX", name[64], target[64];
    if (mkdtemp(dir) == NULL)
        return;
    snprintf(name, sizeof(name), "%s/link", dir);
    snprintf(target, sizeof(target), "%s/target", dir);
    CHECK(symlink(target, name) == 0, "a link to nothing");
    FAILS(mknod(name, S_IFSOCK | 0600, 0), EEXIST, "a socket node over a link");
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    strcpy(at.sun_path, name);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(bind(fd, (struct sockaddr *) &at, sizeof(at)), EADDRINUSE, "bind over a link");
    struct stat info;
    FAILS(lstat(target, &info), ENOENT, "nothing made where the link points");
    CHECK(lstat(name, &info) == 0 && S_ISLNK(info.st_mode), "the link is there");
    CHECK(mknod(target, S_IFSOCK | 0640, 0) == 0 && lstat(target, &info) == 0 && S_ISSOCK(info.st_mode) &&
            (info.st_mode & 0777) == 0640, "a socket node");
    close(fd);
    unlink(name);
    unlink(target);
    CHECK(rmdir(dir) == 0, "nothing else left");
}

int main(void) {
    alarm(120);
    umask(022);
    sockets();
    small_pages();
    shared_futex();
    socket_nodes();
    if (failures == 0)
        puts("edges_darwin: ok");
    return failures != 0;
}
