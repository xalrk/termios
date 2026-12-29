// What random sequences of calls showed to differ from Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <termios.h>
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
    int fresh = polled(tcp, POLLWRNORM | POLLWRBAND), all = polled(tcp, 0x7fff);
    CHECK(fresh == (POLLWRNORM | POLLHUP), "POLLWRNORM of a new TCP socket");
    if (fresh != (POLLWRNORM | POLLHUP))
        printf("FAIL it has %#x, and %#x of all\n", fresh, all);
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

// A Unix socket bound where none can be made is refused: this ended the kernel.
static int bound(const char *name) {
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    snprintf(at.sun_path, sizeof(at.sun_path), "%s", name);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    int err = bind(fd, (struct sockaddr *) &at, offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1) < 0 ? errno : 0;
    close(fd);
    return err;
}
static void bound_sockets(void) {
    int err = bound("/proc/edges-fuzz");
    CHECK((errno = err) == ENOENT, "bind in /proc");
    err = bound("/proc/self/edges-fuzz");
    CHECK((errno = err) == ENOENT, "bind in /proc/self");
    err = bound("/dev/pts/edges-fuzz");
    CHECK((errno = err) == (geteuid() == 0 ? EPERM : EACCES), "bind in /dev/pts");

    char folder[] = "/tmp/edges-fuzz-XXXXXX", old[64], new[64], news[512];
    CHECK(mkdtemp(folder) != NULL, "mkdtemp");
    snprintf(old, sizeof(old), "%s/old", folder);
    snprintf(new, sizeof(new), "%s/new", folder);
    int watch = inotify_init1(IN_NONBLOCK);
    CHECK(inotify_add_watch(watch, folder, IN_CREATE) >= 0, "watch a folder");
    CHECK(bound(old) == 0 && read(watch, news, sizeof(news)) > 0, "inotify hears of a bind");
    close(watch);
    unlink(old);
    // Only where it is allowed: not for the user of a Linux host.
    if (mount("tmpfs", folder, "tmpfs", 0, NULL) == 0) {
        CHECK(bound(old) == 0, "bind on a tmpfs");
        CHECK(mount(NULL, folder, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0, "make it read-only");
        err = bound(new);
        CHECK((errno = err) == EROFS, "bind on a read-only mount");
        err = bound(old);
        CHECK((errno = err) == EADDRINUSE, "bind to a name in use on a read-only mount");
        CHECK(umount(folder) == 0, "umount");
    }
    rmdir(folder);
}

// How a child ended, which is killed after ten seconds: -1.
static int status_in_time(pid_t pid) {
    int status;
    for (int i = 0; i < 1000; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid)
            return status;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}

// Older versions of Linux take any low byte as the signal for the end of a
// child, newer ones refuse what is no signal. One that is taken is not sent:
// this ended the kernel.
static void strange_exit_signal(void) {
    int status = 0;
    pid_t pid = syscall(SYS_clone, 180UL, 0UL, 0UL, 0UL, 0UL);
    if (pid == 0)
        _exit(7);
    if (pid < 0) {
        CHECK(errno == EINVAL, "clone with an exit signal of 180");
        return;
    }
    CHECK(waitpid(pid, &status, 0) == -1 && errno == ECHILD, "wait for it as for a child of fork");
    CHECK(waitpid(pid, &status, __WCLONE) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7, "wait for it with __WCLONE");
}

// What one mapping of a shared file may do is no matter of another: a store
// here never came to an end.
static void shared_store(int neighbour) {
    char name[] = "/tmp/edges-fuzz-XXXXXX";
    int fd = mkstemp(name), size = 4096;
    CHECK(fd >= 0 && unlink(name) == 0 && ftruncate(fd, 2 * size) == 0, "a file of two pages");
    pid_t pid = fork();
    if (pid == 0) {
        char *at = mmap(NULL, 2 * size, neighbour ? PROT_READ | PROT_WRITE : PROT_WRITE, MAP_SHARED, fd, 0);
        if (at == MAP_FAILED)
            _exit(1);
        if (neighbour) {
            if (mprotect(at + size, size, PROT_NONE) < 0 || mprotect(at + size, size, PROT_READ) < 0)
                _exit(2);
        } else {
            pid_t other = fork();
            if (other == 0)
                _exit(mprotect(at, size, PROT_READ) < 0);
            int status;
            if (waitpid(other, &status, 0) != other || status != 0)
                _exit(3);
        }
        *(volatile char *) at = 'x';
        _exit(0);
    }
    int status = status_in_time(pid);
    char byte = 0;
    CHECK(status == 0 && pread(fd, &byte, 1, 0) == 1 && byte == 'x', neighbour ?
        "a store beside a page made read-only" : "a store after mprotect in a child");
    close(fd);
}

// A terminal that any thread of a session's leader opens is the session's.
static void *open_slave(void *name) {
    return (void *) (intptr_t) open(name, O_RDWR);
}
static void terminal_of_a_thread(void) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGHUP, SIG_IGN);
        setsid();
        int master = posix_openpt(O_RDWR | O_NOCTTY);
        char *name = master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ? NULL : ptsname(master);
        pthread_t thread;
        void *slave;
        if (name == NULL || pthread_create(&thread, NULL, open_slave, name) != 0)
            _exit(1);
        pthread_join(thread, &slave);
        if ((intptr_t) slave < 0)
            _exit(2);
        if (tcgetsid((intptr_t) slave) != getpid())
            _exit(3);
        _exit(open("/dev/tty", O_RDWR | O_NOCTTY) < 0 ? 4 : 0);
    }
    CHECK(status_in_time(pid) == 0, "the terminal that a second thread opened");
}

