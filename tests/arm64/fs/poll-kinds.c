// poll() readiness of each kind of descriptor, at once and while waiting:
// procfs files, pipes, a pty, sockets, eventfd, timerfd, signalfd, inotify
// and a POSIX message queue. For the waiting cases a second thread makes the
// descriptor ready 100 ms into a poll with a 30 s timeout; the report says
// whether poll was woken by that (not before it, and not by the timeout) and
// with which events. No wall-clock bound: a loaded runner cannot change it.
// run-poll-kinds.sh runs this natively and in the guest and compares the
// two reports line by line.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// Readiness now, for reading and writing.
static void now(const char *kind, int fd) {
    struct pollfd p = {fd, POLLIN | POLLOUT, 0};
    int r = poll(&p, 1, 0);
    printf("%-20s now     ret=%d revents=%#x\n", kind, r < 0 ? -errno : r, (unsigned) p.revents);
}

struct later {
    void (*action)(void *);
    void *arg;
    int started; // set just before the action makes the descriptor ready
};

static void *later_main(void *arg) {
    struct later *l = arg;
    sleep_ms(100);
    __atomic_store_n(&l->started, 1, __ATOMIC_SEQ_CST);
    l->action(l->arg);
    return NULL;
}

// Waits for events on fd while another thread runs action after 100 ms.
static void waiting(const char *kind, int fd, short events, void (*action)(void *), void *arg) {
    struct later l = {action, arg, 0};
    pthread_t t;
    pthread_create(&t, NULL, later_main, &l);
    struct pollfd p = {fd, events, 0};
    int r = poll(&p, 1, 30000);
    int after = __atomic_load_n(&l.started, __ATOMIC_SEQ_CST);
    pthread_join(t, NULL);
    printf("%-20s waiting ret=%d revents=%#x %s\n", kind, r < 0 ? -errno : r, (unsigned) p.revents,
           r > 0 && after ? "woken" : r > 0 ? "early" : "no-wakeup");
}

static void write_byte(void *arg) {
    if (write(*(int *) arg, "x", 1) != 1)
        perror("write");
}

// A whole line: a pty slave in canonical mode is readable only then.
static void write_line(void *arg) {
    if (write(*(int *) arg, "x\n", 2) != 2)
        perror("write");
}

static void close_fd(void *arg) {
    close(*(int *) arg);
}

static void eventfd_add(void *arg) {
    uint64_t one = 1;
    if (write(*(int *) arg, &one, sizeof(one)) != sizeof(one))
        perror("eventfd write");
}

static void timer_arm(void *arg) {
    struct itimerspec spec = {.it_value = {0, 1000000}};
    timerfd_settime(*(int *) arg, 0, &spec, NULL);
}

static pid_t self_pid;
static void send_usr1(void *arg) {
    (void) arg;
    kill(self_pid, SIGUSR1);
}

static char watched[256];
static void make_file(void *arg) {
    (void) arg;
    char path[300];
    snprintf(path, sizeof(path), "%s/made", watched);
    int fd = open(path, O_CREAT | O_WRONLY, 0600);
    if (fd >= 0)
        close(fd);
}

static void mq_put(void *arg) {
    if (mq_send(*(mqd_t *) arg, "m", 1, 0) != 0)
        perror("mq_send");
}

static void drain(int fd) {
    char buf[256];
    while (read(fd, buf, sizeof(buf)) > 0) {}
}

static void procfs(void) {
    const char *files[] = {"/proc/uptime", "/proc/meminfo", "/proc/self/stat", "/proc/self/status",
                           "/proc/self/cmdline", "/proc/version"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int fd = open(files[i], O_RDONLY);
        if (fd < 0) {
            printf("%-20s open failed\n", files[i]);
            continue;
        }
        now(files[i], fd);
        close(fd);
    }
}

static void pipes(void) {
    int p[2];
    if (pipe2(p, O_NONBLOCK) < 0)
        return;
    now("pipe read empty", p[0]);
    now("pipe write", p[1]);
    waiting("pipe read", p[0], POLLIN, write_byte, &p[1]);
    now("pipe read data", p[0]);
    drain(p[0]);
    waiting("pipe hang-up", p[0], POLLIN, close_fd, &p[1]);
    close(p[0]);
}

static void pty(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0) {
        printf("pty unavailable\n");
        return;
    }
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_NONBLOCK);
    now("pty master", master);
    now("pty slave", slave);
    waiting("pty master read", master, POLLIN, write_byte, &slave);
    drain(master);
    waiting("pty slave read", slave, POLLIN, write_line, &master);
    sleep_ms(50);
    drain(slave);
    close(slave);
    close(master);
}

static void sockets(void) {
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, s) < 0)
        return;
    now("socket empty", s[0]);
    waiting("socket read", s[0], POLLIN, write_byte, &s[1]);
    now("socket data", s[0]);
    drain(s[0]);
    waiting("socket peer closed", s[0], POLLIN, close_fd, &s[1]);
    close(s[0]);
    int d[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, d) < 0)
        return;
    now("dgram empty", d[0]);
    waiting("dgram read", d[0], POLLIN, write_byte, &d[1]);
    close(d[0]);
    close(d[1]);
}

static void eventfds(void) {
    int e = eventfd(0, EFD_NONBLOCK);
    now("eventfd 0", e);
    waiting("eventfd", e, POLLIN, eventfd_add, &e);
    now("eventfd 1", e);
    close(e);
}

static void timerfds(void) {
    int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    now("timerfd unarmed", t);
    waiting("timerfd", t, POLLIN, timer_arm, &t);
    now("timerfd expired", t);
    uint64_t n;
    if (read(t, &n, sizeof(n)) != sizeof(n))
        perror("timerfd read");
    now("timerfd read", t);
    close(t);
}

static void signalfds(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int s = signalfd(-1, &set, SFD_NONBLOCK);
    now("signalfd none", s);
    self_pid = getpid();
    waiting("signalfd", s, POLLIN, send_usr1, NULL);
    now("signalfd pending", s);
    struct signalfd_siginfo info;
    if (read(s, &info, sizeof(info)) != sizeof(info))
        perror("signalfd read");
    now("signalfd read", s);
    close(s);
}

static void inotifies(void) {
    snprintf(watched, sizeof(watched), "/tmp/poll-kinds-%d", getpid());
    mkdir(watched, 0700);
    int in = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(in, watched, IN_CREATE);
    now("inotify empty", in);
    waiting("inotify", in, POLLIN, make_file, NULL);
    now("inotify event", in);
    drain(in);
    now("inotify drained", in);
    close(in);
    char path[300];
    snprintf(path, sizeof(path), "%s/made", watched);
    unlink(path);
    rmdir(watched);
}

static void mqueues(void) {
    char name[64];
    snprintf(name, sizeof(name), "/poll-kinds-%d", getpid());
    struct mq_attr attr = {.mq_maxmsg = 2, .mq_msgsize = 8};
    mqd_t q = mq_open(name, O_RDWR | O_CREAT | O_EXCL | O_NONBLOCK, 0600, &attr);
    if (q == (mqd_t) -1) {
        printf("mqueue unavailable\n");
        return;
    }
    mq_unlink(name);
    now("mqueue empty", q);
    waiting("mqueue", q, POLLIN, mq_put, &q);
    now("mqueue one", q);
    mq_send(q, "n", 1, 0);
    now("mqueue full", q);
    mq_close(q);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    procfs();
    pipes();
    pty();
    sockets();
    eventfds();
    timerfds();
    signalfds();
    inotifies();
    mqueues();
    printf("poll-kinds-done\n");
    return 0;
}
