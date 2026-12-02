// memfd_create files that can be resized and mapped (as Wayland clients
// use them for shared buffers) and whose pages are charged as tmpfs pages,
// and the prctl options and ptrace option the emulator implements:
// PR_SET/GET_NAME, PR_SET/GET_PDEATHSIG, PR_SET/GET_DUMPABLE,
// PR_SET/GET_NO_NEW_PRIVS, PR_SET/GET_CHILD_SUBREAPER, PR_CAPBSET_READ and
// PTRACE_SETOPTIONS with PTRACE_O_EXITKILL.
//   memfd-prctl          (MEMFD_PRCTL_NATIVE=1 skips emulator-only checks)
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static bool native;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %d: %s (errno %s)\n", __LINE__, #cond, strerror(errno)); failures++; } } while (0)

static long shmem_kb(void) {
    char buf[8192];
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char *p = strstr(buf, "\nShmem:");
    return p ? strtol(p + 7, NULL, 10) : -1;
}

static void memfd(void) {
    long before = shmem_kb();
    int fd = (int) syscall(SYS_memfd_create, "wl-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0);
    if (fd < 0) return;
    const size_t size = 1 << 20;
    CHECK(ftruncate(fd, size) == 0);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == (off_t) size && S_ISREG(st.st_mode));
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    if (p == MAP_FAILED) return;
    for (size_t i = 0; i < size; i += 4096)
        p[i] = (char) (i >> 12);
    char c = 0;
    CHECK(pread(fd, &c, 1, 5 * 4096) == 1 && c == 5);
    long during = shmem_kb();
    printf("  Shmem: %ld kB before, %ld kB with 1 MiB mapped and written\n", before, during);
    if (!native)
        CHECK(during - before >= 1024);
    // Another process maps the same file and sees the same pages.
    pid_t pid = fork();
    if (pid == 0) {
        char *q = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (q == MAP_FAILED || q[7 * 4096] != 7) _exit(1);
        q[9 * 4096] = 99;
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(p[9 * 4096] == 99);
    char link[256], proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc, link, sizeof(link) - 1);
    link[n > 0 ? n : 0] = '\0';
    printf("  %s -> %s\n", proc, link);
    CHECK(strncmp(link, "/memfd:wl-shm", 13) == 0);
    CHECK(posix_fallocate(fd, 0, 2 * size) == 0);
    CHECK(fstat(fd, &st) == 0 && st.st_size == (off_t) (2 * size));
    CHECK(munmap(p, size) == 0);
    CHECK(ftruncate(fd, 4096) == 0);
    close(fd);
    long after = shmem_kb();
    printf("  Shmem after close: %ld kB\n", after);
    if (!native)
        CHECK(after <= before + 16);
    errno = 0;
    CHECK(syscall(SYS_memfd_create, "x", 0x100) == -1 && errno == EINVAL);
}

// A large sparse memfd mapping costs only the pages written through it.
static void memfd_sparse(void) {
    long before = shmem_kb();
    int fd = (int) syscall(SYS_memfd_create, "sparse", MFD_CLOEXEC);
    CHECK(fd >= 0);
    if (fd < 0) return;
    const size_t size = (size_t) 2 << 30;
    CHECK(ftruncate(fd, (off_t) size) == 0);
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    if (p == MAP_FAILED) { close(fd); return; }
    CHECK(p[12345] == 0 && p[size - 1] == 0);
    p[0] = 1;
    p[(1 << 20) + 5] = 2;
    p[(1 << 20) + 6] = 3; // the same page again
    long during = shmem_kb();
    printf("  Shmem: %ld kB before, %ld kB with 2 GiB mapped and 2 pages written\n", before, during);
    if (!native)
        CHECK(during - before >= 8 && during - before <= 64);
    char c = 0;
    CHECK(pread(fd, &c, 1, (1 << 20) + 6) == 1 && c == 3);
    CHECK(munmap(p, size) == 0);
    close(fd);
    if (!native)
        CHECK(shmem_kb() <= before + 16);
}

