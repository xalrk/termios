// Processes, signals, waiting and tracing at the edges: each check is
// something Linux answers in one way, whoever runs it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// The guest's C library comes without the kernel's headers.
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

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

// A timer deleted while it fires, again and again.
static void timer_races(void) {
    signal(SIGUSR1, ignore);
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1};
    struct itimerspec often = {{0, 1000000}, {0, 1000000}};
    int made = 0;
    for (int i = 0; i < 200; i++) {
        timer_t timer;
        if (timer_create(CLOCK_PROCESS_CPUTIME_ID, &event, &timer) != 0)
            break;
        timer_settime(timer, 0, &often, NULL);
        for (volatile int spin = 0; spin < 20000 + i * 500; spin++);
        made += timer_delete(timer) == 0;
    }
    CHECK(made == 200, "timers deleted while they fire");
}

// What a process held as root stays closed once it takes other ids.
static void dropped_ids(void) {
    if (geteuid() != 0)
        return;
    int ready[2], done[2];
    if (pipe(ready) < 0 || pipe(done) < 0)
        return;
    pid_t held = fork();
    if (held == 0) {
        close(done[1]);
        char c = prctl(PR_GET_DUMPABLE) == 1;
        int death = 1;
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (setgid(1000) != 0 || setuid(1000) != 0)
            c = 0;
        c = c && prctl(PR_GET_DUMPABLE) != 1 && prctl(PR_GET_PDEATHSIG, &death) == 0 && death == 0;
        char name[64];
        snprintf(name, sizeof(name), "/proc/self/fd/%d", open("/dev/null", O_RDONLY));
        int again = open(name, O_RDONLY); // its own descriptors stay open to it
        c = c && again >= 0;
        close(again);
        write(ready[1], &c, 1);
        read(done[0], &c, 1);
        _exit(0);
    }
    char ok = 0;
    CHECK(read(ready[0], &ok, 1) == 1 && ok, "not dumpable after giving root up");
    pid_t other = fork();
    if (other == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0)
            _exit(9);
        char name[64];
        snprintf(name, sizeof(name), "/proc/%d/environ", held);
        if (open(name, O_RDONLY) >= 0)
            _exit(1);
        int process = syscall(SYS_pidfd_open, held, 0);
        if (process < 0 || syscall(SYS_pidfd_getfd, process, 0, 0) >= 0 || errno != EPERM)
            _exit(2);
        _exit(0);
    }
    int status = -1;
    waitpid(other, &status, 0);
    CHECK(status == 0, "closed to others with its new ids");
    close(done[1]);
    waitpid(held, NULL, 0);
}

// A clone given a bad address for the child's id, while another process looks
// at the child: it is there or it is not. (Linux makes the child all the
// same, so it has to end at once.) The clones wait for the first look, and the
// looks end with the last clone, so the two run at the same time.
static void failing_clones(void) {
    const unsigned long parent_settid = 0x00100000;
    int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED)
        return;
    int *looks = &shared[0], *over = &shared[1];
    pid_t looker = fork();
    if (looker == 0) {
        alarm(60);
        pid_t next = getpid() + 1;
        for (unsigned i = 0; !__atomic_load_n(over, __ATOMIC_SEQ_CST); i++) {
            char name[64], text[256];
            snprintf(name, sizeof(name), "/proc/%d/%s", next + (int) (i % 120), i & 1 ? "cwd" : "fd/0");
            if (readlink(name, text, sizeof(text)) > 0)
                text[0] = 0;
            __atomic_add_fetch(looks, 1, __ATOMIC_SEQ_CST);
        }
        _exit(0);
    }
    if (looker < 0)
        return;
    for (int i = 0; i < 5000 && __atomic_load_n(looks, __ATOMIC_SEQ_CST) == 0; i++)
        usleep(1000);
    int before = __atomic_load_n(looks, __ATOMIC_SEQ_CST);
    // Until each number has been looked at many times over, too.
    for (int i = 0; i < 20000 && (i < 100 || __atomic_load_n(looks, __ATOMIC_SEQ_CST) - before < 5000); i++) {
        long child = syscall(SYS_clone, parent_settid | SIGCHLD, 0, (void *) 8, 0, 0);
        if (child == 0)
            _exit(0);
        if (child > 0)
            waitpid(child, NULL, 0);
    }
    int during = __atomic_load_n(looks, __ATOMIC_SEQ_CST) - before;
    __atomic_store_n(over, 1, __ATOMIC_SEQ_CST);
    int status = -1;
    waitpid(looker, &status, 0);
    CHECK(before > 0 && during > 0 && status == 0, "clones that fail while others look");
    munmap(shared, 4096);
}

// The end of a child sends the signal it chose only to the program that made
// it; one started since gets SIGCHLD.
static void child_signal(const char *self) {
    pid_t pid = fork();
    if (pid == 0) {
        int hold[2];
        char text[16], c;
        if (pipe(hold) < 0)
            _exit(9);
        long child = syscall(SYS_clone, SIGTERM, 0, 0, 0, 0);
        if (child == 0) {
            close(hold[1]);
            read(hold[0], &c, 1);
            _exit(0);
        }
        if (child < 0)
            _exit(9);
        snprintf(text, sizeof(text), "%d", hold[1]);
        setenv("EDGES_CHILD", text, 1);
        execl(self, "edges", (char *) NULL);
        _exit(9);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a child's own exit signal after an execve");
}

int main(int argc, char **argv) {
    if (getenv("EDGES_CHILD") != NULL) {
        close(atoi(getenv("EDGES_CHILD")));
        int status = -1;
        return waitpid(-1, &status, __WALL) <= 0 || status != 0;
    }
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
    timer_races();
    dropped_ids();
    failing_clones();
    child_signal("/proc/self/exe");
    (void) argv;
    if (failures == 0)
        printf("edges_process: ok\n");
    return failures != 0;
}
