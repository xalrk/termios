// clone of a thread with CLONE_PARENT_SETTID at an address that cannot be
// written. Linux ignores the failed write and makes the thread; iSH fails
// the clone with EFAULT, which is fine, but it had already put the new task
// in the process's list of threads, and freed it there: the next signal to
// the process, or the next thread, walked a freed task. Either result is
// accepted; the process must carry on with signals and threads afterwards.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int child_ran;
static volatile sig_atomic_t handled;
static char stack[64 * 1024] __attribute__((aligned(16)));

// Runs on the new thread with the parent's TLS: touches nothing but this.
static int child(void *arg) {
    (void) arg;
    __atomic_add_fetch(&child_ran, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static void on_usr1(int sig) {
    (void) sig;
    handled++;
}

static void *thread_fn(void *arg) {
    return arg;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa = {.sa_handler = on_usr1};
    sigaction(SIGUSR1, &sa, NULL);
    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
        CLONE_PARENT_SETTID;
    int made = 0, efault = 0, other = 0, failures = 0;
    for (int i = 0; i < 50; i++) {
        int before = child_ran;
        // Unmapped: the bottom page of the address space.
        int r = clone(child, stack + sizeof(stack), flags, NULL, (pid_t *) 16, NULL, NULL);
        if (r > 0) {
            made++;
            // The thread shares this stack: wait until it has been and gone.
            for (int w = 0; w < 5000 && child_ran == before; w++) {
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
            struct timespec settle = {0, 20000000};
            nanosleep(&settle, NULL);
        } else if (errno == EFAULT) {
            efault++;
        } else {
            other++;
        }
        // Signals and new threads walk the list of threads.
        int h = handled;
        kill(getpid(), SIGUSR1);
        for (int w = 0; w < 1000 && handled == h; w++) {
            struct timespec ts = {0, 1000000};
            nanosleep(&ts, NULL);
        }
        if (handled == h)
            failures++;
        pthread_t t;
        if (pthread_create(&t, NULL, thread_fn, NULL) != 0 || pthread_join(t, NULL) != 0)
            failures++;
    }
    printf("  clone with a bad parent tid address: %d made, %d EFAULT, %d other\n", made, efault, other);
    printf("  %s  signals reach the process and threads start afterwards\n", failures ? "FAIL" : "PASS");
    if (other)
        printf("  FAIL  clone gave an error other than EFAULT\n");
    int bad = failures != 0 || other != 0;
    printf("clone-settid-fault: %d failure(s)\n", bad);
    return bad;
}
