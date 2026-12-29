// Processes, signals and locks at the edges, second part: endings,
// job control, alternate stacks, and what /proc says of a process.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// The guest's C library comes without the kernel's headers.
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAITERS 0x80000000u
#define FUTEX_OWNER_DIED 0x40000000u
#define AUTODISARM (1u << 31)
#ifndef __WALL
#define __WALL 0x40000000
#endif
#ifndef __WCLONE
#define __WCLONE 0x80000000
#endif
#ifndef __WNOTHREAD
#define __WNOTHREAD 0x20000000
#endif

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static void pause_ms(int ms) {
    struct timespec ts = {ms / 1000, ms % 1000 * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        continue;
}

static long futex(unsigned *word, int op, unsigned value, const struct timespec *timeout) {
    return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

static unsigned *shared_words(void) {
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        exit(1);
    return p;
}

static bool wait_for_word(volatile unsigned *word, unsigned value) {
    for (int i = 0; i < 500; i++) {
        if (__atomic_load_n(word, __ATOMIC_SEQ_CST) == value)
            return true;
        pause_ms(10);
    }
    return false;
}

static volatile sig_atomic_t caught;
static void count(int sig) { (void) sig; caught++; }

static void handle(int sig, void (*handler)(int), int flags) {
    struct sigaction sa = {.sa_handler = handler, .sa_flags = flags};
    sigaction(sig, &sa, NULL);
}

// --- waits ---

static int exit_three(void *arg) { (void) arg; _exit(3); }

static void *wait_other_thread(void *arg) {
    int status;
    pid_t child = *(pid_t *) arg;
    FAILS(waitpid(child, &status, __WNOTHREAD), ECHILD, "__WNOTHREAD leaves out another thread's child");
    CHECK(waitpid(child, &status, 0) == child, "a thread waits for another thread's child");
    return NULL;
}

static void *idle(void *arg) {
    *(volatile pid_t *) arg = (pid_t) syscall(SYS_gettid);
    pause_ms(200);
    return NULL;
}

static void waits(void) {
    static char stack[65536] __attribute__((aligned(16)));
    int status;
    pid_t pid = clone(exit_three, stack + sizeof(stack), 0, NULL);
    FAILS(waitpid(pid, &status, 0), ECHILD, "a child without SIGCHLD is not waited for plainly");
    CHECK(waitpid(pid, &status, __WCLONE) == pid && WEXITSTATUS(status) == 3, "__WCLONE waits for it");
    pid = clone(exit_three, stack + sizeof(stack), 0, NULL);
    CHECK(waitpid(pid, &status, __WALL) == pid, "__WALL waits for it");
    pid = fork();
    if (pid == 0)
        _exit(0);
    FAILS(waitpid(pid, &status, __WCLONE), ECHILD, "__WCLONE leaves out an ordinary child");
    pthread_t thread;
    pthread_create(&thread, NULL, wait_other_thread, &pid);
    pthread_join(thread, NULL);

    volatile pid_t tid = 0;
    pthread_create(&thread, NULL, idle, (void *) &tid);
    while (tid == 0)
        pause_ms(1);
    FAILS(waitpid(tid, &status, 0), ECHILD, "a thread is not waited for");
    pthread_join(thread, NULL);

    handle(SIGCHLD, count, SA_NOCLDWAIT);
    caught = 0;
    pid = fork();
    if (pid == 0)
        _exit(0);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        continue;
    CHECK(errno == ECHILD, "SA_NOCLDWAIT leaves nothing to wait for");
    CHECK(caught == 1, "SA_NOCLDWAIT still sends SIGCHLD");
    signal(SIGCHLD, SIG_DFL);
}

// A child that has ended does not stop or go on any more: a wait for that
// alone finds none, also one that slept as the child ended.
static void waits_without_exits(void) {
    siginfo_t info;
    pid_t pid = fork();
    if (pid == 0)
        _exit(5);
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0, "a child has ended");
    FAILS(waitid(P_ALL, 0, &info, WSTOPPED), ECHILD, "WSTOPPED of ended children");
    FAILS(waitid(P_ALL, 0, &info, WNOHANG | WCONTINUED), ECHILD, "WCONTINUED of ended children");
    FAILS(waitid(P_PID, pid, &info, WSTOPPED | WCONTINUED), ECHILD, "WSTOPPED of one that ended");
    FAILS(waitid(P_PGID, getpgrp(), &info, WSTOPPED), ECHILD, "WSTOPPED of a group that ended");
    int fd = syscall(SYS_pidfd_open, pid, 0);
    FAILS(waitid((idtype_t) 3, fd, &info, WSTOPPED), ECHILD, "WSTOPPED through a pidfd");
    close(fd);
    // Beside one that runs, the wait is for that one.
    pid_t other = fork();
    if (other == 0) {
        pause();
        _exit(0);
    }
    info.si_pid = 1;
    CHECK(waitid(P_ALL, 0, &info, WSTOPPED | WNOHANG) == 0 && info.si_pid == 0, "WSTOPPED with another that runs");
    kill(other, SIGSTOP);
    CHECK(waitid(P_ALL, 0, &info, WSTOPPED) == 0 && info.si_pid == other && info.si_status == SIGSTOP,
            "which then stops");
    kill(other, SIGKILL);
    int status;
    CHECK(waitpid(other, &status, 0) == other && WTERMSIG(status) == SIGKILL, "and is killed");
    CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 5, "the ended one is still there");

    for (int i = 0; i < 3; i++) {
        pid = fork();
        if (pid == 0) {
            if (i == 2)
                ptrace(PTRACE_TRACEME, 0, NULL, NULL);
            pause_ms(100);
            _exit(0);
        }
        fd = syscall(SYS_pidfd_open, pid, 0);
        FAILS(i == 0 ? waitid(P_ALL, 0, &info, WSTOPPED) : i == 1 ? waitid((idtype_t) 3, fd, &info, WCONTINUED) :
                waitid(P_PID, pid, &info, WSTOPPED), ECHILD, "a wait that slept as the child ended");
        close(fd);
        CHECK(waitpid(pid, &status, 0) == pid && status == 0, "its end is there to wait for");
    }
}