static void names_and_flags(void) {
    CHECK(prctl(PR_SET_NAME, "worker-1") == 0);
    char name[16] = {0};
    CHECK(prctl(PR_GET_NAME, name) == 0 && strcmp(name, "worker-1") == 0);
    CHECK(prctl(PR_GET_DUMPABLE) == 1);
    CHECK(prctl(PR_SET_DUMPABLE, 0) == 0 && prctl(PR_GET_DUMPABLE) == 0);
    CHECK(prctl(PR_SET_DUMPABLE, 1) == 0 && prctl(PR_GET_DUMPABLE) == 1);
    errno = 0;
    CHECK(prctl(PR_SET_DUMPABLE, 2) == -1 && errno == EINVAL);
    CHECK(prctl(PR_CAPBSET_READ, 0) == 1);
    pid_t pid = fork();
    if (pid == 0) {
        // No new privileges: set once, kept by children, never cleared.
        // (0 at first, unless whatever started us set it already)
        if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) < 0) _exit(1);
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) _exit(2);
        if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) _exit(3);
        pid_t inner = fork();
        if (inner == 0)
            _exit(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 ? 0 : 4);
        int status;
        waitpid(inner, &status, 0);
        _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 5);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int report[2];
static void on_parent_death(int sig) {
    char msg[32];
    int n = snprintf(msg, sizeof(msg), "%d %d\n", sig, (int) getppid());
    if (write(report[1], msg, (size_t) n) < 0) {}
    _exit(0);
}

// A subreaper adopts a grandchild whose parent exits; the grandchild's
// PR_SET_PDEATHSIG signal arrives then.
static void pdeathsig_and_subreaper(void) {
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    int value = -1;
    CHECK(prctl(PR_GET_CHILD_SUBREAPER, &value) == 0 && value == 1);
    CHECK(pipe(report) == 0);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t middle = fork();
    if (middle == 0) {
        int inherited = -1;
        prctl(PR_GET_CHILD_SUBREAPER, &inherited);
        if (inherited != 0) _exit(9); // not inherited
        pid_t grandchild = fork();
        if (grandchild == 0) {
            signal(SIGUSR1, on_parent_death);
            if (prctl(PR_SET_PDEATHSIG, SIGUSR1) != 0) _exit(2);
            int sig = 0;
            if (prctl(PR_GET_PDEATHSIG, &sig) != 0 || sig != SIGUSR1) _exit(3);
            if (write(ready[1], "r", 1) != 1) _exit(4);
            for (;;)
                pause();
        }
        char c;
        if (read(ready[0], &c, 1) != 1) _exit(5);
        char msg[32];
        snprintf(msg, sizeof(msg), "g %d\n", (int) grandchild);
        if (write(report[1], msg, strlen(msg)) < 0) {}
        _exit(0);
    }
    int status;
    CHECK(waitpid(middle, &status, 0) == middle && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    // Two lines: "g PID" from the middle process, "SIG PPID" from the
    // grandchild once its parent is gone.
    char buf[128] = {0};
    size_t got = 0;
    int lines = 0;
    while (lines < 2 && got < sizeof(buf) - 1) {
        ssize_t n = read(report[0], buf + got, sizeof(buf) - 1 - got);
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n; i++)
            lines += buf[got + (size_t) i] == '\n';
        got += (size_t) n;
    }
    int grandchild = 0, sig = 0, ppid = 0;
    for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        if (line[0] == 'g')
            grandchild = atoi(line + 2);
        else
            sscanf(line, "%d %d", &sig, &ppid);
    }
    printf("  grandchild %d got signal %d with parent %d (we are %d)\n", grandchild, sig, ppid, (int) getpid());
    CHECK(sig == SIGUSR1);
    CHECK(ppid == getpid() && ppid != 1);
    CHECK(grandchild > 0 && waitpid(grandchild, &status, 0) == grandchild && WIFEXITED(status));
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 0) == 0);
}

