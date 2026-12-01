// inotify behaviour fixture. It prints every event it receives in a stable
// form, so the output of a native Linux run and of a run under the emulator
// can be compared byte for byte.
//
//   guest-watch [dir]          deterministic subtests
//   guest-watch stress [dir]   several processes and threads changing one
//                              watched directory while the parent reads
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>

#ifndef IN_MASK_CREATE
#define IN_MASK_CREATE 0x10000000
#endif

static char base[512];

// errno names; strerrorname_np() exists only in glibc, and the fixture is
// built with musl, the guest's C library.
static const char *ename(int e) {
    switch (e) {
        case EPERM: return "EPERM";
        case ENOENT: return "ENOENT";
        case EINTR: return "EINTR";
        case EBADF: return "EBADF";
        case EAGAIN: return "EAGAIN";
        case EACCES: return "EACCES";
        case EEXIST: return "EEXIST";
        case ENOTDIR: return "ENOTDIR";
        case EISDIR: return "EISDIR";
        case EINVAL: return "EINVAL";
        case EMFILE: return "EMFILE";
        case ENOSPC: return "ENOSPC";
        case ENOTTY: return "ENOTTY";
        case ENOSYS: return "ENOSYS";
        default: {
            static char buf[16];
            snprintf(buf, sizeof(buf), "E%d", e);
            return buf;
        }
    }
}
static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("FAIL line %d: %s (errno=%s)\n", __LINE__, #cond, ename(errno)); \
        failures++; \
    } \
} while (0)

static const char *p(const char *fmt, ...) {
    static char bufs[4][1024];
    static int n;
    char *b = bufs[n++ % 4];
    int len = snprintf(b, 1024, "%s/", base);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b + len, 1024 - len, fmt, ap);
    va_end(ap);
    return b;
}

static const char *errname(int r) {
    if (r >= 0)
        return "ok";
    return ename(errno);
}

// Cookies are printed as labels in order of appearance.
static uint32_t cookies[64];
static int ncookies;
static void cookie_reset(void) { ncookies = 0; }
static int cookie_label(uint32_t c) {
    for (int i = 0; i < ncookies; i++)
        if (cookies[i] == c)
            return i + 1;
    if (ncookies < 64)
        cookies[ncookies++] = c;
    return ncookies;
}

static void mask_str(uint32_t m, char *out) {
    static const struct { uint32_t bit; const char *name; } names[] = {
        {IN_ACCESS, "ACCESS"}, {IN_MODIFY, "MODIFY"}, {IN_ATTRIB, "ATTRIB"},
        {IN_CLOSE_WRITE, "CLOSE_WRITE"}, {IN_CLOSE_NOWRITE, "CLOSE_NOWRITE"},
        {IN_OPEN, "OPEN"}, {IN_MOVED_FROM, "MOVED_FROM"}, {IN_MOVED_TO, "MOVED_TO"},
        {IN_CREATE, "CREATE"}, {IN_DELETE, "DELETE"}, {IN_DELETE_SELF, "DELETE_SELF"},
        {IN_MOVE_SELF, "MOVE_SELF"}, {IN_UNMOUNT, "UNMOUNT"}, {IN_Q_OVERFLOW, "Q_OVERFLOW"},
        {IN_IGNORED, "IGNORED"}, {IN_ISDIR, "ISDIR"},
    };
    out[0] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (m & names[i].bit) {
            if (out[0])
                strcat(out, "|");
            strcat(out, names[i].name);
            m &= ~names[i].bit;
        }
    }
    if (m)
        sprintf(out + strlen(out), "|0x%x", m);
}

static void print_event(const struct inotify_event *e) {
    char m[256];
    mask_str(e->mask, m);
    printf("  wd=%d %s", e->wd, m);
    if (e->cookie)
        printf(" cookie=C%d", cookie_label(e->cookie));
    if (e->len)
        printf(" name=%s", e->name);
    printf("\n");
}

// Reads and prints everything queued. The fd must be non-blocking.
static int drain(int ifd) {
    char buf[65536] __attribute__((aligned(8)));
    int count = 0;
    for (;;) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n < 0) {
            if (errno != EAGAIN)
                printf("  read: %s\n", errname(-1));
            return count;
        }
        for (char *q = buf; q < buf + n;) {
            struct inotify_event *e = (struct inotify_event *) q;
            print_event(e);
            count++;
            q += sizeof(*e) + e->len;
        }
    }
}