// A child that takes away all access to a shared segment and gives back reading
// changes its own view of it. Written by a call, a page that the host could not
// write any more ended the kernel.
static void store_in_a_segment(void) {
    int id = shmget(IPC_PRIVATE, 4096, 0600), two[2];
    char *seen = shmat(id, NULL, 0);
    CHECK(id >= 0 && seen != (void *) -1 && pipe(two) == 0, "shmget, shmat, and pipe");
    shmctl(id, IPC_RMID, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (mprotect(seen, 4096, PROT_NONE) < 0 || mprotect(seen, 4096, PROT_READ) < 0)
            _exit(1);
        _exit(seen[0] != 0);
    }
    CHECK(status_in_time(pid) == 0, "mprotect of a segment in a child");
    CHECK(write(two[1], "xy", 2) == 2 && read(two[0], seen, 2) == 2 && seen[1] == 'y', "a read into the segment after that");
    seen[2] = 'z';
    CHECK(seen[2] == 'z', "a store in the segment after that");
    close(two[0]), close(two[1]);
    shmdt(seen);
}

// Pages a forked child does not get (MADV_DONTFORK) next to pages it shares,
// all without access: emptied together, the kernel wrote to one the host had
// closed, and what it closed for this process was closed for the child too.
static void emptied_without_access(void) {
    enum { COUNT = 8, SIZE = COUNT * 4096 };
    char *at = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int first = 0; first < 2; first++) {
        CHECK(mprotect(at, SIZE, PROT_READ | PROT_WRITE) == 0, "access for all pages");
        memset(at, 'a', SIZE);
        CHECK(madvise(at, SIZE, MADV_DOFORK) == 0, "MADV_DOFORK");
        CHECK(madvise(at + (first ? 0 : SIZE / 2), SIZE / 2, MADV_DONTFORK) == 0, "MADV_DONTFORK");
        int go[2];
        CHECK(pipe(go) == 0, "pipe");
        pid_t pid = fork();
        if (pid == 0) {
            char *mine = at + (first ? SIZE / 2 : 0), byte;
            close(go[1]);
            if (read(go[0], &byte, 1) != 1)
                _exit(1);
            for (int i = 0; i < SIZE / 2; i++)
                if (mine[i] != 'a')
                    _exit(2);
            _exit(0);
        }
        CHECK(mprotect(at, SIZE, PROT_NONE) == 0, "no access for any page");
        CHECK(madvise(at, SIZE, MADV_DONTNEED) == 0, "MADV_DONTNEED without access");
        CHECK(write(go[1], "x", 1) == 1, "tell the child");
        CHECK(status_in_time(pid) == 0, "the child's pages stay as they were");
        CHECK(mprotect(at, SIZE, PROT_READ) == 0, "reading again");
        int left = 0;
        for (int i = 0; i < SIZE; i++)
            left += at[i] != 0;
        CHECK(left == 0, "all pages are empty");
        close(go[0]), close(go[1]);
    }
    munmap(at, SIZE);
}

