// kill -9, SIGSTOP and SIGCONT reach a process whose main thread has called
// pthread_exit while another thread runs on. iSH sent SIGKILL and SIGSTOP to
// the leader thread only, which takes no signals once it has exited: the
// process could not be stopped or killed. Each case forks such a child and
// reports how the parent's signals were taken.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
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

static void *spin(void *arg) {
    (void) arg;
    for (;;)
        sleep_ms(10);
    return NULL;
}

// A child whose main thread is gone and whose second thread sleeps for ever.
static pid_t start_child(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t;
        if (pthread_create(&t, NULL, spin, NULL) != 0)
            _exit(2);
        pthread_exit(NULL);
    }
    sleep_ms(300); // the main thread has exited by now
    return pid;
}

// waitpid with a deadline: 0 when nothing happened in time.
static pid_t wait_for(pid_t pid, int *status, int options, long ms) {
    for (long waited = 0; waited < ms; waited += 10) {
        pid_t r = waitpid(pid, status, options | WNOHANG);
        if (r != 0)
            return r;
        sleep_ms(10);
    }
    return 0;
}

int main(void) {
    alarm(30);
    int status = 0;

    pid_t pid = start_child();
    kill(pid, SIGKILL);
    pid_t r = wait_for(pid, &status, 0, 5000);
    check(r == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
        "SIGKILL ends a process whose main thread exited");
    if (r != pid) {
        // Nothing else can end it under the old behaviour: leave it.
        printf("leader-exit-kill: %d failure(s)\n", failures + 2);
        return 1;
    }

    pid = start_child();
    kill(pid, SIGSTOP);
    r = wait_for(pid, &status, WUNTRACED, 5000);
    check(r == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
        "SIGSTOP stops a process whose main thread exited");
    // (iSH does not report WCONTINUED: only that SIGCONT is taken.)
    kill(pid, SIGCONT);
    kill(pid, SIGKILL);
    r = wait_for(pid, &status, 0, 5000);
    check(r == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "and SIGKILL then ends it");

    printf("leader-exit-kill: %d failure(s)\n", failures);
    return failures != 0;
}
