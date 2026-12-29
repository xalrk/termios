// Random sequences of system calls, one line for each call. The same seed
// makes the same calls, so the output of a run on Linux and of one in the
// guest can be compared line by line: call_sequences.py does that, and drops
// calls until the shortest sequence that still differs is left.
//
//   call_sequences [-c] [-k LIST] [-n CALLS] [-t] WORLD FIRST-SEED [SEEDS]
//   call_sequences ... WORLD SEED,SEED,...
//
// -k runs only the calls with these numbers (1,5,9-12), -c prints the calls
// as a C program with their results as comments, and -t works in a new tmpfs.
//
// A controller hands each call to one of a few actors (processes or threads),
// waits until that actor has finished it or sleeps in it, and only then goes
// on. So no line depends on which of two actors is faster. What may differ
// between two correct kernels is not printed: process ids, addresses and
// ports are printed as the slot they belong to.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define ACTORS 5
#define FDS 12
#define NO_PID 4000000
#define PING (-1)
#define PAGE 4096
#define WAKE SIGWINCH // interrupts a call that sleeps; no call uses it
#define COUNT(a) ((int) (sizeof(a) / sizeof((a)[0])))

struct shown_signal { int sig, code, pid, status, value; };

struct actor {
    volatile int live;    // started, and not seen dead
    volatile pid_t pid;   // of its process
    volatile pid_t tid;
    volatile int asked, done; // commands
    volatile int nsignals;
    struct shown_signal signals[64];
    char text[1024];
    char res[6000];
};

static struct shared {
    struct actor actor[ACTORS];
    struct sockaddr_storage addr[FDS]; // what a socket was bound to
    socklen_t addrlen[FDS];
    int id[12];        // queues, semaphores and shared memory
    int made[3][200];  // every one of them, to be removed at the end
    int nmade[3];
} *shared;

static __thread int me;
static __thread int step;
static int command_pipe[ACTORS][2], reply_pipe[2];
static int fd[FDS + 1];
// What each one is, for calls that want a certain kind, or NULL.
static const char *kind_of[FDS + 1];
static __thread char buf[1 << 17];
static int as_c;

// ---- What a call prints ----

static void add(char *to, size_t size, const char *format, va_list args) {
    size_t len = strlen(to);
    vsnprintf(to + len, size - len, format, args);
}
// The call, as C.
__attribute__((format(printf, 1, 2))) static void T(const char *format, ...) {
    va_list args;
    va_start(args, format);
    add(shared->actor[me].text, sizeof(shared->actor[me].text), format, args);
    va_end(args);
}
// What it gave.
__attribute__((format(printf, 1, 2))) static void R(const char *format, ...) {
    va_list args;
    va_start(args, format);
    add(shared->actor[me].res, sizeof(shared->actor[me].res), format, args);
    va_end(args);
}

static const char *error_name(int err) {
    static const struct { int err; const char *name; } names[] = {
#define E(x) {x, #x}
        E(EPERM), E(ENOENT), E(ESRCH), E(EINTR), E(EIO), E(ENXIO), E(E2BIG), E(ENOEXEC), E(EBADF), E(ECHILD),
        E(EAGAIN), E(ENOMEM), E(EACCES), E(EFAULT), E(ENOTBLK), E(EBUSY), E(EEXIST), E(EXDEV), E(ENODEV),
        E(ENOTDIR), E(EISDIR), E(EINVAL), E(ENFILE), E(EMFILE), E(ENOTTY), E(ETXTBSY), E(EFBIG), E(ENOSPC),
        E(ESPIPE), E(EROFS), E(EMLINK), E(EPIPE), E(EDOM), E(ERANGE), E(EDEADLK), E(ENAMETOOLONG), E(ENOLCK),
        E(ENOSYS), E(ENOTEMPTY), E(ELOOP), E(ENODATA), E(EOVERFLOW), E(ENOTSOCK), E(EDESTADDRREQ), E(EMSGSIZE),
        E(EPROTOTYPE), E(ENOPROTOOPT), E(EPROTONOSUPPORT), E(ESOCKTNOSUPPORT), E(EOPNOTSUPP), E(EAFNOSUPPORT),
        E(EADDRINUSE), E(EADDRNOTAVAIL), E(ENETUNREACH), E(ECONNABORTED), E(ECONNRESET), E(ENOBUFS), E(EISCONN),
        E(ENOTCONN), E(ETOOMANYREFS), E(ETIMEDOUT), E(ECONNREFUSED), E(EALREADY), E(EINPROGRESS), E(ESTALE),
#undef E
    };
    for (int i = 0; i < COUNT(names); i++)
        if (names[i].err == err)
            return names[i].name;
    return "unknown error";
}

// The result of a call, or its error.
static long ret(long result) {
    if (result == -1)
        R("-1 %s", error_name(errno));
    else
        R("%ld", result);
    return result;
}
// The same for a call whose result is a new descriptor.
static int ret_fd(int result) {
    if (result < 0)
        R("-1 %s", error_name(errno));
    else
        R("ok");
    return result;
}

static void show_data(const char *data, long size) {
    if (size <= 0)
        return;
    uint32_t hash = 2166136261u;
    for (long i = 0; i < size; i++)
        hash = (hash ^ (unsigned char) data[i]) * 16777619u;
    R(" \"");
    for (long i = 0; i < size && i < 12; i++)
        R("%c", data[i] >= ' ' && data[i] < 127 ? data[i] : '.');
    R("\" %08x", hash);
}

// The seconds left of 100 or 1000, on whatever machine.
static long rounded(long seconds) {
    return (seconds + 20) / 50 * 50;
}

static long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// ---- Choices ----

struct name { const char *name; long value; };
#define N(x) {#x, x}

static uint32_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15u;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9u;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebu;
    return (uint32_t) ((x ^ (x >> 31)) >> 16);
}

#define PICK(table, random) (&(table)[(random) % COUNT(table)])

// One of the first table with any of the second, each one time in `rare`.
static long flags(char *text, uint32_t random, const struct name *base, int nbase,
        const struct name *more, int nmore, int rare) {
    const struct name *first = &base[random % nbase];
    long value = first->value;
    strcpy(text, first->name);
    for (int i = 0; i < nmore; i++) {
        if (mix(random + 77 * i) % rare == 0) {
            value |= more[i].value;
            sprintf(text + strlen(text), "|%s", more[i].name);
        }
    }
    return value;
}
#define FLAGS(text, random, base, more, rare) flags(text, random, base, COUNT(base), more, COUNT(more), rare)

// Bytes that tell which write they came from.
static char *fill(int seed, int size) {
    static __thread char data[1 << 17];
    for (int i = 0; i < size; i++)
        data[i] = 'a' + (seed * 7 + i + i / 26) % 26;
    return data;
}

static const int sizes[] = {0, 1, 5, 10, 100, 512, 1000, 4095, 4096, 4097, 8192, 10000, 65536, 70000};
static const int small_sizes[] = {0, 1, 2, 5, 10, 10, 100, 100, 1000, 5000};
static const long offsets[] = {0, 0, 1, 5, 10, 100, 4095, 4096, 5000, 8192, 10000, 70000, -1, -5};

static const char *slot_of_pid(int pid) {
    static __thread char text[4][16];
    static __thread int next;
    if (pid == 0)
        return "0";
    for (int i = 0; i < ACTORS; i++) {
        if (shared->actor[i].pid == pid) {
            next = (next + 1) % 4;
            sprintf(text[next], "pid[%d]", i);
            return text[next];
        }
    }
    return "other";
}

// A slot for a new descriptor. What was there is closed first.
static int new_slot(uint32_t random) {
    int slot = random % FDS;
    if (fd[slot] >= 0) {
        close(fd[slot]);
        T("close(fd[%d]), ", slot);
    }
    fd[slot] = -1;
    kind_of[slot] = NULL;
    return slot;
}
// A slot that is in use, if one is.
static int slot_in_use(uint32_t random) {
    for (int i = 0; i < FDS; i++) {
        int slot = (random + i) % FDS;
        if (fd[slot] >= 0 && random % 32 != 0)
            return slot;
    }
    return random % FDS;
}
#define FD(slot) fd[slot]

static int find_type(uint32_t random, mode_t type) {
    for (int i = 0; i < FDS; i++) {
        int slot = (random + i) % FDS;
        struct stat st;
        if (fd[slot] >= 0 && fstat(fd[slot], &st) == 0 && (st.st_mode & S_IFMT) == type)
            return slot;
    }
    return slot_in_use(random);
}

static bool is_kind(int slot, const char *kind) {
    return fd[slot] >= 0 && kind_of[slot] != NULL && strcmp(kind_of[slot], kind) == 0;
}
static int find_kind(uint32_t random, const char *kind) {
    for (int i = 0; i < FDS; i++)
        if (is_kind((random + i) % FDS, kind))
            return (random + i) % FDS;
    return -1;
}

// ---- Calls on any descriptor ----

typedef void call_fn(const uint32_t *a);

static void do_close(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    T("close(fd[%d]) + (fd[%d] = -1) + 1", s, s);
    ret(close(FD(s)));
    fd[s] = -1;
}

static int read_size(uint32_t random) {
    return *PICK(sizes, random);
}

// What a signalfd or an inotify gives has process ids and the like in it.
static void show_read(int slot, long size) {
    char link[40], name[40] = "";
    snprintf(link, sizeof(link), "/proc/self/fd/%d", FD(slot));
    int error = errno;
    if (size > 0 && readlink(link, name, sizeof(name) - 1) > 0 && (strstr(name, "signalfd") || strstr(name, "inotify")))
        return;
    errno = error;
    show_data(buf, size);
}
static void do_read(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = read_size(a[1]);
    T("read(fd[%d], buf, %d)", s, size);
    show_read(s, ret(read(FD(s), buf, size)));
}

static void do_write(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = read_size(a[1]);
    T("write(fd[%d], fill(%d, %d), %d)", s, step, size, size);
    ret(write(FD(s), fill(step, size), size));
}

static void do_readv(const uint32_t *a) {
    int s = slot_in_use(a[0]), one = *PICK(small_sizes, a[1]), two = *PICK(small_sizes, a[2]);
    struct iovec iov[2] = {{buf, one}, {buf + one, two}};
    T("readv(fd[%d], (struct iovec[]) {{buf, %d}, {buf + %d, %d}}, 2)", s, one, one, two);
    show_read(s, ret(readv(FD(s), iov, 2)));
}

static void do_writev(const uint32_t *a) {
    int s = slot_in_use(a[0]), one = *PICK(small_sizes, a[1]), two = *PICK(small_sizes, a[2]);
    char *data = fill(step, one + two);
    struct iovec iov[2] = {{data, one}, {data + one, two}};
    T("writev(fd[%d], (struct iovec[]) {{fill(%d, %d), %d}, {fill(%d, %d) + %d, %d}}, 2)", s,
            step, one + two, one, step, one + two, one, two);
    ret(writev(FD(s), iov, 2));
}

static void do_dup(const uint32_t *a) {
    int from = slot_in_use(a[0]);
    int to = a[1] % FDS;
    if (to == from)
        to = (to + 1) % FDS;
    int s = new_slot(to);
    if (a[2] % 3 == 0) {
        T("fd[%d] = fcntl(fd[%d], F_DUPFD_CLOEXEC, 50)", s, from);
        fd[s] = ret_fd(fcntl(FD(from), F_DUPFD_CLOEXEC, 50));
        if (fd[s] >= 0)
            R(" %s", fd[s] >= 50 ? "high" : "low");
    } else {
        T("fd[%d] = dup(fd[%d])", s, from);
        fd[s] = ret_fd(dup(FD(from)));
    }
    kind_of[s] = kind_of[from];
}

static void do_dup2(const uint32_t *a) {
    int from = slot_in_use(a[0]), to = slot_in_use(a[1]);
    static const struct name kinds[] = {{"0", 0}, N(O_CLOEXEC), {"0x1", 1}};
    const struct name *how = PICK(kinds, a[2]);
    T("dup3(fd[%d], fd[%d], %s)", from, to, how->name);
    if (ret_fd(dup3(FD(from), FD(to), how->value)) >= 0)
        kind_of[to] = kind_of[from];
}

static void do_getfl(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    T("fcntl(fd[%d], F_GETFL)", s);
    int got = fcntl(FD(s), F_GETFL);
    if (got < 0)
        ret(got);
    else
        R("%#x", got & ~(0100000 | 0400000)); // O_LARGEFILE is the C library's business
    R(" cloexec %d", fcntl(FD(s), F_GETFD));
}

static const struct name none[] = {{"0", 0}};

static void do_setfl(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    static const struct name more[] = {N(O_NONBLOCK), N(O_NONBLOCK), N(O_APPEND)};
    char text[200];
    long value = FLAGS(text, a[1], none, more, 2);
    T("fcntl(fd[%d], F_SETFL, %s)", s, text);
    ret(fcntl(FD(s), F_SETFL, value));
}

static void do_fionread(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = -1;
    T("ioctl(fd[%d], FIONREAD, buf)", s);
    if (ret(ioctl(FD(s), FIONREAD, &size)) == 0)
        R(" %d", size);
}

static void show_events(unsigned events) {
    static const struct name names[] = {
        {"IN", EPOLLIN}, {"PRI", EPOLLPRI}, {"OUT", EPOLLOUT}, {"ERR", EPOLLERR}, {"HUP", EPOLLHUP},
        {"RDNORM", EPOLLRDNORM}, {"RDBAND", EPOLLRDBAND}, {"WRNORM", EPOLLWRNORM}, {"WRBAND", EPOLLWRBAND},
        {"RDHUP", EPOLLRDHUP}, {"NVAL", POLLNVAL},
    };
    const char *between = "";
    for (int i = 0; i < COUNT(names); i++) {
        if (events & names[i].value) {
            R("%s%s", between, names[i].name);
            between = "|";
            events &= ~names[i].value;
        }
    }
    if (events)
        R("%s%#x", between, events);
}

// Every descriptor, so that a wrong readiness is seen soon.
static void do_poll(const uint32_t *a) {
    struct pollfd fds[FDS];
    static const struct name kinds[] = {
        N(POLLIN|POLLOUT|POLLPRI|POLLRDHUP), N(POLLIN), N(POLLOUT), {"0", 0},
        N(POLLRDNORM|POLLWRNORM|POLLRDBAND|POLLWRBAND),
    };
    const struct name *events = PICK(kinds, a[0] % 3 ? 0 : a[1]);
    for (int i = 0; i < FDS; i++)
        fds[i] = (struct pollfd) {.fd = fd[i], .events = events->value};
    T("poll_all(%s)", events->name);
    int ready = ret(poll(fds, FDS, 0));
    for (int i = 0; i < FDS && ready > 0; i++) {
        if (fds[i].revents) {
            R(" %d:", i);
            show_events(fds[i].revents);
        }
    }
}

static void do_epoll_create(const uint32_t *a) {
    int s = new_slot(a[0]);
    T("fd[%d] = epoll_create1(0)", s);
    fd[s] = ret_fd(epoll_create1(0));
    kind_of[s] = "eventpoll";
}

static void do_epoll_ctl(const uint32_t *a) {
    int ep = find_kind(a[0], "eventpoll"), s = slot_in_use(a[1]);
    if (ep < 0) {
        do_epoll_create(a);
        return;
    }
    static const struct name ops[] = {
        N(EPOLL_CTL_ADD), N(EPOLL_CTL_ADD), N(EPOLL_CTL_ADD), N(EPOLL_CTL_MOD), N(EPOLL_CTL_MOD), N(EPOLL_CTL_DEL),
    };
    static const struct name base[] = {N(EPOLLIN), N(EPOLLOUT), N(EPOLLIN|EPOLLOUT), N(EPOLLIN|EPOLLRDHUP), {"0", 0}};
    static const struct name more[] = {N(EPOLLET), N(EPOLLET), N(EPOLLONESHOT), N(EPOLLPRI)};
    const struct name *op = PICK(ops, a[2]);
    char text[200];
    long events = FLAGS(text, a[3], base, more, 4);
    T("epoll_ctl(fd[%d], %s, fd[%d], &(struct epoll_event) {.events = %s, .data.u32 = %d})", ep, op->name, s, text, s);
    struct epoll_event event = {.events = events, .data.u32 = s};
    ret(epoll_ctl(FD(ep), op->value, FD(s), &event));
}

static void do_epoll_wait(const uint32_t *a) {
    int ep = find_kind(a[0], "eventpoll");
    if (ep < 0) {
        do_epoll_create(a);
        return;
    }
    struct epoll_event events[32];
    int timeout = a[1] % 6 == 0 ? -1 : 0;
    T("epoll_wait(fd[%d], events, 32, %d)", ep, timeout);
    int got = ret(epoll_wait(FD(ep), events, 32, timeout));
    // The order is not promised.
    for (int slot = 0; slot < FDS; slot++) {
        for (int i = 0; i < got; i++) {
            if (events[i].data.u32 == (uint32_t) slot) {
                R(" %d:", slot);
                show_events(events[i].events);
            }
        }
    }
}

// ---- Files ----

static const char *const paths[] = {
    "a", "a", "a", "b", "b", "c", "d", "d", "d/a", "d/a", "d/b", "d/e", "d/e/a", "e", "l", "l", "l/a", "a/", "d/",
    ".", "..", "d/..", "d/.", "a/b", "nope/a", "", "d/e/../b", "d//a", "l/", "m",
};
static const char *path(uint32_t random) {
    return *PICK(paths, random);
}
// For calls that change the file: not the folder above, which is shared.
static const char *own_path(uint32_t random) {
    const char *name = path(random);
    return strncmp(name, "..", 2) && *name ? name : "a";
}
static const int modes[] = {0644, 0644, 0600, 0666, 0755, 0777, 0700, 0444, 0222, 0000, 01777, 04755, 02755, 02770, 0111};

static const struct name access_modes[] = {N(O_RDONLY), N(O_RDWR), N(O_RDWR), N(O_WRONLY)};
static const struct name open_flags[] = {
    N(O_CREAT), N(O_CREAT), N(O_CREAT), N(O_EXCL), N(O_TRUNC), N(O_APPEND), N(O_NONBLOCK), N(O_CLOEXEC),
};
static const struct name open_rare[] = {
    {"0", 0}, {"0", 0}, {"0", 0}, {"0", 0}, {"0", 0}, {"0", 0}, N(O_DIRECTORY), N(O_DIRECTORY), N(O_NOFOLLOW),
    N(O_PATH), N(O_PATH|O_NOFOLLOW), N(O_NOATIME),
};

static void do_open(const uint32_t *a) {
    int s = new_slot(a[0]), mode = *PICK(modes, a[3]);
    const char *name = path(a[1]);
    char text[300];
    long value = FLAGS(text, a[2], access_modes, open_flags, 4);
    const struct name *rare = PICK(open_rare, a[4]);
    if (rare->value) {
        value |= rare->value;
        sprintf(text + strlen(text), "|%s", rare->name);
    }
    // What the two together do has changed between versions of Linux.
    if ((value & O_DIRECTORY) && (value & O_CREAT)) {
        value &= ~O_CREAT;
        sprintf(text, "%#lx", value);
    }
    T("fd[%d] = open(\"%s\", %s, %#o)", s, name, text, mode);
    fd[s] = ret_fd(open(name, value, mode));
}