// A tracee with PTRACE_O_EXITKILL is killed when its tracer exits.
static void exitkill(void) {
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    int pids[2];
    CHECK(pipe(pids) == 0);
    pid_t tracer = fork();
    if (tracer == 0) {
        pid_t tracee = fork();
        if (tracee == 0) {
            ptrace(PTRACE_TRACEME, 0, NULL, NULL);
            raise(SIGSTOP);
            for (;;)
                pause();
        }
        int status;
        if (waitpid(tracee, &status, 0) != tracee || !WIFSTOPPED(status)) _exit(2);
        if (!native) {
            errno = 0;
            // Options that need event stops are refused, not ignored.
            if (ptrace(PTRACE_SETOPTIONS, tracee, NULL, (void *) PTRACE_O_TRACEFORK) != -1 || errno != EINVAL) _exit(3);
            // Syscall stops are not provided either (strace probes this).
            errno = 0;
            if (ptrace(PTRACE_SETOPTIONS, tracee, NULL, (void *) PTRACE_O_TRACESYSGOOD) != -1 || errno != EINVAL) _exit(6);
        }
        if (ptrace(PTRACE_SETOPTIONS, tracee, NULL, (void *) PTRACE_O_EXITKILL) != 0) _exit(4);
        if (write(pids[1], &tracee, sizeof(tracee)) != sizeof(tracee)) _exit(5);
        _exit(0); // without detaching
    }
    int status;
    CHECK(waitpid(tracer, &status, 0) == tracer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    pid_t tracee = 0;
    CHECK(read(pids[0], &tracee, sizeof(tracee)) == sizeof(tracee));
    CHECK(tracee > 0 && waitpid(tracee, &status, 0) == tracee);
    printf("  tracee status %#x\n", status);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(prctl(PR_SET_CHILD_SUBREAPER, 0) == 0);
}

// A child forked by a thread other than the main one sees the process as
// its parent (getppid is the parent's process id, not the thread's): Go's
// os/exec checks this right after PR_SET_PDEATHSIG and kills itself if not.
static int ppid_pipe[2];
static void *fork_from_thread(void *arg) {
    (void) arg;
    pid_t child = fork();
    if (child == 0) {
        pid_t ppid = getppid();
        if (write(ppid_pipe[1], &ppid, sizeof(ppid)) != sizeof(ppid)) _exit(1);
        _exit(0);
    }
    int status;
    waitpid(child, &status, 0);
    return NULL;
}

static void ppid_from_thread(void) {
    CHECK(pipe(ppid_pipe) == 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, fork_from_thread, NULL) == 0);
    pthread_join(thread, NULL);
    pid_t ppid = 0;
    CHECK(read(ppid_pipe[0], &ppid, sizeof(ppid)) == sizeof(ppid));
    printf("  child of a thread: getppid %d, process %d\n", (int) ppid, (int) getpid());
    CHECK(ppid == getpid());
    close(ppid_pipe[0]);
    close(ppid_pipe[1]);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    native = getenv("MEMFD_PRCTL_NATIVE") != NULL;
    // In a child: the first guest process is init, which adopts every
    // orphan anyway, so a subreaper would not be seen.
    pid_t worker = fork();
    if (worker != 0) {
        int status = 0;
        waitpid(worker, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    alarm(120); // a hang fails instead of holding the run
    printf("memfd:\n");
    memfd();
    memfd_sparse();
    printf("prctl names and flags:\n");
    names_and_flags();
    printf("getppid from a thread's child:\n");
    ppid_from_thread();
    printf("pdeathsig and subreaper:\n");
    pdeathsig_and_subreaper();
    printf("PTRACE_O_EXITKILL:\n");
    exitkill();
    if (failures) {
        printf("memfd-prctl-failed\n");
        return 1;
    }
    printf("memfd-prctl-ok\n");
    return 0;
}
