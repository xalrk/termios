// What random sequences of calls showed to differ from Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)

// Neither has a time or a period before one is set, also where an earlier
// timer was in memory.
static void new_timers(void) {
    int clean = 1;
    for (int i = 0; i < 200; i++) {
        struct itimerspec value = {.it_interval = {1000 + i, 5}, .it_value = {1000, 7}}, got;
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
        memset(&got, 1, sizeof(got));
        if (fd < 0 || timerfd_gettime(fd, &got) < 0 || got.it_interval.tv_sec != 0 || got.it_interval.tv_nsec != 0 ||
                got.it_value.tv_sec != 0 || got.it_value.tv_nsec != 0)
            clean = 0;
        timerfd_settime(fd, 0, &value, NULL);
        close(fd);
        timer_t timer;
        struct sigevent none = {.sigev_notify = SIGEV_NONE};
        memset(&got, 1, sizeof(got));
        if (timer_create(CLOCK_MONOTONIC, &none, &timer) < 0) {
            clean = 0;
            continue;
        }
        if (timer_gettime(timer, &got) < 0 || got.it_interval.tv_sec != 0 || got.it_value.tv_sec != 0)
            clean = 0;
        timer_settime(timer, 0, &value, NULL);
        timer_delete(timer);
    }
    CHECK(clean, "a new timer has no time and no period");
}

