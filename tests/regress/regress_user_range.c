// Guest pointers whose range wraps past 2^64, ends exactly at 2^64, or lies
// beyond the 48-bit address space fail with EFAULT (or SIGSEGV for
// rt_sigreturn), as on Linux. The emulator's copy loops used to stop before
// their first iteration for such ranges and report success without copying,
// which handed host stack and heap contents to the guest, and an address in
// the top page of the 64-bit space was copied as a whole page whatever the
// length asked for.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long efault(long res) {
    return res == -1 && errno == EFAULT;
}

static void sigmask_reads(void) {
    uint64_t set = 0;
    errno = 0;
    check(efault(syscall(SYS_rt_sigprocmask, SIG_BLOCK, (void *) (uintptr_t) -8, NULL, 8)),
        "rt_sigprocmask, set ending at 2^64: EFAULT");
    errno = 0;
    check(efault(syscall(SYS_rt_sigprocmask, SIG_BLOCK, (void *) (uintptr_t) -4, NULL, 8)),
        "rt_sigprocmask, set wrapping past 2^64: EFAULT");
    errno = 0;
    check(efault(syscall(SYS_rt_sigprocmask, SIG_BLOCK, (void *) ((uintptr_t) &set | (1ULL << 52)), NULL, 8)),
        "rt_sigprocmask, set above the 48-bit space: EFAULT");
    uint64_t old = 1;
    errno = 0;
    check(efault(syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, (void *) (uintptr_t) -4, 8)),
        "rt_sigprocmask, old set wrapping past 2^64: EFAULT");
    check(syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, &old, 8) == 0 && old == 0, "signal mask unchanged");
}

static void clock_writes(void) {
    errno = 0;
    check(efault(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (void *) (uintptr_t) -16)),
        "clock_gettime, result ending at 2^64: EFAULT");
    errno = 0;
    check(efault(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (void *) (uintptr_t) -8)),
        "clock_gettime, result wrapping past 2^64: EFAULT");
}

// A mapping in the top page of the 48-bit space; the same page number in the
// top page of the 64-bit space was once copied whole into an 8-byte buffer.
static void top_page(void) {
    void *want = (void *) 0xfffffffff000ULL;
    void *p = mmap(want, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != want) {
        if (p != MAP_FAILED)
            munmap(p, 4096);
        printf("  skip top page: cannot map %p\n", want);
        return;
    }
    errno = 0;
    check(efault(syscall(SYS_rt_sigprocmask, SIG_BLOCK, (void *) (uintptr_t) 0xfffffffffffff000ULL, NULL, 8)),
        "rt_sigprocmask, set in the top 64-bit page: EFAULT");
    munmap(p, 4096);
}

static void mqueue(void) {
    const char *name = "/regress_user_range";
    mq_unlink(name);
    struct mq_attr attr = {.mq_maxmsg = 4, .mq_msgsize = 64};
    mqd_t q = mq_open(name, O_CREAT | O_RDWR | O_NONBLOCK, 0600, &attr);
    if (q == (mqd_t) -1) {
        printf("  skip message queue: mq_open: %s\n", strerror(errno));
        return;
    }
    errno = 0;
    check(efault(syscall(SYS_mq_timedsend, q, (void *) (uintptr_t) -16, 16, 0, NULL)),
        "mq_timedsend, message ending at 2^64: EFAULT");
    errno = 0;
    check(efault(syscall(SYS_mq_timedsend, q, (void *) (uintptr_t) -16, 64, 0, NULL)),
        "mq_timedsend, message wrapping past 2^64: EFAULT");
    struct mq_attr now;
    check(mq_getattr(q, &now) == 0 && now.mq_curmsgs == 0, "nothing was queued");
    mq_close(q);
    mq_unlink(name);
}

#define MAGIC19 0x1919191919191919UL
#define MAGIC20 0x2020202020202020UL
#define MAGIC21 0x2121212121212121UL

static void on_segv(int sig, siginfo_t *info, void *ctx) {
    (void) sig;
    (void) info;
    ucontext_t *uc = ctx;
    unsigned long *r = (unsigned long *) uc->uc_mcontext.regs;
    _exit(r[19] == MAGIC19 && r[20] == MAGIC20 && r[21] == MAGIC21 ? 42 : 43);
}

// rt_sigreturn with the frame 64 bytes below 2^64: SIGSEGV, and the
// registers are not loaded from anywhere.
static void bad_sigreturn(void) {
    pid_t pid = fork();
    if (pid == 0) {
        static char alt[65536];
        stack_t ss = {.ss_sp = alt, .ss_size = sizeof(alt)};
        sigaltstack(&ss, NULL);
        struct sigaction sa = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_ONSTACK};
        sigaction(SIGSEGV, &sa, NULL);
        alarm(10);
        register long nr __asm__("x8") = SYS_rt_sigreturn;
        unsigned long sp = (unsigned long) -64;
        __asm__ volatile(
            "mov x19, %0\n\tmov x20, %1\n\tmov x21, %2\n\tmov sp, %3\n\tsvc #0\n\t1: b 1b\n"
            :: "r"(MAGIC19), "r"(MAGIC20), "r"(MAGIC21), "r"(sp), "r"(nr)
            : "x19", "x20", "x21", "memory");
        _exit(44);
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid, "fork and wait");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42,
        "rt_sigreturn, frame wrapping past 2^64: SIGSEGV with registers unchanged");
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 42))
        printf("    child status %#x\n", status);
}

int main(void) {
    sigmask_reads();
    clock_writes();
    top_page();
    mqueue();
    bad_sigreturn();
    printf("user-range: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