static void do_make_file(const uint32_t *a) {
    static const char *const names[] = {"a", "a", "b", "d/a", "d/b"};
    int s = new_slot(a[0]);
    const char *name = *PICK(names, a[1]);
    T("fd[%d] = open(\"%s\", O_RDWR|O_CREAT, 0666)", s, name);
    fd[s] = ret_fd(open(name, O_RDWR | O_CREAT, 0666));
}

static void do_make_folder(const uint32_t *a) {
    int mode = a[0] % 2 ? 0777 : 0755;
    T("mkdir(\"d\", %#o)", mode);
    ret(mkdir("d", mode));
}

static void do_openat(const uint32_t *a) {
    int dir = find_type(a[1], S_IFDIR), s = new_slot((unsigned) dir == a[0] % FDS ? a[0] + 1 : a[0]);
    const char *name = path(a[2]);
    char text[300];
    long value = FLAGS(text, a[3], access_modes, open_flags, 4);
    T("fd[%d] = openat(fd[%d], \"%s\", %s, 0644)", s, dir, name, text);
    fd[s] = ret_fd(openat(FD(dir), name, value, 0644));
}

static void do_pread(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = read_size(a[1]);
    long offset = *PICK(offsets, a[2]);
    T("pread(fd[%d], buf, %d, %ld)", s, size, offset);
    show_data(buf, ret(pread(FD(s), buf, size, offset)));
}

static void do_pwrite(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = read_size(a[1]);
    long offset = *PICK(offsets, a[2]);
    T("pwrite(fd[%d], fill(%d, %d), %d, %ld)", s, step, size, size, offset);
    ret(pwrite(FD(s), fill(step, size), size, offset));
}

static void do_lseek(const uint32_t *a) {
    static const struct name whences[] = {N(SEEK_SET), N(SEEK_SET), N(SEEK_CUR), N(SEEK_END), {"9", 9}};
    int s = slot_in_use(a[0]);
    struct stat st;
    // Positions in a directory are the file system's own.
    if (fstat(FD(s), &st) == 0 && S_ISDIR(st.st_mode)) {
        T("lseek(fd[%d], 0, SEEK_SET)", s);
        ret(lseek(FD(s), 0, SEEK_SET));
        return;
    }
    long offset = *PICK(offsets, a[1]);
    const struct name *whence = PICK(whences, a[2]);
    T("lseek(fd[%d], %ld, %s)", s, offset, whence->name);
    ret(lseek(FD(s), offset, whence->value));
}

static void do_truncate(const uint32_t *a) {
    long size = *PICK(offsets, a[1]);
    if (a[2] % 2) {
        const char *name = path(a[0]);
        T("truncate(\"%s\", %ld)", name, size);
        ret(truncate(name, size));
    } else {
        int s = slot_in_use(a[0]);
        T("ftruncate(fd[%d], %ld)", s, size);
        ret(ftruncate(FD(s), size));
    }
}

static void do_fallocate(const uint32_t *a) {
    static const struct name kinds[] = {{"0", 0}, {"1 /* keep size */", 1}, {"3 /* punch hole, keep size */", 3}, {"2 /* punch hole */", 2}};
    int s = slot_in_use(a[0]);
    long offset = *PICK(offsets, a[1]), size = *PICK(offsets, a[2]);
    const struct name *mode = PICK(kinds, a[3]);
    T("fallocate(fd[%d], %s, %ld, %ld)", s, mode->name, offset, size);
    ret(fallocate(FD(s), mode->value, offset, size));
}

static void do_rename(const uint32_t *a) {
    static const struct name kinds[] = {
        {"0", 0}, {"0", 0}, {"0", 0}, {"1 /* no replace */", 1}, {"2 /* exchange */", 2}, {"3", 3},
    };
    const char *from = path(a[0]), *to = path(a[1]);
    const struct name *how = PICK(kinds, a[2]);
    T("syscall(SYS_renameat2, AT_FDCWD, \"%s\", AT_FDCWD, \"%s\", %s)", from, to, how->name);
    ret(syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, how->value));
}

static void do_link(const uint32_t *a) {
    static const struct name kinds[] = {{"0", 0}, {"0", 0}, N(AT_SYMLINK_FOLLOW), {"1", 1}};
    const char *from = path(a[0]), *to = path(a[1]);
    const struct name *how = PICK(kinds, a[2]);
    T("linkat(AT_FDCWD, \"%s\", AT_FDCWD, \"%s\", %s)", from, to, how->name);
    ret(linkat(AT_FDCWD, from, AT_FDCWD, to, how->value));
}

static void do_symlink(const uint32_t *a) {
    static const char *const names[] = {"l", "l", "d/a", "b", "e", "m", "d/", "a", "d/l"};
    const char *from = path(a[0]), *to = *PICK(names, a[1]);
    T("symlink(\"%s\", \"%s\")", from, to);
    ret(symlink(from, to));
}

static void do_readlink(const uint32_t *a) {
    const char *name = path(a[0]);
    int size = *PICK(small_sizes, a[1]);
    T("syscall(SYS_readlinkat, AT_FDCWD, \"%s\", buf, %d)", name, size);
    show_data(buf, ret(syscall(SYS_readlinkat, AT_FDCWD, name, buf, size)));
}

