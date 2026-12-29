// Signals about descriptors (O_ASYNC, F_NOTIFY, urgent data) and message
// queue notifications at the edges.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

// The guest's C library has these under other names or not at all.
#define BAND_IN 1
#define BAND_OUT 4
#define CODE_IN 1
#define CODE_OUT 2
#define CODE_MSG 3
#define CODE_HUP 6
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif

static volatile sig_atomic_t count, last_fd, last_code, codes;
static volatile long last_band;

static void told(int sig, siginfo_t *info, void *context) {
    (void) sig;
    (void) context;
    count++;
    last_fd = info->si_fd;
    last_code = info->si_code;
    if (info->si_code > 0 && info->si_code < 16)
        codes |= 1 << info->si_code;
    last_band = info->si_band;
}

static void forget(void) {
    count = last_fd = last_code = codes = 0;
    last_band = 0;
}

static void handle(int sig) {
    struct sigaction action = {.sa_sigaction = told, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigaction(sig, &action, NULL);
}

// For what another process or the network does; what this one does itself has
// been told when its call returns.
static int comes(void) {
    for (int i = 0; i < 2000 && count == 0; i++)
        usleep(1000);
    return count != 0;
}

static int async_on(int fd) {
    return fcntl(fd, F_SETOWN, getpid()) == 0 && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC) == 0;
}

static void pipes(void) {
    int p[2], real = SIGRTMIN + 3;
    char c;
    handle(SIGIO);
    handle(real);
    if (pipe(p) < 0)
        return;
    CHECK(async_on(p[0]) && fcntl(p[0], F_GETFL) & O_ASYNC, "O_ASYNC on a pipe");
    forget();
    CHECK(write(p[1], "a", 1) == 1 && count == 1, "SIGIO before write() returns");
    CHECK(write(p[1], "b", 1) == 1 && count == 2, "SIGIO for each write");
    CHECK(read(p[0], &c, 1) == 1 && count == 2, "no SIGIO for reading");

    CHECK(fcntl(p[0], F_SETSIG, real) == 0 && fcntl(p[0], F_GETSIG) == real, "F_SETSIG");
    forget();
    CHECK(write(p[1], "c", 1) == 1 && count == 1, "the signal chosen");
    CHECK(last_fd == p[0] && last_code == CODE_IN && last_band & BAND_IN, "what is ready, and on which descriptor");

    // A signalfd shows the same.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, real);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int fd = signalfd(-1, &set, SFD_NONBLOCK);
    struct signalfd_siginfo info;
    memset(&info, 0, sizeof(info));
    CHECK(write(p[1], "d", 1) == 1 && read(fd, &info, sizeof(info)) == sizeof(info) &&
            info.ssi_fd == p[0] && info.ssi_band & BAND_IN && info.ssi_code == CODE_IN, "through a signalfd");
    close(fd);
    sigprocmask(SIG_UNBLOCK, &set, NULL);

    // A child's copy of the descriptor is the same open file, and the
    // signal goes to the owner whoever writes.
    forget();
    pid_t pid = fork();
    if (pid == 0) {
        forget();
        _exit(write(p[1], "e", 1) != 1 || count != 0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0 && comes(), "written by another process");

    CHECK(fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) & ~O_ASYNC) == 0 && !(fcntl(p[0], F_GETFL) & O_ASYNC),
            "O_ASYNC off");
    forget();
    CHECK(write(p[1], "f", 1) == 1 && count == 0, "no signal once off");

    // The end of the last writer.
    CHECK(async_on(p[0]), "O_ASYNC again");
    forget();
    close(p[1]);
    CHECK(count >= 1, "a signal for the end of the writers");
    close(p[0]);

    // Room in a full pipe.
    if (pipe(p) < 0)
        return;
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    static char fill[65536];
    while (write(p[1], fill, sizeof(fill)) > 0)
        ;
    CHECK(async_on(p[1]) && fcntl(p[1], F_SETSIG, real) == 0, "O_ASYNC on the end written to");
    forget();
    while (count == 0 && read(p[0], fill, sizeof(fill)) == sizeof(fill) && (fcntl(p[0], F_SETFL, O_NONBLOCK), 1))
        ;
    CHECK(count >= 1 && last_code == CODE_OUT && last_band & BAND_OUT && last_fd == p[1], "room in a pipe");
    close(p[0]);
    close(p[1]);
}

