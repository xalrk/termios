// setpgid and setsid name processes, as on Linux, whichever thread calls
// them: setpgid(0, 0) from a thread other than the main one makes a group
// of the process's id; setpgid of a thread id that is not a process's is
// EINVAL; a process may move a child another of its threads forked;
// setsid from another thread makes a session that kill(-pid) reaches; a
// negative group id is EINVAL. iSH used the calling thread's id, made a
// group of a thread id, and refused a child forked by another thread.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static pid_t gettid_(void) {
    return (pid_t) syscall(SYS_gettid);
}

static pid_t grandchild;

static void *setpgid_thread(void *arg) {
    (void) arg;
    int r = setpgid(0, 0);
    check(r == 0, "setpgid(0, 0) from another thread succeeds");
    check(getpgid(0) == getpid(), "and the group is the process's id, not the thread's");
    check(kill(-getpid(), 0) == 0, "kill(-pid, 0) finds the group");
    check(setpgid(gettid_(), 0) == -1 && errno == EINVAL, "setpgid of a thread id: EINVAL");
    check(setpgid(grandchild, grandchild) == 0,
            "setpgid of a child the main thread forked, from another thread");
    check(getpgid(grandchild) == grandchild, "and the child has its own group");
    check(setpgid(0, -1) == -1 && errno == EINVAL, "setpgid with a negative group: EINVAL");
    return NULL;
}

static void *setsid_thread(void *arg) {
    (void) arg;
    pid_t sid = setsid();
    check(sid == getpid(), "setsid from another thread gives the process's id");
    check(getsid(0) == getpid() && getpgid(0) == getpid(),
            "the session and the group are the process's id");
    check(kill(-getpid(), 0) == 0, "kill(-pid, 0) finds the new group");
    return NULL;
}

// Runs fn in a thread of a new child process; the child's failures are its
// exit status.
static void in_child(void *(*fn)(void *)) {
    pid_t child = fork();
    if (child == 0) {
        grandchild = fork();
        if (grandchild == 0) {
            pause();
            _exit(0);
        }
        pthread_t t;
        pthread_create(&t, NULL, fn, NULL);
        pthread_join(t, NULL);
        kill(grandchild, SIGKILL);
        waitpid(grandchild, NULL, 0);
        _exit(failures);
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status)) {
        printf("  FAIL  child status %#x\n", status);
        failures++;
    } else {
        failures += WEXITSTATUS(status);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    in_child(setpgid_thread);
    in_child(setsid_thread);
    printf("setpgid-thread: %d failure(s)\n", failures);
    return failures != 0;
}
