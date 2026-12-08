// execve ends the process's other threads, as Linux does, whichever thread
// calls it: the new program runs alone, keeps the pid, and its parent sees
// it end as usual. iSH left the other threads running the old program
// (with their close-on-exec descriptors closed under them).
// Each case forks a child that starts three threads (one writes a byte to
// an inherited pipe every few milliseconds, one sleeps in a read of a
// close-on-exec pipe, one waits on a condition variable) and then execs
// this program again from the main thread or from a fourth thread. The new
// program checks that no byte arrives any more and that it is the only
// thread, then exits with 42.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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
    if (!ok)
        failures++;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static char self[4096];
static int tick_fd = -1, cloexec_rd = -1;

static void *ticker(void *arg) {
    (void) arg;
    for (;;) {
        if (write(tick_fd, "t", 1) < 0 && errno != EAGAIN)
            return NULL;
        sleep_ms(3);
    }
}

static void *reader(void *arg) {
    (void) arg;
    char c;
    for (;;) {
        ssize_t r = read(cloexec_rd, &c, 1);
        if (r < 0 && errno == EBADF) {
            // The descriptor went away under a thread that lived on.
            if (write(tick_fd, "B", 1) < 0) {}
            sleep_ms(1);
        }
    }
    return NULL;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static void *waiter(void *arg) {
    (void) arg;
    pthread_mutex_lock(&lock);
    for (;;)
        pthread_cond_wait(&cond, &lock);
    return NULL;
}

static void *execer(void *arg) {
    char fdarg[16];
    snprintf(fdarg, sizeof(fdarg), "%d", tick_fd);
    char *argv[] = {self, "new", fdarg, (char *) arg, NULL};
    execv(self, argv);
    _exit(3);
}

// The new program: the pipe goes quiet, one thread, the same pid.
static int new_program(int fd, pid_t old_pid) {
    fcntl(fd, F_SETFL, O_NONBLOCK);
    // What the old threads wrote before they ended.
    sleep_ms(50);
    char buf[256];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    sleep_ms(200);
    ssize_t late = read(fd, buf, sizeof(buf));
    int threads = -1;
    FILE *status = fopen("/proc/self/status", "r");
    if (status != NULL) {
        char line[256];
        while (fgets(line, sizeof(line), status))
            if (sscanf(line, "Threads: %d", &threads) == 1)
                break;
        fclose(status);
    }
    int bad = 0;
    if (late > 0) {
        fprintf(stderr, "    new program: %zd byte(s) from old threads after exec\n", late);
        bad = 1;
    }
    if (threads != 1) {
        fprintf(stderr, "    new program: %d threads\n", threads);
        bad = 1;
    }
    if (getpid() != old_pid) {
        fprintf(stderr, "    new program: pid %d, was %d\n", (int) getpid(), (int) old_pid);
        bad = 1;
    }
    return bad ? 1 : 42;
}

static void run_case(int from_thread) {
    int ticks[2], cl[2];
    if (pipe(ticks) != 0 || pipe2(cl, O_CLOEXEC) != 0) {
        check(0, "pipes");
        return;
    }
    pid_t child = fork();
    if (child == 0) {
        close(ticks[0]);
        tick_fd = ticks[1];
        cloexec_rd = cl[0];
        pthread_t t;
        pthread_create(&t, NULL, ticker, NULL);
        pthread_create(&t, NULL, reader, NULL);
        pthread_create(&t, NULL, waiter, NULL);
        sleep_ms(30);
        char pidarg[16];
        snprintf(pidarg, sizeof(pidarg), "%d", (int) getpid());
        if (from_thread) {
            pthread_create(&t, NULL, execer, pidarg);
            for (;;)
                pause();
        }
        execer(pidarg);
    }
    close(ticks[1]);
    close(cl[0]);
    int status = 0;
    pid_t r = 0;
    for (int i = 0; i < 1000 && r == 0; i++) {
        r = waitpid(child, &status, WNOHANG);
        if (r == 0)
            sleep_ms(10);
    }
    if (r == 0) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        printf("    the process did not end in 10 s\n");
    }
    close(ticks[0]);
    close(cl[1]);
    char what[96];
    snprintf(what, sizeof(what), "exec from the %s ends the other threads; the new program exits 42",
            from_thread ? "fourth thread" : "main thread");
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 42))
        printf("    status %#x\n", status);
    check(r == child && WIFEXITED(status) && WEXITSTATUS(status) == 42, what);
}

int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "new") == 0)
        return new_program(atoi(argv[2]), (pid_t) atoi(argv[3]));
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (realpath(argv[0], self) == NULL) {
        printf("realpath: %s\n", strerror(errno));
        return 2;
    }
    for (int round = 0; round < 3; round++) {
        run_case(0);
        run_case(1);
    }
    printf("exec-threads: %d failure(s)\n", failures);
    return failures != 0;
}