static int new_ifd(void) {
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(ifd >= 0);
    cookie_reset();
    return ifd;
}

// Truncates with ftruncate() rather than O_TRUNC: kernels before 6.9 report
// the O_TRUNC IN_MODIFY before IN_OPEN, later ones after it.
static void write_file(const char *path, const char *data) {
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0);
    CHECK(ftruncate(fd, 0) == 0);
    CHECK(write(fd, data, strlen(data)) == (ssize_t) strlen(data));
    close(fd);
}

static void read_file(const char *path) {
    char b[64];
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, b, sizeof(b)) >= 0);
    close(fd);
}

static void t_init(void) {
    printf("== init and argument errors\n");
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    printf("init1(NONBLOCK|CLOEXEC): %s cloexec=%d nonblock=%d\n", errname(ifd),
            (fcntl(ifd, F_GETFD) & FD_CLOEXEC) != 0, (fcntl(ifd, F_GETFL) & O_NONBLOCK) != 0);
    int bad = inotify_init1(0x1);
    printf("init1(0x1): %s\n", errname(bad));
    int plain = inotify_init1(0);
    printf("init1(0): %s cloexec=%d nonblock=%d\n", errname(plain),
            (fcntl(plain, F_GETFD) & FD_CLOEXEC) != 0, (fcntl(plain, F_GETFL) & O_NONBLOCK) != 0);
    close(plain);

    mkdir(p("init"), 0755);
    write_file(p("init/file"), "x");
    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    printf("add_watch(bad fd): %s\n", errname(inotify_add_watch(999, p("init"), IN_ALL_EVENTS)));
    printf("add_watch(pipe): %s\n", errname(inotify_add_watch(pipefd[0], p("init"), IN_ALL_EVENTS)));
    printf("add_watch(mask 0): %s\n", errname(inotify_add_watch(ifd, p("init"), 0)));
    printf("add_watch(only flags): %s\n", errname(inotify_add_watch(ifd, p("init"), IN_ONESHOT)));
    printf("add_watch(MASK_ADD|MASK_CREATE): %s\n",
            errname(inotify_add_watch(ifd, p("init"), IN_MODIFY | IN_MASK_ADD | IN_MASK_CREATE)));
    printf("add_watch(missing): %s\n", errname(inotify_add_watch(ifd, p("init/missing"), IN_MODIFY)));
    printf("add_watch(ONLYDIR on file): %s\n",
            errname(inotify_add_watch(ifd, p("init/file"), IN_MODIFY | IN_ONLYDIR)));
    printf("add_watch(ONLYDIR on dir): %s\n",
            errname(inotify_add_watch(ifd, p("init"), IN_MODIFY | IN_ONLYDIR)));
    printf("rm_watch(99): %s\n", errname(inotify_rm_watch(ifd, 99)));
    printf("rm_watch(pipe): %s\n", errname(inotify_rm_watch(pipefd[0], 1)));
    char b[64];
    printf("read(empty, nonblock): %s\n", errname(read(ifd, b, sizeof(b))));
    int avail = -1;
    int r = ioctl(ifd, FIONREAD, &avail);
    printf("FIONREAD(empty): %s %d\n", errname(r), avail);
    printf("rm_watch(1): %s\n", errname(inotify_rm_watch(ifd, 1)));
    drain(ifd);
    close(pipefd[0]);
    close(pipefd[1]);
    close(ifd);
    unlink(p("init/file"));
    rmdir(p("init"));
}

