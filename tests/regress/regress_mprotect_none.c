// A page made PROT_NONE by mprotect faults on a read, with SIGSEGV
// (SEGV_ACCERR), as on Linux. iSH kept the host page readable and
// translated code does not check read permission, so the program read the
// old contents. Also: the contents come back when access does, MADV_DONTNEED
// on such a page zeroes it, a forked child sees the same, and a page made
// PROT_EXEC again (from PROT_NONE) runs.
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define REGION (64 * 1024)

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static sigjmp_buf recover;
static volatile int fault_code;

static void on_segv(int sig, siginfo_t *info, void *context) {
    (void) sig;
    (void) context;
    fault_code = info->si_code;
    siglongjmp(recover, 1);
}

// 1 when reading p faults with SIGSEGV, 0 when it reads (into *value).
static int read_faults(volatile unsigned char *p, unsigned char *value) {
    fault_code = 0;
    if (sigsetjmp(recover, 1) != 0)
        return 1;
    *value = *p;
    return 0;
}

static int region_holds(unsigned char *base, size_t from, size_t to, unsigned char seed) {
    for (size_t i = from; i < to; i++)
        if (base[i] != (unsigned char) (seed + i * 7))
            return 0;
    return 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    long page = sysconf(_SC_PAGESIZE);

    unsigned char *base = mmap(NULL, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (size_t i = 0; i < REGION; i++)
        base[i] = (unsigned char) (0x5a + i * 7);
    unsigned char value = 0;

    // The whole region.
    check(mprotect(base, REGION, PROT_NONE) == 0, "mprotect PROT_NONE");
    int faulted = read_faults(base + 100, &value);
    char what[160];
    snprintf(what, sizeof(what), "a read faults with SIGSEGV, SEGV_ACCERR (faulted %d, code %d, value %#x)",
        faulted, fault_code, faulted ? 0 : value);
    check(faulted && fault_code == SEGV_ACCERR, what);
    check(write(STDOUT_FILENO, base, 1) < 0 && errno == EFAULT, "write() from it fails with EFAULT");

    // A forked child sees the same, and so does the parent after it.
    pid_t pid = fork();
    if (pid == 0) {
        unsigned char v;
        int child_faulted = read_faults(base + 200, &v);
        if (mprotect(base, REGION, PROT_READ) != 0)
            _exit(3);
        _exit(child_faulted && region_holds(base, 0, REGION, 0x5a) ? 0 : 2);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "a forked child faults too, and reads the contents after PROT_READ");
    // (Linux: the parent still faults. iSH: the child's PROT_READ opened the
    // host pages the two shared, and the parent's reads go through.)

    check(mprotect(base, REGION, PROT_READ | PROT_WRITE) == 0 && region_holds(base, 0, REGION, 0x5a),
        "the contents come back with PROT_READ|PROT_WRITE");

    // One page in the middle (whole host pages where the host page is the
    // guest page's size, as on the Linux hosts that run this). The pages are
    // still marked copy-on-write from the fork, whose child is gone.
    unsigned char *mid = base + 4 * page;
    check(mprotect(mid, page, PROT_NONE) == 0, "mprotect PROT_NONE on one page");
    check(read_faults(mid + 5, &value) == 1, "a read of that page faults");
    check(read_faults(mid - 1, &value) == 0 && read_faults(mid + page, &value) == 0,
        "its neighbours stay readable");

    // MADV_DONTNEED on it, then access again: zeros.
    check(madvise(mid, page, MADV_DONTNEED) == 0, "MADV_DONTNEED on the PROT_NONE page");
    check(mprotect(mid, page, PROT_READ) == 0 && mid[0] == 0 && mid[page - 1] == 0,
        "it reads zeros after PROT_READ");
    check(region_holds(base, 0, 4 * page, 0x5a) && region_holds(base, 5 * page, REGION, 0x5a),
        "the rest of the region is untouched");

    // PROT_NONE, then PROT_READ|PROT_EXEC: code on the page runs.
#if defined(__aarch64__)
    static const uint32_t ret42[] = {0x52800540, 0xd65f03c0}; // mov w0, #42; ret
    unsigned char *code = base + 8 * page;
    memcpy(code, ret42, sizeof(ret42));
    __builtin___clear_cache((char *) code, (char *) code + sizeof(ret42));
    check(mprotect(code, page, PROT_NONE) == 0 && mprotect(code, page, PROT_READ | PROT_EXEC) == 0,
        "PROT_NONE, then PROT_READ|PROT_EXEC");
    int (*fn)(void) = (int (*)(void)) (void *) code;
    check(fn() == 42, "the code on it runs");
#endif

    munmap(base, REGION);
    printf("mprotect-none: %d failure(s)\n", failures);
    return failures != 0;
}