// --- subreaper and the parent's death ---

static void reaping(void) {
    int fds[2];
    if (pipe(fds) < 0)
        exit(1);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    pid_t child = fork();
    if (child == 0) {
        pid_t me = getpid();
        if (fork() == 0) {
            while (getppid() == me)
                pause_ms(5);
            pid_t parent = getppid();
            _exit(write(fds[1], &parent, sizeof(parent)) == sizeof(parent) ? 9 : 1);
        }
        _exit(0);
    }
    int status;
    pid_t parent = 0;
    waitpid(child, &status, 0);
    CHECK(read(fds[0], &parent, sizeof(parent)) == sizeof(parent) && parent == getpid(), "a subreaper adopts");
    CHECK(waitpid(-1, &status, 0) > 0 && WEXITSTATUS(status) == 9, "and waits for the adopted");
    prctl(PR_SET_CHILD_SUBREAPER, 0);

    // The end of a parent with PR_SET_PDEATHSIG set in the child.
    child = fork();
    if (child == 0) {
        int ready[2];
        if (pipe(ready) < 0)
            _exit(1);
        if (fork() == 0) {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGUSR2);
            sigprocmask(SIG_BLOCK, &set, NULL);
            prctl(PR_SET_PDEATHSIG, SIGUSR2);
            if (write(ready[1], "", 1) != 1)
                _exit(1);
            struct timespec limit = {5, 0};
            int sig = sigtimedwait(&set, NULL, &limit);
            _exit(write(fds[1], &sig, sizeof(sig)) != sizeof(sig));
        }
        char c;
        _exit(read(ready[0], &c, 1) != 1);
    }
    waitpid(child, &status, 0);
    int sig = 0;
    CHECK(read(fds[0], &sig, sizeof(sig)) == sizeof(sig) && sig == SIGUSR2, "PR_SET_PDEATHSIG");

    // It comes from the parent, and only to a child the parent may signal.
    for (int other_user = 0; other_user < (geteuid() == 0 ? 2 : 1); other_user++) {
        child = fork();
        if (child == 0) {
            int ready[2];
            if (pipe(ready) < 0)
                _exit(1);
            pid_t me = getpid();
            if (fork() == 0) {
                sigset_t set;
                sigemptyset(&set);
                sigaddset(&set, SIGUSR2);
                sigprocmask(SIG_BLOCK, &set, NULL);
                prctl(PR_SET_PDEATHSIG, SIGUSR2);
                if (write(ready[1], "", 1) != 1)
                    _exit(1);
                struct timespec limit = {other_user ? 1 : 5, 0};
                siginfo_t info = {0};
                int got = sigtimedwait(&set, &info, &limit);
                int fine = other_user ? got == -1 :
                    got == SIGUSR2 && info.si_code == SI_USER && info.si_pid == me && info.si_uid == getuid();
                _exit(write(fds[1], &fine, sizeof(fine)) != sizeof(fine));
            }
            char c;
            if (read(ready[0], &c, 1) != 1 || (other_user && setresuid(1001, 1001, 1001) != 0))
                _exit(1);
            _exit(0);
        }
        waitpid(child, &status, 0);
        int fine = 0;
        CHECK(read(fds[0], &fine, sizeof(fine)) == sizeof(fine) && fine,
                other_user ? "no signal from a parent that may not send it" : "the parent sends PR_SET_PDEATHSIG's");
    }
    close(fds[0]);
    close(fds[1]);
}

// What has ended is still a process until it is waited for.
static void ended(void) {
    // As the first process, this one has adopted some by now.
    while (waitpid(-1, NULL, 0) > 0)
        continue;
    pid_t first = fork();
    if (first == 0)
        _exit(1);
    pid_t second = fork();
    if (second == 0) {
        setpgid(0, 0);
        _exit(2);
    }
    siginfo_t info;
    waitid(P_PID, (id_t) first, &info, WEXITED | WNOWAIT);
    waitid(P_PID, (id_t) second, &info, WEXITED | WNOWAIT);
    CHECK(getpgid(first) == getpgrp() && getpgid(second) == second, "getpgid of an ended process");
    CHECK(getsid(first) == getsid(0), "getsid of an ended process");
    CHECK(kill(-second, 0) == 0, "kill of an ended group");
    FAILS(kill(-first, 0), ESRCH, "kill of a process's id as a group's");
    int fd = (int) syscall(SYS_pidfd_open, first, 0);
    struct pollfd poll_fd = {.fd = fd, .events = POLLIN};
    CHECK(fd >= 0 && poll(&poll_fd, 1, 0) == 1 && poll_fd.revents == POLLIN, "a pidfd of an ended process");
    CHECK(syscall(SYS_pidfd_send_signal, fd, SIGTERM, NULL, 0) == 0, "and a signal to it");
    if (geteuid() == 0) {
        pid_t other = fork();
        if (other == 0) {
            if (setuid(12345) < 0)
                _exit(2);
            _exit(syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0) == -1 && errno == EPERM ? 0 : 1);
        }
        int refused;
        waitpid(other, &refused, 0);
        CHECK(refused == 0, "which another user may not send");
    }
    int status;
    CHECK(waitpid(-1, &status, 0) == first, "a wait takes the oldest that ended");
    CHECK(waitpid(-1, &status, 0) == second, "and then the next");
    FAILS(getpgid(first), ESRCH, "getpgid after the wait");
    FAILS(syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0), ESRCH, "a signal after the wait");
    close(fd);

    // On its way to its end, with much memory to give back, it is shown too.
    int unread = 0;
    for (int i = 0; i < 10; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            size_t size = 64 << 20;
            char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (memory != MAP_FAILED)
                memset(memory, 1, size);
            _exit(0);
        }
        char state = '?';
        while (state != 'Z' && unread == 0) {
            const char *files[] = {"status", "stat"};
            for (int f = 0; f < 2; f++) {
                char path[64], text[4096];
                snprintf(path, sizeof(path), "/proc/%d/%s", pid, files[f]);
                int file = open(path, O_RDONLY);
                ssize_t n = read(file, text, sizeof(text) - 1);
                close(file);
                text[n > 0 ? n : 0] = '\0';
                char *end = strrchr(text, ')');
                if (n <= 0)
                    unread++;
                else if (f == 1 && end != NULL)
                    state = end[2];
            }
        }
        waitpid(pid, &status, 0);
    }
    CHECK(unread == 0, "stat and status of a process that is ending");
}

