// Waiting file locks: F_SETLKW (and flock without LOCK_NB) waits while
// another process holds a conflicting lock, returns once it is released
// (unlocked, or the holder exits), and fails with EINTR when a signal
// arrives first. A signal whose handler has SA_RESTART, or a stop and
// continue, does not end the wait: Linux restarts it. On AArch64 the emulator passed F_SETLKW as a non-blocking
// request, so the wait failed at once with EAGAIN. Byte ranges away from
// offset 0 check that struct flock is read with the AArch64 layout. OFD
// locks are checked only where F_OFD_SETLK is supported. With the argument
// "tmpfs" the file is on a tmpfs the fixture mounts (root only), where flock
// failed with EBADF.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef F_OFD_GETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif

#define FAR (1L << 30)
#define HOLD_MS 300
#define MIN_WAIT_MS 200

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static char path[64];

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static int lk(int fd, int cmd, short type, off_t start, off_t len) {
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    fl.l_start = start;
    fl.l_len = len;
    return fcntl(fd, cmd, &fl);
}

static void on_alarm(int sig) { (void) sig; }

// SIGALRM after ms milliseconds, with a handler that does not restart calls.
static void alarm_ms(long ms) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = {{0, 0}, {ms / 1000, (ms % 1000) * 1000}};
    setitimer(ITIMER_REAL, &it, NULL);
}

static void alarm_off(void) {
    struct itimerval it = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &it, NULL);
}

static int open_file(void) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        printf("  FAIL  open %s: %s\n", path, strerror(errno));
        exit(1);
    }
    return fd;
}

static void ready(int p) {
    char c = 1;
    if (write(p, &c, 1) != 1)
        exit(1);
}

static void await(int p) {
    char c;
    if (read(p, &c, 1) != 1) {
        printf("  FAIL  child did not get ready\n");
        failures++;
    }
}

static void finish(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        printf("  FAIL  child did not exit normally\n");
        failures++;
        return;
    }
    failures += WEXITSTATUS(status);
}

// kind: "posix" (F_SETLKW), "ofd" (F_OFD_SETLKW) or "flock".
static int take(const char *kind, int fd, int wait) {
    if (strcmp(kind, "flock") == 0)
        return flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB));
    if (strcmp(kind, "ofd") == 0)
        return lk(fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, F_WRLCK, FAR, 1);
    return lk(fd, wait ? F_SETLKW : F_SETLK, F_WRLCK, FAR, 1);
}

static int drop(const char *kind, int fd) {
    if (strcmp(kind, "flock") == 0)
        return flock(fd, LOCK_UN);
    if (strcmp(kind, "ofd") == 0)
        return lk(fd, F_OFD_SETLK, F_UNLCK, FAR, 1);
    return lk(fd, F_SETLK, F_UNLCK, FAR, 1);
}

// The parent holds the lock; a child waits for it, and the parent releases
// it HOLD_MS after the child said it is about to wait.
static void wait_until_unlocked(const char *kind) {
    char what[160];
    int fd = open_file();
    snprintf(what, sizeof(what), "%s: parent takes the lock", kind);
    check(take(kind, fd, 0) == 0, what);
    int p[2];
    if (pipe(p) != 0)
        exit(1);
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        close(p[0]);
        int cfd = open_file();
        if (strcmp(kind, "posix") == 0) {
            struct flock fl;
            memset(&fl, 0, sizeof(fl));
            fl.l_type = F_WRLCK;
            fl.l_whence = SEEK_SET;
            fl.l_start = FAR;
            fl.l_len = 1;
            int r = fcntl(cfd, F_GETLK, &fl);
            snprintf(what, sizeof(what), "posix: F_GETLK reports the holder (got %d type %d start %lld len %lld pid %d)",
                r, fl.l_type, (long long) fl.l_start, (long long) fl.l_len, (int) fl.l_pid);
            check(r == 0 && fl.l_type == F_WRLCK && fl.l_whence == SEEK_SET && fl.l_start == FAR &&
                fl.l_len == 1 && fl.l_pid == getppid(), what);
            check(lk(cfd, F_SETLK, F_WRLCK, 0, 1) == 0 && lk(cfd, F_SETLK, F_UNLCK, 0, 1) == 0,
                "posix: a byte outside the held range locks at once");
        }
        errno = 0;
        int r = take(kind, cfd, 0);
        snprintf(what, sizeof(what), "%s: the non-blocking request fails (got %d, %s)", kind, r, strerror(errno));
        check(r == -1 && (errno == EAGAIN || errno == EACCES || errno == EWOULDBLOCK), what);
        ready(p[1]);
        long t0 = now_ms();
        errno = 0;
        r = take(kind, cfd, 1);
        long waited = now_ms() - t0;
        snprintf(what, sizeof(what), "%s: the waiting request succeeds once released (got %d, %s, after %ld ms)",
            kind, r, r == 0 ? "ok" : strerror(errno), waited);
        check(r == 0 && waited >= MIN_WAIT_MS, what);
        _exit(failures);
    }
    close(p[1]);
    await(p[0]);
    sleep_ms(HOLD_MS);
    check(drop(kind, fd) == 0, "parent releases the lock");
    finish(pid);
    close(p[0]);
    close(fd);
}