static void owners(void) {
    int p[2];
    if (pipe(p) < 0)
        return;
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = syscall(SYS_gettid)}, got = {0};
    CHECK(fcntl(p[0], F_SETOWN_EX, &owner) == 0 && fcntl(p[0], F_GETOWN_EX, &got) == 0 &&
            got.type == F_OWNER_TID && got.pid == owner.pid, "a thread as owner");
    fcntl(p[0], F_SETFL, O_ASYNC);
    forget();
    CHECK(write(p[1], "a", 1) == 1 && count == 1, "SIGIO to a thread");
    owner = (struct f_owner_ex) {.type = F_OWNER_PGRP, .pid = getpgrp()};
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        owner.pid = getpgrp();
        forget();
        _exit(fcntl(p[0], F_SETOWN_EX, &owner) != 0 || fcntl(p[0], F_GETOWN) != -getpgrp() ||
                write(p[1], "b", 1) != 1 || count != 1);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "SIGIO to a process group");
    CHECK(fcntl(p[0], F_GETOWN) == 0, "an owner that has ended is none");
    forget();
    CHECK(write(p[1], "c", 1) == 1 && count == 0, "nor signalled");
    close(p[0]);
    close(p[1]);

    // With no handler it ends the process, unlike SIGURG.
    pid = fork();
    if (pid == 0) {
        signal(SIGIO, SIG_DFL);
        raise(SIGURG);
        raise(SIGIO);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGIO, "SIGIO by default");

    // A user names a root process: the ids at that moment decide.
    if (geteuid() != 0 || pipe(p) < 0)
        return;
    pid_t root = getpid();
    forget();
    pid = fork();
    if (pid == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0)
            _exit(9);
        _exit(fcntl(p[0], F_SETOWN, root) != 0 || fcntl(p[0], F_SETFL, O_ASYNC) != 0 || write(p[1], "d", 1) != 1);
    }
    waitpid(pid, &status, 0);
    CHECK(status == 0 && write(p[1], "e", 1) == 1, "a user makes root the owner");
    usleep(50000);
    CHECK(count == 0, "a user signals root through a descriptor");
    CHECK(fcntl(p[0], F_SETOWN, root) == 0 && write(p[1], "f", 1) == 1 && count == 1, "root itself may");
    close(p[0]);
    close(p[1]);
}

static void sockets(void) {
    int s[2], real = SIGRTMIN + 3;
    static char data[65536];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, s) < 0)
        return;
    CHECK(async_on(s[0]) && fcntl(s[0], F_SETSIG, real) == 0, "O_ASYNC on a socket");
    forget();
    CHECK(write(s[1], "a", 1) == 1 && count == 1 && last_code == CODE_IN && last_fd == s[0], "data on a socket");
    forget();
    CHECK(write(s[0], "b", 1) == 1 && read(s[1], data, 1) == 1 && count == 0, "room nobody was without");
    while (write(s[0], data, sizeof(data)) > 0)
        ;
    forget();
    while (read(s[1], data, sizeof(data)) > 0)
        ;
    CHECK(codes & 1 << CODE_OUT, "room again");
    forget();
    close(s[1]);
    CHECK(codes & 1 << CODE_HUP, "the other end closed");
    close(s[0]);

    struct sockaddr_in name = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(name);
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(listener, (struct sockaddr *) &name, len) == 0 && listen(listener, 5) == 0 &&
            getsockname(listener, (struct sockaddr *) &name, &len) == 0, "a listener");
    CHECK(async_on(listener), "O_ASYNC on a listener");
    forget();
    CHECK(connect(client, (struct sockaddr *) &name, len) == 0 && comes(), "SIGIO for a connection");
    int served = accept(listener, NULL, NULL);
    CHECK(served >= 0 && !(fcntl(served, F_GETFL) & O_ASYNC), "a connection starts without it");

    // SIGURG asks for an owner only. The descriptor's own way of naming one.
    handle(SIGURG);
    int me = getpid(), who = 0;
    CHECK(ioctl(served, 0x8902 /* SIOCSPGRP */, &me) == 0 && ioctl(served, 0x8904 /* SIOCGPGRP */, &who) == 0 &&
            who == me && fcntl(served, F_GETOWN) == me, "SIOCSPGRP");
    forget();
    CHECK(send(client, "x", 1, 0) == 1, "plain data");
    usleep(20000);
    CHECK(count == 0, "plain data is not urgent");
    CHECK(send(client, "!", 1, MSG_OOB) == 1 && comes(), "SIGURG");
    CHECK(recv(served, data, 1, MSG_OOB) == 1 && data[0] == '!', "the urgent byte");
    close(served);
    close(client);
    close(listener);
}