static void t_dir_events(void) {
    printf("== directory events\n");
    mkdir(p("d"), 0755);
    int ifd = new_ifd();
    int wd = inotify_add_watch(ifd, p("d"), IN_ALL_EVENTS);
    printf("watch d: %d\n", wd);

    printf("-- create, write, close\n");
    write_file(p("d/f"), "hello");
    drain(ifd);
    printf("-- open, read, close\n");
    read_file(p("d/f"));
    drain(ifd);
    printf("-- chmod, truncate, utimensat, chown\n");
    CHECK(chmod(p("d/f"), 0600) == 0);
    CHECK(truncate(p("d/f"), 2) == 0);
    CHECK(utimensat(AT_FDCWD, p("d/f"), NULL, 0) == 0);
    CHECK(chown(p("d/f"), getuid(), getgid()) == 0);
    drain(ifd);
    printf("-- O_TRUNC open of an existing file (IN_OPEN not watched)\n");
    CHECK(inotify_add_watch(ifd, p("d"), IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE) == wd);
    int fd = open(p("d/f"), O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);
    fd = open(p("d/new"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    close(fd);
    CHECK(unlink(p("d/new")) == 0);
    CHECK(inotify_add_watch(ifd, p("d"), IN_ALL_EVENTS) == wd);
    drain(ifd);
    printf("-- fd operations: fchmod, ftruncate, pwrite, writev\n");
    fd = open(p("d/f"), O_RDWR);
    CHECK(fchmod(fd, 0644) == 0);
    CHECK(ftruncate(fd, 10) == 0);
    CHECK(pwrite(fd, "ab", 2, 0) == 2);
    char b[4];
    CHECK(pread(fd, b, 2, 0) == 2);
    close(fd);
    drain(ifd);
    printf("-- mkdir, rename, symlink, link\n");
    CHECK(mkdir(p("d/sub"), 0755) == 0);
    CHECK(rename(p("d/f"), p("d/g")) == 0);
    CHECK(rename(p("d/g"), p("d/sub/g")) == 0);
    CHECK(symlink("sub/g", p("d/l")) == 0);
    CHECK(link(p("d/sub/g"), p("d/h")) == 0);
    CHECK(mknod(p("d/fifo"), S_IFIFO | 0644, 0) == 0);
    drain(ifd);
    printf("-- rename back into the watched directory\n");
    CHECK(rename(p("d/sub/g"), p("d/back")) == 0);
    drain(ifd);
    printf("-- unlink, rmdir\n");
    CHECK(unlink(p("d/h")) == 0);
    CHECK(unlink(p("d/l")) == 0);
    CHECK(unlink(p("d/fifo")) == 0);
    CHECK(unlink(p("d/back")) == 0);
    CHECK(rmdir(p("d/sub")) == 0);
    drain(ifd);
    printf("-- opendir, readdir, closedir\n");
    DIR *dir = opendir(p("d"));
    CHECK(dir != NULL);
    while (readdir(dir) != NULL) {}
    closedir(dir);
    drain(ifd);
    printf("-- rmdir of the watched directory\n");
    CHECK(rmdir(p("d")) == 0);
    drain(ifd);
    close(ifd);
}

static void t_file_events(void) {
    printf("== file events\n");
    mkdir(p("fe"), 0755);
    write_file(p("fe/f"), "1");
    int ifd = new_ifd();
    int wd = inotify_add_watch(ifd, p("fe/f"), IN_ALL_EVENTS);
    printf("watch f: %d\n", wd);
    printf("-- write, chmod\n");
    write_file(p("fe/f"), "22");
    CHECK(chmod(p("fe/f"), 0640) == 0);
    drain(ifd);
    printf("-- link then unlink the second name\n");
    CHECK(link(p("fe/f"), p("fe/f2")) == 0);
    drain(ifd);
    CHECK(unlink(p("fe/f2")) == 0);
    drain(ifd);
    printf("-- rename\n");
    CHECK(rename(p("fe/f"), p("fe/f3")) == 0);
    drain(ifd);
    printf("-- unlink the last name\n");
    CHECK(unlink(p("fe/f3")) == 0);
    drain(ifd);
    printf("-- unlink while open\n");
    write_file(p("fe/o"), "o");
    wd = inotify_add_watch(ifd, p("fe/o"), IN_ALL_EVENTS & ~(IN_OPEN | IN_CLOSE | IN_ACCESS));
    printf("watch o: %d\n", wd);
    int fd = open(p("fe/o"), O_RDWR);
    CHECK(unlink(p("fe/o")) == 0);
    drain(ifd);
    printf("-- write to the unlinked file, then close\n");
    CHECK(write(fd, "z", 1) == 1);
    close(fd);
    drain(ifd);
    printf("-- watch parent and child directory, remove child\n");
    CHECK(mkdir(p("fe/c"), 0755) == 0);
    int wp = inotify_add_watch(ifd, p("fe"), IN_ALL_EVENTS);
    int wc = inotify_add_watch(ifd, p("fe/c"), IN_ALL_EVENTS);
    printf("watch fe: %d, fe/c: %d\n", wp, wc);
    CHECK(rmdir(p("fe/c")) == 0);
    drain(ifd);
    printf("-- watched file in a watched directory\n");
    write_file(p("fe/w"), "w");
    int ww = inotify_add_watch(ifd, p("fe/w"), IN_ALL_EVENTS);
    printf("watch fe/w: %d\n", ww);
    write_file(p("fe/w"), "ww");
    CHECK(unlink(p("fe/w")) == 0);
    drain(ifd);
    close(ifd);
    rmdir(p("fe"));
}

static void t_shared_inode(void) {
    printf("== one watch per inode\n");
    mkdir(p("s"), 0755);
    write_file(p("s/a"), "a");
    CHECK(link(p("s/a"), p("s/b")) == 0);
    int ifd = new_ifd();
    int wa = inotify_add_watch(ifd, p("s/a"), IN_MODIFY);
    int wb = inotify_add_watch(ifd, p("s/b"), IN_ATTRIB | IN_MASK_ADD);
    printf("watch a=%d b=%d same=%d\n", wa, wb, wa == wb);
    printf("MASK_CREATE on existing: %s\n", errname(inotify_add_watch(ifd, p("s/a"), IN_MODIFY | IN_MASK_CREATE)));
    CHECK(chmod(p("s/b"), 0600) == 0);
    write_file(p("s/a"), "aa");
    drain(ifd);
    printf("-- replace the mask with IN_ATTRIB only\n");
    printf("rewatch: %d\n", inotify_add_watch(ifd, p("s/b"), IN_ATTRIB));
    write_file(p("s/a"), "aaa");
    CHECK(chmod(p("s/a"), 0644) == 0);
    drain(ifd);
    printf("-- a second instance gets its own wd numbering\n");
    int ifd2 = new_ifd();
    printf("second instance watch: %d\n", inotify_add_watch(ifd2, p("s/b"), IN_ATTRIB));
    CHECK(chmod(p("s/a"), 0600) == 0);
    printf("first:\n");
    drain(ifd);
    printf("second:\n");
    drain(ifd2);
    close(ifd2);
    close(ifd);
    unlink(p("s/a"));
    unlink(p("s/b"));
    rmdir(p("s"));
}

static void t_coalesce_and_format(void) {
    printf("== coalescing and record format\n");
    mkdir(p("c"), 0755);
    write_file(p("c/f"), "");
    int ifd = new_ifd();
    int wd = inotify_add_watch(ifd, p("c/f"), IN_MODIFY | IN_ATTRIB);
    printf("watch: %d\n", wd);
    int fd = open(p("c/f"), O_WRONLY);
    for (int i = 0; i < 5; i++)
        CHECK(write(fd, "x", 1) == 1);
    drain(ifd);
    printf("-- modify, attrib, modify\n");
    CHECK(write(fd, "x", 1) == 1);
    CHECK(fchmod(fd, 0600) == 0);
    CHECK(write(fd, "x", 1) == 1);
    close(fd);
    drain(ifd);
    CHECK(inotify_rm_watch(ifd, wd) == 0);
    drain(ifd);

    printf("-- name padding\n");
    int wdir = inotify_add_watch(ifd, p("c"), IN_CREATE);
    (void) wdir;
    write_file(p("c/abc"), "");
    write_file(p("c/fifteen-chars-x"), "");
    write_file(p("c/sixteen-chars-xx"), "");
    int avail = -1;
    CHECK(ioctl(ifd, FIONREAD, &avail) == 0);
    printf("FIONREAD: %d\n", avail);
    char buf[256] __attribute__((aligned(8)));
    printf("read(15): %s\n", errname(read(ifd, buf, 15)));
    printf("read(16): %s\n", errname(read(ifd, buf, 16)));
    printf("read(31): %s\n", errname(read(ifd, buf, 31)));
    ssize_t n = read(ifd, buf, 40);
    printf("read(40): %zd len=%u\n", n, n > 0 ? ((struct inotify_event *) buf)->len : 0);
    n = read(ifd, buf, sizeof(buf));
    printf("read(256): %zd", n);
    for (char *q = buf; n > 0 && q < buf + n;) {
        struct inotify_event *e = (struct inotify_event *) q;
        size_t nl = strlen(e->name);
        bool zero = true;
        for (size_t i = nl; i < e->len; i++)
            zero &= e->name[i] == 0;
        printf(" [%s len=%u zero-padded=%d]", e->name, e->len, zero);
        q += sizeof(*e) + e->len;
    }
    printf("\n");
    CHECK(ioctl(ifd, FIONREAD, &avail) == 0);
    printf("FIONREAD after: %d\n", avail);
    close(ifd);
    unlink(p("c/f"));
    unlink(p("c/abc"));
    unlink(p("c/fifteen-chars-x"));
    unlink(p("c/sixteen-chars-xx"));
    rmdir(p("c"));
}

static void t_flags(void) {
    printf("== IN_ONESHOT, rm_watch with queued events, IN_DONT_FOLLOW\n");
    mkdir(p("o"), 0755);
    write_file(p("o/f"), "");
    int ifd = new_ifd();
    int wd = inotify_add_watch(ifd, p("o/f"), IN_MODIFY | IN_ONESHOT);
    printf("oneshot watch: %d\n", wd);
    write_file(p("o/f"), "1");
    write_file(p("o/f"), "2");
    drain(ifd);
    printf("rm_watch after oneshot: %s\n", errname(inotify_rm_watch(ifd, wd)));

    printf("-- rm_watch keeps events already queued\n");
    wd = inotify_add_watch(ifd, p("o/f"), IN_MODIFY | IN_ATTRIB);
    write_file(p("o/f"), "3");
    CHECK(chmod(p("o/f"), 0600) == 0);
    CHECK(inotify_rm_watch(ifd, wd) == 0);
    write_file(p("o/f"), "4");
    drain(ifd);

    printf("-- IN_DONT_FOLLOW\n");
    CHECK(symlink("f", p("o/l")) == 0);
    int wf = inotify_add_watch(ifd, p("o/l"), IN_ATTRIB | IN_MOVE_SELF);
    int wl = inotify_add_watch(ifd, p("o/l"), IN_ATTRIB | IN_MOVE_SELF | IN_DONT_FOLLOW);
    printf("follow=%d nofollow=%d differ=%d\n", wf, wl, wf != wl);
    CHECK(chmod(p("o/f"), 0644) == 0);
    CHECK(rename(p("o/l"), p("o/l2")) == 0);
    drain(ifd);
    close(ifd);
    unlink(p("o/l2"));
    unlink(p("o/f"));
    rmdir(p("o"));
}

static void t_moves(void) {
    printf("== moves between watched directories\n");
    mkdir(p("m1"), 0755);
    mkdir(p("m2"), 0755);
    write_file(p("m1/x"), "x");
    write_file(p("m2/z"), "z");
    int ifd = new_ifd();
    int w1 = inotify_add_watch(ifd, p("m1"), IN_ALL_EVENTS & ~(IN_OPEN | IN_CLOSE | IN_ACCESS));
    int w2 = inotify_add_watch(ifd, p("m2"), IN_ALL_EVENTS & ~(IN_OPEN | IN_CLOSE | IN_ACCESS));
    int wx = inotify_add_watch(ifd, p("m1/x"), IN_ALL_EVENTS & ~(IN_OPEN | IN_CLOSE | IN_ACCESS));
    int wz = inotify_add_watch(ifd, p("m2/z"), IN_ALL_EVENTS & ~(IN_OPEN | IN_CLOSE | IN_ACCESS));
    printf("watches m1=%d m2=%d x=%d z=%d\n", w1, w2, wx, wz);
    CHECK(rename(p("m1/x"), p("m2/y")) == 0);
    drain(ifd);
    printf("-- rename over an existing watched file\n");
    CHECK(rename(p("m2/y"), p("m2/z")) == 0);
    drain(ifd);
    printf("-- rename a directory\n");
    CHECK(mkdir(p("m1/dir"), 0755) == 0);
    int wdir = inotify_add_watch(ifd, p("m1/dir"), IN_MOVE_SELF | IN_DELETE_SELF);
    printf("watch dir: %d\n", wdir);
    CHECK(rename(p("m1/dir"), p("m2/dir")) == 0);
    CHECK(rmdir(p("m2/dir")) == 0);
    drain(ifd);
    printf("-- rename to itself and between hard links\n");
    write_file(p("m1/h"), "h");
    CHECK(link(p("m1/h"), p("m1/h2")) == 0);
    drain(ifd);
    CHECK(rename(p("m1/h"), p("m1/h")) == 0);
    CHECK(rename(p("m1/h"), p("m1/h2")) == 0);
    drain(ifd);
    close(ifd);
    unlink(p("m1/h"));
    unlink(p("m1/h2"));
    unlink(p("m2/z"));
    rmdir(p("m1"));
    rmdir(p("m2"));
}

static void t_recursive(void) {
    printf("== recursive watch built in user space\n");
    mkdir(p("r"), 0755);
    int ifd = new_ifd();
    int wds[8];
    char paths[8][600];
    int n = 0;
    wds[n] = inotify_add_watch(ifd, p("r"), IN_CREATE | IN_ONLYDIR);
    snprintf(paths[n++], sizeof(paths[0]), "%s", "r");
    printf("watch r: %d\n", wds[0]);
    const char *mk[] = {"r/a", "r/a/b", "r/a/b/c"};
    for (int i = 0; i < 3; i++) {
        CHECK(mkdir(p("%s", mk[i]), 0755) == 0);
        char buf[4096] __attribute__((aligned(8)));
        ssize_t len = read(ifd, buf, sizeof(buf));
        CHECK(len > 0);
        for (char *q = buf; len > 0 && q < buf + len;) {
            struct inotify_event *e = (struct inotify_event *) q;
            print_event(e);
            if ((e->mask & IN_ISDIR) && (e->mask & IN_CREATE)) {
                const char *parent = NULL;
                for (int j = 0; j < n; j++)
                    if (wds[j] == e->wd)
                        parent = paths[j];
                if (parent && n < 8) {
                    snprintf(paths[n], sizeof(paths[0]), "%.300s/%.255s", parent, e->name);
                    wds[n] = inotify_add_watch(ifd, p("%s", paths[n]), IN_CREATE | IN_ONLYDIR);
                    printf("  added watch %d for %s\n", wds[n], paths[n]);
                    n++;
                }
            }
            q += sizeof(*e) + e->len;
        }
    }
    write_file(p("r/a/b/c/file"), "");
    drain(ifd);
    close(ifd);
    unlink(p("r/a/b/c/file"));
    rmdir(p("r/a/b/c"));
    rmdir(p("r/a/b"));
    rmdir(p("r/a"));
    rmdir(p("r"));
}

static void on_alarm(int sig) { (void) sig; }

// A blocking read bounded by an alarm, so a lost wakeup fails the test
// instead of hanging it.
static ssize_t bounded_read(int fd, void *buf, size_t size) {
    struct sigaction sa = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &sa, NULL); // no SA_RESTART: read returns EINTR
    alarm(10);
    ssize_t n = read(fd, buf, size);
    alarm(0);
    return n;
}

static char thread_path[600];

static void *close_then_create(void *arg) {
    usleep(100000);
    close(*(int *) arg);
    usleep(100000);
    write_file(thread_path, "x");
    return NULL;
}

static void *delayed_create(void *arg) {
    usleep(100000);
    write_file(arg, "late");
    return NULL;
}

static void t_wakeups(void) {
    printf("== blocking read, poll and epoll\n");
    mkdir(p("w"), 0755);
    int ifd = inotify_init1(IN_CLOEXEC);
    int wd = inotify_add_watch(ifd, p("w"), IN_CREATE | IN_DELETE);
    printf("watch: %d\n", wd);
    // A child process with its own instance blocks in read() while one of
    // its threads creates a file; the parent's instance sees the same event.
    snprintf(thread_path, sizeof(thread_path), "%s", p("w/thread"));
    char buf[4096] __attribute__((aligned(8)));
    pid_t tchild = fork();
    if (tchild == 0) {
        int cfd = inotify_init1(IN_CLOEXEC);
        inotify_add_watch(cfd, p("w"), IN_CREATE);
        pthread_t t;
        int pc = pthread_create(&t, NULL, delayed_create, thread_path);
        if (pc != 0)
            printf("pthread_create: %s\n", strerror(pc));
        ssize_t n = bounded_read(cfd, buf, sizeof(buf));
        printf("blocking read woke by thread: %zd\n", n);
        if (n > 0)
            print_event((struct inotify_event *) buf);
        if (pc == 0)
            pthread_join(t, NULL);
        // Another thread closes the descriptor while this one is blocked in
        // read(): as on Linux, the read keeps the instance alive and returns
        // the next event.
        pthread_t closer;
        static int shared_fd;
        shared_fd = cfd;
        snprintf(thread_path, sizeof(thread_path), "%s", p("w/after-close"));
        pc = pthread_create(&closer, NULL, close_then_create, &shared_fd);
        n = bounded_read(cfd, buf, sizeof(buf));
        printf("blocked read after another thread closed the descriptor: %zd\n", n);
        if (n > 0)
            print_event((struct inotify_event *) buf);
        if (pc == 0)
            pthread_join(closer, NULL);
        unlink(thread_path);
        fflush(stdout);
        _exit(0);
    }
    waitpid(tchild, NULL, 0);
    ssize_t n = bounded_read(ifd, buf, sizeof(buf)); // the same CREATE, already queued
    printf("parent instance saw it too: %zd\n", n);

    pid_t child = fork();
    if (child == 0) {
        usleep(100000);
        write_file(p("w/child"), "c");
        _exit(0);
    }
    n = bounded_read(ifd, buf, sizeof(buf));
    printf("blocking read woke by process: %zd\n", n);
    if (n > 0)
        print_event((struct inotify_event *) buf);
    waitpid(child, NULL, 0);

    struct pollfd pfd = {.fd = ifd, .events = POLLIN};
    printf("poll empty: %d\n", poll(&pfd, 1, 0));
    CHECK(unlink(p("w/thread")) == 0);
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 1000);
    printf("poll after event: %d revents=%s\n", pr, pfd.revents == POLLIN ? "POLLIN" : "other");
    n = bounded_read(ifd, buf, sizeof(buf));
    printf("read: %zd\n", n);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLET, .data.u32 = 7};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ifd, &ev) == 0);
    struct epoll_event out[2];
    printf("epoll empty: %d\n", epoll_wait(ep, out, 2, 0));
    child = fork();
    if (child == 0) {
        usleep(100000);
        unlink(p("w/child"));
        _exit(0);
    }
    int er = epoll_wait(ep, out, 2, 2000);
    printf("epoll woke: %d data=%u in=%d\n", er, er > 0 ? out[0].data.u32 : 0, er > 0 && (out[0].events & EPOLLIN));
    printf("epoll again (edge, nothing new): %d\n", epoll_wait(ep, out, 2, 0));
    waitpid(child, NULL, 0);
    write_file(p("w/again"), "");
    printf("epoll after new event: %d\n", epoll_wait(ep, out, 2, 0));
    n = bounded_read(ifd, buf, sizeof(buf));
    printf("read: %zd\n", n);
    close(ep);
    close(ifd);
    unlink(p("w/again"));
    rmdir(p("w"));
}

