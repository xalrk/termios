// The last thread out of init's group need not be init's first thread (java
// runs main on a second thread). iSH then made init its own parent and never
// halted; and halt_system slept holding pids_lock, so a child it had just
// signalled could not finish exiting and the host process ended with its own
// SIGTERM (status 143) seconds later.
//
// Run as init under iSH: the main thread forks a child that blocks, starts a
// second thread and exits alone; the second thread then ends the process.
// The runner checks that iSH exits promptly with the process's status, 7.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int hold[2];

static void *last_thread(void *arg) {
    (void) arg;
    usleep(100 * 1000);
    printf("init-thread-exit-ok\n");
    fflush(stdout);
    syscall(SYS_exit_group, 7);
    return NULL;
}

int main(void) {
    if (pipe(hold) != 0)
        return 1;
    pid_t child = fork();
    if (child == 0) {
        // Blocks until every write end is closed, or a signal ends it.
        char c;
        close(hold[1]);
        (void) read(hold[0], &c, 1);
        _exit(0);
    }
    pthread_t t;
    if (pthread_create(&t, NULL, last_thread, NULL) != 0)
        return 1;
    // Only this thread exits; the process lives on in last_thread.
    syscall(SYS_exit, 0);
    return 0;
}
