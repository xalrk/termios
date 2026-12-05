// A thread waits in F_SETLKW while another thread closes the descriptor.
// When the holder releases the lock, the waiter must not keep it: no
// descriptor of the process names the file any more, so no later close or
// exit would remove it, and other processes would wait on it for as long as
// anything held the file open. Linux takes the lock back and the waiter gets
// EBADF. Also: F_GETLK names the process that holds a lock, not the thread
// that took it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static char path[64];

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static int lk(int fd, int cmd, short type) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 1;
    return fcntl(fd, cmd, &fl);
}

struct waiter {
    int fd;
    int result;
    int err;
};

static void *wait_thread(void *arg) {
    struct waiter *w = arg;
    errno = 0;
    w->result = lk(w->fd, F_SETLKW, F_WRLCK);
    w->err = errno;
    return NULL;
}

// In a new process: whether the byte can be locked at once.
static int other_process_locks(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(path, O_RDWR);
        _exit(fd >= 0 && lk(fd, F_SETLK, F_WRLCK) == 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void *lock_thread(void *arg) {
    int *fds = arg;
    fds[1] = lk(fds[0], F_SETLK, F_WRLCK);
    return NULL;
}

// A thread other than the leader takes the lock; another process asks who
// holds it.
static void getlk_pid(void) {
    int fds[2] = {open(path, O_RDWR), -1};
    pthread_t t;
    pthread_create(&t, NULL, lock_thread, fds);
    pthread_join(t, NULL);
    check(fds[1] == 0, "a second thread takes a lock");
    int p[2];
    if (pipe(p) != 0)
        exit(1);
    pid_t pid = fork();
    if (pid == 0) {
        int cfd = open(path, O_RDWR);
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_len = 1;
        int got[2] = {fcntl(cfd, F_GETLK, &fl) == 0 && fl.l_type == F_WRLCK, (int) fl.l_pid};
        _exit(write(p[1], got, sizeof(got)) == sizeof(got) ? 0 : 1);
    }
    int got[2] = {0, 0};
    if (read(p[0], got, sizeof(got)) != sizeof(got))
        got[0] = 0;
    waitpid(pid, NULL, 0);
    char what[160];
    snprintf(what, sizeof(what), "F_GETLK in another process gives the holder's process id (got %d, want %d)",
        got[1], (int) getpid());
    check(got[0] && got[1] == getpid(), what);
    close(p[0]);
    close(p[1]);
    close(fds[0]);
}

int main(void) {
    snprintf(path, sizeof(path), "/tmp/regress_lock_close.%d", (int) getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        return 1;
    }
    close(fd);

    int ready[2], release[2];
    if (pipe(ready) != 0 || pipe(release) != 0)
        return 1;
    pid_t holder = fork();
    if (holder == 0) {
        int hfd = open(path, O_RDWR);
        char c = lk(hfd, F_SETLK, F_WRLCK) == 0;
        if (write(ready[1], &c, 1) != 1 || read(release[0], &c, 1) != 1)
            _exit(1);
        lk(hfd, F_SETLK, F_UNLCK);
        _exit(0);
    }
    char c = 0;
    check(read(ready[0], &c, 1) == 1 && c == 1, "another process holds the lock");

    struct waiter w = {.fd = open(path, O_RDWR)};
    pthread_t t;
    pthread_create(&t, NULL, wait_thread, &w);
    sleep_ms(200);
    check(close(w.fd) == 0, "a second thread closes the descriptor during the wait");
    sleep_ms(100);
    if (write(release[1], &c, 1) != 1)
        return 1;
    alarm(10);
    pthread_join(t, NULL);
    alarm(0);
    char what[160];
    snprintf(what, sizeof(what), "the waiter gets EBADF once the holder releases (got %d, %s)",
        w.result, w.result == 0 ? "ok" : strerror(w.err));
    check(w.result == -1 && w.err == EBADF, what);
    waitpid(holder, NULL, 0);
    check(other_process_locks(), "no lock is left: another process takes it at once");
    getlk_pid();

    unlink(path);
    printf("lock-close: %d failure(s)\n", failures);
    return failures != 0;
}