// --- job control ---

static void job_control(void) {
    unsigned *words = shared_words();
    // A stopped job whose shell ends is hung up and continued.
    pid_t shell = fork();
    if (shell == 0) {
        setsid();
        pid_t job = fork();
        if (job == 0) {
            setpgid(0, 0);
            alarm(20);
            handle(SIGHUP, SIG_DFL, 0);
            __atomic_store_n(&words[0], (unsigned) getpid(), __ATOMIC_SEQ_CST);
            raise(SIGSTOP);
            _exit(0);
        }
        int status;
        waitpid(job, &status, WUNTRACED);
        words[1] = WIFSTOPPED(status);
        _exit(0);
    }
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    int status;
    pid_t job;
    waitpid(shell, &status, 0);
    CHECK(words[1] == 1, "the job stopped");
    // It was adopted by init or by this process, depending on when.
    bool gone = false;
    for (int i = 0; i < 300 && !gone; i++) {
        waitpid(-1, &status, WNOHANG);
        gone = kill((pid_t) words[0], 0) < 0;
        pause_ms(10);
    }
    CHECK(gone, "a stopped job that lost its shell is hung up");
    if (!gone)
        kill((pid_t) words[0], SIGKILL);
    prctl(PR_SET_CHILD_SUBREAPER, 0);

    // SIGTSTP does not stop a process of an orphaned group, SIGSTOP does.
    pid_t leader = fork();
    if (leader == 0) {
        setsid();
        handle(SIGTSTP, SIG_DFL, 0);
        raise(SIGTSTP);
        words[2] = 1;
        _exit(0);
    }
    CHECK(waitpid(leader, &status, WUNTRACED) == leader && WIFEXITED(status) && words[2] == 1,
            "SIGTSTP is nothing to an orphaned group");
    if (WIFSTOPPED(status)) {
        kill(leader, SIGKILL);
        waitpid(leader, &status, 0);
    }

    // A continue takes a pending stop back, and a stop a pending continue.
    sigset_t set, pending;
    sigemptyset(&set);
    sigaddset(&set, SIGTSTP);
    sigaddset(&set, SIGCONT);
    sigprocmask(SIG_BLOCK, &set, NULL);
    kill(getpid(), SIGTSTP);
    kill(getpid(), SIGCONT);
    sigpending(&pending);
    CHECK(!sigismember(&pending, SIGTSTP) && sigismember(&pending, SIGCONT), "SIGCONT takes SIGTSTP back");
    kill(getpid(), SIGTSTP);
    sigpending(&pending);
    CHECK(sigismember(&pending, SIGTSTP) && !sigismember(&pending, SIGCONT), "SIGTSTP takes SIGCONT back");
    kill(getpid(), SIGCONT);
    struct timespec none = {0, 0};
    sigtimedwait(&set, NULL, &none);
    sigprocmask(SIG_UNBLOCK, &set, NULL);

    // A signal sent while a process is stopped is taken when it goes on,
    // before it runs any further.
    job = fork();
    if (job == 0) {
        handle(SIGUSR1, count, 0);
        caught = 0;
        kill(getpid(), SIGSTOP);
        _exit(caught == 1 ? 0 : 1);
    }
    waitpid(job, &status, WUNTRACED);
    kill(job, SIGUSR1);
    kill(job, SIGCONT);
    CHECK(waitpid(job, &status, 0) == job && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "a signal sent to a stopped process comes first");
    munmap(words, 4096);
}

// --- alternate stacks ---

static volatile unsigned stack_flags;
static volatile int stack_set;
static char alternate[65536], another[65536];

static void on_alternate(int sig) {
    (void) sig;
    stack_t old, new = {.ss_sp = another, .ss_size = sizeof(another)};
    sigaltstack(NULL, &old);
    stack_flags = (unsigned) old.ss_flags;
    stack_set = sigaltstack(&new, NULL) == 0 ? 0 : errno;
    caught++;
}

static void on_overflow(int sig) {
    char here;
    _exit(sig == SIGSEGV && &here >= alternate && &here < alternate + sizeof(alternate) ? 42 : 1);
}

static void alternate_stacks(void) {
    stack_t ss = {.ss_sp = alternate, .ss_size = sizeof(alternate)}, old;
    CHECK(sigaltstack(&ss, NULL) == 0, "sigaltstack");
    handle(SIGUSR1, on_alternate, SA_ONSTACK);
    raise(SIGUSR1);
    CHECK(stack_flags == SS_ONSTACK, "SS_ONSTACK in a handler on the alternate stack");
    CHECK(stack_set == EPERM, "the stack in use cannot be changed");

    ss.ss_flags = (int) AUTODISARM;
    CHECK(sigaltstack(&ss, NULL) == 0, "sigaltstack with SS_AUTODISARM");
    sigaltstack(NULL, &old);
    CHECK((unsigned) old.ss_flags == AUTODISARM, "SS_AUTODISARM is told");
    raise(SIGUSR1);
    CHECK(stack_flags == SS_DISABLE, "SS_AUTODISARM takes the stack away in the handler");
    CHECK(stack_set == 0, "so that it can be changed there");
    sigaltstack(NULL, &old);
    CHECK((unsigned) old.ss_flags == AUTODISARM && old.ss_sp == alternate, "and the return puts it back");

    ss.ss_flags = 64;
    FAILS(sigaltstack(&ss, NULL), EINVAL, "sigaltstack with an unknown flag");
    ss.ss_flags = 0;
    ss.ss_size = 1024;
    FAILS(sigaltstack(&ss, NULL), ENOMEM, "sigaltstack too small");

    // A handler without room for its frame: SIGSEGV instead, on the stack
    // that its own handler has.
    pid_t pid = fork();
    if (pid == 0) {
        ss.ss_size = sizeof(alternate);
        sigaltstack(&ss, NULL);
        handle(SIGSEGV, on_overflow, SA_ONSTACK);
        handle(SIGUSR1, count, 0);
        char *small = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        kill(getpid(), 0);
#if defined(__aarch64__)
        register long x0 __asm__("x0") = getpid();
        register long x1 __asm__("x1") = SIGUSR1;
        register long x8 __asm__("x8") = SYS_kill;
        __asm__ volatile("mov sp, %3\n svc #0\n" : "+r"(x0) : "r"(x1), "r"(x8), "r"(small + 4096) : "memory");
#elif defined(__x86_64__)
        long ret;
        __asm__ volatile("mov %4, %%rsp\n syscall\n" : "=a"(ret)
                : "a"((long) SYS_kill), "D"((long) getpid()), "S"((long) SIGUSR1), "r"(small + 4096)
                : "rcx", "r11", "memory");
#endif
        _exit(2);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42,
            "no room for a frame gives SIGSEGV on the alternate stack");
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
}

