// System calls given a buffer on a page the guest may not access fail with
// EFAULT, as on Linux: a PROT_NONE page (fresh, or made PROT_NONE after it
// was used) for reads and writes, a read-only page for the calls that write
// into the buffer. The guest used to die of SIGSEGV on a fresh PROT_NONE
// page, and read the old bytes from one made PROT_NONE later. A load from
// a fresh PROT_NONE page in the program itself gets SIGSEGV (iSH sent
// SIGBUS, the answer for a file page past the end of its file). The
// vDSO stays readable to system calls. Raw system calls only: the C library
// would touch the buffer itself.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long efault(long res, int err, const char *call, const char *where) {
    char what[160];
    snprintf(what, sizeof(what), "%s with a buffer on %s: EFAULT", call, where);
    check(res == -1 && err == EFAULT, what);
    if (res != -1 || err != EFAULT)
        printf("        got %ld, %s\n", res, strerror(err));
    return res;
}

#define SYS(...) ({ errno = 0; long r_ = syscall(__VA_ARGS__); int e_ = errno; errno = e_; r_; })

static char file_path[64];
static int file_fd, pipe_fd[2];

// The calls that read from the buffer.
static void reads_fail(char *page, const char *where) {
    long r = SYS(SYS_write, pipe_fd[1], page, 16);
    efault(r, errno, "write", where);
    r = SYS(SYS_openat, AT_FDCWD, page, O_RDONLY);
    efault(r, errno, "open (path)", where);
    struct stat st;
    r = SYS(SYS_newfstatat, AT_FDCWD, page, &st, 0);
    efault(r, errno, "stat (path)", where);
}

// The calls that write into the buffer.
static void writes_fail(char *page, const char *where) {
    long r = SYS(SYS_pread64, file_fd, page, 16, 0);
    efault(r, errno, "read", where);
    r = SYS(SYS_newfstatat, AT_FDCWD, "/", page, 0);
    efault(r, errno, "stat (result)", where);
    r = SYS(SYS_getcwd, page, 256);
    efault(r, errno, "getcwd", where);
}

// A load from the page in the program itself: SIGSEGV.
static void load_faults(volatile char *page, const char *where) {
    char what[160];
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGSEGV, SIG_DFL);
        (void) page[0];
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    snprintf(what, sizeof(what), "a load from %s: SIGSEGV", where);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, what);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV)
        printf("        status %#x\n", status);
}

int main(void) {
    long page_size = sysconf(_SC_PAGESIZE);
    snprintf(file_path, sizeof(file_path), "/tmp/regress-efault-%d", (int) getpid());
    file_fd = open(file_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    check(file_fd >= 0 && write(file_fd, "0123456789abcdef", 16) == 16, "make a file");
    check(pipe(pipe_fd) == 0, "make a pipe");

    char *none = mmap(NULL, page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(none != MAP_FAILED, "map a PROT_NONE page");
    reads_fail(none, "a PROT_NONE page");
    writes_fail(none, "a PROT_NONE page");
    load_faults(none, "a PROT_NONE page");

    // Used, then made PROT_NONE, then given back its access.
    char *used = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(used != MAP_FAILED, "map a read-write page");
    strcpy(used, file_path);
    check(SYS(SYS_write, pipe_fd[1], used, 4) == 4 && read(pipe_fd[0], (char[4]){0}, 4) == 4,
        "write from the page while it is accessible");
    check(mprotect(used, page_size, PROT_NONE) == 0, "make it PROT_NONE");
    reads_fail(used, "a page made PROT_NONE after use");
    writes_fail(used, "a page made PROT_NONE after use");
    check(mprotect(used, page_size, PROT_READ | PROT_WRITE) == 0 && strcmp(used, file_path) == 0,
        "back to read-write: the contents are kept");
    long fd = SYS(SYS_openat, AT_FDCWD, used, O_RDONLY);
    check(fd >= 0, "open with the path on it works again");
    if (fd >= 0)
        close((int) fd);

    // Read-only: the calls that read the buffer work, those that write fail.
    char *ro = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(ro != MAP_FAILED, "map another page");
    strcpy(ro, file_path);
    check(mprotect(ro, page_size, PROT_READ) == 0, "make it read-only");
    check(SYS(SYS_write, pipe_fd[1], ro, 4) == 4 && read(pipe_fd[0], (char[4]){0}, 4) == 4,
        "write from a read-only page");
    fd = SYS(SYS_openat, AT_FDCWD, ro, O_RDONLY);
    check(fd >= 0, "open with the path on a read-only page");
    if (fd >= 0)
        close((int) fd);
    struct stat st;
    check(SYS(SYS_newfstatat, AT_FDCWD, ro, &st, 0) == 0 && st.st_size == 16,
        "stat with the path on a read-only page");
    writes_fail(ro, "a read-only page");
    check(strcmp(ro, file_path) == 0, "the read-only page is unchanged");

    // The vDSO (mapped by the kernel, read and execute) reads like any code.
    unsigned long vdso = getauxval(AT_SYSINFO_EHDR);
    if (vdso != 0)
        check(SYS(SYS_write, pipe_fd[1], (void *) vdso, 4) == 4 && read(pipe_fd[0], (char[4]){0}, 4) == 4,
            "write from the vDSO");
    else
        printf("  note  no vDSO\n");

    unlink(file_path);
    printf("efault-prot-none: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
