// Data that is there beats a signal, and a call cut short by the host for no
// guest signal goes on.
//   data:  a writer writes to a pipe and at once signals the blocked
//          reader (a handler, no SA_RESTART): the reader gets the data, as
//          on Linux, which looks for data in a pipe before signals.
//   flock: a thread waits in flock(LOCK_EX) while signals for the process
//          are taken by other threads: the flock waits on (iSH ended it
//          with EINTR when the thread it woke found the signal gone), across
//          a stop and continue too, and gets the lock when it is freed.
//   copy:  copy_file_range from a pipe with nothing in it: Linux refuses a
//          pipe (EINVAL), here it waits; either way SIGKILL ends the
//          process. iSH retried the interrupted read for ever.
//   regress_eintr_retry [data|flock|copy]  (all by default)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void on_signal(int sig) {
    (void) sig;
}

static pid_t gettid_(void) {
    return (pid_t) syscall(SYS_gettid);
}

struct reader {
    int fd;
    pid_t tid;
    volatile int ready;
    ssize_t got;
    int err;
};

static void *read_one(void *arg) {
    struct reader *r = arg;
    r->tid = gettid_();
    __atomic_store_n(&r->ready, 1, __ATOMIC_RELEASE);
    char c;
    r->got = read(r->fd, &c, 1);
    r->err = r->got < 0 ? errno : 0;
    return NULL;
}

// rounds times: a reader blocks in read; the data is written, then the
// reader is signalled. Returns how many reads gave EINTR instead.
static int data_rounds(int use_socket, int rounds) {
    int eintr = 0, other = 0;
    for (int i = 0; i < rounds; i++) {
        int fds[2];
        if (use_socket ? socketpair(AF_UNIX, SOCK_STREAM, 0, fds) : pipe(fds))
            return -1;
        struct reader r = {.fd = fds[0]};
        pthread_t t;
        pthread_create(&t, NULL, read_one, &r);
        while (!__atomic_load_n(&r.ready, __ATOMIC_ACQUIRE))
            sched_yield();
        // Let it block in the read for most rounds; none for some.
        if (i % 4 != 0)
            sleep_ms(1);
        if (write(fds[1], "x", 1) != 1)
            return -1;
        syscall(SYS_tgkill, getpid(), r.tid, SIGUSR2);
        pthread_join(t, NULL);
        if (r.got < 0 && r.err == EINTR)
            eintr++;
        else if (r.got != 1)
            other++;
        close(fds[0]);
        close(fds[1]);
    }
    if (other)
        printf("    %d reads failed otherwise\n", other);
    return eintr + other;
}

static void data_case(void) {
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGUSR2, &sa, NULL);
    // (Not a socket: Linux's AF_UNIX stream read looks for signals first.)
    int pipe_bad = data_rounds(0, 200);
    printf("    pipe: %d of 200 reads lost the data\n", pipe_bad);
    check(pipe_bad == 0, "data: a pipe read gives the data written before the signal");
}

static char lock_path[64];
static int flock_result = -2, flock_errno;
static void *flock_wait(void *arg) {
    (void) arg;
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    int fd = open(lock_path, O_RDWR);
    flock_result = flock(fd, LOCK_EX);
    flock_errno = errno;
    close(fd);
    return NULL;
}