// --- signal numbers and groups that are not there ---

static void sending(void) {
    FAILS(kill(-0x7ffffff0, 0), ESRCH, "kill of a group that is not there");
    // Neither signal can be kept in a handler's mask.
    struct sigaction sa = {.sa_handler = count}, old;
    sigfillset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR1, NULL, &old);
    CHECK(!sigismember(&old.sa_mask, SIGKILL) && !sigismember(&old.sa_mask, SIGSTOP),
            "SIGKILL and SIGSTOP leave a handler's mask");
    handle(SIGUSR1, count, SA_RESETHAND);
    raise(SIGUSR1);
    sigaction(SIGUSR1, NULL, &old);
    CHECK(old.sa_handler == SIG_DFL, "SA_RESETHAND");
}

// A signal number that is none is looked at after the process it is for, and
// SIGKILL goes before what a stopped process has waiting.
static void odd_signals(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pause();
        _exit(0);
    }
    int fd = (int) syscall(SYS_pidfd_open, pid, 0), status;
    siginfo_t info = {.si_code = SI_QUEUE};
    FAILS(kill(pid, 65), EINVAL, "kill with signal 65");
    FAILS(kill(pid, -1), EINVAL, "kill with signal -1");
    FAILS(syscall(SYS_tgkill, pid, pid, 65), EINVAL, "tgkill with signal 65");
    FAILS(syscall(SYS_rt_sigqueueinfo, pid, 65, &info), EINVAL, "rt_sigqueueinfo with signal 65");
    FAILS(syscall(SYS_pidfd_send_signal, fd, 65, NULL, 0), EINVAL, "pidfd_send_signal with signal 65");
    FAILS(kill(-getpgrp(), 65), EINVAL, "kill of a group with signal 65");

    kill(pid, SIGSTOP);
    CHECK(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status), "the process stops");
    kill(pid, SIGTERM);
    syscall(SYS_tgkill, pid, pid, SIGQUIT);
    kill(pid, SIGKILL);
    struct pollfd poll_fd = {.fd = fd};
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0 && info.si_status == SIGKILL,
            "SIGKILL goes before SIGQUIT");
    CHECK(poll(&poll_fd, 1, 0) == 0, "a pidfd before the wait");
    waitpid(pid, &status, 0);
    // POLLHUP came with Linux 6.9.
    poll_fd.events = POLLIN;
    CHECK(poll(&poll_fd, 1, 1000) == 1 && (poll_fd.revents & ~POLLHUP) == POLLIN, "a pidfd after the wait");
#ifdef __aarch64__
    CHECK(poll_fd.revents & POLLHUP, "which is hung up");
#endif
    info = (siginfo_t) {.si_code = SI_QUEUE};
    FAILS(kill(pid, 65), ESRCH, "kill of no process with signal 65");
    FAILS(kill(-pid, 65), ESRCH, "kill of no group with signal 65");
    FAILS(syscall(SYS_tgkill, pid, pid, 65), ESRCH, "tgkill of no thread with signal 65");
    FAILS(syscall(SYS_rt_sigqueueinfo, pid, 65, &info), ESRCH, "rt_sigqueueinfo of no process with signal 65");
    FAILS(syscall(SYS_pidfd_send_signal, fd, 65, NULL, 0), ESRCH, "pidfd_send_signal of no process with signal 65");
    close(fd);
}

// A signal that ends the process does so also while it waits for that signal,
// unless it is blocked, or would leave a core.
static void waiting_for_the_end(void) {
    const struct { int sig; bool block, handled, taken; } cases[] = {
        {SIGALRM, false, false, false}, {SIGRTMIN + 1, false, false, false},
        {SIGALRM, true, false, true}, {SIGALRM, false, true, true},
        {SIGQUIT, false, false, true}, {SIGCHLD, true, false, true},
    };
    struct rlimit none = {0, 0};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int ready[2];
        if (pipe(ready) < 0)
            exit(1);
        pid_t pid = fork();
        if (pid == 0) {
            setrlimit(RLIMIT_CORE, &none);
            caught = 0;
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, cases[i].sig);
            if (cases[i].block)
                sigprocmask(SIG_BLOCK, &set, NULL);
            if (cases[i].handled)
                handle(cases[i].sig, count, 0);
            struct timespec limit = {5, 0};
            if (write(ready[1], "", 1) != 1)
                _exit(1);
            _exit(sigtimedwait(&set, NULL, &limit) == cases[i].sig && caught == 0 ? 42 : 1);
        }
        char c;
        int status;
        CHECK(read(ready[0], &c, 1) == 1, "the waiting process");
        pause_ms(100);
        kill(pid, cases[i].sig);
        waitpid(pid, &status, 0);
        CHECK(cases[i].taken ? WIFEXITED(status) && WEXITSTATUS(status) == 42 :
                WIFSIGNALED(status) && WTERMSIG(status) == cases[i].sig, "sigtimedwait and a signal's action");
        if (failures)
            printf("  case %u, status %#x\n", i, status);
        close(ready[0]);
        close(ready[1]);
    }
}

