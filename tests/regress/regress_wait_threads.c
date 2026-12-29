// wait() for any child also finds a child that another thread of the
// process forked, as on Linux. iSH looked only at the children of the
// calling thread: wait(-1) said ECHILD (or slept for ever) while a sibling
// thread's child was there to reap.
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

static int go[2];
static pid_t forked;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int forked_ready, main_done;

// Forks a child that exits with 7 once it reads a byte from go, then stays
// alive until the main thread is done, so its children stay its own.
static void *forker(void *arg) {
    (void) arg;
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        if (read(go[0], &c, 1) != 1)
            _exit(3);
        _exit(7);
    }
    pthread_mutex_lock(&lock);
    forked = pid;
    forked_ready = 1;
    pthread_cond_broadcast(&cond);
    while (!main_done)
        pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void round_trip(int round, int by_pid) {
    pthread_t thread;
    forked_ready = main_done = 0;
    if (pipe(go) != 0 || pthread_create(&thread, NULL, forker, NULL) != 0) {
        check(0, "set up");
        return;
    }
    pthread_mutex_lock(&lock);
    while (!forked_ready)
        pthread_cond_wait(&cond, &lock);
    pid_t child = forked;
    pthread_mutex_unlock(&lock);

    int status = 0;
    pid_t early = waitpid(by_pid ? child : -1, &status, WNOHANG);
    int early_errno = early < 0 ? errno : 0;
    char c = 'x';
    if (write(go[1], &c, 1) != 1)
        check(0, "write");
    pid_t got = waitpid(by_pid ? child : -1, &status, 0);
    int got_errno = got < 0 ? errno : 0;
    int again = waitpid(-1, NULL, WNOHANG);
    int again_errno = again < 0 ? errno : 0;

    pthread_mutex_lock(&lock);
    main_done = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    close(go[0]);
    close(go[1]);

    int ok = early == 0 && got == child && WIFEXITED(status) && WEXITSTATUS(status) == 7 &&
        again < 0 && again_errno == ECHILD;
    if (round == 0 || !ok) {
        printf("  round %d, %s: WNOHANG %d (errno %d), wait %d (errno %d) status %#x, then %d (errno %d)\n",
                round, by_pid ? "by pid" : "any child", (int) early, early_errno,
                (int) got, got_errno, status, again, again_errno);
        check(early == 0, "WNOHANG before the child exits returns 0, not ECHILD");
        check(got == child && WIFEXITED(status) && WEXITSTATUS(status) == 7,
                "the wait returns the other thread's child and its status");
        check(again < 0 && again_errno == ECHILD, "then no child is left");
    }
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int round = 0; round < 20 && failures == 0; round++) {
        round_trip(round, 0);
        if (failures == 0)
            round_trip(round, 1);
    }
    printf("wait-threads: %d failure(s)\n", failures);
    return failures != 0;
}