// vmsplice with SPLICE_F_NONBLOCK puts into a named pipe what there is room
// for, though the descriptor itself would wait.
static void full_fifo(void) {
    char folder[] = "/tmp/edges-fuzz-XXXXXX", path[64];
    CHECK(mkdtemp(folder) != NULL, "mkdtemp");
    snprintf(path, sizeof(path), "%s/fifo", folder);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    int fd = open(path, O_RDWR | O_CLOEXEC);
    static char data[200000], back[200000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = i * 7 + i / 251;
    struct iovec iov[2] = {{data, 1000}, {data + 1000, sizeof(data) - 1000}};
    alarm(20);
    ssize_t put = vmsplice(fd, iov, 2, SPLICE_F_NONBLOCK);
    CHECK(put > 0 && put < (ssize_t) sizeof(data), "vmsplice of more than a named pipe holds");
    CHECK(vmsplice(fd, iov, 2, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN, "vmsplice into a full named pipe");
    ssize_t got = 0, n;
    while (got < put && (n = read(fd, back + got, put - got)) > 0)
        got += n;
    CHECK(got == put && !memcmp(back, data, got), "what vmsplice put into a named pipe");
    alarm(0);
    close(fd);
    unlink(path);
    rmdir(folder);
}

// From one pipe to another, a full output or one without a reader is told of
// even when the input is at its end.
static void ended_input(void) {
    int in[2], out[2];
    static char data[4096];
    CHECK(pipe(in) == 0 && pipe2(out, O_NONBLOCK) == 0, "two pipes");
    close(in[1]);
    signal(SIGPIPE, SIG_IGN);
    alarm(20);
    CHECK(splice(in[0], NULL, out[1], NULL, 100, 0) == 0, "splice from a pipe at its end");
    while (write(out[1], data, sizeof(data)) > 0)
        ;
    CHECK(splice(in[0], NULL, out[1], NULL, 100, 0) == -1 && errno == EAGAIN, "splice from a pipe at its end to a full one");
    CHECK(tee(in[0], out[1], 100, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN, "tee from a pipe at its end to a full one");
    int epoll = epoll_create1(0);
    CHECK(splice(epoll, NULL, out[1], NULL, 100, 0) == -1 && errno == EAGAIN, "splice from an epoll to a full pipe");
    close(out[0]);
    CHECK(splice(epoll, NULL, out[1], NULL, 100, 0) == -1 && errno == EPIPE, "splice from an epoll to a pipe without a reader");
    CHECK(splice(in[0], NULL, out[1], NULL, 100, 0) == -1 && errno == EPIPE, "splice from a pipe at its end to one without a reader");
    alarm(0);
    close(in[0]);
    close(out[1]);

    CHECK(pipe2(out, O_NONBLOCK | O_DIRECT) == 0 && !(fcntl(out[0], F_GETFL) & O_DIRECT) &&
        (fcntl(out[1], F_GETFL) & O_DIRECT), "O_DIRECT is of the writing end");
    struct epoll_event event = {.events = EPOLLOUT | EPOLLET};
    CHECK(epoll_ctl(epoll, EPOLL_CTL_ADD, out[1], &event) == 0 && epoll_wait(epoll, &event, 1, 0) == 1 &&
        epoll_wait(epoll, &event, 1, 0) == 0, "an edge of a pipe");
    CHECK(fcntl(out[0], F_SETPIPE_SZ, 4096) == 4096 && epoll_wait(epoll, &event, 1, 0) == 1, "an edge from a pipe's new size");
    close(epoll);
    close(out[0]);
    close(out[1]);
}

// A stop and a SIGCONT without a handler do not end sigsuspend or msgrcv.
static volatile sig_atomic_t handled;
static void on_usr1(int sig) {
    handled = sig;
}
static void stopped_waits(void) {
    for (int way = 0; way < 2; way++) {
        const char *name = way ? "msgrcv over a stop" : "sigsuspend over a stop";
        int queue = msgget(IPC_PRIVATE, 0600), status;
        CHECK(queue >= 0, "msgget");
        pid_t pid = fork();
        if (pid == 0) {
            struct sigaction action = {.sa_handler = on_usr1};
            sigaction(SIGUSR1, &action, NULL);
            alarm(20);
            sigset_t none;
            sigemptyset(&none);
            struct { long type; char data[8]; } message;
            int res = way ? (int) msgrcv(queue, &message, 8, 0, 0) : sigsuspend(&none);
            _exit(res == -1 && errno == EINTR && handled == SIGUSR1 ? 0 : 1);
        }
        usleep(100000);
        kill(pid, SIGSTOP);
        CHECK(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status), name);
        kill(pid, SIGCONT);
        usleep(100000);
        kill(pid, SIGUSR1);
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, name);
        msgctl(queue, IPC_RMID, NULL);
    }
}

// An attachment ends with the last of its pages, and shmdt takes away those of
// one attachment only.
static int attached(int id) {
    struct shmid_ds ds;
    return shmctl(id, IPC_STAT, &ds) == 0 ? (int) ds.shm_nattch : -1;
}
static void attachments(void) {
    int one = shmget(IPC_PRIVATE, 4096, 0600), five = shmget(IPC_PRIVATE, 5 * 4096, 0600);
    char *room = mmap(NULL, 16 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(one >= 0 && five >= 0 && room != MAP_FAILED, "shmget and mmap");
    CHECK(shmat(one, room + 2 * 4096, SHM_REMAP) == room + 2 * 4096 && attached(one) == 1, "shmat");
    CHECK(shmat(five, room, SHM_REMAP) == room && attached(five) == 1, "shmat over an attachment");
    CHECK(attached(one) == 0, "an attachment that another took the place of");
    CHECK(shmdt(room + 2 * 4096) == -1 && errno == EINVAL, "shmdt of an attachment that is gone");
    CHECK(shmat(five, room + 3 * 4096, SHM_REMAP) == room + 3 * 4096 && attached(five) == 2, "the segment a second time");
    CHECK(shmdt(room) == 0 && attached(five) == 1, "shmdt of the first");
    room[4 * 4096] = 'x';
    CHECK(room[4 * 4096] == 'x' && munmap(room + 3 * 4096, 5 * 4096) == 0 && attached(five) == 0, "munmap of the second");
    CHECK(semctl(0x7ffffff, 0, SETVAL, -1) == -1 && errno == ERANGE, "SETVAL of a negative value");
    shmctl(one, IPC_RMID, NULL);
    shmctl(five, IPC_RMID, NULL);
    munmap(room, 16 * 4096);
}

// POLLRDNORM and POLLWRNORM are other names of POLLIN and POLLOUT, for all but
// eventfds; a socket other than TCP's has POLLWRBAND too.
static int polled(int fd, int events) {
    struct pollfd one = {fd, events};
    return poll(&one, 1, 0) == 1 ? one.revents : 0;
}
static void other_names(void) {
    int p[2], sv[2], number = eventfd(1, 0), ep = epoll_create1(0);
    CHECK(pipe(p) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "pipe and socketpair");
    CHECK(polled(p[0], POLLRDNORM) == 0, "POLLRDNORM of an empty pipe");
    CHECK(polled(p[1], POLLWRNORM | POLLWRBAND) == POLLWRNORM, "POLLWRNORM of a pipe");
    CHECK(polled(sv[0], POLLRDNORM | POLLWRNORM | POLLWRBAND) == (POLLWRNORM | POLLWRBAND), "POLLWRNORM and POLLWRBAND of a socket");
    CHECK(polled(number, POLLRDNORM | POLLWRNORM) == 0, "POLLRDNORM of an eventfd");
    int tcp = socket(AF_INET, SOCK_STREAM, 0), udp = socket(AF_INET, SOCK_DGRAM, 0), file = open("/proc/self/exe", O_RDONLY);
    CHECK(polled(tcp, POLLWRNORM | POLLWRBAND) == (POLLWRNORM | POLLHUP), "POLLWRNORM of a new TCP socket");
    CHECK(polled(udp, POLLWRNORM | POLLWRBAND) == (POLLWRNORM | POLLWRBAND), "POLLWRNORM and POLLWRBAND of UDP");
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, file, NULL) == -1 && errno == EPERM, "EPOLL_CTL_DEL of a file");
    CHECK(epoll_ctl(tcp, EPOLL_CTL_ADD, file, NULL) == -1 && errno == EFAULT, "epoll_ctl without an event");
    close(tcp), close(udp), close(file);
    struct epoll_event event = {.events = EPOLLRDNORM | EPOLLET};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &event) == 0 && epoll_wait(ep, &event, 1, 0) == 0, "EPOLLRDNORM of an empty pipe");
    CHECK(write(p[1], "x", 1) == 1 && write(sv[1], "x", 1) == 1, "write");
    CHECK(epoll_wait(ep, &event, 1, 1000) == 1 && event.events == EPOLLRDNORM, "EPOLLRDNORM of a pipe");
    CHECK(epoll_wait(ep, &event, 1, 0) == 0, "EPOLLRDNORM with EPOLLET comes once");
    CHECK(polled(p[0], POLLIN | POLLRDNORM | POLLRDBAND) == (POLLIN | POLLRDNORM), "POLLIN and POLLRDNORM");
    CHECK(polled(p[0], POLLIN) == POLLIN, "POLLIN alone");
    CHECK(polled(sv[0], POLLRDNORM) == POLLRDNORM, "POLLRDNORM of a socket");
    event.events = EPOLLIN | EPOLLOUT | EPOLLET;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, number, &event) == 0 && epoll_wait(ep, &event, 1, 0) == 1 &&
          event.events == (EPOLLIN | EPOLLOUT), "an eventfd with EPOLLET");
    CHECK(epoll_wait(ep, &event, 1, 0) == 0, "an eventfd with EPOLLET, again");
    CHECK(eventfd_write(number, 1) == 0 && epoll_wait(ep, &event, 1, 0) == 1 && event.events == (EPOLLIN | EPOLLOUT),
          "all that an eventfd is ready for after a write");
    struct pollfd two[2] = {{p[0], POLLRDNORM}, {p[0], POLLIN}};
    CHECK(poll(two, 2, 0) == 2 && two[0].revents == POLLRDNORM && two[1].revents == POLLIN, "one pipe polled for either");
    close(p[0]), close(p[1]), close(sv[0]), close(sv[1]), close(number), close(ep);
}

int main(void) {
    other_names();
    new_timers();
    full_fifo();
    ended_input();
    stopped_waits();
    attachments();
    if (failures == 0)
        printf("edges_fuzz: ok\n");
    return failures != 0;
}