static void do_unlink(const uint32_t *a) {
    static const struct name kinds[] = {{"0", 0}, {"0", 0}, N(AT_REMOVEDIR), {"1", 1}};
    const char *name = path(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("unlinkat(AT_FDCWD, \"%s\", %s)", name, how->name);
    ret(unlinkat(AT_FDCWD, name, how->value));
}

static void do_mkdir(const uint32_t *a) {
    static const char *const names[] = {"d", "d", "d/e", "e", "d/e/", "l", "b", "nope/x", ".", "d/.."};
    const char *name = *PICK(names, a[0]);
    int mode = a[1] % 2 ? 0777 : *PICK(modes, a[2]);
    T("mkdir(\"%s\", %#o)", name, mode);
    ret(mkdir(name, mode));
}

static void do_mknod(const uint32_t *a) {
    static const struct name kinds[] = {N(S_IFREG), N(S_IFIFO), N(S_IFSOCK), N(S_IFDIR), {"0", 0}};
    const char *name = path(a[0]);
    const struct name *kind = PICK(kinds, a[1]);
    T("mknod(\"%s\", %s|0640, 0)", name, kind->name);
    ret(mknod(name, kind->value | 0640, 0));
}

static void do_chmod(const uint32_t *a) {
    int mode = *PICK(modes, a[1]);
    if (a[2] % 3 == 0) {
        int s = slot_in_use(a[0]);
        T("fchmod(fd[%d], %#o)", s, mode);
        ret(fchmod(FD(s), mode));
    } else {
        const char *name = own_path(a[0]);
        T("chmod(\"%s\", %#o)", name, mode);
        ret(chmod(name, mode));
    }
}

static void do_chown(const uint32_t *a) {
    static const int ids[] = {0, 1000, 1000, 1000, 1001, -1, -1};
    int uid = *PICK(ids, a[1]), gid = *PICK(ids, a[2]);
    if (a[3] % 3 == 0) {
        int s = slot_in_use(a[0]);
        T("fchown(fd[%d], %d, %d)", s, uid, gid);
        ret(fchown(FD(s), uid, gid));
    } else {
        const char *name = own_path(a[0]);
        int how = a[3] % 2 ? AT_SYMLINK_NOFOLLOW : 0;
        T("fchownat(AT_FDCWD, \"%s\", %d, %d, %s)", name, uid, gid, how ? "AT_SYMLINK_NOFOLLOW" : "0");
        ret(fchownat(AT_FDCWD, name, uid, gid, how));
    }
}

static void show_stat(const struct stat *st) {
    R(" mode %o uid %d gid %d", st->st_mode, st->st_uid, st->st_gid);
    // Links and sizes of directories are the file system's own.
    if (!S_ISDIR(st->st_mode))
        R(" links %d size %ld", (int) st->st_nlink, (long) st->st_size);
    if (st->st_mtim.tv_sec < 100000)
        R(" mtime %ld.%09ld", (long) st->st_mtim.tv_sec, st->st_mtim.tv_nsec);
}

static void do_stat(const uint32_t *a) {
    struct stat st;
    int got;
    if (a[1] % 3 == 0) {
        int s = slot_in_use(a[0]);
        T("fstat(fd[%d], &st)", s);
        got = ret(fstat(FD(s), &st));
    } else {
        const char *name = path(a[0]);
        T("%s(\"%s\", &st)", a[1] % 3 == 1 ? "lstat" : "stat", name);
        got = ret(a[1] % 3 == 1 ? lstat(name, &st) : stat(name, &st));
        if (!strncmp(name, "..", 2))
            return;
    }
    if (got == 0)
        show_stat(&st);
}

static void do_utimens(const uint32_t *a) {
    static const struct name kinds[] = {
        {"0x3fffffff /* now */", 0x3fffffff}, {"0x3ffffffe /* omit */", 0x3ffffffe}, {"123456789", 123456789}, {"0", 0}, {"-5", -5},
    };
    const char *name = own_path(a[0]);
    const struct name *kind = PICK(kinds, a[1]);
    int how = a[2] % 2 ? AT_SYMLINK_NOFOLLOW : 0;
    T("utimensat(AT_FDCWD, \"%s\", (struct timespec[]) {{1, %s}, {1000, %s}}, %s)", name, kind->name, kind->name,
            how ? "AT_SYMLINK_NOFOLLOW" : "0");
    struct timespec times[2] = {{1, kind->value}, {1000, kind->value}};
    ret(utimensat(AT_FDCWD, name, times, how));
}

static void do_access(const uint32_t *a) {
    static const struct name kinds[] = {N(F_OK), N(R_OK), N(W_OK), N(X_OK), N(R_OK|W_OK), {"8", 8}};
    const char *name = path(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("access(\"%s\", %s)", name, how->name);
    ret(access(name, how->value));
}

static int by_name(const void *one, const void *two) {
    return strcmp(*(char *const *) one, *(char *const *) two);
}

static void do_getdents(const uint32_t *a) {
    int s = find_type(a[0], S_IFDIR), size = a[1] % 4 ? 32768 : 10;
    static __thread char kinds[100][64];
    char *names[100];
    int count = 0;
    T("syscall(SYS_getdents64, fd[%d], buf, %d)", s, size);
    long got = syscall(SYS_getdents64, FD(s), buf, size);
    if (got <= 0) {
        ret(got);
        return;
    }
    for (long at = 0; at < got && count < 100; count++) {
        unsigned short len;
        memcpy(&len, buf + at + 16, 2);
        snprintf(kinds[count], sizeof(kinds[0]), "%.50s/%d", buf + at + 19, buf[at + 18]);
        names[count] = kinds[count];
        at += len;
    }
    qsort(names, count, sizeof(names[0]), by_name);
    for (int i = 0; i < count; i++)
        R(" %s", names[i]);
}

static void do_chdir(const uint32_t *a) {
    static const char *const names[] = {"d", "d/e", "l", "a", "."};
    const char *name = *PICK(names, a[0]);
    // There and back, or later names would lead out of the test's folder.
    T("chdir(\"%s\") + fchdir(back)", name);
    int back = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
    ret(chdir(name));
    struct stat st;
    if (a[1] % 2)
        R(" a: %s", stat("a", &st) == 0 ? "there" : error_name(errno));
    if (fchdir(back) < 0)
        R(" no way back: %s", error_name(errno));
    close(back);
}

static void do_umask(const uint32_t *a) {
    static const int masks[] = {022, 0, 077, 0777, 027};
    int mask = *PICK(masks, a[0]);
    T("umask(%#o)", mask);
    R("%#o", umask(mask));
}

static void do_flock(const uint32_t *a) {
    static const struct name kinds[] = {
        N(LOCK_SH), N(LOCK_EX), N(LOCK_UN), N(LOCK_UN), N(LOCK_SH|LOCK_NB), N(LOCK_EX|LOCK_NB), N(LOCK_EX|LOCK_NB), {"0", 0},
    };
    int s = slot_in_use(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("flock(fd[%d], %s)", s, how->name);
    ret(flock(FD(s), how->value));
}

static void do_lock(const uint32_t *a) {
    static const struct name kinds[] = {
        N(F_SETLK), N(F_SETLK), N(F_SETLK), N(F_SETLKW), N(F_GETLK), N(F_GETLK), {"37 /* F_OFD_SETLK */", 37},
        {"37 /* F_OFD_SETLK */", 37}, {"36 /* F_OFD_GETLK */", 36}, {"38 /* F_OFD_SETLKW */", 38},
    };
    static const struct name types[] = {N(F_RDLCK), N(F_WRLCK), N(F_WRLCK), N(F_UNLCK), {"7", 7}};
    static const struct name whences[] = {N(SEEK_SET), N(SEEK_SET), N(SEEK_CUR), N(SEEK_END)};
    static const long lengths[] = {0, 0, 1, 5, 10, 100, 4096, -1, -5};
    int s = slot_in_use(a[0]);
    const struct name *cmd = PICK(kinds, a[1]), *type = PICK(types, a[2]), *whence = PICK(whences, a[3]);
    struct flock lock = {
        .l_type = type->value, .l_whence = whence->value, .l_start = *PICK(offsets, a[4]), .l_len = *PICK(lengths, a[5]),
    };
    T("fcntl(fd[%d], %s, &(struct flock) {.l_type = %s, .l_whence = %s, .l_start = %ld, .l_len = %ld})", s,
            cmd->name, type->name, whence->name, (long) lock.l_start, (long) lock.l_len);
    if (ret(fcntl(FD(s), cmd->value, &lock)) == 0 && (cmd->value == F_GETLK || cmd->value == 36)) {
        R(" type %d whence %d", lock.l_type, lock.l_whence);
        if (lock.l_type != F_UNLCK)
            R(" start %ld len %ld by %s", (long) lock.l_start, (long) lock.l_len,
                    lock.l_pid == -1 ? "-1" : slot_of_pid(lock.l_pid));
    }
}

static void do_copy(const uint32_t *a) {
    int in = slot_in_use(a[0]), out = slot_in_use(a[1]), size = read_size(a[2]);
    off_t from = *PICK(offsets, a[3]), to = *PICK(offsets, a[4]);
    if (a[5] % 4 == 1) {
        T("sendfile(fd[%d], fd[%d], &(off_t) {%ld}, %d)", out, in, (long) from, size);
        ret(sendfile(FD(out), FD(in), &from, size));
        R(" at %ld", (long) from);
    } else if (a[5] % 4 == 3) {
        T("sendfile(fd[%d], fd[%d], NULL, %d)", out, in, size);
        ret(sendfile(FD(out), FD(in), NULL, size));
    } else {
        T("syscall(SYS_copy_file_range, fd[%d], &(off_t) {%ld}, fd[%d], &(off_t) {%ld}, %dL, 0)", in, (long) from, out, (long) to, size);
        ret(syscall(SYS_copy_file_range, FD(in), &from, FD(out), &to, (size_t) size, 0));
        R(" at %ld %ld", (long) from, (long) to);
    }
}

static void do_xattr(const uint32_t *a) {
    static const char *const names[] = {"user.one", "user.two", "user.one", "trusted.x", "user.", "none.x", "one"};
    static const struct name kinds[] = {{"0", 0}, {"0", 0}, N(XATTR_CREATE), N(XATTR_REPLACE), {"4", 4}};
    const char *file = own_path(a[0]), *name = *PICK(names, a[1]);
    int size = *PICK(small_sizes, a[2]);
    if (size > 1000)
        size = 1000;
    const struct name *how = PICK(kinds, a[3]);
    if (a[4] % 4 < 2) {
        T("setxattr(\"%s\", \"%s\", fill(%d, %d), %d, %s)", file, name, step, size, size, how->name);
        ret(setxattr(file, name, fill(step, size), size, how->value));
    } else if (a[4] % 4 == 2) {
        T("getxattr(\"%s\", \"%s\", buf, %d)", file, name, size);
        long got = ret(getxattr(file, name, buf, size));
        if (size > 0)
            show_data(buf, got);
    } else {
        T("removexattr(\"%s\", \"%s\")", file, name);
        ret(removexattr(file, name));
    }
}

// ---- Pipes ----

static void do_pipe(const uint32_t *a) {
    static const struct name kinds[] = {
        N(O_NONBLOCK), N(O_NONBLOCK), N(O_NONBLOCK), {"0", 0}, N(O_NONBLOCK|O_CLOEXEC), N(O_NONBLOCK|O_DIRECT),
    };
    int s = new_slot(a[0] % (FDS - 1));
    new_slot(s + 1);
    const struct name *how = PICK(kinds, a[1]);
    T("pipe2(&fd[%d], %s)", s, how->name);
    ret(pipe2(&fd[s], how->value));
}

static void do_fifo(const uint32_t *a) {
    static const char *const names[] = {"f", "f", "g"};
    static const struct name kinds[] = {
        N(O_RDONLY|O_NONBLOCK), N(O_WRONLY|O_NONBLOCK), N(O_RDWR|O_NONBLOCK), N(O_RDONLY), N(O_WRONLY), N(O_RDWR),
    };
    int s = new_slot(a[0]);
    const char *name = *PICK(names, a[1]);
    const struct name *how = PICK(kinds, a[2]);
    mkfifo(name, 0666);
    T("fd[%d] = (mkfifo(\"%s\", 0666), open(\"%s\", %s))", s, name, name, how->name);
    fd[s] = ret_fd(open(name, how->value));
}

static void do_plain_file(const uint32_t *a) {
    static const struct name kinds[] = {N(O_RDWR|O_CREAT), N(O_RDWR|O_CREAT|O_APPEND), N(O_RDONLY|O_CREAT), N(O_WRONLY|O_CREAT)};
    int s = new_slot(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("fd[%d] = open(\"a\", %s, 0644)", s, how->name);
    fd[s] = ret_fd(open("a", how->value, 0644));
}

static const struct name splice_flags[] = {
    {"0", 0}, N(SPLICE_F_NONBLOCK), N(SPLICE_F_NONBLOCK), N(SPLICE_F_MOVE|SPLICE_F_NONBLOCK), {"16", 16},
};

static void do_splice(const uint32_t *a) {
    int in = slot_in_use(a[0]), out = slot_in_use(a[1]), size = read_size(a[2]);
    const struct name *how = PICK(splice_flags, a[3]);
    if (a[4] % 6 == 0) {
        off_t at = *PICK(offsets, a[5]);
        T("splice(fd[%d], &(off_t) {%ld}, fd[%d], NULL, %d, %s)", in, (long) at, out, size, how->name);
        ret(splice(FD(in), &at, FD(out), NULL, size, how->value));
        R(" at %ld", (long) at);
    } else {
        T("splice(fd[%d], NULL, fd[%d], NULL, %d, %s)", in, out, size, how->name);
        ret(splice(FD(in), NULL, FD(out), NULL, size, how->value));
    }
}

static void do_tee(const uint32_t *a) {
    int in = slot_in_use(a[0]), out = slot_in_use(a[1]), size = read_size(a[2]);
    const struct name *how = PICK(splice_flags, a[3]);
    T("tee(fd[%d], fd[%d], %d, %s)", in, out, size, how->name);
    ret(tee(FD(in), FD(out), size, how->value));
}

static void do_vmsplice(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = read_size(a[1]);
    const struct name *how = PICK(splice_flags, a[2]);
    // A pipe holds on to the pages themselves, so these must not change.
    char *data = mmap(NULL, size + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(data, fill(step, size), size);
    struct iovec iov = {data, size};
    bool in = (fcntl(FD(s), F_GETFL) & O_ACCMODE) == O_RDONLY;
    T("vmsplice(fd[%d], &(struct iovec) {fresh(%d, %d), %d}, 1, %s)", s, step, size, size, how->name);
    errno = 0;
    long got = ret(vmsplice(FD(s), &iov, 1, how->value));
    if (in)
        show_data(data, got);
    munmap(data, size + 1);
}

static void do_pipe_size(const uint32_t *a) {
    static const int wanted[] = {4096, 1, 0, 8192, 8193, 65536, 131072, 262144, -1};
    int s = slot_in_use(a[0]), size = *PICK(wanted, a[1]);
    if (a[2] % 3 == 0) {
        T("fcntl(fd[%d], F_GETPIPE_SZ)", s);
        ret(fcntl(FD(s), F_GETPIPE_SZ));
    } else {
        T("fcntl(fd[%d], F_SETPIPE_SZ, %d)", s, size);
        ret(fcntl(FD(s), F_SETPIPE_SZ, size));
    }
}

// ---- Sockets ----

static const struct name socket_flags[] = {N(SOCK_NONBLOCK), N(SOCK_NONBLOCK), N(SOCK_NONBLOCK), {"0", 0}};
static const struct name socket_types[] = {N(SOCK_STREAM), N(SOCK_STREAM), N(SOCK_DGRAM), N(SOCK_SEQPACKET)};

static void do_socketpair(const uint32_t *a) {
    int s = new_slot(a[0] % (FDS - 1));
    new_slot(s + 1);
    const struct name *type = PICK(socket_types, a[1]), *how = PICK(socket_flags, a[2]);
    T("socketpair(AF_UNIX, %s|%s, 0, &fd[%d])", type->name, how->name, s);
    ret(socketpair(AF_UNIX, type->value | how->value, 0, &fd[s]));
    shared->addrlen[s] = shared->addrlen[s + 1] = 0;
}

static void do_socket(const uint32_t *a) {
    static const struct name families[] = {N(AF_UNIX), N(AF_INET), N(AF_INET)};
    int s = new_slot(a[0]);
    const struct name *family = PICK(families, a[1]), *type = PICK(socket_types, a[2]), *how = PICK(socket_flags, a[3]);
    T("fd[%d] = socket(%s, %s|%s, 0)", s, family->name, type->name, how->name);
    fd[s] = ret_fd(socket(family->value, type->value | how->value, 0));
    shared->addrlen[s] = 0;
}

static int family_of(int s) {
    int family = 0, saved = errno;
    socklen_t len = sizeof(family);
    int got = getsockopt(FD(s), SOL_SOCKET, SO_DOMAIN, &family, &len);
    errno = saved;
    return got < 0 ? AF_UNIX : family;
}

static void show_addr(const struct sockaddr_storage *addr, socklen_t len) {
    if (len == 0) {
        R(" no address");
        return;
    }
    if (addr->ss_family == AF_UNIX) {
        if (len <= sizeof(sa_family_t))
            R(" unnamed");
        else
            R(" \"%s\" len %d", ((const struct sockaddr_un *) addr)->sun_path, (int) len);
        return;
    }
    const struct sockaddr_in *in = (const void *) addr;
    if (addr->ss_family == AF_INET) {
        for (int i = 0; i < FDS; i++) {
            const struct sockaddr_in *known = (const void *) &shared->addr[i];
            if (shared->addrlen[i] > 0 && known->sin_family == AF_INET && known->sin_port == in->sin_port) {
                R(" %s port of %d", inet_ntoa(in->sin_addr), i);
                return;
            }
        }
        R(" %s port %s", inet_ntoa(in->sin_addr), in->sin_port ? "other" : "0");
    } else {
        R(" family %d len %d", addr->ss_family, (int) len);
    }
}

static void do_bind(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    struct sockaddr_storage addr = {0};
    socklen_t len;
    if (family_of(s) == AF_INET) {
        struct sockaddr_in *in = (void *) &addr;
        *in = (struct sockaddr_in) {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        len = sizeof(*in);
        T("bind_loopback(fd[%d], %d)", s, s);
    } else {
        struct sockaddr_un *un = (void *) &addr;
        un->sun_family = AF_UNIX;
        sprintf(un->sun_path, "s%d", a[1] % 3);
        len = offsetof(struct sockaddr_un, sun_path) + 3;
        T("bind_unix(fd[%d], %d, \"%s\")", s, s, un->sun_path);
    }
    if (ret(bind(FD(s), (void *) &addr, len)) == 0) {
        len = sizeof(addr);
        getsockname(FD(s), (void *) &addr, &len);
        shared->addr[s] = addr;
        shared->addrlen[s] = len;
    }
}

static void do_listen(const uint32_t *a) {
    int s = slot_in_use(a[0]), backlog = a[1] % 3 * 4;
    T("listen(fd[%d], %d)", s, backlog);
    ret(listen(FD(s), backlog));
}

// Loopback traffic is delivered soon after the call, not in it.
static void let_arrive(int s) {
    if (family_of(s) == AF_INET)
        usleep(2000);
}

static int bound_slot(uint32_t random, int family) {
    for (int i = 0; i < FDS; i++) {
        int slot = (random + i) % FDS;
        if (shared->addrlen[slot] > 0 && shared->addr[slot].ss_family == family)
            return slot;
    }
    return random % FDS;
}

static void do_connect(const uint32_t *a) {
    int s = slot_in_use(a[0]), to = bound_slot(a[1], family_of(s));
    if (a[2] % 16 == 0) {
        T("connect(fd[%d], &(struct sockaddr) {.sa_family = AF_UNSPEC}, sizeof(struct sockaddr))", s);
        struct sockaddr addr = {.sa_family = AF_UNSPEC};
        ret(connect(FD(s), &addr, sizeof(addr)));
    } else {
        T("connect(fd[%d], (void *) &addr[%d], addrlen[%d])", s, to, to);
        ret(connect(FD(s), (void *) &shared->addr[to], shared->addrlen[to]));
    }
    let_arrive(s);
}

static void do_accept(const uint32_t *a) {
    int from = -1;
    for (int i = 0; i < FDS && from < 0; i++) {
        int slot = (a[0] + i) % FDS, listening = 0;
        socklen_t len = sizeof(listening);
        if (FD(slot) >= 0 && getsockopt(FD(slot), SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) == 0 && listening)
            from = slot;
    }
    if (from < 0)
        from = slot_in_use(a[0]);
    int s = new_slot((unsigned) from == a[1] % FDS ? a[1] + 1 : a[1]);
    struct sockaddr_storage addr = {0};
    socklen_t len = sizeof(addr);
    const struct name *how = PICK(socket_flags, a[2]);
    T("fd[%d] = accept4(fd[%d], NULL, NULL, %s)", s, from, how->name);
    fd[s] = ret_fd(accept4(FD(from), (void *) &addr, &len, how->value));
    shared->addrlen[s] = 0;
    if (fd[s] >= 0)
        show_addr(&addr, len);
}

static const struct name send_flags[] = {
    {"0", 0}, {"0", 0}, N(MSG_NOSIGNAL), N(MSG_DONTWAIT), N(MSG_DONTWAIT|MSG_NOSIGNAL), N(MSG_MORE), N(MSG_EOR), N(MSG_OOB),
};
static const struct name recv_flags[] = {
    {"0", 0}, {"0", 0}, N(MSG_DONTWAIT), N(MSG_PEEK|MSG_DONTWAIT), N(MSG_TRUNC|MSG_DONTWAIT), N(MSG_PEEK|MSG_TRUNC|MSG_DONTWAIT),
    N(MSG_WAITALL|MSG_DONTWAIT), N(MSG_OOB|MSG_DONTWAIT),
};

static void do_send(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = *PICK(small_sizes, a[1]);
    const struct name *how = PICK(send_flags, a[2]);
    T("send(fd[%d], fill(%d, %d), %d, %s)", s, step, size, size, how->name);
    ret(send(FD(s), fill(step, size), size, how->value));
    let_arrive(s);
}

static void do_sendto(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = *PICK(small_sizes, a[1]), to = bound_slot(a[3], family_of(s));
    const struct name *how = PICK(send_flags, a[2]);
    T("sendto(fd[%d], fill(%d, %d), %d, %s, (void *) &addr[%d], addrlen[%d])", s, step, size, size, how->name, to, to);
    ret(sendto(FD(s), fill(step, size), size, how->value, (void *) &shared->addr[to], shared->addrlen[to]));
    let_arrive(s);
}

static void do_recv(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = *PICK(small_sizes, a[1]);
    const struct name *how = PICK(recv_flags, a[2]);
    struct sockaddr_storage addr = {0};
    socklen_t len = sizeof(addr);
    T("recvfrom(fd[%d], buf, %d, %s, NULL, NULL)", s, size, how->name);
    long got = ret(recvfrom(FD(s), buf, size, how->value, (void *) &addr, &len));
    // With MSG_TRUNC a TCP socket drops the bytes and leaves the buffer.
    if (!(how->value & MSG_TRUNC))
        show_data(buf, got < size ? got : size);
    if (got >= 0)
        show_addr(&addr, len);
}

static void do_send_fd(const uint32_t *a) {
    int s = slot_in_use(a[0]), passed = slot_in_use(a[1]), size = *PICK(small_sizes, a[2]), count = 1 + a[3] % 2;
    // Sockets in flight inside each other are only freed some time later, so
    // what is passed is no socket.
    struct stat st;
    bool socket = fstat(FD(passed), &st) < 0 || S_ISSOCK(st.st_mode);
    int one = socket ? 0 : FD(passed);
    char control[CMSG_SPACE(2 * sizeof(int))] = {0};
    struct iovec iov = {fill(step, size), size};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
    int fds[2] = {one, one};
    memcpy(CMSG_DATA(cmsg), fds, count * sizeof(int));
    if (socket)
        T("send_fds(fd[%d], fill(%d, %d), %d, 0, %d)", s, step, size, size, count);
    else
        T("send_fds(fd[%d], fill(%d, %d), %d, fd[%d], %d)", s, step, size, size, passed, count);
    ret(sendmsg(FD(s), &msg, MSG_DONTWAIT));
    let_arrive(s);
}

static void do_recvmsg(const uint32_t *a) {
    int s = slot_in_use(a[0]), size = *PICK(small_sizes, a[1]), room = a[2] % 4, peek = a[3] % 5 == 0 ? MSG_PEEK : 0;
    char control[CMSG_SPACE(3 * sizeof(int))] = {0};
    struct iovec iov = {buf, size};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = room ? CMSG_LEN(room * sizeof(int)) : 0};
    T("recv_fds(fd[%d], buf, %d, %d, MSG_DONTWAIT%s)", s, size, room, peek ? "|MSG_PEEK" : "");
    long got = ret(recvmsg(FD(s), &msg, MSG_DONTWAIT | peek));
    if (got < 0)
        return;
    show_data(buf, got);
    R(" flags %#x", msg.msg_flags & ~MSG_CMSG_CLOEXEC);
    if (msg.msg_controllen < sizeof(struct cmsghdr))
        return;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        R(" control %d/%d len %d", cmsg->cmsg_level, cmsg->cmsg_type, (int) cmsg->cmsg_len);
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            for (size_t at = 0; at + sizeof(int) <= cmsg->cmsg_len - CMSG_LEN(0); at += sizeof(int)) {
                int got_fd;
                struct stat st;
                memcpy(&got_fd, CMSG_DATA(cmsg) + at, sizeof(int));
                R(" %s", fstat(got_fd, &st) < 0 ? error_name(errno) : "open");
                close(got_fd);
            }
        }
    }
}

static void do_shutdown(const uint32_t *a) {
    static const struct name kinds[] = {N(SHUT_RD), N(SHUT_WR), N(SHUT_WR), N(SHUT_RDWR), {"5", 5}};
    int s = slot_in_use(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("shutdown(fd[%d], %s)", s, how->name);
    ret(shutdown(FD(s), how->value));
    let_arrive(s);
}

static void do_sockopt(const uint32_t *a) {
    static const struct option { const char *text; int level, name; } options[] = {
#define O(level, name) {#level ", " #name, level, name}
        O(SOL_SOCKET, SO_ERROR), O(SOL_SOCKET, SO_ERROR), O(SOL_SOCKET, SO_TYPE), O(SOL_SOCKET, SO_DOMAIN), O(SOL_SOCKET, SO_PROTOCOL),
        O(SOL_SOCKET, SO_ACCEPTCONN), O(SOL_SOCKET, SO_REUSEADDR), O(SOL_SOCKET, SO_REUSEPORT), O(SOL_SOCKET, SO_KEEPALIVE),
        O(SOL_SOCKET, SO_BROADCAST), O(SOL_SOCKET, SO_OOBINLINE), O(SOL_SOCKET, SO_PASSCRED), O(SOL_SOCKET, SO_DONTROUTE),
        O(SOL_SOCKET, SO_SNDBUF), O(SOL_SOCKET, SO_RCVBUF), O(SOL_SOCKET, SO_RCVLOWAT), O(SOL_SOCKET, SO_PRIORITY),
        O(IPPROTO_TCP, TCP_NODELAY), O(IPPROTO_TCP, TCP_KEEPIDLE), O(IPPROTO_TCP, TCP_KEEPCNT), O(IPPROTO_TCP, TCP_CORK),
        O(IPPROTO_IP, IP_TTL), O(IPPROTO_IP, IP_TOS), {"SOL_SOCKET, 9999", SOL_SOCKET, 9999}, {"77, 1", 77, 1},
#undef O
    };
    static const int values[] = {0, 1, 1, 2, 100, 5000, -1};
    int s = slot_in_use(a[0]), value = *PICK(values, a[2]);
    const struct option *option = PICK(options, a[1]);
    socklen_t len = a[4] % 8 == 0 ? 2 : sizeof(int);
    if (a[3] % 2) {
        T("setsockopt(fd[%d], %s, &(int) {%d}, %d)", s, option->text, value, (int) len);
        ret(setsockopt(FD(s), option->level, option->name, &value, len));
    } else {
        value = 0;
        T("getsockopt(fd[%d], %s, buf, &(socklen_t) {%d})", s, option->text, (int) len);
        if (ret(getsockopt(FD(s), option->level, option->name, &value, &len)) == 0)
            R(" %d len %d", value, (int) len);
    }
}

static void do_names(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    struct sockaddr_storage addr = {0};
    socklen_t len = sizeof(addr);
    T("%s(fd[%d], (void *) buf, &(socklen_t) {128})", a[1] % 2 ? "getsockname" : "getpeername", s);
    if (ret((a[1] % 2 ? getsockname : getpeername)(FD(s), (void *) &addr, &len)) == 0)
        show_addr(&addr, len);
}

// ---- Memory ----

#define REGION ((char *) 0x3000000000)
#define REGION_PAGES 24

static sigjmp_buf fault_jump;
static volatile int faulting;
static siginfo_t fault_info;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void) context;
    if (!faulting) {
        signal(sig, SIG_DFL);
        return;
    }
    fault_info = *info;
    siglongjmp(fault_jump, 1);
}

static void show_fault(void) {
    long offset = (char *) fault_info.si_addr - REGION;
    R("%s code %d at ", fault_info.si_signo == SIGSEGV ? "SIGSEGV" : fault_info.si_signo == SIGBUS ? "SIGBUS" : "other", fault_info.si_code);
    if (offset >= 0 && offset < REGION_PAGES * PAGE)
        R("%#lx", offset);
    else
        R("%p", fault_info.si_addr);
}

static bool is_mapped(char *at) {
    return msync((char *) ((uintptr_t) at & -PAGE), PAGE, MS_ASYNC) == 0;
}

static int page_of(uint32_t random) {
    return random % REGION_PAGES;
}
static int length_from(int page, uint32_t random) {
    static const int lengths[] = {1, 1, 1, 2, 2, 3, 4, 6, 8, 16};
    int pages = *PICK(lengths, random);
    return page + pages > REGION_PAGES ? REGION_PAGES - page : pages;
}

static const struct name protections[] = {
    N(PROT_READ|PROT_WRITE), N(PROT_READ|PROT_WRITE), N(PROT_READ|PROT_WRITE), N(PROT_READ), N(PROT_READ), N(PROT_NONE), N(PROT_WRITE),
    N(PROT_READ|PROT_EXEC),
};

static void show_place(char *got) {
    if (got == MAP_FAILED)
        ret(-1);
    else
        R("%#lx", (long) (got - REGION));
}

static void do_mmap(const uint32_t *a) {
    static const struct name kinds[] = {
        N(MAP_PRIVATE|MAP_ANONYMOUS), N(MAP_PRIVATE|MAP_ANONYMOUS), N(MAP_SHARED|MAP_ANONYMOUS), N(MAP_PRIVATE), N(MAP_SHARED), N(MAP_SHARED),
    };
    int page = page_of(a[0]), pages = length_from(page, a[1]), s = a[5] % 3;
    const struct name *prot = PICK(protections, a[2]), *kind = PICK(kinds, a[3]);
    long offset = a[4] % 5 == 4 ? 1 : a[4] % 5 * PAGE;
    bool anonymous = kind->value & MAP_ANONYMOUS, careful = a[5] % 7 == 0;
    // A length that ends inside a page, now and then.
    long size = pages * PAGE - (a[5] % 11 == 0 ? 100 : 0);
    const char *fixed = careful ? "0x100000 /* fixed, no replace */" : "MAP_FIXED";
    if (anonymous)
        T("(char *) mmap(REGION + %#x, %#lx, %s, %s|%s, -1, 0) - REGION", page * PAGE, size, prot->name, kind->name, fixed);
    else
        T("(char *) mmap(REGION + %#x, %#lx, %s, %s|%s, fd[%d], %#lx) - REGION", page * PAGE, size, prot->name, kind->name, fixed, s, offset);
    show_place(mmap(REGION + page * PAGE, size, prot->value, kind->value | (careful ? 0x100000 : MAP_FIXED),
            anonymous ? -1 : FD(s), anonymous ? 0 : offset));
}

static void do_munmap(const uint32_t *a) {
    int page = page_of(a[0]), pages = length_from(page, a[1]), odd = a[2] % 16 == 0;
    T("munmap(REGION + %#x, %#x)", page * PAGE + odd, pages * PAGE);
    ret(munmap(REGION + page * PAGE + odd, pages * PAGE));
}

static void do_mprotect(const uint32_t *a) {
    int page = page_of(a[0]), pages = length_from(page, a[1]), odd = a[3] % 16 == 0;
    const struct name *prot = PICK(protections, a[2]);
    T("mprotect(REGION + %#x, %#x, %s)", page * PAGE + odd, pages * PAGE, prot->name);
    ret(mprotect(REGION + page * PAGE + odd, pages * PAGE, prot->value));
}

static void do_mremap(const uint32_t *a) {
    static const struct name kinds[] = {
        {"0", 0}, N(MREMAP_MAYMOVE|MREMAP_FIXED), N(MREMAP_MAYMOVE|MREMAP_FIXED), N(MREMAP_FIXED), {"7 /* and don't unmap */", 7},
    };
    int page = page_of(a[0]), pages = length_from(page, a[1]), to = page_of(a[2]), more = length_from(to, a[3]);
    const struct name *how = PICK(kinds, a[4]);
    if (a[5] % 3 == 0)
        more = pages;
    if (to + more > REGION_PAGES)
        to = 0;
    // Growing in place must end inside the region.
    if (how->value == 0 && page + more > REGION_PAGES)
        more = REGION_PAGES - page;
    int old = a[5] % 13 == 0 ? 0 : pages;
    T("(char *) mremap(REGION + %#x, %#x, %#x, %s, REGION + %#x) - REGION", page * PAGE, old * PAGE, more * PAGE, how->name, to * PAGE);
    show_place(mremap(REGION + page * PAGE, old * PAGE, more * PAGE, how->value, REGION + to * PAGE));
}

static void do_madvise(const uint32_t *a) {
    static const struct name kinds[] = {
        N(MADV_DONTNEED), N(MADV_DONTNEED), N(MADV_DONTNEED), N(MADV_WILLNEED), N(MADV_NORMAL), N(MADV_REMOVE), N(MADV_DONTFORK), N(MADV_DOFORK),
        {"18 /* wipe on fork */", 18}, {"19 /* keep on fork */", 19}, {"22 /* populate read */", 22}, {"23 /* populate write */", 23}, {"999", 999},
    };
    int page = page_of(a[0]), pages = length_from(page, a[1]);
    const struct name *how = PICK(kinds, a[2]);
    T("madvise(REGION + %#x, %#x, %s)", page * PAGE, pages * PAGE, how->name);
    ret(madvise(REGION + page * PAGE, pages * PAGE, how->value));
}

static void do_msync(const uint32_t *a) {
    static const struct name kinds[] = {N(MS_SYNC), N(MS_ASYNC), N(MS_SYNC|MS_INVALIDATE), N(MS_SYNC|MS_ASYNC), {"0", 0}, {"8", 8}};
    int page = page_of(a[0]), pages = length_from(page, a[1]);
    const struct name *how = PICK(kinds, a[2]);
    T("msync(REGION + %#x, %#x, %s)", page * PAGE, pages * PAGE, how->name);
    ret(msync(REGION + page * PAGE, pages * PAGE, how->value));
}

static void do_mlock(const uint32_t *a) {
    int page = page_of(a[0]), pages = length_from(page, a[1]);
    T("%s(REGION + %#x, %#x)", a[2] % 2 ? "mlock" : "munlock", page * PAGE, pages * PAGE);
    ret((a[2] % 2 ? mlock : munlock)(REGION + page * PAGE, pages * PAGE));
}

static void do_load(const uint32_t *a) {
    long at = page_of(a[0]) * PAGE + *PICK(small_sizes, a[1]) % PAGE;
    T("load(REGION + %#lx)", at);
    // A read next to other mappings may find zeros (docs/LIMITATIONS.md).
    if (!is_mapped(REGION + at)) {
        R("not mapped");
        return;
    }
    faulting = 1;
    if (sigsetjmp(fault_jump, 1) == 0) {
        int got = *(volatile unsigned char *) (REGION + at);
        R("%d", got);
    } else {
        show_fault();
    }
    faulting = 0;
}

static void do_store(const uint32_t *a) {
    bool wide = a[2] % 8 == 0; // eight bytes across two pages
    long at = page_of(a[0]) * PAGE + (wide ? PAGE - 4 : *PICK(small_sizes, a[1]) % PAGE);
    T("store%s(REGION + %#lx, %d)", wide ? "_wide" : "", at, step);
    faulting = 1;
    if (sigsetjmp(fault_jump, 1) == 0) {
        if (wide)
            *(volatile uint64_t *) (REGION + at) = step * 0x0101010101010101u;
        else
            *(volatile unsigned char *) (REGION + at) = step;
        R("ok");
    } else {
        show_fault();
    }
    faulting = 0;
}

// The kernel as the one that reads and writes the region.
static void do_mem_io(const uint32_t *a) {
    int s = a[0] % 3, size = *PICK(sizes, a[1]);
    long at = page_of(a[2]) * PAGE + *PICK(small_sizes, a[3]) % PAGE, offset = *PICK(offsets, a[4]);
    if (at + size > REGION_PAGES * PAGE)
        size = REGION_PAGES * PAGE - at;
    switch (a[5] % 6) {
        case 0: case 1:
            T("pread(fd[%d], REGION + %#lx, %d, %ld)", s, at, size, offset);
            ret(pread(FD(s), REGION + at, size, offset));
            break;
        case 2: case 3:
            T("pwrite(fd[%d], REGION + %#lx, %d, %ld)", s, at, size, offset);
            // Linux may make the file longer all the same when it fails.
            struct stat before;
            fstat(FD(s), &before);
            if (ret(pwrite(FD(s), REGION + at, size, offset)) < 0 && errno == EFAULT && ftruncate(FD(s), before.st_size) == 0)
                R(" (made no longer)");
            break;
        case 4:
            T("read(fd[4], REGION + %#lx, %d)", at, size);
            ret(read(FD(4), REGION + at, size));
            break;
        case 5:
            T("write(fd[5], REGION + %#lx, %d)", at, size);
            ret(write(FD(5), REGION + at, size));
    }
}

static void do_mem_truncate(const uint32_t *a) {
    static const long lengths[] = {0, 100, 4096, 5000, 8192, 16384, 20000};
    int s = a[0] % 2;
    long size = *PICK(lengths, a[1]);
    T("ftruncate(fd[%d], %ld)", s, size);
    ret(ftruncate(FD(s), size));
}

// The whole region: what each page allows, and what is in those that can be
// read.
static void do_mem_show(const uint32_t *a) {
    (void) a;
    T("show_region()");
    static char line[600], pages[REGION_PAGES][8];
    for (int i = 0; i < REGION_PAGES; i++)
        strcpy(pages[i], "-");
    FILE *maps = fopen("/proc/self/maps", "r");
    while (maps != NULL && fgets(line, sizeof(line), maps)) {
        unsigned long start, end;
        char how[8];
        if (sscanf(line, "%lx-%lx %4s", &start, &end, how) != 3)
            continue;
        for (int i = 0; i < REGION_PAGES; i++) {
            unsigned long page = (unsigned long) REGION + i * PAGE;
            if (page >= start && page < end)
                strcpy(pages[i], how);
        }
    }
    if (maps != NULL)
        fclose(maps);
    for (volatile int i = 0; i < REGION_PAGES; i++) {
        R(" %s", pages[i]);
        if (pages[i][0] != 'r')
            continue;
        faulting = 1;
        if (sigsetjmp(fault_jump, 1) == 0) {
            uint32_t hash = 0;
            for (int at = 0; at < PAGE; at++)
                hash = hash * 31 + ((volatile unsigned char *) REGION)[i * PAGE + at];
            R(":%x", hash);
        } else {
            R(":");
            show_fault();
        }
        faulting = 0;
    }
}

// ---- Processes and signals ----

static const struct name signals[] = {
    N(SIGUSR1), N(SIGUSR1), N(SIGUSR2), N(SIGTERM), N(SIGCHLD), N(SIGCONT), N(SIGCONT), N(SIGSTOP), N(SIGTSTP), N(SIGTTIN), N(SIGHUP),
    N(SIGINT), N(SIGALRM), N(SIGKILL), {"40", 40}, {"41", 41}, {"40", 40}, {"0", 0}, N(SIGURG), {"65", 65}, N(SIGQUIT),
};

static void on_signal(int sig, siginfo_t *info, void *context) {
    (void) context;
    struct actor *actor = &shared->actor[me];
    int n = actor->nsignals;
    if (sig == WAKE || n >= COUNT(actor->signals))
        return;
    struct shown_signal *shown = &actor->signals[n];
    int code = info->si_code;
    bool sent = code == SI_USER || code == SI_QUEUE || code == SI_TKILL;
    shown->sig = sig;
    shown->code = code;
    shown->pid = sent || sig == SIGCHLD ? info->si_pid : -1;
    shown->status = sig == SIGCHLD && code > 0 ? info->si_status : 0;
    shown->value = code == SI_QUEUE ? info->si_value.sival_int : 0;
    actor->nsignals = n + 1;
}

static void serve(void);

static int target(uint32_t random) {
    // Rather one that exists.
    for (int i = 0; i < ACTORS; i++) {
        int slot = (random + i) % ACTORS;
        if (shared->actor[slot].live && random % 8 != 0)
            return slot;
    }
    return random % ACTORS;
}

static void do_fork(const uint32_t *a) {
    int slot = -1;
    for (int i = 0; i < ACTORS && slot < 0; i++) {
        int s = (a[0] + i) % ACTORS;
        if (!shared->actor[s].live && (shared->actor[s].pid == NO_PID || (kill(shared->actor[s].pid, 0) < 0 && errno == ESRCH)))
            slot = s;
    }
    if (slot < 0) {
        T("0 /* no room for another process */");
        return;
    }
    T("FORK(%d)", slot);
    struct actor *actor = &shared->actor[slot];
    actor->asked = actor->done = actor->nsignals = 0;
    sigset_t all, old;
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, &old);
    pid_t pid = fork();
    if (pid == 0) {
        me = slot;
        while (!actor->live)
            sched_yield();
        sigprocmask(SIG_SETMASK, &old, NULL);
        serve();
        _exit(99);
    }
    if (pid > 0) {
        actor->tid = actor->pid = pid;
        actor->live = 1;
        R("pid[%d]", slot);
    } else {
        ret(pid);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
}

static void do_exit(const uint32_t *a) {
    // The sequence is over when the first process ends.
    if (me == 0 && a[1] % 8 != 0) {
        do_fork(a);
        return;
    }
    static const int codes[] = {0, 1, 7, 255, 256};
    int code = *PICK(codes, a[0]);
    T("_exit(%d)", code);
    _exit(code);
}

static void show_status(int status) {
    if (WIFEXITED(status))
        R(" exited %d", WEXITSTATUS(status));
    else if (WIFSTOPPED(status))
        R(" stopped by %d", WSTOPSIG(status));
    else if (WIFCONTINUED(status))
        R(" continued");
    else if (WIFSIGNALED(status))
        R(" killed by %d", WTERMSIG(status)); // no core files in the guest
    else
        R(" status %#x", status);
}

static void do_wait(const uint32_t *a) {
    static const struct name more[] = {N(WNOHANG), N(WNOHANG), N(WNOHANG), N(WUNTRACED), N(WCONTINUED), N(__WALL), N(__WNOTHREAD)};
    char options[200], who[40];
    long value = FLAGS(options, a[0], none, more, 3);
    int slot = target(a[2]), pid;
    if (a[1] % 4 == 0)
        pid = shared->actor[slot].pid, sprintf(who, "pid[%d]", slot);
    else if (a[1] % 4 == 1)
        pid = -shared->actor[slot].pid, sprintf(who, "-pid[%d]", slot);
    else if (a[1] % 8 == 2)
        pid = 0, strcpy(who, "0");
    else
        pid = -1, strcpy(who, "-1");
    T("waitpid(%s, &status, %s)", who, options);
    int status = 0, got = waitpid(pid, &status, value);
    if (got > 0) {
        R("%s", slot_of_pid(got));
        show_status(status);
    } else {
        ret(got);
    }
}

static int plain_code(int sig, int code) {
    return sig == SIGCHLD && code == CLD_DUMPED ? CLD_KILLED : code; // no core files in the guest
}

static void do_waitid(const uint32_t *a) {
    static const struct name more[] = {N(WNOHANG), N(WNOHANG), N(WNOHANG), N(WSTOPPED), N(WCONTINUED), N(WNOWAIT), N(WNOWAIT)};
    static const struct name base[] = {N(WEXITED), N(WEXITED), {"0", 0}};
    char options[200], who[40];
    long value = FLAGS(options, a[0], base, more, 3);
    int slot = target(a[2]);
    idtype_t type = a[1] % 3 == 0 ? P_PID : a[1] % 3 == 1 ? P_PGID : P_ALL;
    id_t id = type == P_ALL || (type == P_PGID && a[3] % 3 == 0) ? 0 : (id_t) shared->actor[slot].pid;
    if (id)
        sprintf(who, "pid[%d]", slot);
    else
        strcpy(who, "0");
    T("waitid(%s, %s, &info, %s)", type == P_ALL ? "P_ALL" : type == P_PID ? "P_PID" : "P_PGID", who, options);
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    if (ret(waitid(type, id, &info, value)) == 0)
        R(" signo %d code %d %s status %d", info.si_signo, plain_code(info.si_signo, info.si_code), slot_of_pid(info.si_pid), info.si_status);
}

static void do_kill(const uint32_t *a) {
    int slot = target(a[0]);
    const struct name *sig = PICK(signals, a[1]);
    int pid = shared->actor[slot].pid;
    if (a[2] % 6 == 0) {
        T("kill(-pid[%d], %s)", slot, sig->name);
        ret(kill(-pid, sig->value));
    } else if (a[2] % 6 == 1) {
        T("kill(0, %s)", sig->name);
        ret(kill(0, sig->value));
    } else if (a[2] % 6 == 2) {
        T("syscall(SYS_tgkill, pid[%d], pid[%d], %s)", slot, slot, sig->name);
        ret(syscall(SYS_tgkill, pid, pid, sig->value));
    } else {
        T("kill(pid[%d], %s)", slot, sig->name);
        ret(kill(pid, sig->value));
    }
}

static void do_sigqueue(const uint32_t *a) {
    int slot = target(a[0]);
    const struct name *sig = PICK(signals, a[1]);
    T("sigqueue(pid[%d], %s, (union sigval) {%d})", slot, sig->name, step);
    ret(sigqueue(shared->actor[slot].pid, sig->value, (union sigval) {.sival_int = step}));
}

static void do_setpgid(const uint32_t *a) {
    int slot = target(a[0]), group = target(a[1]);
    if (a[2] % 3 == 0) {
        T("setpgid(0, 0)");
        ret(setpgid(0, 0));
    } else if (a[2] % 3 == 1) {
        T("setpgid(pid[%d], 0)", slot);
        ret(setpgid(shared->actor[slot].pid, 0));
    } else {
        T("setpgid(pid[%d], pid[%d])", slot, group);
        ret(setpgid(shared->actor[slot].pid, shared->actor[group].pid));
    }
}

static void do_setsid(const uint32_t *a) {
    (void) a;
    T("setsid()");
    int got = setsid();
    if (got < 0)
        ret(got);
    else
        R("%s", slot_of_pid(got));
}

static void do_ids(const uint32_t *a) {
    int slot = target(a[0]), pid = shared->actor[slot].pid;
    T("getpgid(pid[%d]), getsid(pid[%d]), getppid()", slot, slot);
    int group = getpgid(pid);
    R("group %s", group < 0 ? error_name(errno) : slot_of_pid(group));
    int session = getsid(pid);
    R(" session %s parent %s", session < 0 ? error_name(errno) : slot_of_pid(session), slot_of_pid(getppid()));
}

static void signal_set(sigset_t *set, char *text, uint32_t random) {
    static const struct name members[] = {
        N(SIGUSR1), N(SIGUSR2), N(SIGTERM), N(SIGCHLD), N(SIGTSTP), N(SIGCONT), N(SIGALRM), {"40", 40}, {"41", 41}, N(SIGKILL), N(SIGHUP),
    };
    sigemptyset(set);
    strcpy(text, "SET(0");
    for (int i = 0; i < COUNT(members); i++) {
        if (mix(random + i * 31) % 3 == 0) {
            sigaddset(set, members[i].value);
            sprintf(text + strlen(text), ", %s", members[i].name);
        }
    }
    strcat(text, ")");
}

static void show_set(const sigset_t *set) {
    for (int sig = 1; sig < 65; sig++)
        if (sigismember(set, sig) == 1)
            R(" %d", sig);
}

static void do_sigprocmask(const uint32_t *a) {
    static const struct name hows[] = {N(SIG_BLOCK), N(SIG_BLOCK), N(SIG_UNBLOCK), N(SIG_SETMASK), N(SIG_UNBLOCK)};
    const struct name *how = PICK(hows, a[0]);
    sigset_t set, old;
    char text[300];
    signal_set(&set, text, a[1]);
    T("sigprocmask(%s, %s, NULL)", how->name, text);
    ret(sigprocmask(how->value, &set, &old));
    show_set(&old);
}

static void do_sigaction(const uint32_t *a) {
    static const struct name more[] = {N(SA_RESTART), N(SA_RESTART), N(SA_NODEFER), N(SA_RESETHAND), N(SA_NOCLDSTOP), N(SA_NOCLDWAIT)};
    const struct name *sig = PICK(signals, a[0]);
    char text[300], mask[300] = "SET(0)";
    struct sigaction action = {0}, old = {0};
    action.sa_flags = FLAGS(text, a[1], none, more, 4);
    sigemptyset(&action.sa_mask);
    if (a[3] % 3 == 0)
        signal_set(&action.sa_mask, mask, a[4]);
    const char *how;
    if (a[2] % 5 == 0) {
        action.sa_handler = SIG_DFL, how = "SIG_DFL";
    } else if (a[2] % 5 == 1) {
        action.sa_handler = SIG_IGN, how = "SIG_IGN";
    } else {
        action.sa_sigaction = on_signal, how = "on_signal";
        action.sa_flags |= SA_SIGINFO;
    }
    T("ACTION(%s, %s, %s, %s)", sig->name, how, text, mask);
    if (ret(sigaction(sig->value, &action, &old)) == 0)
        R(" was %s", old.sa_handler == SIG_DFL ? "default" : old.sa_handler == SIG_IGN ? "ignored" : "handled");
}

static void do_sigpending(const uint32_t *a) {
    (void) a;
    sigset_t set;
    T("sigpending(&set)");
    ret(sigpending(&set));
    show_set(&set);
}

static void do_sigwait(const uint32_t *a) {
    sigset_t set;
    char text[300];
    signal_set(&set, text, a[0]);
    bool forever = a[1] % 4 == 0;
    T("syscall(SYS_rt_sigtimedwait, %s, &info, %s, 8)", text, forever ? "NULL" : "&(struct timespec) {0}");
    siginfo_t info = {0};
    struct timespec zero = {0};
    int got = ret(syscall(SYS_rt_sigtimedwait, &set, &info, forever ? NULL : &zero, 8));
    if (got > 0)
        R(" code %d from %s value %d", plain_code(got, info.si_code),
                info.si_code <= 0 || got == SIGCHLD ? slot_of_pid(info.si_pid) : "none", info.si_code == SI_QUEUE ? info.si_value.sival_int : 0);
}

static void do_sigsuspend(const uint32_t *a) {
    sigset_t set;
    char text[300];
    signal_set(&set, text, a[0]);
    T("sigsuspend(%s)", text);
    ret(sigsuspend(&set));
}

static void do_itimer(const uint32_t *a) {
    static const long seconds[] = {0, 0, 100, 1000};
    long first = *PICK(seconds, a[0]), every = *PICK(seconds, a[1]);
    struct itimerval value = {.it_value.tv_sec = first, .it_interval.tv_sec = every}, old;
    if (a[2] % 3 == 0) {
        value.it_value = (struct timeval) {0, 1};
        value.it_interval.tv_sec = 100;
    }
    T("setitimer(ITIMER_REAL, &(struct itimerval) {{%ld, 0}, {%ld, %ld}}, NULL) + 0 * usleep(20000)",
            (long) value.it_interval.tv_sec, (long) value.it_value.tv_sec, (long) value.it_value.tv_usec);
    // It may end the process at once, after the result is noted.
    sigset_t all, before;
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, &before);
    // While its signal waits, Linux does not start the next period.
    sigset_t waiting;
    sigpending(&waiting);
    ret(setitimer(ITIMER_REAL, &value, &old));
    if (sigismember(&waiting, SIGALRM))
        R(" was waiting to be taken");
    else
        R(" was %ld every %ld", rounded(old.it_value.tv_sec), (long) old.it_interval.tv_sec);
    sigprocmask(SIG_SETMASK, &before, NULL);
    // Awake, as a sleep of this length would be taken for a wait.
    for (long start = now_ms(); now_ms() - start < (value.it_value.tv_usec ? 20 : 3);)
        continue;
}

static void do_prctl(const uint32_t *a) {
    static const int sigs[] = {0, SIGUSR1, SIGTERM, SIGHUP, 99};
    int sig = *PICK(sigs, a[1]);
    if (a[0] % 2) {
        T("prctl(PR_SET_PDEATHSIG, %d)", sig);
        ret(prctl(PR_SET_PDEATHSIG, sig));
    } else {
        T("prctl(PR_SET_CHILD_SUBREAPER, %d)", a[1] % 2);
        ret(prctl(PR_SET_CHILD_SUBREAPER, a[1] % 2));
    }
}

static void do_setuid(const uint32_t *a) {
    static const int ids[] = {0, 1000, 1001, -1};
    int real = *PICK(ids, a[0]), effective = *PICK(ids, a[1]), saved = *PICK(ids, a[2]);
    T("syscall(SYS_setresuid, %d, %d, %d)", real, effective, saved);
    ret(syscall(SYS_setresuid, real, effective, saved));
    R(" now %d %d", getuid(), geteuid());
}

static void do_crash(const uint32_t *a) {
    if (a[0] % 2) {
        T("*(volatile char *) 0 = 0");
        *(char *volatile) NULL = 0;
        R("went on");
    } else {
        T("syscall(SYS_tkill, getpid(), SIGABRT)");
        ret(syscall(SYS_tkill, getpid(), SIGABRT));
    }
}

static void do_pidfd(const uint32_t *a) {
    int slot = target(a[0]), s = a[1] % 3;
    if (fd[s] < 0) {
        T("fd[%d] = syscall(SYS_pidfd_open, pid[%d], 0)", s, slot);
        fd[s] = ret_fd(syscall(SYS_pidfd_open, shared->actor[slot].pid, 0));
    } else if (a[2] % 3 == 0) {
        T("close(fd[%d]) + (fd[%d] = -1) + 1", s, s);
        ret(close(fd[s]));
        fd[s] = -1;
    } else if (a[2] % 3 == 1) {
        const struct name *sig = PICK(signals, a[3]);
        T("syscall(SYS_pidfd_send_signal, fd[%d], %s, NULL, 0)", s, sig->name);
        ret(syscall(SYS_pidfd_send_signal, fd[s], sig->value, NULL, 0));
    } else {
        struct pollfd one = {.fd = fd[s], .events = POLLIN | POLLHUP};
        T("poll(&(struct pollfd) {fd[%d], POLLIN|POLLHUP}, 1, 0)", s);
        ret(poll(&one, 1, 0));
        R(" ");
        show_events(one.revents);
    }
}

// ---- eventfd, timerfd, signalfd and inotify ----

static void do_eventfd(const uint32_t *a) {
    static const struct name kinds[] = {N(EFD_NONBLOCK), N(EFD_NONBLOCK), N(EFD_NONBLOCK|EFD_SEMAPHORE), {"0", 0}, {"2", 2}};
    static const unsigned values[] = {0, 0, 1, 3, 0xffffffff};
    int s = new_slot(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    unsigned value = *PICK(values, a[2]);
    T("fd[%d] = eventfd(%u, %s)", s, value, how->name);
    fd[s] = ret_fd(eventfd(value, how->value));
}

static void do_write_number(const uint32_t *a) {
    static const uint64_t values[] = {0, 1, 1, 2, 5, 0xffffffff, UINT64_MAX - 1, UINT64_MAX - 2, UINT64_MAX};
    // More than 8 is refused by new Linux only.
    static const int lengths[] = {8, 8, 8, 8, 4, 7, 0};
    int s = slot_in_use(a[0]), size = *PICK(lengths, a[2]);
    uint64_t value[2] = {*PICK(values, a[1])};
    T("write(fd[%d], (uint64_t[2]) {%#llx}, %d)", s, (unsigned long long) value[0], size);
    ret(write(FD(s), value, size));
}

static void do_read_events(const uint32_t *a) {
    static const int lengths[] = {8, 8, 4, 128, 256, 256, 1000, 1000, 1000, 0};
    int s = slot_in_use(a[0]), size = *PICK(lengths, a[1]);
    bool signals_in = is_kind(s, "signalfd"), names_in = is_kind(s, "inotify");
    T("read(fd[%d], buf, %d)", s, size);
    errno = 0;
    long got = ret(read(FD(s), buf, size));
    if (got <= 0)
        return;
    if (signals_in) {
        for (int i = 0; i < got / 128; i++) {
            struct signalfd_siginfo info;
            memcpy(&info, buf + i * 128, sizeof(info));
            R(" signal %d code %d value %d pid %s", info.ssi_signo, info.ssi_code, info.ssi_int, slot_of_pid(info.ssi_pid));
        }
    } else if (names_in) {
        for (long at = 0; at < got;) {
            struct inotify_event event;
            memcpy(&event, buf + at, sizeof(event));
            R(" [%d %#x %s%s]", event.wd, event.mask, event.cookie ? "cookie " : "", event.len ? buf + at + sizeof(event) : "");
            at += sizeof(event) + event.len;
        }
    } else if (got == 8) {
        uint64_t value;
        memcpy(&value, buf, 8);
        R(" value %#llx", (unsigned long long) value);
    } else {
        show_data(buf, got);
    }
}

static void do_timerfd(const uint32_t *a) {
    static const struct name clocks[] = {N(CLOCK_MONOTONIC), N(CLOCK_REALTIME), N(CLOCK_BOOTTIME), N(CLOCK_PROCESS_CPUTIME_ID)};
    static const struct name kinds[] = {N(TFD_NONBLOCK), N(TFD_NONBLOCK), {"0", 0}, {"1", 1}};
    int s = new_slot(a[0]);
    const struct name *clock = PICK(clocks, a[1]), *how = PICK(kinds, a[2]);
    T("fd[%d] = timerfd_create(%s, %s)", s, clock->name, how->name);
    fd[s] = ret_fd(timerfd_create(clock->value, how->value));
    kind_of[s] = "timerfd";
}

static int find_timer(uint32_t random) {
    int s = find_kind(random, "timerfd");
    return s >= 0 ? s : slot_in_use(random);
}

static void show_timer(const struct itimerspec *value) {
    R(" in %ld every %ld", rounded(value->it_value.tv_sec), (long) value->it_interval.tv_sec);
}

static void do_timerfd_settime(const uint32_t *a) {
    static const struct { long sec, nsec; } times[] = {{0, 0}, {0, 1}, {0, 1}, {0, 1}, {100, 0}, {1000, 0}, {0, 1000000000}, {-1, 0}, {0, -1}};
    static const struct name kinds[] = {{"0", 0}, {"0", 0}, {"0", 0}, N(TFD_TIMER_ABSTIME), {"8", 8}};
    int s = find_timer(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    int first = a[2] % COUNT(times);
    struct itimerspec value = {.it_value = {times[first].sec, times[first].nsec}, .it_interval.tv_sec = a[3] % 3 == 0 ? 100 : 0}, old = {0};
    // An absolute time is long past whatever the clock, and comes once.
    if (how->value == TFD_TIMER_ABSTIME) {
        if (value.it_value.tv_sec > 1)
            value.it_value.tv_sec = 1;
        value.it_interval.tv_sec = 0;
    }
    T("timerfd_settime(fd[%d], %s, &(struct itimerspec) {{%ld, 0}, {%ld, %ld}}, &old) + 0 * usleep(3000)", s, how->name,
            (long) value.it_interval.tv_sec, (long) value.it_value.tv_sec, value.it_value.tv_nsec);
    if (ret(timerfd_settime(FD(s), how->value, &value, &old)) == 0)
        show_timer(&old);
    usleep(3000);
}

static void do_timerfd_gettime(const uint32_t *a) {
    int s = find_timer(a[0]);
    struct itimerspec value;
    T("timerfd_gettime(fd[%d], &old)", s);
    if (ret(timerfd_gettime(FD(s), &value)) == 0)
        show_timer(&value);
}

static void do_signalfd(const uint32_t *a) {
    static const struct name kinds[] = {N(SFD_NONBLOCK), N(SFD_NONBLOCK), N(SFD_NONBLOCK|SFD_CLOEXEC), {"0", 0}, {"1", 1}};
    sigset_t set;
    char text[300];
    signal_set(&set, text, a[2]);
    const struct name *how = PICK(kinds, a[1]);
    if (a[3] % 3 == 0) {
        int s = slot_in_use(a[0]);
        T("signalfd(fd[%d], %s, %s)", s, text, how->name);
        // For no descriptor at all it would make one.
        if (FD(s) < 0)
            R("no descriptor");
        else
            ret_fd(signalfd(FD(s), &set, how->value));
    } else {
        int s = new_slot(a[0]);
        T("fd[%d] = signalfd(-1, %s, %s)", s, text, how->name);
        fd[s] = ret_fd(signalfd(-1, &set, how->value));
        kind_of[s] = "signalfd";
    }
}

static const struct name queued_signals[] = {N(SIGUSR1), N(SIGUSR2), {"40", 40}, {"40", 40}, {"41", 41}, N(SIGCHLD), N(SIGCONT)};

static void do_queue_self(const uint32_t *a) {
    const struct name *sig = PICK(queued_signals, a[0]);
    if (a[1] % 3 == 0) {
        T("kill(getpid(), %s)", sig->name);
        ret(kill(getpid(), sig->value));
    } else if (a[1] % 3 == 1) {
        T("sigqueue(getpid(), %s, (union sigval) {%d})", sig->name, step);
        ret(sigqueue(getpid(), sig->value, (union sigval) {.sival_int = step}));
    } else {
        T("syscall(SYS_tkill, syscall(SYS_gettid), %s)", sig->name);
        ret(syscall(SYS_tkill, syscall(SYS_gettid), sig->value));
    }
}

static void do_inotify(const uint32_t *a) {
    static const struct name kinds[] = {N(IN_NONBLOCK), N(IN_NONBLOCK), N(IN_NONBLOCK), {"0", 0}, {"1", 1}};
    int s = new_slot(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    T("fd[%d] = inotify_init1(%s)", s, how->name);
    fd[s] = ret_fd(inotify_init1(how->value));
    kind_of[s] = "inotify";
}

static void do_add_watch(const uint32_t *a) {
    static const char *const watched[] = {".", ".", "d", "d", "a", "a", "d/a", "l", "nope", "b"};
    static const struct name base[] = {
        N(IN_ALL_EVENTS), N(IN_ALL_EVENTS), N(IN_MODIFY), N(IN_CREATE|IN_DELETE), N(IN_MOVE|IN_MOVE_SELF|IN_DELETE_SELF), N(IN_OPEN|IN_CLOSE),
        N(IN_ATTRIB), {"0", 0},
    };
    static const struct name more[] = {
        N(IN_ONESHOT), N(IN_ONLYDIR), N(IN_DONT_FOLLOW), N(IN_MASK_ADD), N(IN_EXCL_UNLINK), {"0x10000000 /* create */", 0x10000000},
    };
    int s = find_kind(a[0], "inotify");
    if (s < 0) {
        do_inotify(a);
        return;
    }
    char text[300];
    long mask = FLAGS(text, a[1], base, more, 8);
    const char *name = *PICK(watched, a[2]);
    T("inotify_add_watch(fd[%d], \"%s\", %s)", s, name, text);
    ret(inotify_add_watch(FD(s), name, mask));
}

static void do_rm_watch(const uint32_t *a) {
    int s = find_kind(a[0], "inotify"), watch = a[1] % 5;
    if (s < 0) {
        do_inotify(a);
        return;
    }
    T("inotify_rm_watch(fd[%d], %d)", s, watch);
    ret(inotify_rm_watch(FD(s), watch));
}

// Changes for inotify to report.
static void do_change(const uint32_t *a) {
    static const char *const names[] = {"a", "a", "b", "d/a", "d/b", "d", "l"};
    const char *one = *PICK(names, a[1]), *two = *PICK(names, a[2]);
    int file;
    switch (a[0] % 10) {
        case 0: case 1:
            T("touch(\"%s\", O_WRONLY|O_CREAT, \"x\", 1)", one);
            file = ret_fd(open(one, O_WRONLY | O_CREAT, 0644));
            if (file >= 0) {
                ret(write(file, "x", 1));
                close(file);
            }
            break;
        case 2:
            T("touch(\"%s\", O_RDONLY, NULL, 0)", one);
            file = ret_fd(open(one, O_RDONLY));
            if (file >= 0)
                close(file);
            break;
        case 3: T("rename(\"%s\", \"%s\")", one, two); ret(rename(one, two)); break;
        case 4: T("unlink(\"%s\")", one); ret(unlink(one)); break;
        case 5: T("mkdir(\"%s\", 0755)", a[1] % 2 ? "d" : "b"); ret(mkdir(a[1] % 2 ? "d" : "b", 0755)); break;
        case 6: T("rmdir(\"%s\")", one); ret(rmdir(one)); break;
        case 7: T("chmod(\"%s\", 0755)", one); ret(chmod(one, 0755)); break;
        case 8: T("truncate(\"%s\", %d)", one, a[2] % 2 * 10); ret(truncate(one, a[2] % 2 * 10)); break;
        case 9: T("link(\"%s\", \"%s\")", one, two); ret(link(one, two)); break;
    }
}

// ---- System V queues, semaphores and memory, and POSIX queues ----

#define KEY 0x7e570000
enum { QUEUES, SEMAPHORES, MEMORY };

static const struct name get_flags[] = {
    N(IPC_CREAT|0666), N(IPC_CREAT|0666), N(IPC_CREAT|0600), N(IPC_CREAT|IPC_EXCL|0666), {"0", 0}, N(IPC_CREAT|0444), {"0666", 0666},
};
static const struct name keys[] = {{"0x7e570000", KEY}, {"0x7e570000", KEY}, {"0x7e570001", KEY + 1}, N(IPC_PRIVATE)};

// Four slots of each kind.
static void keep_id(int kind, int slot, int id) {
    if (ret_fd(id) < 0)
        return;
    shared->id[slot] = id;
    if (shared->nmade[kind] < COUNT(shared->made[kind]))
        shared->made[kind][shared->nmade[kind]++] = id;
}
static int id_slot(int kind, uint32_t random) {
    for (int i = 0; i < 4; i++) {
        int slot = kind * 4 + (random + i) % 4;
        if (shared->id[slot] >= 0 && random % 32 != 0)
            return slot;
    }
    return kind * 4 + random % 4;
}

static void show_perm(const struct ipc_perm *perm) {
    R(" mode %o uid %d gid %d by %d %d", perm->mode & 07777, perm->uid, perm->gid, perm->cuid, perm->cgid);
}

static void do_msgget(const uint32_t *a) {
    int slot = QUEUES * 4 + a[0] % 4;
    const struct name *key = PICK(keys, a[1]), *how = PICK(get_flags, a[2]);
    T("id[%d] = msgget(%s, %s)", slot, key->name, how->name);
    keep_id(QUEUES, slot, msgget(key->value, how->value));
}

struct message { long type; char data[9000]; };
static __thread struct message message;

static void do_msgsnd(const uint32_t *a) {
    static const long types[] = {1, 1, 2, 3, 7, 0, -1};
    static const int lengths[] = {0, 1, 5, 10, 100, 1000, 8192, 8193, -1};
    int slot = id_slot(QUEUES, a[0]), size = *PICK(lengths, a[2]);
    const char *wait = a[3] % 6 == 0 ? "0" : "IPC_NOWAIT";
    message.type = *PICK(types, a[1]);
    memcpy(message.data, fill(step, 8200), 8200);
    T("msgsnd(id[%d], message(%ld, %d), %d, %s)", slot, message.type, step, size, wait);
    ret(msgsnd(shared->id[slot], &message, size, a[3] % 6 == 0 ? 0 : IPC_NOWAIT));
}

static void do_msgrcv(const uint32_t *a) {
    static const struct name kinds[] = {
        N(IPC_NOWAIT), N(IPC_NOWAIT), N(IPC_NOWAIT|MSG_NOERROR), {"IPC_NOWAIT|020000 /* except */", IPC_NOWAIT | 020000}, {"0", 0},
        {"IPC_NOWAIT|040000 /* copy */", IPC_NOWAIT | 040000},
    };
    static const long types[] = {0, 0, 0, 1, 2, 3, -1, -2, -7};
    static const int lengths[] = {9000, 9000, 9000, 0, 5, 100, -1};
    int slot = id_slot(QUEUES, a[0]), size = *PICK(lengths, a[1]);
    long type = *PICK(types, a[2]);
    const struct name *how = PICK(kinds, a[3]);
    T("msgrcv(id[%d], buf, %d, %ld, %s)", slot, size, type, how->name);
    long got = ret(msgrcv(shared->id[slot], &message, size, type, how->value));
    if (got >= 0)
        R(" type %ld", message.type);
    show_data(message.data, got);
}

static void do_msgctl(const uint32_t *a) {
    int slot = id_slot(QUEUES, a[0]);
    struct msqid_ds state = {0};
    if (a[1] % 8 == 0) {
        T("msgctl(id[%d], IPC_RMID, NULL)", slot);
        ret(msgctl(shared->id[slot], IPC_RMID, NULL));
        return;
    }
    if (a[1] % 8 < 3) {
        static const int limits[] = {100, 1000, 16384, 20000};
        int limit = *PICK(limits, a[2]), mode = *PICK(modes, a[3]);
        T("set_queue(id[%d], %d, %#o)", slot, limit, mode);
        if (msgctl(shared->id[slot], IPC_STAT, &state) < 0) {
            ret(-1);
            return;
        }
        state.msg_qbytes = limit;
        state.msg_perm.mode = mode;
        ret(msgctl(shared->id[slot], IPC_SET, &state));
        return;
    }
    T("msgctl(id[%d], IPC_STAT, (void *) buf)", slot);
    if (ret(msgctl(shared->id[slot], IPC_STAT, &state)) == 0) {
        show_perm(&state.msg_perm);
        R(" messages %d of %d last %s %s", (int) state.msg_qnum, (int) state.msg_qbytes, slot_of_pid(state.msg_lspid), slot_of_pid(state.msg_lrpid));
    }
}

static void do_semget(const uint32_t *a) {
    static const int counts[] = {1, 2, 3, 3, 0, -1, 4};
    int slot = SEMAPHORES * 4 + a[0] % 4, count = *PICK(counts, a[3]);
    const struct name *key = PICK(keys, a[1]), *how = PICK(get_flags, a[2]);
    T("id[%d] = semget(%s, %d, %s)", slot, key->name, count, how->name);
    keep_id(SEMAPHORES, slot, semget(key->value, count, how->value));
}

static void do_semop(const uint32_t *a) {
    static const int changes[] = {1, 1, 2, -1, -1, -2, 0, 5, 32767};
    int slot = id_slot(SEMAPHORES, a[0]), count = a[1] % 8 == 0 ? 0 : 1 + a[1] % 3;
    struct sembuf ops[3];
    T("semop(id[%d], (struct sembuf[]) {", slot);
    for (int i = 0; i < 3; i++) {
        uint32_t random = mix(a[2] + i * 91);
        bool nowait = random / 128 % 4 != 0, undo = random / 512 % 4 == 0;
        ops[i] = (struct sembuf) {random % 16 == 0 ? 9 : random % 3, *PICK(changes, random / 16), (nowait ? IPC_NOWAIT : 0) | (undo ? SEM_UNDO : 0)};
        if (i < count)
            T("%s{%d, %d, %s%s}", i ? ", " : "", ops[i].sem_num, ops[i].sem_op, nowait ? "IPC_NOWAIT" : "0", undo ? "|SEM_UNDO" : "");
    }
    T("}, %d)", count);
    ret(semop(shared->id[slot], ops, count));
}

static void do_semctl(const uint32_t *a) {
    static const struct name kinds[] = {N(GETVAL), N(SETVAL), N(GETPID), N(GETNCNT), N(GETZCNT), N(IPC_STAT), N(GETALL), N(GETALL), N(SETALL), N(IPC_RMID), {"99", 99}};
    static const int values[] = {0, 1, 2, 5, 32767, 32768, -1};
    int slot = id_slot(SEMAPHORES, a[0]), number = a[2] % 16 == 0 ? 9 : a[2] % 16 == 1 ? -1 : (int) (a[2] % 3), value = *PICK(values, a[3]);
    const struct name *how = PICK(kinds, a[1]);
    unsigned short all[8] = {1, 2, value, 4};
    struct semid_ds state = {0};
    union { int val; struct semid_ds *buf; unsigned short *array; } arg = {0};
    if (how->value == SETVAL) {
        arg.val = value;
        T("semctl(id[%d], %d, SETVAL, %d)", slot, number, value);
    } else if (how->value == SETALL || how->value == GETALL) {
        arg.array = all;
        T("semctl(id[%d], %d, %s, (unsigned short[8]) {1, 2, %d, 4})", slot, number, how->name, value);
    } else {
        arg.buf = &state;
        T("semctl(id[%d], %d, %s, (void *) buf)", slot, number, how->name);
    }
    errno = 0;
    int got = semctl(shared->id[slot], number, how->value, arg);
    if (how->value == GETPID && got > 0) {
        R("%s", slot_of_pid(got));
        return;
    }
    ret(got);
    if (got == 0 && how->value == GETALL)
        R(" %d %d %d %d", all[0], all[1], all[2], all[3]);
    if (got == 0 && how->value == IPC_STAT) {
        show_perm(&state.sem_perm);
        R(" count %d", (int) state.sem_nsems);
    }
}

static void do_shmget(const uint32_t *a) {
    static const int lengths[] = {4096, 4096, 100, 8192, 20000, 0, 1};
    int slot = MEMORY * 4 + a[0] % 4, size = *PICK(lengths, a[3]);
    const struct name *key = PICK(keys, a[1]), *how = PICK(get_flags, a[2]);
    T("id[%d] = shmget(%s, %d, %s)", slot, key->name, size, how->name);
    keep_id(MEMORY, slot, shmget(key->value, size, how->value));
}

static void do_shmat(const uint32_t *a) {
    static const struct name kinds[] = {{"0", 0}, {"0", 0}, N(SHM_RDONLY), N(SHM_RND), N(SHM_REMAP), N(SHM_REMAP|SHM_RDONLY)};
    int slot = id_slot(MEMORY, a[0]), page = a[1] % 6, odd = a[3] % 6 == 0 ? 100 : 0;
    const struct name *how = PICK(kinds, a[2]);
    T("(char *) shmat(id[%d], REGION + %#x, %s) - REGION", slot, page * PAGE + odd, how->name);
    show_place(shmat(shared->id[slot], REGION + page * PAGE + odd, how->value));
}

static void do_shmdt(const uint32_t *a) {
    int page = a[0] % 6, odd = a[1] % 12 == 0 ? 100 : 0;
    T("shmdt(REGION + %#x)", page * PAGE + odd);
    ret(shmdt(REGION + page * PAGE + odd));
}

static void do_shmctl(const uint32_t *a) {
    int slot = id_slot(MEMORY, a[0]);
    struct shmid_ds state = {0};
    if (a[1] % 5 == 0) {
        T("shmctl(id[%d], IPC_RMID, NULL)", slot);
        ret(shmctl(shared->id[slot], IPC_RMID, NULL));
        return;
    }
    T("shmctl(id[%d], IPC_STAT, (void *) buf)", slot);
    if (ret(shmctl(shared->id[slot], IPC_STAT, &state)) == 0) {
        show_perm(&state.shm_perm);
        R(" flags %o size %ld attached %d by %s last %s", state.shm_perm.mode & ~07777, (long) state.shm_segsz, (int) state.shm_nattch,
                slot_of_pid(state.shm_cpid), slot_of_pid(state.shm_lpid));
    }
}

static void do_shm_use(const uint32_t *a) {
    uint32_t args[3] = {a[0] % 6, a[1], 1};
    (a[2] % 2 ? do_load : do_store)(args);
}

struct queue_attr { long flags, most, size, now, unused[4]; };

static void do_mq_open(const uint32_t *a) {
    static const char *const names[] = {"cs-one", "cs-one", "cs-two", "", "cs/one"};
    static const struct name base[] = {N(O_RDWR), N(O_RDWR), N(O_RDONLY), N(O_WRONLY)};
    static const struct name more[] = {N(O_CREAT), N(O_CREAT), N(O_CREAT), N(O_EXCL), N(O_NONBLOCK), N(O_NONBLOCK), N(O_NONBLOCK)};
    static const long most[] = {1, 2, 3, 10, 0, -1}, lengths[] = {10, 100, 100, 8192, 0, -1};
    int s = new_slot(a[0]), mode = *PICK(modes, a[4]);
    const char *name = *PICK(names, a[1]);
    char text[300];
    long value = FLAGS(text, a[2], base, more, 2);
    struct queue_attr attr = {.most = *PICK(most, a[3]), .size = *PICK(lengths, a[5])};
    bool own = a[6] % 3 != 0;
    if (own)
        T("fd[%d] = syscall(SYS_mq_open, \"%s\", %s, %#o, (long[8]) {0, %ld, %ld})", s, name, text, mode, attr.most, attr.size);
    else
        T("fd[%d] = syscall(SYS_mq_open, \"%s\", %s, %#o, NULL)", s, name, text, mode);
    fd[s] = ret_fd(syscall(SYS_mq_open, name, value, mode, own ? &attr : NULL));
}

static void do_mq_unlink(const uint32_t *a) {
    const char *name = a[0] % 3 ? "cs-one" : "cs-two";
    T("syscall(SYS_mq_unlink, \"%s\")", name);
    ret(syscall(SYS_mq_unlink, name));
}

static const struct { const char *text; long sec, nsec; } waits[] = {
    {"NULL", -7, 0}, {"&(struct timespec) {1, 0}", 1, 0}, {"&(struct timespec) {1, 0}", 1, 0}, {"&(struct timespec) {1, 0}", 1, 0},
    {"&(struct timespec) {1, 1000000000}", 1, 1000000000}, {"&(struct timespec) {-1, 0}", -1, 0},
};

static void do_mq_send(const uint32_t *a) {
    static const unsigned priorities[] = {0, 0, 1, 2, 5, 32767, 32768};
    static const int lengths[] = {0, 1, 5, 10, 11, 100, 101};
    int s = slot_in_use(a[0]), size = *PICK(lengths, a[1]), wait = a[3] % COUNT(waits);
    unsigned priority = *PICK(priorities, a[2]);
    struct timespec until = {waits[wait].sec, waits[wait].nsec};
    T("syscall(SYS_mq_timedsend, fd[%d], fill(%d, %d), %dL, %u, %s)", s, step, size, size, priority, waits[wait].text);
    ret(syscall(SYS_mq_timedsend, FD(s), fill(step, size), (size_t) size, priority, wait ? &until : NULL));
}

static void do_mq_receive(const uint32_t *a) {
    static const int lengths[] = {10000, 10000, 10000, 100, 10, 0};
    int s = slot_in_use(a[0]), size = *PICK(lengths, a[1]), wait = a[3] % COUNT(waits);
    unsigned priority = 77;
    struct timespec until = {waits[wait].sec, waits[wait].nsec};
    T("syscall(SYS_mq_timedreceive, fd[%d], buf, %dL, &status, %s)", s, size, waits[wait].text);
    long got = ret(syscall(SYS_mq_timedreceive, FD(s), buf, (size_t) size, &priority, wait ? &until : NULL));
    if (got >= 0)
        R(" priority %u", priority);
    show_data(buf, got);
}

static void do_mq_attr(const uint32_t *a) {
    int s = slot_in_use(a[0]);
    struct queue_attr set = {.flags = a[2] % 4 == 0 ? 1 : a[2] % 2 ? O_NONBLOCK : 0, .most = 5}, got = {0};
    bool change = a[1] % 2;
    if (change)
        T("syscall(SYS_mq_getsetattr, fd[%d], (long[8]) {%ld, 5}, buf)", s, set.flags);
    else
        T("syscall(SYS_mq_getsetattr, fd[%d], NULL, buf)", s);
    if (ret(syscall(SYS_mq_getsetattr, FD(s), change ? &set : NULL, &got)) == 0)
        R(" flags %#lx most %ld size %ld now %ld", got.flags, got.most, got.size, got.now);
}

static void do_mq_notify(const uint32_t *a) {
    static const struct name kinds[] = {N(SIGEV_SIGNAL), N(SIGEV_SIGNAL), N(SIGEV_NONE), {"9", 9}};
    int s = slot_in_use(a[0]);
    const struct name *how = PICK(kinds, a[1]);
    struct sigevent event = {.sigev_notify = how->value, .sigev_signo = a[2] % 8 ? SIGUSR1 : 99, .sigev_value.sival_int = step};
    if (a[3] % 4 == 0) {
        T("syscall(SYS_mq_notify, fd[%d], NULL)", s);
        ret(syscall(SYS_mq_notify, FD(s), NULL));
    } else {
        T("syscall(SYS_mq_notify, fd[%d], &(struct sigevent) {.sigev_notify = %s, .sigev_signo = %d, .sigev_value.sival_int = %d})",
                s, how->name, event.sigev_signo, step);
        ret(syscall(SYS_mq_notify, FD(s), &event));
    }
}

static void remove_ipc(void) {
    for (int i = 0; i < shared->nmade[QUEUES]; i++)
        msgctl(shared->made[QUEUES][i], IPC_RMID, NULL);
    for (int i = 0; i < shared->nmade[SEMAPHORES]; i++)
        semctl(shared->made[SEMAPHORES][i], 0, IPC_RMID);
    for (int i = 0; i < shared->nmade[MEMORY]; i++)
        shmctl(shared->made[MEMORY][i], IPC_RMID, NULL);
    syscall(SYS_mq_unlink, "cs-one");
    syscall(SYS_mq_unlink, "cs-two");
}

// ---- Terminals ----

// Linux hands what is written on to the other side in a thread of its own.
// Awake, as a sleep would be taken for a wait of the call.
static void let_pass(void) {
    for (long start = now_ms(); now_ms() - start < 4;)
        continue;
}

static int find_terminal(uint32_t random) {
    int slot = find_kind(random, random / 16 % 3 ? "slave" : "master");
    return slot >= 0 ? slot : slot_in_use(random);
}

static const struct name open_ways[] = {
    N(O_RDWR|O_NOCTTY|O_NONBLOCK), N(O_RDWR|O_NOCTTY|O_NONBLOCK), N(O_RDWR|O_NONBLOCK), N(O_RDWR|O_NONBLOCK), N(O_RDWR), N(O_RDWR|O_NOCTTY),
};

static void do_open_terminal(const uint32_t *a) {
    int s = new_slot(a[0] % (FDS - 1));
    new_slot(s + 1);
    const struct name *how = PICK(open_ways, a[1]), *master = PICK(open_ways, a[2] % 2);
    T("open_terminal(&fd[%d], %s, %s)", s, master->name, how->name);
    char name[64];
    fd[s] = open("/dev/ptmx", master->value);
    if (fd[s] < 0 || grantpt(fd[s]) < 0 || unlockpt(fd[s]) < 0 || ptsname_r(fd[s], name, sizeof(name)) != 0) {
        ret(-1);
        return;
    }
    fd[s + 1] = ret_fd(open(name, how->value));
    kind_of[s] = "master";
    kind_of[s + 1] = "slave";
}

static void do_reopen_terminal(const uint32_t *a) {
    int s = new_slot(a[0]), from = find_kind(a[1], a[1] % 4 ? "slave" : "master");
    const struct name *how = PICK(open_ways, a[2]);
    if (a[3] % 3 == 0 || from < 0) {
        T("fd[%d] = open(\"/dev/tty\", %s)", s, how->name);
        fd[s] = ret_fd(open("/dev/tty", how->value));
    } else {
        char name[64];
        sprintf(name, "/proc/self/fd/%d", fd[from]);
        T("fd[%d] = reopen(fd[%d], %s)", s, from, how->name);
        fd[s] = ret_fd(open(name, how->value));
    }
    kind_of[s] = "slave";
}

static const struct { const char *text; const char *bytes; int size; } typed[] = {
#define B(bytes) {#bytes, bytes, sizeof(bytes) - 1}
    B("abc\n"), B("abc\n"), B("one\ntwo\nthree"), B("x"), B("\r"), B("\n"), B("a\tb\n"), B("ab\177c\n"), B("\177\177"), B("some words\027here\n"),
    B("gone\025kept\n"), B("\004"), B("part\004"), B("\004\004z\n"), B("\003"), B("\034"), B("\032"), B("\023"), B("\021"), B("\026\003q\n"), B("re\022\n"),
    B("\377\377\n"), B("caf\303\251\177\n"), B("\303\251\177\177"), B("UPPER lower\n"), B("\001\033[A"), B("\b \b"), B("a\r\nb\r\n"), B("\t\t\177x\n"), B(""),
#undef B
};

static void do_type(const uint32_t *a) {
    int s = find_terminal(a[0]);
    if (a[1] % 8 == 0) {
        static const int long_ones[] = {300, 4095, 4096, 5000};
        int size = *PICK(long_ones, a[2]);
        T("write(fd[%d], fill(%d, %d), %d)", s, step, size, size);
        ret(write(FD(s), fill(step, size), size));
    } else {
        int i = a[2] % COUNT(typed);
        T("write(fd[%d], %s, %d)", s, typed[i].text, typed[i].size);
        ret(write(FD(s), typed[i].bytes, typed[i].size));
    }
    let_pass();
}

static void do_read_terminal(const uint32_t *a) {
    static const int lengths[] = {1000, 1000, 10000, 100, 5, 2, 1, 0};
    int s = find_terminal(a[0]), size = *PICK(lengths, a[1]);
    T("read(fd[%d], buf, %d)", s, size);
    long got = ret(read(FD(s), buf, size));
    if (got > 0) {
        R(" ");
        for (int i = 0; i < got && i < 40; i++)
            R(buf[i] > ' ' && buf[i] < 127 && buf[i] != '\\' ? "%c" : "\\%03o", (unsigned char) buf[i]);
        show_data(buf, got);
    }
    let_pass();
}

static const struct name local_modes[] = {
    N(ICANON|ISIG|ECHO|ECHOE|ECHOK|ECHOCTL|ECHOKE|IEXTEN), N(ICANON|ISIG|ECHO|ECHOE|ECHOK|ECHOCTL|ECHOKE|IEXTEN), {"0", 0}, N(ISIG), N(ICANON),
    N(ICANON|ECHO), N(ICANON|ISIG|ECHO|ECHOPRT|IEXTEN), N(ICANON|ECHONL), N(ECHO|ECHOCTL),
};
static const struct name local_more[] = {N(NOFLSH), N(TOSTOP), N(ECHO), N(IEXTEN)};
static const struct name input_modes[] = {N(ICRNL|IXON), N(ICRNL|IXON), {"0", 0}, N(IXON|IXANY), N(INLCR)};
static const struct name input_more[] = {N(IGNCR), N(ISTRIP), N(PARMRK), N(IUTF8), N(IMAXBEL), N(IUCLC)};
static const struct name output_modes[] = {N(OPOST|ONLCR), N(OPOST|ONLCR), {"0", 0}, N(OPOST), N(OPOST|OCRNL), N(OPOST|ONLRET)};
static const struct name output_more[] = {N(ONOCR), N(OLCUC), N(XTABS)};

static void do_set_terminal(const uint32_t *a) {
    int s = find_terminal(a[0]);
    static const struct name whens[] = {N(TCSANOW), N(TCSANOW), N(TCSAFLUSH), N(TCSADRAIN)};
    const struct name *when = PICK(whens, a[1]);
    char local[300], input[200], output[200];
    struct termios set;
    long l = FLAGS(local, a[2], local_modes, local_more, 6), i = FLAGS(input, a[3], input_modes, input_more, 8),
        o = FLAGS(output, a[4], output_modes, output_more, 10);
    int least = a[5] % 4 == 0 ? 0 : a[5] % 4 == 1 ? 5 : 1;
    T("set_terminal(fd[%d], %s, %s, %s, %s, %d)", s, when->name, input, output, local, least);
    if (tcgetattr(FD(s), &set) < 0) {
        ret(-1);
        return;
    }
    set.c_iflag = i;
    set.c_oflag = o;
    set.c_lflag = l;
    set.c_cc[VMIN] = least;
    set.c_cc[VTIME] = 0;
    ret(tcsetattr(FD(s), when->value, &set));
    let_pass();
}

static void do_get_terminal(const uint32_t *a) {
    int s = find_terminal(a[0]);
    struct termios got;
    T("tcgetattr(fd[%d], &termios)", s);
    if (ret(tcgetattr(FD(s), &got)) == 0) {
        R(" %#x %#x %#x %#x line %d cc", got.c_iflag, got.c_oflag, got.c_cflag, got.c_lflag, got.c_line);
        for (int i = 0; i < 17; i++)
            R(" %x", got.c_cc[i]);
    }
}

static void do_window_size(const uint32_t *a) {
    int s = find_terminal(a[0]);
    struct winsize size = {0};
    if (a[1] % 2) {
        size = (struct winsize) {.ws_row = a[2] % 3 * 10, .ws_col = 80, .ws_xpixel = a[3] % 2};
        T("ioctl(fd[%d], TIOCSWINSZ, &(struct winsize) {%d, %d, %d})", s, size.ws_row, size.ws_col, size.ws_xpixel);
        ret(ioctl(FD(s), TIOCSWINSZ, &size));
    } else {
        T("ioctl(fd[%d], TIOCGWINSZ, buf)", s);
        if (ret(ioctl(FD(s), TIOCGWINSZ, &size)) == 0)
            R(" %d %d %d %d", size.ws_row, size.ws_col, size.ws_xpixel, size.ws_ypixel);
    }
}

static void do_flow(const uint32_t *a) {
    int s = find_terminal(a[0]);
    static const struct name queues[] = {N(TCIFLUSH), N(TCOFLUSH), N(TCIOFLUSH), {"7", 7}};
    static const struct name flows[] = {N(TCOOFF), N(TCOON), N(TCOON), N(TCIOFF), N(TCION), {"7", 7}};
    if (a[1] % 5 < 2) {
        const struct name *queue = PICK(queues, a[2]);
        T("tcflush(fd[%d], %s)", s, queue->name);
        ret(tcflush(FD(s), queue->value));
    } else if (a[1] % 5 < 4) {
        const struct name *flow = PICK(flows, a[2]);
        T("tcflow(fd[%d], %s)", s, flow->name);
        ret(tcflow(FD(s), flow->value));
    } else {
        T("tcdrain(fd[%d])", s);
        ret(tcdrain(FD(s)));
    }
    let_pass();
}

static void do_terminal_ioctl(const uint32_t *a) {
    int s = find_terminal(a[0]);
    static const struct { const char *name; long request; bool gives; } asks[] = {
#define Q(x, gives) {#x, x, gives}
        Q(TIOCOUTQ, true), Q(FIONREAD, true), Q(TIOCGPKT, true), Q(TIOCGEXCL, true), Q(TIOCGPTLCK, true), Q(TIOCGETD, true), Q(TIOCEXCL, false),
        Q(TIOCNXCL, false), Q(TIOCGSOFTCAR, true), Q(TIOCMGET, true), Q(TIOCSBRK, false), Q(TIOCCBRK, false), Q(TIOCSERGETLSR, true),
#undef Q
    };
    static const struct { const char *name; long request; int most; } sets[] = {
#define Q(x, most) {#x, x, most}
        Q(TIOCPKT, 2), Q(TIOCPKT, 2), Q(TIOCSPTLCK, 2), Q(FIONBIO, 2), Q(TIOCSETD, 1), Q(TIOCSIG, 4),
#undef Q
    };
    if (a[1] % 3) {
        int i = a[2] % COUNT(asks), value = -1;
        T("ioctl(fd[%d], %s, buf)", s, asks[i].name);
        if (ret(ioctl(FD(s), asks[i].request, &value)) == 0 && asks[i].gives)
            R(" %d", value);
    } else {
        int i = a[2] % COUNT(sets), value = a[3] % sets[i].most;
        T("ioctl(fd[%d], %s, %s{%d})", s, sets[i].name, sets[i].request == TIOCSIG ? "(int) " : "&(int) ", value);
        ret(sets[i].request == TIOCSIG ? ioctl(FD(s), TIOCSIG, value) : ioctl(FD(s), sets[i].request, &value));
        let_pass();
    }
}

static void do_control(const uint32_t *a) {
    int s = find_terminal(a[0]), slot = target(a[2]);
    switch (a[1] % 8) {
        case 0:
            T("ioctl(fd[%d], TIOCSCTTY, %d)", s, a[3] % 4 == 0);
            ret(ioctl(FD(s), TIOCSCTTY, a[3] % 4 == 0));
            break;
        case 1:
            T("ioctl(fd[%d], TIOCNOTTY)", s);
            ret(ioctl(FD(s), TIOCNOTTY));
            break;
        case 2: case 3: {
            T("tcgetpgrp(fd[%d])", s);
            int got = tcgetpgrp(FD(s));
            if (got < 0)
                ret(got);
            else
                R("%s", slot_of_pid(got));
            break;
        }
        case 4: {
            T("tcgetsid(fd[%d])", s);
            int got = tcgetsid(FD(s));
            if (got < 0)
                ret(got);
            else
                R("%s", slot_of_pid(got));
            break;
        }
        default:
            T("tcsetpgrp(fd[%d], pid[%d])", s, slot);
            ret(tcsetpgrp(FD(s), shared->actor[slot].pid));
    }
}

static void do_vhangup(const uint32_t *a) {
    if (a[0] % 4) {
        do_close(a + 1);
        return;
    }
    T("vhangup()");
    ret(vhangup());
}

// ---- Worlds ----

struct call { int weight; call_fn *run; };

static const struct call file_calls[] = {
    {14, do_open}, {4, do_openat}, {3, do_close}, {6, do_read}, {8, do_write}, {3, do_pread}, {4, do_pwrite}, {2, do_readv}, {2, do_writev},
    {5, do_lseek}, {5, do_truncate}, {3, do_fallocate}, {7, do_rename}, {5, do_link}, {4, do_symlink}, {2, do_readlink}, {6, do_unlink},
    {5, do_mkdir}, {2, do_mknod}, {6, do_chmod}, {4, do_chown}, {8, do_stat}, {2, do_utimens}, {3, do_access}, {4, do_getdents}, {2, do_dup},
    {1, do_dup2}, {2, do_getfl}, {2, do_setfl}, {4, do_flock}, {7, do_lock}, {3, do_copy}, {2, do_chdir}, {1, do_umask}, {3, do_xattr}, {0, NULL},
};
static const struct call pipe_calls[] = {
    {8, do_pipe}, {5, do_fifo}, {2, do_plain_file}, {7, do_close}, {12, do_read}, {14, do_write}, {2, do_readv}, {2, do_writev}, {8, do_splice},
    {5, do_tee}, {4, do_vmsplice}, {5, do_pipe_size}, {3, do_fionread}, {8, do_poll}, {2, do_epoll_create}, {8, do_epoll_ctl}, {9, do_epoll_wait},
    {3, do_dup}, {1, do_dup2}, {3, do_setfl}, {2, do_getfl}, {1, do_lseek}, {0, NULL},
};
static const struct call socket_calls[] = {
    {8, do_socketpair}, {8, do_socket}, {8, do_bind}, {7, do_listen}, {9, do_connect}, {9, do_accept}, {10, do_send}, {5, do_sendto}, {12, do_recv},
    {5, do_send_fd}, {6, do_recvmsg}, {5, do_shutdown}, {8, do_sockopt}, {4, do_names}, {4, do_close}, {3, do_read}, {3, do_write}, {2, do_fionread},
    {8, do_poll}, {1, do_epoll_create}, {6, do_epoll_ctl}, {6, do_epoll_wait}, {2, do_dup}, {2, do_setfl}, {1, do_getfl}, {1, do_plain_file}, {0, NULL},
};
static const struct call memory_calls[] = {
    {14, do_mmap}, {5, do_munmap}, {8, do_mprotect}, {8, do_mremap}, {7, do_madvise}, {3, do_msync}, {2, do_mlock}, {12, do_load}, {16, do_store},
    {14, do_mem_io}, {4, do_mem_truncate}, {6, do_mem_show}, {2, do_fork}, {1, do_exit}, {1, do_wait}, {0, NULL},
};
static const struct call process_calls[] = {
    {14, do_fork}, {5, do_exit}, {12, do_wait}, {8, do_waitid}, {18, do_kill}, {6, do_sigqueue}, {5, do_setpgid}, {2, do_setsid}, {5, do_ids},
    {8, do_sigprocmask}, {14, do_sigaction}, {4, do_sigpending}, {5, do_sigwait}, {3, do_sigsuspend}, {4, do_itimer}, {2, do_prctl}, {1, do_setuid},
    {1, do_crash}, {4, do_pidfd}, {0, NULL},
};
static const struct call event_calls[] = {
    {5, do_eventfd}, {9, do_write_number}, {18, do_read_events}, {4, do_timerfd}, {7, do_timerfd_settime}, {3, do_timerfd_gettime}, {5, do_signalfd},
    {8, do_queue_self}, {4, do_inotify}, {9, do_add_watch}, {3, do_rm_watch}, {18, do_change}, {3, do_close}, {2, do_dup}, {2, do_fionread},
    {7, do_poll}, {2, do_epoll_create}, {7, do_epoll_ctl}, {7, do_epoll_wait}, {1, do_setfl}, {1, do_getfl}, {1, do_sigpending}, {0, NULL},
};

static const struct call ipc_calls[] = {
    {4, do_msgget}, {8, do_msgsnd}, {8, do_msgrcv}, {4, do_msgctl}, {3, do_semget}, {9, do_semop}, {9, do_semctl}, {3, do_shmget}, {4, do_shmat},
    {3, do_shmdt}, {4, do_shmctl}, {5, do_shm_use}, {8, do_mq_open}, {1, do_mq_unlink}, {9, do_mq_send}, {8, do_mq_receive}, {4, do_mq_attr},
    {3, do_mq_notify}, {3, do_poll}, {1, do_close}, {1, do_epoll_create}, {2, do_epoll_ctl}, {2, do_epoll_wait}, {2, do_sigwait}, {0, NULL},
};

static const struct call terminal_calls[] = {
    {6, do_open_terminal}, {4, do_reopen_terminal}, {24, do_type}, {24, do_read_terminal}, {10, do_set_terminal}, {4, do_get_terminal},
    {4, do_window_size}, {6, do_flow}, {8, do_terminal_ioctl}, {12, do_control}, {1, do_vhangup}, {3, do_close}, {1, do_dup}, {2, do_setfl},
    {7, do_poll}, {1, do_epoll_create}, {4, do_epoll_ctl}, {4, do_epoll_wait}, {4, do_fork}, {1, do_exit}, {3, do_wait}, {3, do_kill},
    {5, do_sigaction}, {2, do_sigprocmask}, {4, do_setpgid}, {1, do_setsid}, {2, do_ids}, {0, NULL},
};

// All that has a descriptor, for what one kind does to another.
static const struct call mixed_calls[] = {
    {4, do_pipe}, {3, do_fifo}, {4, do_plain_file}, {4, do_socketpair}, {3, do_socket}, {3, do_bind}, {3, do_listen}, {4, do_connect}, {4, do_accept},
    {3, do_eventfd}, {3, do_timerfd}, {4, do_timerfd_settime}, {3, do_signalfd}, {3, do_queue_self}, {2, do_inotify}, {4, do_add_watch}, {6, do_change},
    {3, do_open_terminal}, {4, do_close}, {8, do_read}, {8, do_write}, {2, do_readv}, {2, do_writev}, {5, do_write_number}, {6, do_send}, {6, do_recv},
    {6, do_send_fd}, {6, do_recvmsg}, {2, do_shutdown}, {8, do_splice}, {4, do_tee}, {3, do_vmsplice}, {6, do_copy}, {2, do_pipe_size}, {3, do_fionread},
    {9, do_poll}, {4, do_epoll_create}, {12, do_epoll_ctl}, {12, do_epoll_wait}, {4, do_dup}, {3, do_dup2}, {4, do_setfl}, {2, do_getfl}, {2, do_lseek}, {0, NULL},
};

enum { TWO_THREADS, TWO_USERS, FAMILY };
static const struct world {
    const char *name;
    const struct call *calls;
    int actors;
    call_fn *first[6]; // so that the later calls find something to work on
} worlds[] = {
    {"files", file_calls, TWO_USERS, {do_make_folder, do_make_file, do_make_file, do_open, do_make_file, do_open}},
    {"pipes", pipe_calls, TWO_THREADS, {do_pipe, do_pipe, do_epoll_create, do_epoll_ctl, do_fifo, do_epoll_ctl}},
    {"sockets", socket_calls, TWO_THREADS, {do_socketpair, do_socketpair, do_socket, do_bind, do_socket, do_listen}},
    {"memory", memory_calls, FAMILY, {do_mmap, do_mmap, do_mmap, do_mmap, do_mmap, do_store}},
    {"processes", process_calls, FAMILY, {do_fork, do_sigaction, do_fork, do_sigaction, do_fork, do_sigprocmask}},
    {"events", event_calls, TWO_THREADS, {do_eventfd, do_inotify, do_add_watch, do_timerfd, do_signalfd, do_epoll_create}},
    {"ipc", ipc_calls, TWO_USERS, {do_msgget, do_semget, do_shmget, do_mq_open, do_mq_open, do_shmat}},
    {"mixed", mixed_calls, TWO_THREADS, {do_pipe, do_socketpair, do_eventfd, do_open_terminal, do_epoll_create, do_epoll_ctl}},
    {"terminals", terminal_calls, FAMILY, {do_open_terminal, do_fork, do_control, do_type, do_read_terminal, do_set_terminal}},
};
static const struct world *world;
static uint64_t seed;

static void run_call(int number) {
    uint32_t args[8];
    int total = 0, i;
    step = number;
    for (i = 0; i < COUNT(args); i++)
        args[i] = mix(seed * 1000003 + number * 64 + i);
    for (i = 0; world->calls[i].run != NULL; i++)
        total += world->calls[i].weight;
    int at = args[7] % total;
    for (i = 0; at >= world->calls[i].weight; i++)
        at -= world->calls[i].weight;
    if (world->calls == mixed_calls && (find_kind(0, "master") >= 0 || find_kind(0, "slave") >= 0))
        let_pass();
    errno = 0;
    (number <= COUNT(world->first) ? world->first[number - 1] : world->calls[i].run)(args);
}

// Which actor a call goes to.
static int actor_of(int number) {
    uint32_t random = mix(seed * 1000003 + number * 64 + 60);
    switch (world->actors) {
        case TWO_THREADS: return random % 4 == 0;
        case TWO_USERS: return random % 2;
        default: return random % 3 == 0 ? 0 : random / 3 % ACTORS;
    }
}

// An actor: does what the controller says, until that goes away.
static void serve(void) {
    struct actor *actor = &shared->actor[me];
    for (;;) {
        int number;
        ssize_t got = read(command_pipe[me][0], &number, sizeof(number));
        if (got < 0 && errno == EINTR)
            continue;
        if (got != sizeof(number))
            _exit(98);
        if (number != PING)
            run_call(number);
        actor->done++;
        while (write(reply_pipe[1], "", 1) < 0 && errno == EINTR)
            continue;
    }
}

static void *actor_main(void *arg) {
    me = (int) (long) arg;
    shared->actor[me].pid = getpid();
    shared->actor[me].tid = syscall(SYS_gettid);
    shared->actor[me].live = 1;
    serve();
    return NULL;
}

// Away from the numbers that the calls get.
static int high(int low) {
    int copy = fcntl(low, F_DUPFD_CLOEXEC, 200);
    close(low);
    return copy;
}

// The process the actors live in, or the first of them.
static void start_actors(void) {
    for (int i = 0; i < FDS; i++)
        fd[i] = -1;
    // The controller's ends: an actor whose controller has died must end.
    for (int i = 0; i < ACTORS; i++)
        close(command_pipe[i][1]);
    setsid();
    umask(022);
    struct sigaction wake = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO};
    sigaction(WAKE, &wake, NULL);
    signal(SIGPIPE, SIG_IGN);
    if (world->calls == event_calls || world->calls == mixed_calls) {
        sigset_t set;
        sigemptyset(&set);
        for (int i = 0; i < COUNT(queued_signals); i++)
            sigaddset(&set, queued_signals[i].value);
        sigprocmask(SIG_BLOCK, &set, NULL);
        close(open("a", O_WRONLY | O_CREAT, 0644));
        if (mkdir("d", 0755) < 0 || symlink("a", "l") < 0)
            _exit(97);
    }
    if (world->calls == ipc_calls) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        sigprocmask(SIG_BLOCK, &set, NULL);
    }
    if (world->calls == memory_calls || world->calls == ipc_calls) {
        struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER};
        sigaction(SIGSEGV, &action, NULL);
        sigaction(SIGBUS, &action, NULL);
    }
    if (world->calls == memory_calls) {
        fd[0] = open("m0", O_RDWR | O_CREAT, 0644);
        fd[1] = open("m1", O_RDWR | O_CREAT, 0644);
        fd[2] = open("m0", O_RDONLY);
        if (write(fd[0], fill(1, 5 * PAGE), 5 * PAGE) < 0 || write(fd[1], fill(2, 6000), 6000) < 0 || pipe2(&fd[4], O_NONBLOCK) < 0)
            _exit(97);
    }
    if (world->actors == TWO_THREADS) {
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 1 << 20);
        pthread_create(&thread, &attr, actor_main, (void *) 1L);
    }
    if (world->actors == TWO_USERS && fork() == 0) {
        if (syscall(SYS_setgroups, 0, NULL) < 0 || syscall(SYS_setresgid, 1000, 1000, 1000) < 0 || syscall(SYS_setresuid, 1000, 1000, 1000) < 0)
            fprintf(stderr, "the second process stays root\n");
        actor_main((void *) 1L);
    }
    actor_main((void *) 0L);
}

