// Processes, signals, waiting and tracing at the edges: each check is
// something Linux answers in one way, whoever runs it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static void ignore(int sig) { (void) sig; }

static void signals(void) {
    // The kernel's own struct: a signal number out of range, negative ones
    // included, is refused.
    unsigned long action[4] = {0};
    FAILS(syscall(SYS_rt_sigaction, -1, action, NULL, 8), EINVAL, "sigaction of signal -1");
    FAILS(syscall(SYS_rt_sigaction, -1000, action, NULL, 8), EINVAL, "sigaction of signal -1000");
    FAILS(syscall(SYS_rt_sigaction, 0, action, NULL, 8), EINVAL, "sigaction of signal 0");
    FAILS(syscall(SYS_rt_sigaction, 65, action, NULL, 8), EINVAL, "sigaction of signal 65");
    CHECK(syscall(SYS_rt_sigaction, 64, NULL, action, 8) == 0, "sigaction of signal 64");
    FAILS(kill(INT32_MIN, 0), ESRCH, "kill of the lowest pid");
}

static void waiting(void) {
    pid_t pid = fork();
    if (pid == 0)
        _exit(7);
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    FAILS(waitid(P_PID, pid, &info, 0), EINVAL, "waitid without a kind of change");
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0 && info.si_status == 7, "waitid WNOWAIT");
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 7, "the child is still there after WNOWAIT");
    FAILS(wait4(INT32_MIN, &status, 0, NULL), ESRCH, "wait4 of the lowest pid");
    FAILS(wait4(-1, &status, 0x40, NULL), EINVAL, "wait4 with an unknown option");
}

static void sessions(void) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        pause();
        _exit(0);
    }
    pid_t sid = -1;
    for (int i = 0; i < 500 && (sid = getsid(pid)) != pid; i++)
        usleep(10000);
    CHECK(sid == pid, "getsid of another process");
    CHECK(getsid(0) != pid, "getsid of the caller");
    FAILS(setpgid(pid, 0), EPERM, "setpgid of a process in another session");
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    FAILS(getsid(pid), ESRCH, "getsid of a process that is gone");
}

static void tracing(void) {
    pid_t pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        raise(SIGSTOP);
        _exit(3);
    }
    int status;
    waitpid(pid, &status, 0);
    // A request that fails must leave the child usable.
    FAILS(ptrace(PTRACE_PEEKDATA, pid, (void *) 8, NULL), EIO, "peek at an address that is not there");
    FAILS(ptrace(0x7777, pid, NULL, NULL), EIO, "an unknown request");
    static long word = 0x1122334455667788;
    errno = 0;
    CHECK(ptrace(PTRACE_PEEKDATA, pid, &word, NULL) == word && errno == 0, "peek at a whole word");
    CHECK(ptrace(PTRACE_CONT, pid, NULL, NULL) == 0, "continue");
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 3,
            "the child ends as it wants");
}

static void empty_arguments(const char *self) {
    int fds[2];
    if (pipe(fds) < 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        char *none[] = {NULL}, *env[] = {(char *) "EDGES_COUNT=1", NULL};
        execve(self, none, env);
        _exit(9);
    }
    close(fds[1]);
    char answer[16] = "";
    if (read(fds[0], answer, sizeof(answer) - 1) < 0)
        answer[0] = 0;
    close(fds[0]);
    waitpid(pid, NULL, 0);
    CHECK(strcmp(answer, "argc 1") == 0, "a program started without arguments has argc 1");
}

static void futexes(void) {
    // Two processes wait and wake through different mappings of one page.
    int fd = syscall(SYS_memfd_create, "futex", 0);
    if (ftruncate(fd, 4096) < 0)
        return;
    int *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    pid_t pid = fork();
    if (pid == 0) {
        int *b = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        struct timespec limit = {10, 0};
        while (__atomic_load_n(b, __ATOMIC_SEQ_CST) == 0)
            if (syscall(SYS_futex, b, FUTEX_WAIT, 0, &limit, NULL, 0) < 0 && errno == ETIMEDOUT)
                _exit(1);
        _exit(0);
    }
    usleep(100000);
    __atomic_store_n(a, 1, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, a, FUTEX_WAKE, 1, NULL, NULL, 0);
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a futex in shared memory wakes another process");
}

static void timers(void) {
    // Processor time: sleeping does not count, computing does.
    signal(SIGVTALRM, ignore);
    struct itimerval set = {.it_value = {.tv_usec = 50000}}, left;
    setitimer(ITIMER_VIRTUAL, &set, NULL);
    usleep(150000);
    getitimer(ITIMER_VIRTUAL, &left);
    CHECK(left.it_value.tv_sec == 0 && left.it_value.tv_usec > 0, "a virtual timer stands still while sleeping");
    setitimer(ITIMER_VIRTUAL, &(struct itimerval) {0}, NULL);

    timer_t timer;
    struct sigevent event = {.sigev_notify = SIGEV_NONE};
    CHECK(timer_create(CLOCK_PROCESS_CPUTIME_ID, &event, &timer) == 0, "a timer on the process's own time");
    timer_delete(timer);
}

int main(int argc, char **argv) {
    if (getenv("EDGES_COUNT") != NULL) {
        printf("argc %d", argc);
        return 0;
    }
    signals();
    waiting();
    sessions();
    tracing();
    empty_arguments("/proc/self/exe");
    futexes();
    timers();
    (void) argv;
    if (failures == 0)
        printf("edges_process: ok\n");
    return failures != 0;
}