static unsigned read_limit(const char *name, unsigned fallback) {
    char path[128];
    snprintf(path, sizeof(path), "/proc/sys/fs/inotify/%s", name);
    FILE *f = fopen(path, "r");
    unsigned v = fallback;
    if (f) {
        if (fscanf(f, "%u", &v) != 1)
            v = fallback;
        fclose(f);
    }
    return v;
}

static void t_overflow(void) {
    printf("== queue overflow\n");
    unsigned limit = read_limit("max_queued_events", 16384);
    printf("max_queued_events: %u\n", limit);
    mkdir(p("q"), 0755);
    write_file(p("q/f"), "");
    int ifd = new_ifd();
    inotify_add_watch(ifd, p("q/f"), IN_OPEN | IN_CLOSE_NOWRITE);
    unsigned opens = limit / 2 + 100;
    for (unsigned i = 0; i < opens; i++) {
        int fd = open(p("q/f"), O_RDONLY);
        close(fd);
    }
    char buf[65536] __attribute__((aligned(8)));
    unsigned events = 0, overflows = 0;
    int last_wd = 0;
    uint32_t last_mask = 0;
    for (;;) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n <= 0)
            break;
        for (char *q = buf; q < buf + n;) {
            struct inotify_event *e = (struct inotify_event *) q;
            if (e->mask & IN_Q_OVERFLOW)
                overflows++;
            else
                events++;
            last_wd = e->wd;
            last_mask = e->mask;
            q += sizeof(*e) + e->len;
        }
    }
    char m[128];
    mask_str(last_mask, m);
    printf("events=%u overflow=%u last: wd=%d %s\n", events, overflows, last_wd, m);
    printf("-- the queue accepts events again\n");
    int fd = open(p("q/f"), O_RDONLY);
    close(fd);
    drain(ifd);
    close(ifd);
    unlink(p("q/f"));
    rmdir(p("q"));
}

