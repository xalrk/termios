// An app session made while init is gone or exiting gets an error, not an
// assertion; and a guest poweroff (init exiting) with a session that was set
// up but never started exits the host process at once with status 0. The
// unstarted task used to keep the halt waiting for two seconds and then got
// a host SIGTERM aimed at the thread it copied from init: the app's own.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/real.h"

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void) {
    assert(mount_root(&realfs, "/") == 0);
    assert(become_first_process() == 0);
    struct task *init = current;
    init->zombie = true;
    int err = become_new_init_child();
    init->zombie = false;
    current = init;
    printf("init gone: %d\n", err);
    assert(err == _ESRCH);
    init->exiting = true;
    err = become_new_init_child();
    init->exiting = false;
    current = init;
    printf("init exiting: %d\n", err);
    assert(err == _ESRCH);

    double start = now();
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(become_new_init_child() == 0); // set up, never started
        current = init;
        do_exit(0); // halts the system: _exit(0)
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    double took = now() - start;
    printf("halt with an unstarted task: %s %d after %.2f s\n",
           WIFEXITED(status) ? "exit" : "signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status), took);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0 && took < 1.5);
    puts("init-halt-ok");
    return 0;
}