static void other_files(void) {
    // Those that cannot tell: ignored by F_SETFL, refused by FIOASYNC.
    int fd = eventfd(0, 0), on = 1;
    CHECK(fcntl(fd, F_SETFL, O_ASYNC) == 0 && !(fcntl(fd, F_GETFL) & O_ASYNC), "O_ASYNC on an eventfd");
    FAILS(ioctl(fd, FIOASYNC, &on), ENOTTY, "FIOASYNC on an eventfd");
    close(fd);

    char dir[] = "/tmp/edges-signals-XXXXXX", path[64];
    if (mkdtemp(dir) == NULL)
        return;
    snprintf(path, sizeof(path), "%s/file", dir);
    int watch = inotify_init1(IN_NONBLOCK);
    CHECK(inotify_add_watch(watch, dir, IN_CREATE) > 0 && async_on(watch), "O_ASYNC on inotify");
    forget();
    close(open(path, O_CREAT | O_RDWR, 0600));
    CHECK(count == 1, "SIGIO from inotify");
    close(watch);
    unlink(path);
    rmdir(dir);

    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0)
        return; // the test root may have no ptys
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    if (slave >= 0) {
        CHECK(async_on(slave), "O_ASYNC on a terminal");
        forget();
        CHECK(write(master, "half", 4) == 4, "part of a line");
        usleep(20000);
        CHECK(count == 0, "no SIGIO for part of a line");
        CHECK(write(master, "\n", 1) == 1 && comes(), "SIGIO for a line");
        close(slave);
    }
    close(master);
}

static void directories(void) {
    char dir[] = "/tmp/edges-notify-XXXXXX", one[64], two[64];
    if (mkdtemp(dir) == NULL)
        return;
    snprintf(one, sizeof(one), "%s/one", dir);
    snprintf(two, sizeof(two), "%s/two", dir);
    int real = SIGRTMIN + 3, fd = open(dir, O_RDONLY | O_DIRECTORY);
    int file = open(one, O_CREAT | O_RDWR, 0600);
    FAILS(fcntl(file, F_NOTIFY, DN_MODIFY), ENOTDIR, "F_NOTIFY on a file");
    CHECK(fcntl(fd, F_SETSIG, real) == 0 && fcntl(fd, F_NOTIFY, DN_MODIFY) == 0 && fcntl(fd, F_GETOWN) == getpid(),
            "F_NOTIFY");
    forget();
    CHECK(write(file, "a", 1) == 1 && count == 1 && last_fd == fd && last_code == CODE_MSG, "a file changed");
    CHECK(write(file, "b", 1) == 1 && count == 1, "told once");
    CHECK(fcntl(fd, F_NOTIFY, DN_RENAME | DN_ATTRIB | DN_MULTISHOT) == 0, "F_NOTIFY that stays");
    forget();
    CHECK(rename(one, two) == 0 && count == 1, "a name changed");
    CHECK(chmod(two, 0640) == 0 && count == 2, "a mode changed");
    CHECK(write(file, "c", 1) == 1 && count == 2, "what was not asked for");
    CHECK(fcntl(fd, F_NOTIFY, DN_CREATE | DN_DELETE | DN_MULTISHOT) == 0, "F_NOTIFY for more");
    forget();
    close(open(one, O_CREAT | O_RDWR, 0600));
    CHECK(count == 1, "a file made");
    CHECK(unlink(one) == 0 && count >= 2, "a file removed");
    int copy = dup(fd);
    close(copy); // any close by the program ends it
    forget();
    close(open(one, O_CREAT | O_RDWR, 0600));
    CHECK(count == 0, "nothing after a close");
    CHECK(fcntl(fd, F_NOTIFY, DN_CREATE | DN_MULTISHOT) == 0 && fcntl(fd, F_NOTIFY, 0) == 0, "F_NOTIFY off");
    unlink(one);
    close(open(one, O_CREAT | O_RDWR, 0600));
    CHECK(count == 0, "nothing once off");
    close(file);
    close(fd);
    unlink(one);
    unlink(two);
    rmdir(dir);
}