// ---------------------------------------------------------------------------
// Stress: writers in several processes, each with several threads.

#define STRESS_PROCS 4
#define STRESS_THREADS 2
#define STRESS_FILES 100

struct writer { int proc, thread; };

static void *stress_writer(void *arg) {
    struct writer *w = arg;
    for (int i = 0; i < STRESS_FILES; i++) {
        char a[600], b[600];
        snprintf(a, sizeof(a), "%s/st/c%d-%d-%d", base, w->proc, w->thread, i);
        snprintf(b, sizeof(b), "%s/st/r%d-%d-%d", base, w->proc, w->thread, i);
        write_file(a, "data");
        if (rename(a, b) != 0 || unlink(b) != 0)
            printf("writer error %d-%d-%d\n", w->proc, w->thread, i);
    }
    return NULL;
}

static int stress(void) {
    mkdir(p("st"), 0755);
    int ifd = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(ifd, p("st"), IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE);
    pid_t kids[STRESS_PROCS];
    for (int i = 0; i < STRESS_PROCS; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            pthread_t t[STRESS_THREADS];
            struct writer w[STRESS_THREADS];
            for (int j = 0; j < STRESS_THREADS; j++) {
                w[j] = (struct writer) {i, j};
                pthread_create(&t[j], NULL, stress_writer, &w[j]);
            }
            for (int j = 0; j < STRESS_THREADS; j++)
                pthread_join(t[j], NULL);
            _exit(0);
        }
    }
    unsigned creates = 0, closes = 0, from = 0, to = 0, deletes = 0, overflow = 0, other = 0, paired = 0;
    // Cookies of MOVED_FROM events waiting for their MOVED_TO.
    static uint32_t pending[STRESS_PROCS * STRESS_THREADS * STRESS_FILES];
    unsigned npending = 0;
    char buf[65536] __attribute__((aligned(8)));
    int running = STRESS_PROCS;
    for (;;) {
        struct pollfd pfd = {.fd = ifd, .events = POLLIN};
        int pr = poll(&pfd, 1, running ? 50 : 0);
        if (pr > 0) {
            ssize_t n = read(ifd, buf, sizeof(buf));
            for (char *q = buf; n > 0 && q < buf + n;) {
                struct inotify_event *e = (struct inotify_event *) q;
                if (e->mask & IN_Q_OVERFLOW) overflow++;
                else if (e->mask & IN_CREATE) creates++;
                else if (e->mask & IN_CLOSE_WRITE) closes++;
                else if (e->mask & IN_MOVED_FROM) {
                    from++;
                    if (npending < sizeof(pending) / sizeof(pending[0]))
                        pending[npending++] = e->cookie;
                } else if (e->mask & IN_MOVED_TO) {
                    to++;
                    for (unsigned k = 0; k < npending; k++) {
                        if (pending[k] == e->cookie && e->cookie != 0) {
                            pending[k] = pending[--npending];
                            paired++;
                            break;
                        }
                    }
                } else if (e->mask & IN_DELETE) deletes++;
                else other++;
                q += sizeof(*e) + e->len;
            }
            continue;
        }
        if (!running)
            break;
        while (running && waitpid(-1, NULL, WNOHANG) > 0)
            running--;
    }
    unsigned total = STRESS_PROCS * STRESS_THREADS * STRESS_FILES;
    printf("stress creates=%u close_write=%u moved_from=%u moved_to=%u paired=%u deletes=%u overflow=%u other=%u\n",
            creates, closes, from, to, paired, deletes, overflow, other);
    bool ok = creates == total && closes == total && from == total && to == total &&
            paired == total && deletes == total && overflow == 0 && other == 0;
    close(ifd);
    rmdir(p("st"));
    printf(ok ? "guest-watch-stress-ok\n" : "guest-watch-stress-FAILED\n");
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    bool stress_mode = argc > 1 && strcmp(argv[1], "stress") == 0;
    const char *dir = argc > (stress_mode ? 2 : 1) ? argv[stress_mode ? 2 : 1] : "/tmp";
    snprintf(base, sizeof(base), "%s/fsn-%d", dir, (int) getpid());
    if (mkdir(base, 0755) != 0) {
        perror("mkdir");
        return 2;
    }
    if (stress_mode) {
        int r = stress();
        rmdir(base);
        return r;
    }
    t_init();
    t_dir_events();
    t_file_events();
    t_shared_inode();
    t_coalesce_and_format();
    t_flags();
    t_moves();
    t_recursive();
    t_wakeups();
    t_overflow();
    rmdir(base);
    printf(failures ? "guest-watch-FAILED: %d\n" : "guest-watch-ok\n", failures);
    return failures ? 1 : 0;
}