// ---- The controller ----

enum { IDLE, SLEEPS, STOPPED, DEAD, HANGS };

static char state_of(int slot) {
    char name[64], line[400];
    struct actor *actor = &shared->actor[slot];
    snprintf(name, sizeof(name), "/proc/%d/task/%d/stat", actor->pid, actor->tid);
    int file = open(name, O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return 'X';
    ssize_t len = read(file, line, sizeof(line) - 1);
    close(file);
    line[len > 0 ? len : 0] = 0;
    char *end = strrchr(line, ')');
    return end != NULL ? end[2] : 'X';
}

// Waits until the actor has done all it was asked, or cannot.
static int settle(int slot) {
    struct actor *actor = &shared->actor[slot];
    int sleeping = 0, stopped = 0;
    long start = now_ms();
    for (;;) {
        if (actor->done == actor->asked)
            return IDLE;
        struct pollfd reply = {.fd = reply_pipe[0], .events = POLLIN};
        char replies[64];
        if (poll(&reply, 1, 3) > 0 && read(reply_pipe[0], replies, sizeof(replies)) < 0)
            return HANGS;
        if (actor->done == actor->asked)
            return IDLE;
        char state = state_of(slot);
        if (state == 'X' || state == 'Z') {
            usleep(1000);
            return actor->done == actor->asked ? IDLE : DEAD;
        }
        sleeping = state == 'S' ? sleeping + 1 : 0;
        stopped = state == 'T' ? stopped + 1 : 0;
        if (sleeping >= 5)
            return SLEEPS;
        if (stopped >= 2)
            return STOPPED;
        if (now_ms() - start > 10000)
            return HANGS;
    }
}

static void ask(int slot, int number) {
    shared->actor[slot].asked++;
    if (write(command_pipe[slot][1], &number, sizeof(number)) != sizeof(number))
        printf("the command pipe is full\n");
}

static int asleep[ACTORS]; // the call it sleeps or was stopped in, or 0

static void show_call(int slot, int number, const char *what) {
    struct actor *actor = &shared->actor[slot];
    if (as_c)
        printf("    STEP(%d, %s); // %d: %s%s\n", slot, actor->text, number, actor->res, what);
    else
        printf("%d %c %s = %s%s\n", number, 'A' + slot, actor->text, actor->res, what);
}

static bool hangs(int slot) {
    printf("%c HANGS in %s\n", 'A' + slot, shared->actor[slot].text);
    return false;
}

static void show_signals(int slot) {
    struct actor *actor = &shared->actor[slot];
    for (int i = 0; i < actor->nsignals; i++) {
        struct shown_signal *shown = &actor->signals[i];
        printf("%s %c got signal %d code %d", as_c ? "    //" : " ", 'A' + slot, shown->sig, plain_code(shown->sig, shown->code));
        if (shown->pid >= 0)
            printf(" from %s", slot_of_pid(shown->pid));
        printf(" status %d value %d\n", shown->status, shown->value);
    }
    actor->nsignals = 0;
}

// What became of all of them through the last call.
static bool look_at_all(void) {
    int states[ACTORS], before[ACTORS];
    memset(before, -1, sizeof(before));
    // One that ends or wakes may change another that was looked at already,
    // so until two rounds find the same.
    for (;;) {
        for (int slot = 0; slot < ACTORS; slot++) {
            struct actor *actor = &shared->actor[slot];
            states[slot] = DEAD;
            if (!actor->live)
                continue;
            if (world->actors == FAMILY && asleep[slot] == 0 && actor->asked == actor->done)
                ask(slot, PING);
            states[slot] = settle(slot);
            if (states[slot] == HANGS)
                return hangs(slot);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0)
            continue;
        if (world->actors != FAMILY || !memcmp(before, states, sizeof(states)))
            break;
        memcpy(before, states, sizeof(states));
    }
    for (int slot = 0; slot < ACTORS; slot++) {
        struct actor *actor = &shared->actor[slot];
        if (!actor->live)
            continue;
        if (states[slot] == IDLE && asleep[slot] != 0) {
            show_call(slot, asleep[slot], " (after a sleep)");
            asleep[slot] = 0;
        }
        show_signals(slot);
        if (states[slot] == DEAD) {
            printf("%s %c is gone\n", as_c ? "    //" : " ", 'A' + slot);
            actor->live = 0;
            asleep[slot] = 0;
            // Commands it never read are not for the next one in its place.
            int number;
            fcntl(command_pipe[slot][0], F_SETFL, O_NONBLOCK);
            while (read(command_pipe[slot][0], &number, sizeof(number)) > 0)
                continue;
            fcntl(command_pipe[slot][0], F_SETFL, 0);
        }
    }
    return true;
}

static bool one_call(int number) {
    int slot = actor_of(number);
    if (!shared->actor[slot].live)
        slot = 0;
    struct actor *actor = &shared->actor[slot];
    if (!actor->live)
        return false;
    if (asleep[slot] != 0) {
        syscall(SYS_tgkill, actor->pid, actor->tid, WAKE);
        if (settle(slot) == HANGS)
            return hangs(slot);
        if (!look_at_all())
            return false;
    }
    if (!actor->live || asleep[slot] != 0 || settle(slot) != IDLE)
        return true;
    actor->text[0] = actor->res[0] = 0;
    ask(slot, number);
    int state = settle(slot);
    if (state == HANGS)
        return hangs(slot);
    show_call(slot, number, state == IDLE ? "" : state == DEAD ? "ends" : state == STOPPED ? "stops" : "sleeps");
    if (state == SLEEPS || state == STOPPED)
        asleep[slot] = number;
    return look_at_all();
}

static int open_one(const char *name, const struct stat *st, int type, struct FTW *at) {
    (void) st, (void) at;
    if (type == FTW_D || type == FTW_DNR)
        chmod(name, 0700);
    return 0;
}
static int remove_one(const char *name, const struct stat *st, int type, struct FTW *at) {
    (void) st, (void) type, (void) at;
    remove(name);
    return 0;
}
static void remove_folder(const char *name) {
    nftw(name, open_one, 20, FTW_PHYS);
    nftw(name, remove_one, 20, FTW_DEPTH | FTW_PHYS);
    // Out of the way of the next run.
    if (access(name, F_OK) == 0) {
        char aside[100];
        snprintf(aside, sizeof(aside), "left-%ld-%s", now_ms(), name);
        printf(as_c ? "// the folder cannot be removed: %s\n" : "  the folder cannot be removed: %s\n", rmdir(name) < 0 ? error_name(errno) : "but now it can");
        rename(name, aside);
    }
}

static bool wanted(const char *list, int number) {
    if (list == NULL)
        return true;
    while (*list) {
        char *end;
        long from = strtol(list, &end, 10), to = from;
        if (*end == '-')
            to = strtol(end + 1, &end, 10);
        if (number >= from && number <= to)
            return true;
        list = *end ? end + 1 : end;
    }
    return false;
}

// The rest of the program that -c prints.
static const char *const c_start =
    "// cc -w -static -pthread; run as root in an empty folder\n"
    "#define _GNU_SOURCE\n"
    "#include <errno.h>\n#include <fcntl.h>\n#include <grp.h>\n#include <netinet/in.h>\n#include <netinet/tcp.h>\n#include <poll.h>\n#include <pthread.h>\n"
    "#include <signal.h>\n#include <stddef.h>\n#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
    "#include <sys/epoll.h>\n#include <sys/eventfd.h>\n#include <sys/file.h>\n#include <sys/inotify.h>\n#include <sys/ioctl.h>\n#include <sys/mman.h>\n"
    "#include <sys/msg.h>\n#include <sys/prctl.h>\n#include <sys/sem.h>\n#include <sys/sendfile.h>\n#include <sys/shm.h>\n#include <sys/signalfd.h>\n#include <sys/socket.h>\n#include <sys/stat.h>\n"
    "#include <sys/syscall.h>\n#include <sys/time.h>\n#include <sys/timerfd.h>\n#include <sys/uio.h>\n#include <sys/un.h>\n#include <sys/wait.h>\n#include <sys/xattr.h>\n"
    "#include <termios.h>\n#include <time.h>\n#include <unistd.h>\n"
    "#define REGION ((char *) 0x3000000000)\n"
    "struct shared { volatile int turn; int pid[8], id[12]; } *shared;\n"
    "__thread int me; int fd[16], back, status; char buf[1 << 18]; struct stat st; siginfo_t info; sigset_t set; struct epoll_event events[32];\n"
    "struct itimerspec old; struct sockaddr_storage addr[16]; socklen_t addrlen[16];\n"
    "char *fill(int seed, int size) { static char data[1 << 18]; for (int i = 0; i < size; i++) data[i] = 'a' + (seed * 7 + i + i / 26) % 26; return data; }\n"
    "char *fresh(int seed, int size) { return memcpy(malloc(size + 1), fill(seed, size), size); }\n"
    "void on_signal(int sig, siginfo_t *i, void *c) { printf(\"  %d got signal %d code %d\\n\", me, sig, i->si_code); }\n"
    "sigset_t *make_set(const int *sig) { static sigset_t s; sigemptyset(&s); while (*++sig) sigaddset(&s, *sig); return &s; }\n"
    "#define SET(...) make_set((int[]) {__VA_ARGS__, 0})\n"
    "int ACTION(int sig, void *how, int flags, sigset_t *mask) { struct sigaction a = {.sa_sigaction = how, .sa_flags = flags, .sa_mask = *mask}; if (how == on_signal) a.sa_flags |= SA_SIGINFO; return sigaction(sig, &a, NULL); }\n"
    "int poll_all(int what) { struct pollfd p[12]; for (int i = 0; i < 12; i++) p[i] = (struct pollfd) {fd[i], what}; int n = poll(p, 12, 0); for (int i = 0; i < 12; i++) if (p[i].revents) printf(\"  fd[%d] %#x\\n\", i, p[i].revents); return n; }\n"
    "int bind_loopback(int s, int n) { struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; int r = bind(s, (void *) &a, sizeof(a)); addrlen[n] = sizeof(addr[n]); getsockname(s, (void *) &addr[n], &addrlen[n]); return r; }\n"
    "int bind_unix(int s, int n, char *name) { struct sockaddr_un a = {.sun_family = AF_UNIX}; strcpy(a.sun_path, name); int r = bind(s, (void *) &a, offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1); addrlen[n] = sizeof(addr[n]); getsockname(s, (void *) &addr[n], &addrlen[n]); return r; }\n"
    "int send_fds(int s, char *data, int size, int one, int count) { char c[64] = {0}; struct iovec v = {data, size}; struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = c, .msg_controllen = CMSG_SPACE(count * 4)}; struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(count * 4); for (int i = 0; i < count; i++) memcpy(CMSG_DATA(h) + i * 4, &one, 4); return sendmsg(s, &m, MSG_DONTWAIT); }\n"
    "int recv_fds(int s, char *data, int size, int room, int flags) { char c[64] = {0}; struct iovec v = {data, size}; struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = c, .msg_controllen = room ? CMSG_LEN(room * 4) : 0}; int r = recvmsg(s, &m, flags); printf(\"  flags %#x control %d\\n\", m.msg_flags, (int) m.msg_controllen); return r; }\n"
    "int load(char *at) { return *(volatile unsigned char *) at; }\nint store(char *at, int value) { *(volatile char *) at = value; return 0; }\n"
    "int store_wide(char *at, int value) { *(volatile uint64_t *) at = value * 0x0101010101010101u; return 0; }\n"
    "int show_region(void) { char line[600]; FILE *f = fopen(\"/proc/self/maps\", \"r\"); while (fgets(line, 600, f)) if (!strncmp(line, \"30000\", 5)) printf(\"  %s\", line); return fclose(f); }\n"
    "int touch(char *name, int flags, char *data, int size) { int f = open(name, flags, 0644); write(f, data, size); return close(f); }\n"
    "void *message(long type, int seed) { static struct { long type; char data[9000]; } m; m.type = type; memcpy(m.data, fill(seed, 9000), 9000); return &m; }\n"
    "int set_queue(int queue, int limit, int mode) { struct msqid_ds s; if (msgctl(queue, IPC_STAT, &s) < 0) return -1; s.msg_qbytes = limit; s.msg_perm.mode = mode; return msgctl(queue, IPC_SET, &s); }\n"
    "int open_terminal(int *f, int master, int slave) { char name[64]; f[0] = open(\"/dev/ptmx\", master); grantpt(f[0]); unlockpt(f[0]); ptsname_r(f[0], name, 64); return f[1] = open(name, slave); }\n"
    "int reopen(int f, int how) { char name[64]; sprintf(name, \"/proc/self/fd/%d\", f); return open(name, how); }\n"
    "struct termios termios;\n"
    "int set_terminal(int f, int when, int in, int out, int local, int least) { struct termios t; if (tcgetattr(f, &t) < 0) return -1; t.c_iflag = in; t.c_oflag = out; t.c_lflag = local; t.c_cc[VMIN] = least; t.c_cc[VTIME] = 0; return tcsetattr(f, when, &t); }\n"
    "#define pid shared->pid\n#define id shared->id\n"
    "#define FORK(n) ({ int child = fork(); if (child == 0) me = n; else pid[n] = child; child; })\n"
    "#define STEP(who, ...) do { int number = ++steps, was = me; if (was == who) { while (shared->turn != number) usleep(100); errno = 0; "
    "long r = (long) ({ __VA_ARGS__; }); if (me == was) { printf(\"%s = %ld %s\\n\", #__VA_ARGS__, r, r == -1 ? strerror(errno) : \"\"); usleep(20000); shared->turn = number + 1; } } } while (0)\n"
    "void *steps_of(void *who) {\n    int steps = 0;\n    me = (int) (long) who;\n";

static void c_end(void) {
    printf("    while (shared->turn <= steps) usleep(100);\n    exit(0);\n}\nint main(void) {\n"
        "    setvbuf(stdout, NULL, _IONBF, 0);\n    shared = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_SHARED|MAP_ANONYMOUS, -1, 0);\n"
        "    shared->turn = 1; pid[0] = getpid(); back = open(\".\", O_PATH); memset(fd, -1, sizeof(fd)); signal(SIGPIPE, SIG_IGN);\n");
    if (world->calls == event_calls || world->calls == mixed_calls)
        printf("    sigprocmask(SIG_BLOCK, SET(0, SIGUSR1, SIGUSR2, 40, 41, SIGCHLD, SIGCONT), NULL);\n"
            "    mkdir(\"d\", 0755); touch(\"a\", O_WRONLY|O_CREAT, \"\", 0); symlink(\"a\", \"l\");\n");
    if (world->calls == memory_calls)
        printf("    fd[0] = open(\"m0\", O_RDWR|O_CREAT, 0644); fd[1] = open(\"m1\", O_RDWR|O_CREAT, 0644); fd[2] = open(\"m0\", O_RDONLY); pipe2(&fd[4], O_NONBLOCK);\n"
            "    write(fd[0], fill(1, 20480), 20480); write(fd[1], fill(2, 6000), 6000);\n");
    if (world->calls == ipc_calls)
        printf("    memset(id, -1, sizeof(id)); sigprocmask(SIG_BLOCK, SET(0, SIGUSR1), NULL);\n");
    if (world->actors == TWO_THREADS)
        printf("    pthread_t other; pthread_create(&other, NULL, steps_of, (void *) 1);\n");
    if (world->actors == TWO_USERS)
        printf("    if ((pid[1] = fork()) == 0) { setgroups(0, NULL); setgid(1000); setuid(1000); steps_of((void *) 1); }\n");
    printf("    steps_of((void *) 0);\n}\n");
}

static void run_seed(const char *keep, int calls) {
    char folder[64], inner[80];
    snprintf(folder, sizeof(folder), "cs-%s-%llu", world->name, (unsigned long long) seed);
    remove_folder(folder);
    // One folder in another: the calls may close the outer one with "..".
    snprintf(inner, sizeof(inner), "%s/w", folder);
    if (mkdir(folder, 0777) < 0 || mkdir(inner, 0777) < 0) {
        printf("no folder: %s\n", strerror(errno));
        return;
    }
    memset(shared, 0, sizeof(*shared));
    memset(asleep, 0, sizeof(asleep));
    memset(shared->id, -1, sizeof(shared->id));
    if (world->calls == ipc_calls)
        remove_ipc();
    for (int i = 0; i < ACTORS; i++) {
        shared->actor[i].pid = NO_PID;
        if (pipe(command_pipe[i]) < 0)
            return;
        command_pipe[i][0] = high(command_pipe[i][0]);
        command_pipe[i][1] = high(command_pipe[i][1]);
    }
    if (pipe(reply_pipe) < 0)
        return;
    reply_pipe[0] = high(reply_pipe[0]);
    reply_pipe[1] = high(reply_pipe[1]);
    printf(as_c ? "// %s, seed %llu\n" : "== %s %llu\n", world->name, (unsigned long long) seed);
    if (as_c)
        printf("%s", c_start);
    fflush(stdout);

    pid_t first = fork();
    if (first == 0) {
        if (chdir(inner) < 0)
            _exit(97);
        start_actors();
        _exit(97);
    }
    int needed = world->actors == FAMILY ? 1 : 2;
    for (int i = 0; i < needed; i++)
        for (int n = 0; n < 5000 && !shared->actor[i].live; n++)
            usleep(1000);
    for (int number = 1; number <= calls; number++)
        if (wanted(keep, number) && !one_call(number))
            break;
    if (as_c)
        c_end();
    fflush(stdout);
    for (int i = 0; i < ACTORS; i++)
        if (shared->actor[i].live)
            kill(shared->actor[i].pid, SIGKILL);
    for (int i = 0; i < ACTORS; i++) {
        close(command_pipe[i][0]);
        close(command_pipe[i][1]);
    }
    close(reply_pipe[0]);
    close(reply_pipe[1]);
    for (int n = 0; n < 4000; n++) {
        pid_t got = waitpid(-1, NULL, WNOHANG);
        if (got < 0 && errno == ECHILD)
            break;
        if (got == 0)
            usleep(500);
    }
    if (world->calls == ipc_calls)
        remove_ipc();
    remove_folder(folder);
    if (!as_c)
        printf("== end\n");
    fflush(stdout);
}

int main(int argc, char **argv) {
    const char *keep = NULL;
    int calls = 60, option, tmpfs = 0;
    while ((option = getopt(argc, argv, "ck:n:t")) != -1) {
        switch (option) {
            case 'c': as_c = 1; break;
            case 'k': keep = optarg; break;
            case 'n': calls = atoi(optarg); break;
            case 't': tmpfs = 1; break;
            default: return 2;
        }
    }
    for (int i = 0; i < COUNT(worlds); i++)
        if (argc - optind >= 2 && !strcmp(worlds[i].name, argv[optind]))
            world = &worlds[i];
    if (world == NULL) {
        fprintf(stderr, "usage: call_sequences [-c] [-k LIST] [-n CALLS] [-t] WORLD FIRST-SEED [SEEDS]\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (access("/proc/self/stat", F_OK) < 0) {
        mkdir("/proc", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
    }
    umask(0);
    if (tmpfs) {
        mkdir("cs-tmpfs", 0777);
        if (mount("tmpfs", "cs-tmpfs", "tmpfs", 0, NULL) < 0 || chdir("cs-tmpfs") < 0) {
            perror("tmpfs");
            return 2;
        }
    }
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    // A process that dumps core sleeps while it ends. This limit means no
    // core even where a program would be started to take it.
    setrlimit(RLIMIT_CORE, &(struct rlimit) {1, 1});
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    uint64_t first = strtoull(argv[optind + 1], NULL, 0);
    uint64_t count = argc - optind > 2 ? strtoull(argv[optind + 2], NULL, 0) : 1;
    for (seed = first; seed < first + count; seed++)
        run_seed(keep, calls);
    for (char *more = strchr(argv[optind + 1], ','); more != NULL; more = strchr(more + 1, ',')) {
        seed = strtoull(more + 1, NULL, 0);
        run_seed(keep, calls);
    }
    if (tmpfs && chdir("..") == 0) {
        umount("cs-tmpfs");
        rmdir("cs-tmpfs");
    }
    return 0;
}
