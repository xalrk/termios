// The siginfo of kill() and of SIGCHLD, as Linux fills it.
//   kill from a second thread: si_pid is the sender's process id, not its
//   thread id (iSH gave the thread id).
//   SIGCHLD: si_code CLD_EXITED with the exit code in si_status, CLD_KILLED
//   with the signal, CLD_STOPPED with the stop signal; si_pid the child's
//   process id also when the last thread out is not its first. iSH sent
//   SI_KERNEL with the raw wait status and the last thread's id, and a stop
//   taken by a second thread went to that thread's creator (the child
//   itself) instead of the parent.
// The parent blocks the signals and takes them with sigtimedwait.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static int take(int sig, siginfo_t *info) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    struct timespec ts = {10, 0};
    return sigtimedwait(&set, info, &ts);
}

static pid_t parent_pid;
static volatile pid_t sender_tid;
static void *kill_parent(void *arg) {
    (void) arg;
    sender_tid = (pid_t) syscall(SYS_gettid);
    kill(parent_pid, SIGUSR1);
    return NULL;
}

static void *exit_later(void *arg) {
    sleep_ms(50);
    exit((int) (long) arg);
}

// A second thread takes the stop: the main thread blocks every signal.
static void *spin_unblocked(void *arg) {
    (void) arg;
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    for (;;)
        sleep_ms(5);
    return NULL;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, NULL);
    parent_pid = getpid();
    siginfo_t info;

    // kill from a second thread of a child.
    int p[2];
    if (pipe(p) != 0)
        return 2;
    pid_t child = fork();
    if (child == 0) {
        pthread_t t;
        pthread_create(&t, NULL, kill_parent, NULL);
        pthread_join(t, NULL);
        pid_t tid = sender_tid;
        if (write(p[1], &tid, sizeof(tid)) != sizeof(tid))
            _exit(3);
        _exit(0);
    }
    pid_t tid = 0;
    if (read(p[0], &tid, sizeof(tid)) != sizeof(tid))
        return 2;
    memset(&info, 0, sizeof(info));
    int got = take(SIGUSR1, &info);
    printf("    kill from thread %d of %d: si_pid %d, si_code %d\n", (int) tid, (int) child,
            (int) info.si_pid, info.si_code);
    check(got == SIGUSR1 && info.si_pid == child && info.si_code == SI_USER,
            "kill's si_pid is the sender's process id");
    take(SIGCHLD, &info);
    waitpid(child, NULL, 0);

    // exit(7)
    child = fork();
    if (child == 0)
        _exit(7);
    memset(&info, 0, sizeof(info));
    got = take(SIGCHLD, &info);
    printf("    exit(7): code %d status %d pid %d\n", info.si_code, info.si_status, (int) info.si_pid);
    check(got == SIGCHLD && info.si_code == CLD_EXITED && info.si_status == 7 && info.si_pid == child,
            "SIGCHLD for exit(7): CLD_EXITED, si_status 7, the child's pid");
    waitpid(child, NULL, 0);

    // killed by SIGTERM
    child = fork();
    if (child == 0) {
        for (;;)
            pause();
    }
    sleep_ms(50);
    kill(child, SIGTERM);
    memset(&info, 0, sizeof(info));
    got = take(SIGCHLD, &info);
    printf("    SIGTERM: code %d status %d pid %d\n", info.si_code, info.si_status, (int) info.si_pid);
    check(got == SIGCHLD && info.si_code == CLD_KILLED && info.si_status == SIGTERM && info.si_pid == child,
            "SIGCHLD for a kill: CLD_KILLED, si_status SIGTERM");
    waitpid(child, NULL, 0);

    // The first thread leaves, another calls exit(5).
    child = fork();
    if (child == 0) {
        pthread_t t;
        pthread_create(&t, NULL, exit_later, (void *) 5L);
        pthread_exit(NULL);
    }
    memset(&info, 0, sizeof(info));
    got = take(SIGCHLD, &info);
    printf("    exit(5) from a second thread: code %d status %d pid %d\n", info.si_code, info.si_status,
            (int) info.si_pid);
    check(got == SIGCHLD && info.si_code == CLD_EXITED && info.si_status == 5 && info.si_pid == child,
            "SIGCHLD when the last thread is not the first: the process's pid and code");
    waitpid(child, NULL, 0);

    // Stopped, the stop taken by a second thread.
    child = fork();
    if (child == 0) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, NULL);
        pthread_t t;
        pthread_create(&t, NULL, spin_unblocked, NULL);
        for (;;)
            pause();
    }
    sleep_ms(100);
    kill(child, SIGSTOP);
    memset(&info, 0, sizeof(info));
    got = take(SIGCHLD, &info);
    printf("    SIGSTOP: code %d status %d pid %d\n", info.si_code, info.si_status, (int) info.si_pid);
    check(got == SIGCHLD && info.si_code == CLD_STOPPED && info.si_status == SIGSTOP && info.si_pid == child,
            "SIGCHLD for a stop: CLD_STOPPED, si_status SIGSTOP, to the parent");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    printf("sigchld-info: %d failure(s)\n", failures);
    return failures != 0;
}
