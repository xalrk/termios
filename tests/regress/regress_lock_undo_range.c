// A thread waits in F_SETLKW for a SEEK_END or SEEK_CUR range while another
// thread closes the descriptor and then moves what the range is counted from
// (appends to the file, or seeks a dup of the descriptor). When the holder
// lets go, the waiter gets EBADF and the lock it was granted must go too.
// iSH worked the range out again for the undo, from the new size or offset,
// and unlocked other bytes: the granted lock stayed, owned by no descriptor.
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

static int lk(int fd, int cmd, short type, short whence, off_t start) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = whence;
    fl.l_start = start;
    fl.l_len = 1;
    return fcntl(fd, cmd, &fl);
}

// In a new process: whether byte 10 can be locked at once.
static int other_process_locks(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(path, O_RDWR);
        _exit(fd >= 0 && lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 10) == 0 ? 0 : 1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct waiter {
    int fd;
    short whence;
    int result;
    int err;
};

static void *wait_thread(void *arg) {
    struct waiter *w = arg;
    errno = 0;
    w->result = lk(w->fd, F_SETLKW, F_WRLCK, w->whence, 0);
    w->err = errno;
    return NULL;
}

static void run(short whence, const char *name) {
    // Ten bytes: SEEK_END and an offset of 10 both name byte 10.
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, "0123456789", 10) != 10)
        exit(1);
    close(fd);

    int ready[2], release[2];
    if (pipe(ready) != 0 || pipe(release) != 0)
        exit(1);
    pid_t holder = fork();
    if (holder == 0) {
        int hfd = open(path, O_RDWR);
        char c = lk(hfd, F_SETLK, F_WRLCK, SEEK_SET, 10) == 0;
        if (write(ready[1], &c, 1) != 1 || read(release[0], &c, 1) != 1)
            _exit(1);
        lk(hfd, F_SETLK, F_UNLCK, SEEK_SET, 10);
        _exit(0);
    }
    char c = 0;
    char what[200];
    snprintf(what, sizeof(what), "%s: another process holds byte 10", name);
    check(read(ready[0], &c, 1) == 1 && c == 1, what);

    struct waiter w = {.fd = open(path, O_RDWR), .whence = whence};
    lseek(w.fd, 10, SEEK_SET);
    int dup_fd = dup(w.fd);
    pthread_t t;
    pthread_create(&t, NULL, wait_thread, &w);
    sleep_ms(300);
    snprintf(what, sizeof(what), "%s: a second thread closes the descriptor during the wait", name);
    check(close(w.fd) == 0, what);
    if (whence == SEEK_END) {
        int afd = open(path, O_WRONLY | O_APPEND);
        snprintf(what, sizeof(what), "%s: the file grows to 20 bytes", name);
        check(afd >= 0 && write(afd, "abcdefghij", 10) == 10, what);
        close(afd);
    } else {
        snprintf(what, sizeof(what), "%s: a dup of it seeks to 20", name);
        check(lseek(dup_fd, 20, SEEK_SET) == 20, what);
    }
    sleep_ms(100);
    if (write(release[1], &c, 1) != 1)
        exit(1);
    alarm(10);
    pthread_join(t, NULL);
    alarm(0);
    snprintf(what, sizeof(what), "%s: the waiter gets EBADF once the holder releases (got %d, %s)", name,
        w.result, w.result == 0 ? "ok" : strerror(w.err));
    check(w.result == -1 && w.err == EBADF, what);
    waitpid(holder, NULL, 0);
    snprintf(what, sizeof(what), "%s: byte 10 is free: another process locks it at once", name);
    check(other_process_locks(), what);
    close(dup_fd);
    close(ready[0]);
    close(ready[1]);
    close(release[0]);
    close(release[1]);
}

int main(void) {
    snprintf(path, sizeof(path), "/tmp/regress_lock_undo.%d", (int) getpid());
    run(SEEK_END, "SEEK_END");
    run(SEEK_CUR, "SEEK_CUR");
    unlink(path);
    printf("lock-undo-range: %d failure(s)\n", failures);
    return failures != 0;
}