// A signal ends the wait with EINTR.
static void wait_interrupted(const char *kind) {
    char what[160];
    int fd = open_file();
    check(take(kind, fd, 0) == 0, "parent takes the lock");
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        int cfd = open_file();
        alarm_ms(MIN_WAIT_MS);
        long t0 = now_ms();
        errno = 0;
        int r = take(kind, cfd, 1);
        int err = errno;
        long waited = now_ms() - t0;
        alarm_off();
        snprintf(what, sizeof(what), "%s: a signal interrupts the wait with EINTR (got %d, %s, after %ld ms)",
            kind, r, strerror(err), waited);
        check(r == -1 && err == EINTR && waited >= MIN_WAIT_MS / 2, what);
        _exit(failures);
    }
    finish(pid);
    check(drop(kind, fd) == 0, "parent releases the lock");
    close(fd);
}

static volatile sig_atomic_t restart_handled;
static void on_restart_alarm(int sig) { (void) sig; restart_handled++; }

// A SA_RESTART handler runs during the wait, and the waiter is stopped and
// continued: the wait goes on and succeeds once the lock is released.
static void wait_restarted(const char *kind) {
    char what[160];
    int fd = open_file();
    check(take(kind, fd, 0) == 0, "parent takes the lock");
    int p[2];
    if (pipe(p) != 0)
        exit(1);
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        close(p[0]);
        int cfd = open_file();
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_restart_alarm;
        sa.sa_flags = SA_RESTART;
        sigaction(SIGALRM, &sa, NULL);
        struct itimerval it = {{0, 0}, {0, 150 * 1000}};
        setitimer(ITIMER_REAL, &it, NULL);
        ready(p[1]);
        errno = 0;
        int r = take(kind, cfd, 1);
        int err = errno;
        snprintf(what, sizeof(what), "%s: the wait restarts after a SA_RESTART handler and a stop (got %d, %s, %d handled)",
            kind, r, r == 0 ? "ok" : strerror(err), (int) restart_handled);
        check(r == 0 && restart_handled == 1, what);
        _exit(failures);
    }
    close(p[1]);
    await(p[0]);
    sleep_ms(50);
    kill(pid, SIGSTOP);
    sleep_ms(50);
    kill(pid, SIGCONT);
    sleep_ms(HOLD_MS);
    check(drop(kind, fd) == 0, "parent releases the lock");
    finish(pid);
    close(p[0]);
    close(fd);
}

// A child holds the lock and exits without unlocking; the parent waits.
static void wait_for_exit(const char *kind) {
    char what[160];
    int p[2];
    if (pipe(p) != 0)
        exit(1);
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        int cfd = open_file();
        if (take(kind, cfd, 0) != 0)
            _exit(1);
        ready(p[1]);
        sleep_ms(HOLD_MS);
        _exit(0);
    }
    close(p[1]);
    await(p[0]);
    int fd = open_file();
    alarm_ms(5000); // the waiter is never woken: fail instead of hanging
    long t0 = now_ms();
    errno = 0;
    int r = take(kind, fd, 1);
    int err = errno;
    long waited = now_ms() - t0;
    alarm_off();
    snprintf(what, sizeof(what), "%s: the wait ends when the holder exits (got %d, %s, after %ld ms)",
        kind, r, r == 0 ? "ok" : strerror(err), waited);
    check(r == 0, what);
    drop(kind, fd);
    close(fd);
    finish(pid);
    close(p[0]);
}

int main(int argc, char **argv) {
    char mnt[64] = "";
    if (argc > 1 && strcmp(argv[1], "tmpfs") == 0) {
        snprintf(mnt, sizeof(mnt), "/tmp/regress_lock_wait.mnt.%d", (int) getpid());
        if (mkdir(mnt, 0700) != 0 || mount("none", mnt, "tmpfs", 0, NULL) != 0) {
            printf("mount tmpfs at %s: %s\n", mnt, strerror(errno));
            rmdir(mnt);
            return 1;
        }
        struct statfs sf;
        check(statfs(mnt, &sf) == 0 && sf.f_type == 0x01021994, "the file is on a tmpfs");
        snprintf(path, sizeof(path), "%s/file", mnt);
    } else {
        snprintf(path, sizeof(path), "/tmp/regress_lock_wait.%d", (int) getpid());
    }
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("open %s: %s\n", path, strerror(errno));
        return 1;
    }
    errno = 0;
    int ofd = lk(fd, F_OFD_SETLK, F_WRLCK, FAR, 1);
    int ofd_err = errno;
    close(fd);

    const char *kinds[] = {"posix", "flock", "ofd"};
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (strcmp(kinds[i], "ofd") == 0 && ofd != 0) {
            printf("  skip  ofd: F_OFD_SETLK is not supported (%s)\n", strerror(ofd_err));
            continue;
        }
        wait_until_unlocked(kinds[i]);
        wait_interrupted(kinds[i]);
        wait_restarted(kinds[i]);
        wait_for_exit(kinds[i]);
    }
    unlink(path);
    if (mnt[0] != '\0') {
        umount(mnt);
        rmdir(mnt);
    }
    printf("lock-wait: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