// --- priority-inheritance locks ---

static void *spin(void *arg) {
    (void) arg;
    for (volatile unsigned long i = 0;; i = i + 1)
        continue;
    return NULL;
}

static unsigned *lock_word;
static volatile long lock_result;
static volatile int holder_tid;

static void *take_and_give(void *arg) {
    (void) arg;
    lock_result = futex(lock_word, FUTEX_LOCK_PI, 0, NULL) == 0 ? 0 : errno;
    holder_tid = (int) syscall(SYS_gettid);
    if (lock_result == 0 && (*lock_word & 0x3fffffff) != (unsigned) holder_tid)
        lock_result = -1;
    if (lock_result == 0 && futex(lock_word, FUTEX_UNLOCK_PI, 0, NULL) < 0)
        lock_result = -2;
    return NULL;
}

static void inheritance_locks(void) {
    unsigned self = (unsigned) syscall(SYS_gettid);
    lock_word = shared_words();
    errno = 0;
    CHECK(futex(lock_word, FUTEX_LOCK_PI, 0, NULL) == 0 && *lock_word == self, "FUTEX_LOCK_PI of a free lock");
    FAILS(futex(lock_word, FUTEX_LOCK_PI, 0, NULL), EDEADLK, "FUTEX_LOCK_PI of one's own lock");
    pthread_t thread;
    lock_result = 99;
    handle(SIGUSR1, count, 0);
    pthread_create(&thread, NULL, take_and_give, NULL);
    CHECK(wait_for_word(lock_word, self | FUTEX_WAITERS), "a waiter marks the lock");
    // No handler ends the wait, with SA_RESTART or not.
    caught = 0;
    pause_ms(50);
    pthread_kill(thread, SIGUSR1);
    pause_ms(150);
    CHECK(lock_result == 99 && caught == 1, "a handler does not end a lock's wait");
    CHECK(futex(lock_word, FUTEX_UNLOCK_PI, 0, NULL) == 0, "FUTEX_UNLOCK_PI");
    pthread_join(thread, NULL);
    CHECK(lock_result == 0, "the lock is handed to its waiter");
    CHECK((*lock_word & ~FUTEX_WAITERS) == 0, "and is free in the end");
    *lock_word = 0;
    FAILS(futex(lock_word, FUTEX_UNLOCK_PI, 0, NULL), EPERM, "FUTEX_UNLOCK_PI of a lock not held");
    CHECK(futex(lock_word, FUTEX_TRYLOCK_PI, 0, NULL) == 0 && *lock_word == self, "FUTEX_TRYLOCK_PI");

    // Held by another process, with a deadline.
    pid_t pid = fork();
    if (pid == 0) {
        struct timespec at;
        clock_gettime(CLOCK_REALTIME, &at);
        if (futex(lock_word, FUTEX_TRYLOCK_PI, 0, NULL) == 0 || errno != EAGAIN)
            _exit(1);
        if (futex(lock_word, FUTEX_LOCK_PI, 0, &at) == 0 || errno != ETIMEDOUT)
            _exit(2);
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a lock another process holds");
    if (status != 0)
        printf("  status %#x\n", status);
    *lock_word = 0;

    // The C library's own: with an owner that ends holding it.
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    CHECK(pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) == 0, "PTHREAD_PRIO_INHERIT");
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutex_t *mutex = (pthread_mutex_t *) shared_words();
    pthread_mutex_init(mutex, &attr);
    unsigned *held = shared_words();
    pid = fork();
    if (pid == 0) {
        pthread_mutex_lock(mutex);
        __atomic_store_n(held, 1, __ATOMIC_SEQ_CST);
        pause_ms(200);
        _exit(0);
    }
    wait_for_word(held, 1);
    CHECK(pthread_mutex_lock(mutex) == EOWNERDEAD, "a robust lock whose owner ended");
    CHECK(pthread_mutex_consistent(mutex) == 0 && pthread_mutex_unlock(mutex) == 0, "made consistent");
    CHECK(pthread_mutex_lock(mutex) == 0 && pthread_mutex_unlock(mutex) == 0, "and used again");
    waitpid(pid, &status, 0);
}

// --- exec from a thread, and what stays ---

static void *run_program(void *arg) {
    char *argv[] = {arg, "after-exec", NULL};
    execv("/proc/self/exe", argv);
    return NULL;
}

static int after_exec(void) {
    sigset_t mask, pending;
    sigprocmask(SIG_BLOCK, NULL, &mask);
    sigpending(&pending);
    struct sigaction usr1, usr2;
    sigaction(SIGUSR1, NULL, &usr1);
    sigaction(SIGUSR2, NULL, &usr2);
    stack_t ss;
    sigaltstack(NULL, &ss);
    if (getpid() != syscall(SYS_gettid))
        return 10;
    if (!sigismember(&mask, SIGTERM) || !sigismember(&pending, SIGTERM))
        return 11;
    if (usr1.sa_handler != SIG_DFL || usr2.sa_handler != SIG_IGN)
        return 12;
    if (ss.ss_flags != SS_DISABLE)
        return 13;
    timer_t none = 0;
    struct itimerspec left;
    if (syscall(SYS_timer_gettime, none, &left) == 0)
        return 14;
    return alarm(0) > 0 ? 0 : 15;
}

static void across_exec(char *self) {
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGTERM);
        sigprocmask(SIG_BLOCK, &set, NULL);
        kill(getpid(), SIGTERM);
        handle(SIGUSR1, count, 0);
        signal(SIGUSR2, SIG_IGN);
        stack_t ss = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
        sigaltstack(&ss, NULL);
        struct sigevent event = {.sigev_notify = SIGEV_NONE};
        timer_t timer;
        timer_create(CLOCK_MONOTONIC, &event, &timer);
        alarm(30);
        pthread_t thread;
        pthread_create(&thread, NULL, run_program, self);
        pause_ms(10000);
        _exit(1);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0, "an execve from a second thread");
    if (status != 0)
        printf("  status %#x\n", status);
}

// --- vfork ---