// One thread waits in flock with SIGUSR2 open, another spins with it open
// too, and the process is sent SIGUSR2 again and again: the flock may end
// with EINTR only after the handler ran in the waiting thread (Linux
// interrupts no thread that takes no signal).
static volatile pid_t waiter_tid;
static volatile int waiter_handled;
static volatile int spin_stop;
static void on_signal_count(int sig) {
    (void) sig;
    if (gettid_() == waiter_tid)
        waiter_handled++;
}
static void unblock_usr2(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
}
static void *spin_thread(void *arg) {
    (void) arg;
    unblock_usr2();
    while (!spin_stop) {}
    return NULL;
}
static void *flock_count(void *arg) {
    (void) arg;
    waiter_tid = gettid_();
    unblock_usr2();
    int fd = open(lock_path, O_RDWR);
    int spurious = 0;
    for (;;) {
        int before = waiter_handled;
        int r = flock(fd, LOCK_EX);
        if (r == 0)
            break;
        if (errno != EINTR) {
            spurious = -errno;
            break;
        }
        if (waiter_handled == before)
            spurious++;
    }
    close(fd);
    return (void *) (long) spurious;
}
static void flock_spurious_case(void) {
    struct sigaction sa = {.sa_handler = on_signal_count};
    sigaction(SIGUSR2, &sa, NULL);
    int holder = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (holder < 0 || flock(holder, LOCK_EX) != 0) {
        check(0, "flock: set up");
        return;
    }
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    spin_stop = 0;
    pthread_t waiter, spinner;
    pthread_create(&waiter, NULL, flock_count, NULL);
    pthread_create(&spinner, NULL, spin_thread, NULL);
    sleep_ms(100);
    for (int i = 0; i < 300; i++) {
        kill(getpid(), SIGUSR2);
        if (i % 10 == 0)
            sleep_ms(1);
    }
    sleep_ms(50);
    flock(holder, LOCK_UN);
    void *res;
    pthread_join(waiter, &res);
    spin_stop = 1;
    pthread_join(spinner, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    close(holder);
    long spurious = (long) res;
    printf("    flock: %ld EINTR without a handler in the waiting thread (handled there %d)\n",
            spurious, waiter_handled);
    check(spurious == 0, "flock: no EINTR in a thread that took no signal");
}

// A child waits in flock while it is stopped and continued: Linux restarts
// the wait, and the child gets the lock once it is freed.
static void flock_stop_case(void) {
    int holder = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (holder < 0 || flock(holder, LOCK_EX) != 0) {
        check(0, "flock: set up");
        return;
    }
    pid_t child = fork();
    if (child == 0) {
        int fd = open(lock_path, O_RDWR);
        int r = flock(fd, LOCK_EX);
        _exit(r == 0 ? 0 : 100 + errno);
    }
    sleep_ms(100);
    for (int i = 0; i < 5; i++) {
        kill(child, SIGSTOP);
        sleep_ms(20);
        kill(child, SIGCONT);
        sleep_ms(20);
    }
    int status = 0;
    pid_t early = waitpid(child, &status, WNOHANG);
    flock(holder, LOCK_UN);
    if (early == 0)
        waitpid(child, &status, 0);
    close(holder);
    if (early != 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        printf("    flock across stop: ended early %d, status %#x\n", early != 0, status);
    check(early == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "flock: a wait stopped and continued goes on and gets the lock");
}

static void flock_case(void) {
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGUSR2, &sa, NULL);
    snprintf(lock_path, sizeof(lock_path), "/tmp/eintr-retry-%d", (int) getpid());
    int holder = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (holder < 0 || flock(holder, LOCK_EX) != 0) {
        check(0, "flock: set up");
        return;
    }
    pthread_t t;
    pthread_create(&t, NULL, flock_wait, NULL);
    sleep_ms(100);
    // Signals for the process: only this thread takes SIGUSR2.
    for (int i = 0; i < 50; i++) {
        kill(getpid(), SIGUSR2);
        sleep_ms(2);
    }
    int still_waiting = flock_result == -2;
    flock(holder, LOCK_UN);
    pthread_join(t, NULL);
    close(holder);
    if (!still_waiting || flock_result != 0)
        printf("    flock: %d (errno %d)\n", flock_result, flock_errno);
    check(still_waiting, "flock: the waiting thread waits on through the process's signals");
    check(flock_result == 0, "flock: and gets the lock when it is freed");
    flock_stop_case();
    flock_spurious_case();
    unlink(lock_path);
}

static void copy_case(void) {
    int p[2];
    if (pipe(p) != 0)
        return;
    char out_path[64];
    snprintf(out_path, sizeof(out_path), "/tmp/eintr-retry-out-%d", (int) getpid());
    pid_t child = fork();
    if (child == 0) {
        int out = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ssize_t r = copy_file_range(p[0], NULL, out, NULL, 4096, 0);
        _exit(r < 0 && errno == EINVAL ? 7 : 8);
    }
    sleep_ms(300);
    kill(child, SIGKILL);
    int status = 0;
    pid_t r = 0;
    for (int i = 0; i < 300 && r == 0; i++) {
        r = waitpid(child, &status, WNOHANG);
        if (r == 0)
            sleep_ms(10);
    }
    if (r == 0) {
        printf("    copy: the child did not end\n");
        // Unblock it so the test can finish.
        if (write(p[1], "x", 1) != 1) {}
        close(p[1]);
        waitpid(child, &status, 0);
    }
    unlink(out_path);
    int refused = r == child && WIFEXITED(status) && WEXITSTATUS(status) == 7;
    int killed = r == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    check(refused || killed, "copy: copy_file_range from an empty pipe ends by SIGKILL (or is refused)");
}

int main(int argc, char **argv) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *which = argc > 1 ? argv[1] : "all";
    if (!strcmp(which, "all") || !strcmp(which, "data"))
        data_case();
    if (!strcmp(which, "all") || !strcmp(which, "flock"))
        flock_case();
    if (!strcmp(which, "all") || !strcmp(which, "copy"))
        copy_case();
    printf("eintr-retry: %d failure(s)\n", failures);
    return failures != 0;
}