// A thread's open files after those of its process: the kernel took one entry
// to be in two directories, and ended.
static void files_of_a_thread(void) {
    char name[80], to[80];
    struct stat st;
    for (int i = 0; i < 2; i++) {
        CHECK(lstat("/proc/self/fd/0", &st) == 0 && S_ISLNK(st.st_mode), "/proc/self/fd/0");
        CHECK(lstat("/proc/self/fdinfo/0", &st) == 0 && S_ISREG(st.st_mode), "/proc/self/fdinfo/0");
        snprintf(name, sizeof(name), "/proc/self/task/%d/fd/0", getpid());
        CHECK(lstat(name, &st) == 0 && S_ISLNK(st.st_mode) && readlink(name, to, sizeof(to)) > 0, "a thread's fd/0");
        snprintf(name, sizeof(name), "/proc/self/task/%d/fdinfo/0", getpid());
        CHECK(lstat(name, &st) == 0 && S_ISREG(st.st_mode), "a thread's fdinfo/0");
    }
}

// Terabytes of a file, or locked: refused or not, that takes no more memory
// than there is.
static void huge_mappings(void) {
    size_t size = (size_t) 8 << 40;
    FILE *file = tmpfile();
    CHECK(file != NULL, "tmpfile");
    for (int i = 0; i < 4; i++) {
        char *at = i < 2 ? mmap(NULL, size, PROT_NONE, i == 0 ? MAP_SHARED : MAP_PRIVATE, fileno(file), 0) :
            mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | (i == 2 ? MAP_NORESERVE : 0), -1, 0);
        if (at == MAP_FAILED) {
            CHECK(errno == ENOMEM, "a huge mapping");
            continue;
        }
        CHECK(madvise(at, size, MADV_DONTFORK) == 0 || errno == ENOMEM, "MADV_DONTFORK of a huge mapping");
        CHECK(munmap(at, size) == 0, "munmap of a huge mapping");
    }
    fclose(file);
}

// A sendfile of two gigabytes that a terminal swallows ends with its process.
static void endless_sendfile(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int master = open("/dev/ptmx", O_RDWR | O_NOCTTY), zero = open("/dev/zero", O_RDONLY);
        for (;;)
            if (sendfile(master, zero, NULL, 0x7ffff000) < 0)
                pause();
    }
    usleep(200000);
    kill(pid, SIGKILL);
    int status = status_in_time(pid);
    CHECK(status != -1 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "SIGKILL during a long sendfile");
}

// Several threads that read one open file of /proc shared the text it was
// being made in without a lock.
static void *read_from_start(void *fd) {
    char text[1000];
    for (int i = 0; i < 300; i++) {
        lseek((int) (intptr_t) fd, 0, SEEK_SET);
        while (read((int) (intptr_t) fd, text, sizeof(text)) > 0)
            continue;
    }
    return NULL;
}
static void one_file_of_proc(void) {
    pthread_t threads[4];
    int fd = open("/proc/self/smaps", O_RDONLY);
    CHECK(fd >= 0, "smaps");
    for (int i = 0; i < 4; i++)
        pthread_create(&threads[i], NULL, read_from_start, (void *) (intptr_t) fd);
    for (int i = 0; i < 4; i++)
        pthread_join(threads[i], NULL);
    close(fd);
    // One that tells of itself.
    char name[40], text[200] = "";
    int next = dup(0);
    close(next);
    snprintf(name, sizeof(name), "/proc/self/fdinfo/%d", next);
    dup2(0, next);
    fd = open(name, O_RDONLY);
    CHECK(fd >= 0 && dup2(fd, next) == next, "fdinfo");
    CHECK(read(next, text, sizeof(text) - 1) > 0 && strncmp(text, "pos:\t0\n", 7) == 0, "fdinfo of itself");
    CHECK(pread(next, text, sizeof(text) - 1, 0) > 0, "pread of the same");
    close(fd), close(next);
}

// A page of a large mapping that is read by a call for the first time while
// another thread takes the access to it.
static int taken_round;
static char *volatile taken_page;
static void *take_access(void *unused) {
    (void) unused;
    for (int round = 1; round <= 3000; round++) {
        while (__atomic_load_n(&taken_round, __ATOMIC_SEQ_CST) < round)
            continue;
        mprotect(taken_page, 4096, PROT_NONE);
        __atomic_store_n(&taken_round, -round, __ATOMIC_SEQ_CST);
    }
    return NULL;
}
static void access_taken_while_read(void) {
    size_t size = 512ul << 20;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    int fd = open("/dev/null", O_WRONLY), wrong = 0;
    CHECK(memory != MAP_FAILED && fd >= 0, "a large mapping");
    pthread_t thread;
    pthread_create(&thread, NULL, take_access, NULL);
    for (int round = 1; round <= 3000; round++) {
        taken_page = memory + round * 0x10000l;
        struct iovec *vector = (void *) (taken_page + 64);
        __atomic_store_n(&taken_round, round, __ATOMIC_SEQ_CST);
        // The call reads the vector itself, or finds that it may not.
        long result = syscall(SYS_writev, fd, vector, 4);
        wrong += result != 0 && !(result == -1 && errno == EFAULT);
        while (__atomic_load_n(&taken_round, __ATOMIC_SEQ_CST) != -round)
            continue;
    }
    pthread_join(thread, NULL);
    CHECK(wrong == 0, "reads of pages that lose their access");
    munmap(memory, size);
    close(fd);
}