static void vfork_and_signals(void) {
    caught = 0;
    handle(SIGUSR1, count, 0);
    volatile unsigned *word = shared_words();
    pid_t parent = getpid();
    pid_t pid = vfork();
    if (pid == 0) {
        kill(parent, SIGUSR1);
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
        word[0] = 1;
        _exit(0);
    }
    CHECK(word[0] == 1, "a signal does not end vfork's wait");
    CHECK(caught == 1, "and is taken after it");
    int status;
    waitpid(pid, &status, 0);
}

// --- exit codes when several threads end the process ---

static void *exits(void *arg) { _exit((int) (long) arg); }

static void exit_races(void) {
    bool good = true;
    for (int i = 0; i < 20; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            pthread_t threads[4];
            for (long t = 0; t < 4; t++)
                pthread_create(&threads[t], NULL, exits, (void *) (t + 20));
            pause_ms(5000);
            _exit(1);
        }
        int status;
        waitpid(pid, &status, 0);
        good &= WIFEXITED(status) && WEXITSTATUS(status) >= 20 && WEXITSTATUS(status) < 24;
    }
    CHECK(good, "an exit code of one of the threads");
}

// --- /proc ---

static void proc_files(void) {
    signal(SIGUSR1, SIG_IGN);
    handle(SIGUSR2, count, 0);
    char text[2048] = "";
    int fd = open("/proc/self/stat", O_RDONLY);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    CHECK(n > 0, "/proc/self/stat");
    char *p = strrchr(text, ')');
    int fields = 2;
    unsigned long long value[64] = {0};
    for (p = p ? strtok(p + 1, " \n") : NULL; p != NULL && fields < 63; p = strtok(NULL, " \n"))
        value[++fields] = strtoull(p, NULL, 10);
    CHECK(fields == 52, "/proc/self/stat has 52 fields");
    CHECK(value[18] == 20 && value[19] == 0, "priority and nice in stat");
    CHECK(value[33] & 1ull << (SIGUSR1 - 1), "an ignored signal in stat");
    CHECK(value[34] & 1ull << (SIGUSR2 - 1), "a caught signal in stat");
    CHECK(value[48] != 0 && value[49] > value[48], "the arguments' addresses in stat");
    signal(SIGUSR1, SIG_DFL);

    // A directory of a process that is gone names no other.
    pid_t pid = fork();
    if (pid == 0) {
        pause();
        _exit(0);
    }
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d", pid);
    int dir = open(path, O_DIRECTORY);
    CHECK(syscall(SYS_pidfd_send_signal, dir, 0, NULL, 0) == 0, "a signal through /proc/PID");
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    FAILS(syscall(SYS_pidfd_send_signal, dir, 0, NULL, 0), ESRCH, "and to a process that is gone");
    close(dir);
}

// --- resources ---

static void usage(void) {
    pid_t pid = fork();
    if (pid == 0) {
        size_t size = 32 << 20;
        memset(mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 1, size);
        struct rusage self;
        getrusage(RUSAGE_SELF, &self);
        _exit(self.ru_maxrss >= 32 << 10 && self.ru_maxrss < 80 << 10 ? 0 : 1);
    }
    int status;
    struct rusage child, children;
    CHECK(wait4(pid, &status, 0, &child) == pid && status == 0, "ru_maxrss of itself");
    CHECK(child.ru_maxrss >= 32 << 10, "ru_maxrss from wait4");
    getrusage(RUSAGE_CHILDREN, &children);
    CHECK(children.ru_maxrss >= child.ru_maxrss, "ru_maxrss of the children");
}

// --- seccomp ---

struct insn { unsigned short code; unsigned char jt, jf; unsigned k; };
struct prog { unsigned short len; struct insn *insns; };
#define SET_FILTER 1
#define TSYNC 1
#define RET_KILL 0x80000000u
#define RET_TRAP 0x00030000u
#define RET_ERRNO 0x00050000u
#define RET_ALLOW 0x7fff0000u

// Answers with the call nr, and lets the others pass.
static long refuse(int nr, unsigned answer, unsigned flags) {
    struct insn insns[] = {
        {0x20, 0, 0, 0},               // the call's number
        {0x15, 0, 1, (unsigned) nr},   // is it nr?
        {0x06, 0, 0, answer},
        {0x06, 0, 0, RET_ALLOW},
    };
    struct prog prog = {4, insns};
    return syscall(SYS_seccomp, SET_FILTER, flags, &prog);
}

static int seccomp_before; // not 0 where the tests run under a filter already
static volatile int trapped_errno, trapped_call;
static void on_trap(int sig, siginfo_t *info, void *context) {
    (void) sig;
    (void) context;
    trapped_errno = info->si_errno;
    trapped_call = info->si_code == 1 ? info->si_syscall : -1;
}

static void *asks_group(void *arg) {
    int *pipe_end = arg;
    char c;
    if (read(pipe_end[0], &c, 1) != 1)
        return NULL;
    errno = 0;
    return (void *) (long) (syscall(SYS_getpgid, 0) == -1 ? errno : 0);
}