static volatile int thread_ran, thread_value;
static void in_thread(union sigval value) {
    thread_value = value.sival_int;
    __atomic_store_n(&thread_ran, 1, __ATOMIC_SEQ_CST);
}

static void queues(void) {
    char name[64];
    snprintf(name, sizeof(name), "/edges-signals-%d", (int) getpid());
    struct mq_attr attr = {.mq_maxmsg = 4, .mq_msgsize = 16};
    mqd_t queue = mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, &attr);
    if (queue < 0) {
        CHECK(errno == ENOSYS, "a message queue");
        return;
    }
    mq_unlink(name);
    char message[16];
    for (int round = 0; round < 3; round++) {
        struct sigevent event = {.sigev_notify = SIGEV_THREAD, .sigev_value.sival_int = 40 + round,
            .sigev_notify_function = in_thread};
        thread_ran = 0;
        CHECK(mq_notify(queue, &event) == 0, "a notification that starts a thread");
        FAILS(mq_notify(queue, &event), EBUSY, "a second one");
        CHECK(mq_send(queue, "hi", 2, 0) == 0, "a message");
        for (int i = 0; i < 2000 && !__atomic_load_n(&thread_ran, __ATOMIC_SEQ_CST); i++)
            usleep(1000);
        CHECK(thread_ran && thread_value == 40 + round, "the thread started for it");
        CHECK(mq_receive(queue, message, sizeof(message), NULL) == 2, "the message");
    }

    // What the C libraries build it from: 32 bytes that come back on a
    // netlink socket, with what happened in the last.
    char cookie[32], back[64];
    memset(cookie, 7, sizeof(cookie));
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0, "a netlink socket");
    struct sigevent raw = {.sigev_notify = SIGEV_THREAD, .sigev_signo = fd, .sigev_value.sival_ptr = cookie};
    CHECK(syscall(SYS_mq_notify, queue, &raw) == 0, "mq_notify with a netlink socket");
    CHECK(recv(fd, back, sizeof(back), MSG_DONTWAIT) == -1 && errno == EAGAIN, "nothing yet");
    CHECK(mq_send(queue, "hi", 2, 0) == 0 && recv(fd, back, sizeof(back), MSG_DONTWAIT) == 32 &&
            back[0] == 7 && back[31] == 1, "the bytes for a message");
    mq_receive(queue, message, sizeof(message), NULL);
    CHECK(syscall(SYS_mq_notify, queue, &raw) == 0 && syscall(SYS_mq_notify, queue, NULL) == 0 &&
            recv(fd, back, sizeof(back), MSG_DONTWAIT) == 32 && back[31] == 2, "the bytes for its end");
    CHECK(syscall(SYS_mq_notify, queue, &raw) == 0, "mq_notify once more");
    int copy = dup(queue);
    close(copy);
    CHECK(recv(fd, back, sizeof(back), MSG_DONTWAIT) == 32 && back[31] == 2, "the bytes for a close");
    raw.sigev_value.sival_ptr = (void *) 8;
    FAILS(syscall(SYS_mq_notify, queue, &raw), EFAULT, "mq_notify with a bad cookie");
    raw.sigev_value.sival_ptr = cookie;
    raw.sigev_signo = 1000;
    FAILS(syscall(SYS_mq_notify, queue, &raw), EBADF, "mq_notify with no socket");
    raw.sigev_signo = queue;
    FAILS(syscall(SYS_mq_notify, queue, &raw), ENOTSOCK, "mq_notify with another file");
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
        raw.sigev_signo = pair[0];
        FAILS(syscall(SYS_mq_notify, queue, &raw), EINVAL, "mq_notify with another socket");
        close(pair[0]);
        close(pair[1]);
    }
    close(fd);
    mq_close(queue);
}

int main(void) {
    alarm(120);
    pipes();
    owners();
    sockets();
    other_files();
    directories();
    queues();
    if (failures == 0)
        printf("edges_signals: ok\n");
    return failures != 0;
}