// A gigabyte without the end of a line for a terminal, which drops it: a
// signal ends that.
static void on_alarm(int sig) {
    (void) sig;
}
static void endless_line(void) {
    size_t size = 1ul << 30;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(memory != MAP_FAILED && master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0, "a pty");
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    struct termios settings;
    CHECK(slave >= 0 && tcgetattr(slave, &settings) == 0, "the slave");
    settings.c_lflag &= ~(ECHO | ISIG);
    settings.c_cc[VEOF] = 4;
    tcsetattr(slave, TCSANOW, &settings);
    for (int kills = 0; kills < 2; kills++) {
        pid_t pid = fork();
        if (pid == 0) {
            struct sigaction action = {.sa_handler = on_alarm};
            sigaction(SIGALRM, &action, NULL);
            long written = write(master, memory, size);
            _exit(written > 0 || (written == -1 && errno == EINTR) ? 0 : 1);
        }
        usleep(300000);
        kill(pid, kills ? SIGKILL : SIGALRM);
        int status = status_in_time(pid);
        CHECK(kills ? status == SIGKILL || status == 0 : status == 0, kills ? "SIGKILL ends an endless line" : "a signal ends an endless line");
    }
    munmap(memory, size);
    close(slave), close(master);
}

// What a process has the kernel look at when it ends may lie past the end of a
// mapped file: that ended the kernel.
static void *wait_forever(void *unused) {
    (void) unused;
    for (;;)
        pause();
    return NULL;
}
static void ends_past_a_file(void) {
    char name[] = "past-XXXXXX";
    int fd = mkstemp(name);
    CHECK(fd >= 0 && write(fd, "short", 5) == 5, "a short file");
    for (int kind = 0; kind < 6; kind++) {
        pid_t pid = fork();
        if (pid == 0) {
            char *memory = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, kind & 1 ? MAP_SHARED : MAP_PRIVATE, fd, 0);
            pthread_t thread;
            if (memory == MAP_FAILED || (kind >= 2 && pthread_create(&thread, NULL, wait_forever, NULL) != 0))
                _exit(1);
            syscall(SYS_set_robust_list, memory + 0x8000, 24);
            syscall(SYS_set_tid_address, memory + 0x9000);
            if (kind >= 4)
                kill(getpid(), SIGKILL);
            _exit(0);
        }
        int status = status_in_time(pid);
        CHECK(status == (kind >= 4 ? SIGKILL : 0), "the end of a process with its lists past a file");
    }
    unlink(name);
    close(fd);
}

// A set of signals has eight bytes.
static void sizes_of_signal_sets(void) {
    static const size_t sizes[] = {0, 4, 7, 9, 16, 128, 0x7ffffff8};
    static unsigned long set[64], action[8];
    struct timespec now = {0};
    for (int i = 0; i < 7; i++) {
        size_t size = sizes[i];
        CHECK(syscall(SYS_rt_sigaction, SIGUSR1, NULL, action, size) == -1 && errno == EINVAL, "rt_sigaction with another size");
        CHECK(syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, set, size) == -1 && errno == EINVAL, "rt_sigprocmask with another size");
        CHECK(syscall(SYS_rt_sigtimedwait, set, NULL, &now, size) == -1 && errno == EINVAL, "rt_sigtimedwait with another size");
        CHECK(syscall(SYS_rt_sigsuspend, set, size) == -1 && errno == EINVAL, "rt_sigsuspend with another size");
        CHECK(syscall(SYS_ppoll, NULL, 0, &now, set, size) == -1 && errno == EINVAL, "ppoll with another size");
        memset(set, 0xff, sizeof(set));
        long result = syscall(SYS_rt_sigpending, set, size);
        CHECK(size > 8 ? result == -1 && errno == EINVAL : result == 0, "rt_sigpending with another size");
        for (size_t at = size > 8 ? 0 : size; at < sizeof(set); at++)
            if (((unsigned char *) set)[at] != 0xff) {
                CHECK(0, "rt_sigpending wrote more than asked for");
                break;
            }
        memset(set, 0, sizeof(set));
    }
    CHECK(syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, set, 8) == 0, "rt_sigprocmask");
}