static int seccomp_child(int which, char *self) {
    if (which != 5 && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
        return 1;
    errno = 0;
    switch (which) {
        case 0: { // an error of the filter's choice, in a child too, and the strictest answer counts
            if (refuse(SYS_getpgid, RET_ERRNO | 77, 0) != 0 || syscall(SYS_getpgid, 0) != -1 || errno != 77)
                return 2;
            if (refuse(SYS_getpgid, RET_ALLOW, 0) != 0 || syscall(SYS_getpgid, 0) != -1 || errno != 77)
                return 3;
            if (prctl(21, 0, 0, 0, 0) != 2)
                return 4;
            pid_t pid = fork();
            if (pid == 0)
                _exit(syscall(SYS_getpgid, 0) == -1 && errno == 77 ? 0 : 1);
            int status;
            waitpid(pid, &status, 0);
            if (status != 0)
                return 5;
            char *argv[] = {self, "after-seccomp", NULL};
            execv("/proc/self/exe", argv);
            return 6;
        }
        case 1: { // SIGSYS that a handler takes
            struct sigaction sa = {.sa_sigaction = on_trap, .sa_flags = SA_SIGINFO};
            sigaction(SIGSYS, &sa, NULL);
            if (refuse(SYS_getpgid, RET_TRAP | 5, 0) != 0)
                return 2;
            syscall(SYS_getpgid, 0);
            return trapped_errno == 5 && trapped_call == SYS_getpgid ? 0 : 3;
        }
        case 2: // the end
            refuse(SYS_getpgid, RET_KILL, 0);
            syscall(SYS_getpgid, 0);
            return 2;
        case 3: { // every thread at once
            int fds[2];
            pthread_t thread;
            void *result = NULL;
            if (pipe(fds) < 0)
                return 2;
            pthread_create(&thread, NULL, asks_group, fds);
            if (refuse(SYS_getpgid, RET_ERRNO | 78, TSYNC) != 0 || write(fds[1], "", 1) != 1)
                return 3;
            pthread_join(thread, &result);
            return (long) result == 78 ? 0 : 4;
        }
        case 4: // strict: read, write, exit
            if (prctl(22, 1, 0, 0, 0) != 0)
                return 2;
            if (write(1, "", 0) != 0)
                return 3;
            syscall(SYS_getpid);
            return 4;
        case 5: { // programs that are none
            struct insn insns[] = {{0x20, 0, 0, 0}, {0x06, 0, 0, RET_ALLOW}};
            struct prog prog = {2, insns};
            prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
            insns[0].k = 64; // past the call's data
            if (syscall(SYS_seccomp, SET_FILTER, 0, &prog) != -1 || errno != EINVAL)
                return 2;
            insns[0] = (struct insn) {0x05, 0, 0, 1}; // a jump past the end
            if (syscall(SYS_seccomp, SET_FILTER, 0, &prog) != -1 || errno != EINVAL)
                return 3;
            insns[0] = (struct insn) {0x20, 0, 0, 0};
            prog.len = 1; // no return
            if (syscall(SYS_seccomp, SET_FILTER, 0, &prog) != -1 || errno != EINVAL)
                return 4;
            prog.len = 0;
            if (syscall(SYS_seccomp, SET_FILTER, 0, &prog) != -1 || errno != EINVAL)
                return 5;
            return prctl(21, 0, 0, 0, 0) == seccomp_before ? 0 : 6;
        }
    }
    return 1;
}

static void seccomp_filters(char *self) {
    static const char *what[] = {"a filter's error", "SECCOMP_RET_TRAP", "SECCOMP_RET_KILL_PROCESS",
        "SECCOMP_FILTER_FLAG_TSYNC", "strict mode", "filters that are refused"};
    seccomp_before = prctl(21, 0, 0, 0, 0);
    for (int i = 0; i < 6; i++) {
        if (i == 4 && seccomp_before != 0)
            continue; // strict mode is for a program without one
        pid_t pid = fork();
        if (pid == 0)
            syscall(SYS_exit_group, seccomp_child(i, self));
        int status, want = i == 2 ? SIGSYS : i == 4 ? SIGKILL : 0;
        waitpid(pid, &status, 0);
        CHECK(want != 0 ? WIFSIGNALED(status) && WTERMSIG(status) == want : status == 0, what[i]);
        if (WIFEXITED(status) && status != 0)
            printf("  exit code %d\n", WEXITSTATUS(status));
    }
}

// --- which calls a handler ends ---

static int wait_fds[2], sem_id, queue_id;
static mqd_t posix_queue;
static char fifo_path[64];

static long blocked_read(void) { char c; return read(wait_fds[0], &c, 1); }
static long blocked_wait(void) { int s; return waitpid(-1, &s, 0); }
static long blocked_semop(void) { struct sembuf op = {0, -1, 0}; return semop(sem_id, &op, 1); }
static long blocked_msgrcv(void) { struct { long t; char c[8]; } m; return msgrcv(queue_id, &m, 8, 0, 0); }
static long blocked_mq(void) { char m[64]; return mq_receive(posix_queue, m, sizeof(m), NULL); }
static long blocked_poll(void) { struct pollfd p = {wait_fds[0], POLLIN, 0}; return poll(&p, 1, 2000); }
static long blocked_sleep(void) { struct timespec ts = {2, 0}; return nanosleep(&ts, NULL); }
static long blocked_futex(void) { static unsigned word; return futex(&word, FUTEX_WAIT, 0, NULL); }
static long blocked_open(void) { return open(fifo_path, O_RDONLY); }
static long blocked_sigwait(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    // The C library's own begins again after EINTR.
    return syscall(SYS_rt_sigtimedwait, &set, NULL, NULL, 8);
}

// 0 for a call that ended with EINTR, 1 for one that went on.
static int restarts(long (*call)(void), int flags) {
    unsigned *words = shared_words();
    pid_t pid = fork();
    if (pid == 0) {
        handle(SIGUSR1, count, flags);
        pid_t child = fork(); // for blocked_wait
        if (child == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            pause_ms(5000);
            _exit(0);
        }
        words[0] = 1;
        errno = 0;
        long result = call();
        words[1] = result == -1 && errno == EINTR ? 1 : 2;
        kill(child, SIGKILL);
        _exit(0);
    }
    wait_for_word(words, 1);
    pause_ms(60);
    kill(pid, SIGUSR1);
    int result = -1;
    for (int i = 0; i < 25 && words[1] == 0; i++)
        pause_ms(10);
    result = words[1] == 0 ? 1 : words[1] == 1 ? 0 : -1;
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    munmap(words, 4096);
    return result;
}

static void restarting(void) {
    if (pipe(wait_fds) < 0)
        exit(1);
    sem_id = semget(IPC_PRIVATE, 1, 0600);
    semctl(sem_id, 0, SETVAL, 0);
    queue_id = msgget(IPC_PRIVATE, 0600);
    struct mq_attr attr = {.mq_maxmsg = 2, .mq_msgsize = 64};
    char name[32];
    snprintf(name, sizeof(name), "/edges%d", (int) getpid());
    posix_queue = mq_open(name, O_RDWR | O_CREAT, 0600, &attr);
    mq_unlink(name);
    snprintf(fifo_path, sizeof(fifo_path), "/tmp/edges_proc2.%d", (int) getpid());
    mkfifo(fifo_path, 0600);
    static const struct { const char *name; long (*call)(void); int restarts; } calls[] = {
        {"read", blocked_read, 1},
        {"waitpid", blocked_wait, 1},
        {"futex", blocked_futex, 1},
        {"open of a FIFO", blocked_open, 1},
        {"mq_receive", blocked_mq, 1},
        {"semop", blocked_semop, 0},
        {"msgrcv", blocked_msgrcv, 0},
        {"poll", blocked_poll, 0},
        {"nanosleep", blocked_sleep, 0},
        {"sigwaitinfo", blocked_sigwait, 0},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        int with = restarts(calls[i].call, SA_RESTART), without = restarts(calls[i].call, 0);
        CHECK(with == calls[i].restarts, calls[i].name);
        CHECK(without == 0, calls[i].name);
        if (with != calls[i].restarts || without != 0)
            printf("  %s: SA_RESTART %d, without %d\n", calls[i].name, with, without);
    }
    unlink(fifo_path);
    semctl(sem_id, 0, IPC_RMID);
    msgctl(queue_id, IPC_RMID, NULL);
    if (posix_queue != (mqd_t) -1)
        mq_close(posix_queue);
    close(wait_fds[0]);
    close(wait_fds[1]);
}

// --- timers, clocks, and queued signals ---

static void timers(void) {
    // A timer's signal that waits counts the periods missed.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    sigprocmask(SIG_BLOCK, &set, NULL);
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN};
    event.sigev_value.sival_int = 1234;
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0, "timer_create");
    struct itimerspec its = {{0, 10000000}, {0, 10000000}};
    timer_settime(timer, 0, &its, NULL);
    pause_ms(205);
    siginfo_t info;
    struct timespec limit = {1, 0};
    CHECK(sigtimedwait(&set, &info, &limit) == SIGRTMIN && info.si_code == SI_TIMER &&
            info.si_value.sival_int == 1234, "a timer's signal");
    CHECK(info.si_overrun >= 10 && info.si_overrun <= 40, "si_overrun");
    CHECK(timer_getoverrun(timer) == info.si_overrun, "timer_getoverrun");
    // One more waits as the timer is deleted, and goes with it (Linux 6.13):
    // unblocked at the end of this part, it would end the program.
    pause_ms(50);
    sigset_t pending;
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGRTMIN), "the timer's next signal");
    union sigval own = {.sival_int = 7};
    CHECK(sigqueue(getpid(), SIGRTMIN, own) == 0, "and one of the program's");
    timer_delete(timer);
    CHECK(sigtimedwait(&set, &info, &limit) == SIGRTMIN && info.si_code == SI_QUEUE && info.si_value.sival_int == 7,
            "which is all that is left");
    struct timespec soon = {0, 50000000};
    FAILS(sigtimedwait(&set, &info, &soon), EAGAIN, "nothing of a deleted timer");

    // A sleep on the process's CPU clock ends as another thread works.
    struct timespec before, after, cpu = {0, 30000000};
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t thread;
        pthread_create(&thread, NULL, spin, NULL);
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &before);
        int err = clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, 0, &cpu, NULL);
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &after);
        long passed = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000;
        _exit(err != 0 ? 1 : passed < 29 ? 2 : 0);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a sleep on the process's CPU clock");
    if (status != 0)
        printf("  status %#x\n", status);
    CHECK(clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0, &cpu, NULL) == EINVAL, "none on the thread's own");

    // setitimer: a signal of CPU time, and what is left.
    struct itimerval virtual = {{0, 0}, {0, 20000}}, left;
    caught = 0;
    handle(SIGVTALRM, count, 0);
    setitimer(ITIMER_VIRTUAL, &virtual, NULL);
    clock_gettime(CLOCK_MONOTONIC, &before);
    do {
        for (volatile int i = 0; i < 100000; i = i + 1)
            continue;
        clock_gettime(CLOCK_MONOTONIC, &after);
    } while (caught == 0 && after.tv_sec - before.tv_sec < 5);
    CHECK(caught == 1, "ITIMER_VIRTUAL");
    getitimer(ITIMER_VIRTUAL, &left);
    if (caught != 1) {
        struct rusage self;
        getrusage(RUSAGE_SELF, &self);
        printf("  caught %d, left %ld us, user %ld us, system %ld us\n", (int) caught, (long) left.it_value.tv_usec,
                (long) self.ru_utime.tv_usec, (long) self.ru_stime.tv_usec);
    }
    CHECK(left.it_value.tv_sec == 0 && left.it_value.tv_usec == 0, "and none left");

    // More signals than RLIMIT_SIGPENDING allows are refused.
    pid = fork();
    if (pid == 0) {
        struct rlimit few = {0, 0};
        setrlimit(RLIMIT_SIGPENDING, &few);
        union sigval value = {.sival_int = 1};
        int refused = sigqueue(getpid(), SIGRTMIN, value) == -1 && errno == EAGAIN;
        // kill goes through all the same.
        int sent = kill(getpid(), SIGRTMIN) == 0 && sigtimedwait(&set, NULL, &limit) == SIGRTMIN;
        _exit(refused ? sent ? 0 : 2 : 1);
    }
    waitpid(pid, &status, 0);
    CHECK(status == 0, "RLIMIT_SIGPENDING");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "after-exec") == 0)
        return after_exec();
    if (argc > 1 && strcmp(argv[1], "after-seccomp") == 0)
        return syscall(SYS_getpgid, 0) == -1 && errno == 77 ? 0 : 7;
    alarm(100);
    setvbuf(stdout, NULL, _IONBF, 0);
    waits();
    waits_without_exits();
    reaping();
    ended();
    job_control();
    alternate_stacks();
    sending();
    odd_signals();
    waiting_for_the_end();
    inheritance_locks();
    across_exec(argv[0]);
    vfork_and_signals();
    exit_races();
    proc_files();
    restarting();
    timers();
    usage();
    seccomp_filters(argv[0]);
    if (failures)
        return 1;
    puts("edges_proc2: ok");
    return 0;
}