// Lengths no buffer has.
static void huge_messages(void) {
    int two[2];
    static char text[8] = "";
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, two) == 0, "socketpair");
    struct iovec vector[2] = {{text, 2}, {text + 2, 1ul << 36}};
    struct msghdr message = {.msg_iov = vector, .msg_iovlen = 2};
    CHECK(recvmsg(two[0], &message, 0) == -1 && errno == EAGAIN, "a huge recvmsg from an empty socket");
    CHECK(write(two[1], "hello", 5) == 5, "write");
    CHECK(recvmsg(two[0], &message, 0) == 5 && memcmp(text, "hello", 5) == 0, "a huge recvmsg");
    message.msg_iovlen = 0;
    CHECK(recvmsg(two[0], &message, 0) >= -1, "recvmsg without a buffer");
    vector[1].iov_len = -1;
    message.msg_iovlen = 2;
    CHECK(recvmsg(two[0], &message, 0) == -1 && errno == EINVAL, "recvmsg of a negative length");
    close(two[0]), close(two[1]);
}

// A page a petabyte into a file: every page up to there was looked for.
static void mapped_far_out(void) {
    int fd = syscall(SYS_memfd_create, "far", 0);
    CHECK(fd >= 0, "memfd_create");
    if (pwrite(fd, "x", 1, (off_t) 1 << 50) != 1) {
        CHECK(errno == EFBIG || errno == ENOSPC || errno == ENOMEM, "a write a petabyte into a file");
        close(fd);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        char *at = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        _exit(at == MAP_FAILED ? errno != ENOMEM && errno != ENOSPC && errno != EFBIG : at[0] != 0);
    }
    CHECK(status_in_time(pid) == 0, "mmap of a file with a page far out");
    close(fd);
}

// New settings for a pty, made on its master while others poll both ends and
// write to them: this stopped the whole kernel.
static int pty_ends[2];
static volatile int pty_done;
static void *poll_ends(void *arg) {
    (void) arg;
    while (!pty_done) {
        struct pollfd both[2] = {{pty_ends[0], POLLIN | POLLOUT, 0}, {pty_ends[1], POLLIN | POLLPRI, 0}};
        poll(both, 2, 1);
    }
    return NULL;
}
static void *write_ends(void *arg) {
    char text[300];
    memset(text, 'a', sizeof(text));
    while (!pty_done) {
        (void) !write(pty_ends[(intptr_t) arg], text, sizeof(text));
        (void) !read(pty_ends[1 - (intptr_t) arg], text, sizeof(text));
        memset(text, 'a', sizeof(text));
    }
    return NULL;
}
static void settings_under_poll(void) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        pty_ends[0] = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        char *name = pty_ends[0] < 0 || grantpt(pty_ends[0]) < 0 || unlockpt(pty_ends[0]) < 0 ? NULL : ptsname(pty_ends[0]);
        if (name == NULL || (pty_ends[1] = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK)) < 0)
            _exit(1);
        pthread_t threads[5];
        for (int i = 0; i < 5; i++)
            if (pthread_create(&threads[i], NULL, i < 3 ? poll_ends : write_ends, (void *) (intptr_t) (i % 2)) != 0)
                _exit(2);
        struct termios how;
        for (int i = 0; i < 6000; i++) {
            if (tcgetattr(pty_ends[0], &how) < 0)
                _exit(3);
            how.c_lflag ^= ICANON;
            if (tcsetattr(pty_ends[0], TCSANOW, &how) < 0)
                _exit(4);
        }
        pty_done = 1;
        for (int i = 0; i < 5; i++)
            pthread_join(threads[i], NULL);
        _exit(0);
    }
    CHECK(status_in_time(pid) == 0, "settings of a pty that is polled");
}

int main(void) {
    bound_sockets();
    strange_exit_signal();
    shared_store(0);
    shared_store(1);
    terminal_of_a_thread();
    other_names();
    new_timers();
    full_fifo();
    ended_input();
    stopped_waits();
    attachments();
    store_in_a_segment();
    emptied_without_access();
    files_of_a_thread();
    huge_mappings();
    endless_sendfile();
    one_file_of_proc();
    mapped_far_out();
    access_taken_while_read();
    endless_line();
    sizes_of_signal_sets();
    ends_past_a_file();
    huge_messages();
    settings_under_poll();
    if (failures == 0)
        printf("edges_fuzz: ok\n");
    return failures != 0;
}
