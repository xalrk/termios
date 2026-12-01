// Kernel-interface probe for glibc userlands and display servers.
//
// Each probe runs in its own child process with an alarm, so a crash or hang
// in one probe is reported and does not stop the others. Output lines:
//
//   PROBE <name> <ok|ENOSYS|E...|FAIL|CRASH|TIMEOUT> <detail>
//
// Build: cc -O1 -pthread sysprobe.c -o sysprobe   (glibc or musl)
// Run:   ./sysprobe [name-substring]
#define _GNU_SOURCE
#include <dirent.h>
#include <grp.h>
#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// Host syscall numbers where the headers define them; AArch64 numbers otherwise.
#ifdef SYS_clone3
#define NR_clone3 SYS_clone3
#else
#define NR_clone3 435
#endif
#ifdef SYS_close_range
#define NR_close_range SYS_close_range
#else
#define NR_close_range 436
#endif
#ifdef SYS_openat2
#define NR_openat2 SYS_openat2
#else
#define NR_openat2 437
#endif
#ifdef SYS_faccessat2
#define NR_faccessat2 SYS_faccessat2
#else
#define NR_faccessat2 439
#endif
#ifdef SYS_epoll_pwait2
#define NR_epoll_pwait2 SYS_epoll_pwait2
#else
#define NR_epoll_pwait2 441
#endif
#ifdef SYS_landlock_create_ruleset
#define NR_landlock_create_ruleset SYS_landlock_create_ruleset
#else
#define NR_landlock_create_ruleset 444
#endif
#ifdef SYS_futex_waitv
#define NR_futex_waitv SYS_futex_waitv
#else
#define NR_futex_waitv 449
#endif
#ifdef SYS_io_uring_setup
#define NR_io_uring_setup SYS_io_uring_setup
#else
#define NR_io_uring_setup 425
#endif
#ifdef SYS_pidfd_send_signal
#define NR_pidfd_send_signal SYS_pidfd_send_signal
#else
#define NR_pidfd_send_signal 424
#endif
#ifdef SYS_pidfd_open
#define NR_pidfd_open SYS_pidfd_open
#else
#define NR_pidfd_open 434
#endif
#ifdef SYS_statx
#define NR_statx SYS_statx
#else
#define NR_statx 291
#endif
#ifdef SYS_rseq
#define NR_rseq SYS_rseq
#else
#define NR_rseq 293
#endif
#ifdef SYS_membarrier
#define NR_membarrier SYS_membarrier
#else
#define NR_membarrier 283
#endif
#ifdef SYS_seccomp
#define NR_seccomp SYS_seccomp
#else
#define NR_seccomp 277
#endif
#ifdef SYS_execveat
#define NR_execveat SYS_execveat
#else
#define NR_execveat 281
#endif
#ifdef SYS_sync_file_range
#define NR_sync_file_range SYS_sync_file_range
#else
#define NR_sync_file_range 84
#endif
#ifdef SYS_syncfs
#define NR_syncfs SYS_syncfs
#else
#define NR_syncfs 267
#endif
#ifdef SYS_getrandom
#define NR_getrandom SYS_getrandom
#else
#define NR_getrandom 278
#endif

static char detail[512];
// Shared with the parent so a hung probe can say which step it was in.
static char *progress = "";
#define STEP(...) do { snprintf(progress, 120, " (last step: " __VA_ARGS__); strcat(progress, ")"); } while (0)
#define SAY(...) snprintf(detail, sizeof detail, __VA_ARGS__)

// Result codes returned by probe functions: 0 ok, -1 FAIL (detail explains),
// a positive errno for an error result.
#define ERR(e) (e)
#define CHECK_RC(rc) do { if ((rc) < 0) return errno; } while (0)

static const char *errname(int e) {
    switch (e) {
    case ENOSYS: return "ENOSYS"; case EINVAL: return "EINVAL";
    case EPERM: return "EPERM"; case EACCES: return "EACCES";
    case ENOENT: return "ENOENT"; case EBADF: return "EBADF";
    case EFAULT: return "EFAULT"; case EAGAIN: return "EAGAIN";
    case ENOTTY: return "ENOTTY"; case EOPNOTSUPP: return "EOPNOTSUPP";
    case EXDEV: return "EXDEV"; case ENOMEM: return "ENOMEM";
    case EAFNOSUPPORT: return "EAFNOSUPPORT"; case EPROTONOSUPPORT: return "EPROTONOSUPPORT";
    case ENODEV: return "ENODEV"; case ESRCH: return "ESRCH";
    case EBUSY: return "EBUSY"; case EEXIST: return "EEXIST";
    case ENOTDIR: return "ENOTDIR"; case EISDIR: return "EISDIR";
    case ENODATA: return "ENODATA"; case EIO: return "EIO";
    case ETIMEDOUT: return "ETIMEDOUT"; case EINTR: return "EINTR";
    case ESPIPE: return "ESPIPE"; case ENOTSOCK: return "ENOTSOCK";
    case ECONNREFUSED: return "ECONNREFUSED"; case EIDRM: return "EIDRM";
    case E2BIG: return "E2BIG"; case ERANGE: return "ERANGE";
    default: return NULL;
    }
}

static int wait_child(pid_t pid, int *status) {
    while (waitpid(pid, status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return 0;
}

// ---------------------------------------------------------------- auxv
static int p_auxv(void) {
    SAY("HWCAP=%#lx HWCAP2=%#lx MINSIGSTKSZ=%lu SYSINFO_EHDR=%#lx PLATFORM=%s",
        getauxval(AT_HWCAP), getauxval(AT_HWCAP2), getauxval(51),
        getauxval(AT_SYSINFO_EHDR),
        getauxval(AT_PLATFORM) ? (char *)getauxval(AT_PLATFORM) : "-");
    return 0;
}

static int p_uname(void) {
    struct utsname u;
    CHECK_RC(uname(&u));
    SAY("%s %s %s", u.sysname, u.release, u.machine);
    return 0;
}

// ---------------------------------------------------------------- processes
struct clone_args_ {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack,
        stack_size, tls, set_tid, set_tid_size, cgroup;
};

static int p_clone3(void) {
    struct clone_args_ a;
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    long pid = syscall(NR_clone3, &a, sizeof a);
    if (pid < 0)
        return errno;
    if (pid == 0)
        _exit(7);
    int st;
    wait_child(pid, &st);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) {
        SAY("child status %#x", st);
        return -1;
    }
    return 0;
}

static int p_clone3_pidfd(void) {
    struct clone_args_ a;
    int pidfd = -1;
    memset(&a, 0, sizeof a);
    a.flags = 0x1000; // CLONE_PIDFD
    a.pidfd = (uintptr_t)&pidfd;
    a.exit_signal = SIGCHLD;
    long pid = syscall(NR_clone3, &a, sizeof a);
    if (pid < 0)
        return errno;
    if (pid == 0)
        _exit(0);
    int st;
    wait_child(pid, &st);
    SAY("pidfd=%d", pidfd);
    return pidfd >= 0 ? 0 : -1;
}

static int p_posix_spawn(void) {
    pid_t pid;
    char *argv[] = {"true", NULL};
    const char *path = access("/bin/true", X_OK) == 0 ? "/bin/true" : "/usr/bin/true";
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc)
        return rc;
    int st;
    wait_child(pid, &st);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : (SAY("status %#x", st), -1);
}

static int p_vfork(void) {
    pid_t pid = vfork();
    if (pid < 0)
        return errno;
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", "exit 3", (char *)NULL);
        _exit(127);
    }
    int st;
    wait_child(pid, &st);
    return WIFEXITED(st) && WEXITSTATUS(st) == 3 ? 0 : (SAY("status %#x", st), -1);
}

static int p_fexecve(void) {
    int fd = open("/bin/sh", O_RDONLY | O_CLOEXEC);
    CHECK_RC(fd);
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = {"sh", "-c", "exit 5", NULL};
        fexecve(fd, argv, environ);
        _exit(100 + (errno & 0x7f));
    }
    int st;
    wait_child(pid, &st);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 5)
        return 0;
    SAY("fexecve child status %d (100+errno means it failed)", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return WIFEXITED(st) && WEXITSTATUS(st) >= 100 ? WEXITSTATUS(st) - 100 : -1;
}

static int p_execveat(void) {
    int fd = open("/bin/sh", O_RDONLY);
    CHECK_RC(fd);
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = {"sh", "-c", "exit 6", NULL};
        syscall(NR_execveat, fd, "", argv, environ, 0x1000 /* AT_EMPTY_PATH */);
        _exit(100 + (errno & 0x7f));
    }
    int st;
    wait_child(pid, &st);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 6)
        return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) >= 100 ? WEXITSTATUS(st) - 100 : -1;
}

static int p_pidfd(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pause();
        _exit(0);
    }
    int fd = syscall(NR_pidfd_open, pid, 0);
    if (fd < 0) {
        int e = errno;
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return e;
    }
    long rc = syscall(NR_pidfd_send_signal, fd, SIGKILL, NULL, 0);
    int e = errno;
    if (rc < 0)
        kill(pid, SIGKILL);
    int st;
    wait_child(pid, &st);
    if (rc < 0) {
        SAY("pidfd_open ok; pidfd_send_signal failed");
        return e;
    }
    return 0;
}

static void *thread_fn(void *arg) { return arg; }

static int p_threads(void) {
    pthread_t t[32];
    for (int i = 0; i < 32; i++) {
        int rc = pthread_create(&t[i], NULL, thread_fn, (void *)(intptr_t)i);
        if (rc) {
            SAY("pthread_create #%d failed", i);
            return rc;
        }
    }
    for (int i = 0; i < 32; i++) {
        void *r;
        pthread_join(t[i], &r);
        if ((intptr_t)r != i)
            return -1;
    }
    return 0;
}

static int p_thread_bigstack(void) {
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 << 20);
    pthread_t t;
    int rc = pthread_create(&t, &at, thread_fn, NULL);
    if (rc)
        return rc;
    pthread_join(t, NULL);
    return 0;
}

static pthread_mutex_t pi_mutex;
static void *pi_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&pi_mutex);
    pthread_mutex_unlock(&pi_mutex);
    return NULL;
}
static int p_pi_mutex(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    int rc = pthread_mutex_init(&pi_mutex, &a);
    if (rc)
        return rc;
    pthread_mutex_lock(&pi_mutex);
    pthread_t t;
    pthread_create(&t, NULL, pi_thread, NULL);
    usleep(50000);
    rc = pthread_mutex_unlock(&pi_mutex);
    pthread_join(t, NULL);
    return rc;
}

static int p_robust_mutex(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
    pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
    pthread_mutex_t *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED)
        return errno;
    pthread_mutex_init(m, &a);
    pid_t pid = fork();
    if (pid == 0) {
        pthread_mutex_lock(m);
        _exit(0); // die holding the lock
    }
    wait_child(pid, NULL);
    int rc = pthread_mutex_lock(m);
    if (rc == EOWNERDEAD)
        return 0;
    SAY("expected EOWNERDEAD, got %d", rc);
    return -1;
}

static int p_cond_monotonic(void) {
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_t c;
    pthread_cond_init(&c, &ca);
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += 20000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&m);
    int rc = pthread_cond_timedwait(&c, &m, &ts);
    pthread_mutex_unlock(&m);
    return rc == ETIMEDOUT ? 0 : (SAY("rc=%d", rc), -1);
}

extern const unsigned int __rseq_size __attribute__((weak));
extern const ptrdiff_t __rseq_offset __attribute__((weak));
static int p_rseq(void) {
    if (&__rseq_size == NULL) {
        SAY("libc does not export __rseq_size (not glibc 2.35+)");
        // Try a raw registration instead.
        static __thread struct { uint32_t cpu_id_start, cpu_id; uint64_t cs; uint32_t flags; uint32_t pad[3]; } __attribute__((aligned(32))) area;
        long rc = syscall(NR_rseq, &area, 32, 0, 0x53053053);
        if (rc < 0)
            return errno;
        SAY("raw registration ok, cpu_id=%u", area.cpu_id);
        return 0;
    }
    if (__rseq_size == 0) {
        SAY("glibc did not register rseq (__rseq_size=0)");
        return -1;
    }
    char *tp = (char *)__builtin_thread_pointer();
    volatile uint32_t *cpu_id = (uint32_t *)(tp + __rseq_offset + 4);
    SAY("glibc registered rseq: size=%u cpu_id=%d sched_getcpu=%d", __rseq_size, (int)*cpu_id, sched_getcpu());
    return (int)*cpu_id >= 0 ? 0 : -1;
}

static int p_getcpu(void) {
    int c = sched_getcpu();
    if (c < 0)
        return errno;
    unsigned cpu = 99, node = 99;
    long rc = syscall(SYS_getcpu, &cpu, &node, NULL);
    SAY("sched_getcpu=%d getcpu=%ld cpu=%u", c, rc, cpu);
    return rc < 0 ? errno : 0;
}

static int p_affinity(void) {
    cpu_set_t s;
    CHECK_RC(sched_getaffinity(0, sizeof s, &s));
    SAY("affinity=%d nprocs_onln=%ld conf=%ld", CPU_COUNT(&s), sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_NPROCESSORS_CONF));
    return 0;
}

static int p_setresuid(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (setgroups(0, NULL) < 0) _exit(10);
        if (setresgid(65534, 65534, 65534) < 0) _exit(11);
        if (setresuid(65534, 65534, 65534) < 0) _exit(12);
        if (geteuid() != 65534 || getegid() != 65534) _exit(13);
        if (setuid(0) == 0) _exit(14); // must not regain root
        _exit(0);
    }
    int st;
    wait_child(pid, &st);
    SAY("child exit %d", WEXITSTATUS(st));
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int p_capget(void) {
    struct { uint32_t version; int pid; } h = {0x20080522, 0};
    struct { uint32_t eff, perm, inh; } d[2];
    long rc = syscall(SYS_capget, &h, d);
    if (rc < 0)
        return errno;
    SAY("eff=%#x perm=%#x", d[0].eff, d[0].perm);
    return 0;
}

// ---------------------------------------------------------------- namespaces, sandboxing
static int unshare_flag(int flag) {
    pid_t pid = fork();
    if (pid == 0)
        _exit(unshare(flag) < 0 ? errno : 0);
    int st;
    wait_child(pid, &st);
    return WEXITSTATUS(st);
}
static int p_userns(void) { return unshare_flag(CLONE_NEWUSER); }
static int p_mountns(void) { return unshare_flag(CLONE_NEWNS); }
static int p_pidns(void) { return unshare_flag(CLONE_NEWPID); }
static int p_netns(void) { return unshare_flag(CLONE_NEWNET); }

static int p_seccomp(void) {
    uint32_t action = 0x7fff0000; // SECCOMP_RET_ALLOW
    long rc = syscall(NR_seccomp, 2 /* GET_ACTION_AVAIL */, 0, &action);
    int e = errno;
    SAY("PR_GET_SECCOMP=%d", prctl(PR_GET_SECCOMP, 0, 0, 0, 0));
    return rc < 0 ? e : 0;
}

static int p_no_new_privs(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) _exit(errno);
        _exit(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 ? 0 : 99);
    }
    int st;
    wait_child(pid, &st);
    return WEXITSTATUS(st) == 99 ? -1 : WEXITSTATUS(st);
}

static int p_landlock(void) {
    long rc = syscall(NR_landlock_create_ruleset, NULL, 0, 1 /* VERSION */);
    if (rc < 0)
        return errno;
    SAY("ABI version %ld", rc);
    return 0;
}

static int p_io_uring(void) {
    char params[120];
    memset(params, 0, sizeof params);
    long fd = syscall(NR_io_uring_setup, 4, params);
    if (fd < 0)
        return errno;
    close(fd);
    return 0;
}

// ---------------------------------------------------------------- prctl
static int p_prctl(void) {
    struct { const char *n; int op; unsigned long a2, a3, a4, a5; } ops[] = {
        {"SET_NAME", PR_SET_NAME, (unsigned long)"probe", 0, 0, 0},
        {"GET_NAME", PR_GET_NAME, 0, 0, 0, 0},
        {"SET_PDEATHSIG", PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0},
        {"GET_PDEATHSIG", PR_GET_PDEATHSIG, 0, 0, 0, 0},
        {"GET_DUMPABLE", PR_GET_DUMPABLE, 0, 0, 0, 0},
        {"SET_DUMPABLE", PR_SET_DUMPABLE, 1, 0, 0, 0},
        {"SET_CHILD_SUBREAPER", PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0},
        {"CAPBSET_READ", PR_CAPBSET_READ, 0, 0, 0, 0},
        {"GET_KEEPCAPS", PR_GET_KEEPCAPS, 0, 0, 0, 0},
        {"SET_TIMERSLACK", PR_SET_TIMERSLACK, 50000, 0, 0, 0},
        {"SET_THP_DISABLE", 41, 1, 0, 0, 0},
        {"GET_TID_ADDRESS", 40, 0, 0, 0, 0},
        {"SET_VMA_ANON_NAME", 0x53564d41, 0, 0, 0, 0},
        {"SVE_GET_VL", 51, 0, 0, 0, 0},
        {"GET_TAGGED_ADDR_CTRL", 56, 0, 0, 0, 0},
        {"PAC_RESET_KEYS", 54, 0, 0, 0, 0},
        {"GET_SPECULATION_CTRL", 52, 0, 0, 0, 0},
    };
    char buf[64], *o = detail;
    static char namebuf[32];
    void *vma = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int failures = 0;
    detail[0] = 0;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        unsigned long a2 = ops[i].a2, a3 = ops[i].a3, a4 = ops[i].a4, a5 = ops[i].a5;
        if (ops[i].op == PR_GET_NAME || ops[i].op == PR_GET_PDEATHSIG || ops[i].op == 40)
            a2 = (unsigned long)namebuf;
        if (ops[i].op == 0x53564d41) {
            a3 = (unsigned long)vma; a4 = 4096; a5 = (unsigned long)"probe";
        }
        int rc = prctl(ops[i].op, a2, a3, a4, a5);
        if (rc < 0) {
            failures++;
            const char *en = errname(errno);
            snprintf(buf, sizeof buf, "%s=%s ", ops[i].n, en ? en : "E?");
            if (o + strlen(buf) < detail + sizeof detail - 1) { strcpy(o, buf); o += strlen(buf); }
        }
    }
    if (!failures)
        SAY("all %zu options accepted", sizeof ops / sizeof ops[0]);
    return failures ? -1 : 0;
}

// ---------------------------------------------------------------- files
struct open_how_ { uint64_t flags, mode, resolve; };

static int p_openat2(void) {
    struct open_how_ h = {O_RDONLY | O_DIRECTORY, 0, 0x02 /* NO_MAGICLINKS */};
    long fd = syscall(NR_openat2, AT_FDCWD, "/etc", &h, sizeof h);
    if (fd < 0)
        return errno;
    struct open_how_ b = {O_RDONLY, 0, 0x08 /* BENEATH */};
    long fd2 = syscall(NR_openat2, fd, "../etc/hostname", &b, sizeof b);
    int e = errno;
    SAY("RESOLVE_BENEATH escape -> %s", fd2 >= 0 ? "opened (wrong)" : (errname(e) ? errname(e) : "E?"));
    return fd2 >= 0 ? -1 : 0;
}

static int p_faccessat2(void) {
    long rc = syscall(NR_faccessat2, AT_FDCWD, "/", R_OK, AT_EACCESS);
    if (rc < 0)
        return errno;
    rc = syscall(NR_faccessat2, AT_FDCWD, "/proc/self/exe", F_OK, AT_SYMLINK_NOFOLLOW);
    return rc < 0 ? errno : 0;
}

static int p_close_range(void) {
    // Fixed high numbers so the range holds nothing else.
    int a = dup2(0, 900), b = dup2(0, 901), c = dup2(0, 902);
    long rc = syscall(NR_close_range, a, c, 0);
    if (rc < 0)
        return errno;
    if (fcntl(a, F_GETFD) >= 0 || fcntl(b, F_GETFD) >= 0 || fcntl(c, F_GETFD) >= 0) {
        SAY("descriptors still open");
        return -1;
    }
    int d = dup2(0, 903);
    rc = syscall(NR_close_range, d, d, 4 /* CLOSE_RANGE_CLOEXEC */);
    if (rc < 0) {
        SAY("CLOSE_RANGE_CLOEXEC unsupported");
        return errno;
    }
    return (fcntl(d, F_GETFD) & FD_CLOEXEC) ? 0 : (SAY("CLOEXEC not set"), -1);
}

static int p_statx(void) {
    struct { uint32_t mask, blksize; uint64_t attributes; uint32_t nlink, uid, gid; uint16_t mode; char rest[256]; } sx;
    long rc = syscall(NR_statx, AT_FDCWD, "/", 0, 0x7ff /* BASIC_STATS */ | 0x800 /* BTIME */, &sx);
    if (rc < 0)
        return errno;
    SAY("mask=%#x mode=%o", sx.mask, sx.mode);
    if (!(sx.mode & 040000))
        return -1;
    int fd = open("/", O_RDONLY);
    rc = syscall(NR_statx, fd, "", 0x1000 /* AT_EMPTY_PATH */, 0x7ff, &sx);
    return rc < 0 ? errno : 0;
}

static int p_getrandom(void) {
    char b[32];
    long rc = syscall(NR_getrandom, b, sizeof b, 0);
    if (rc < 0)
        return errno;
    rc = syscall(NR_getrandom, b, sizeof b, 1 /* NONBLOCK */);
    if (rc < 0)
        return errno;
    rc = syscall(NR_getrandom, b, sizeof b, 4 /* INSECURE */);
    if (rc < 0) {
        SAY("GRND_INSECURE rejected");
        return errno;
    }
    return 0;
}

static int p_membarrier(void) {
    long q = syscall(NR_membarrier, 0, 0, 0);
    if (q < 0)
        return errno;
    long r = syscall(NR_membarrier, 1 << 4, 0, 0); // REGISTER_PRIVATE_EXPEDITED
    long x = syscall(NR_membarrier, 1 << 3, 0, 0); // PRIVATE_EXPEDITED
    SAY("query=%#lx register=%ld expedited=%ld", q, r, x);
    return r == 0 && x == 0 ? 0 : -1;
}

static int p_futex_waitv(void) {
    static uint32_t word = 1;
    struct { uint64_t val, uaddr; uint32_t flags, reserved; } w = {0, (uintptr_t)&word, 2 | 128, 0};
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += 1;
    long rc = syscall(NR_futex_waitv, &w, 1, 0, &ts, CLOCK_MONOTONIC);
    if (rc < 0 && errno == EAGAIN)
        return 0; // value mismatch reported correctly
    return rc < 0 ? errno : -1;
}

static int p_epoll_pwait2(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev;
    struct timespec ts = {0, 1000000};
    long rc = syscall(NR_epoll_pwait2, ep, &ev, 1, &ts, NULL, 8);
    return rc < 0 ? errno : 0;
}

static int p_locks(void) {
    char path[] = "/tmp/probe-lock-XXXXXX";
    int fd = mkstemp(path);
    CHECK_RC(fd);
    unlink(path);
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(fd, F_SETLK, &fl) < 0) { SAY("F_SETLK"); return errno; }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) { SAY("flock"); return errno; }
    struct flock ofd = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    fl.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &fl); // OFD locks conflict with this process's POSIX locks
    if (fcntl(fd, 37 /* F_OFD_SETLK */, &ofd) < 0) { SAY("F_OFD_SETLK"); return errno; }
    ofd.l_type = F_UNLCK;
    fcntl(fd, 37, &ofd);
    fl.l_type = F_WRLCK;
    if (fcntl(fd, F_SETLK, &fl) < 0) { SAY("F_SETLK again"); return errno; }
    // A second process must see the POSIX lock.
    pid_t pid = fork();
    if (pid == 0) {
        struct flock t = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        fcntl(fd, F_GETLK, &t);
        _exit(t.l_type == F_UNLCK ? 1 : 0);
    }
    int st;
    wait_child(pid, &st);
    if (WEXITSTATUS(st)) { SAY("F_GETLK in child does not see the parent's lock"); return -1; }
    return 0;
}

static int p_fsync(void) {
    int fd = open("/tmp", O_RDONLY | O_DIRECTORY);
    CHECK_RC(fd);
    if (fsync(fd) < 0) { SAY("fsync(dir)"); return errno; }
    if (fdatasync(fd) < 0) { SAY("fdatasync(dir)"); return errno; }
    long r1 = syscall(NR_sync_file_range, fd, 0, 0, 2);
    int e1 = errno;
    long r2 = syscall(NR_syncfs, fd);
    int e2 = errno;
    SAY("sync_file_range=%s syncfs=%s", r1 < 0 ? (errname(e1) ?: "E?") : "ok", r2 < 0 ? (errname(e2) ?: "E?") : "ok");
    return 0;
}

static int p_copy_ops(void) {
    char a[] = "/tmp/probe-a-XXXXXX", b[] = "/tmp/probe-b-XXXXXX";
    int fa = mkstemp(a), fb = mkstemp(b);
    unlink(a); unlink(b);
    if (write(fa, "hello world", 11) != 11) return errno;
    if (fallocate(fa, 0, 0, 65536) < 0) { SAY("fallocate"); return errno; }
    off_t in = 0, out = 0;
    if (copy_file_range(fa, &in, fb, &out, 11, 0) != 11) { SAY("copy_file_range"); return errno; }
    in = 0;
    if (sendfile(fb, fa, &in, 11) != 11) { SAY("sendfile"); return errno; }
    int p[2];
    pipe(p);
    lseek(fa, 0, SEEK_SET);
    if (splice(fa, NULL, p[1], NULL, 11, 0) != 11) { SAY("splice file->pipe"); return errno; }
    return 0;
}

static int p_xattr(void) {
    char a[] = "/tmp/probe-x-XXXXXX";
    int fd = mkstemp(a);
    long rc = syscall(SYS_fsetxattr, fd, "user.probe", "1", 1, 0);
    int e = errno;
    unlink(a);
    long g = syscall(SYS_fgetxattr, fd, "security.capability", NULL, 0);
    int ge = errno;
    SAY("fgetxattr(security.capability) -> %s", g < 0 ? (errname(ge) ?: "E?") : "ok");
    return rc < 0 ? e : 0;
}

static int p_inotify(void) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK_RC(fd);
    char dir[] = "/tmp/probe-in-XXXXXX";
    mkdtemp(dir);
    if (inotify_add_watch(fd, dir, IN_CREATE) < 0) return errno;
    char f[64];
    snprintf(f, sizeof f, "%s/x", dir);
    close(open(f, O_CREAT | O_WRONLY, 0600));
    struct pollfd pf = {fd, POLLIN, 0};
    int n = poll(&pf, 1, 1000);
    unlink(f); rmdir(dir);
    if (n != 1) { SAY("no IN_CREATE event within 1s (inotify is a stub)"); return -1; }
    return 0;
}

static int p_getdents(void) {
    DIR *d = opendir("/usr/lib");
    if (!d) return errno;
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    SAY("%d entries in /usr/lib", n);
    return n > 2 ? 0 : -1;
}

static int p_statfs(void) {
    struct statfs s;
    CHECK_RC(statfs("/", &s));
    SAY("type=%#lx bsize=%ld blocks=%ld bavail=%ld", (long)s.f_type, (long)s.f_bsize, (long)s.f_blocks, (long)s.f_bavail);
    return 0;
}

// ---------------------------------------------------------------- memory
static int p_memfd_shared(void) {
    int fd = memfd_create("probe", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return errno;
    if (ftruncate(fd, 65536) < 0) { SAY("ftruncate"); return errno; }
    volatile unsigned char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { SAY("mmap MAP_SHARED"); return errno; }
    pid_t pid = fork();
    if (pid == 0) {
        unsigned char *q = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (q == MAP_FAILED) _exit(2);
        q[100] = 0x5a;
        q[65535] = 0xa5;
        _exit(0);
    }
    int st;
    wait_child(pid, &st);
    if (WEXITSTATUS(st)) { SAY("child mmap failed"); return -1; }
    if (p[100] != 0x5a || p[65535] != 0xa5) { SAY("child's write through a fresh MAP_SHARED mapping is not visible to the parent"); return -1; }
    unsigned char rb;
    pread(fd, &rb, 1, 100);
    if (rb != 0x5a) { SAY("write through mapping not visible to read()"); return -1; }
    if (fcntl(fd, 1033 /* F_ADD_SEALS */, 2 /* SEAL_SHRINK */) < 0) { SAY("F_ADD_SEALS"); return errno; }
    if (fcntl(fd, 1034 /* F_GET_SEALS */) != 2) { SAY("F_GET_SEALS"); return -1; }
    return 0;
}

static int send_fd(int sock, int fd) {
    char c = 'x';
    struct iovec iov = {&c, 1};
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof fd);
    return sendmsg(sock, &m, 0) == 1 ? 0 : -1;
}

static int recv_fd(int sock) {
    char c;
    struct iovec iov = {&c, 1};
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf};
    if (recvmsg(sock, &m, 0) != 1) return -1;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
    if (!cm || cm->cmsg_type != SCM_RIGHTS) return -2;
    int fd;
    memcpy(&fd, CMSG_DATA(cm), sizeof fd);
    return fd;
}

// The wl_shm pattern: a client creates a memfd, passes it over a Unix
// socket, and the server maps it MAP_SHARED and reads what the client drew.
static int p_scm_memfd(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) return errno;
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        int fd = recv_fd(sv[1]);
        if (fd < 0) _exit(2);
        unsigned char *q = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (q == MAP_FAILED) _exit(3);
        q[0] = 0x77;
        msync(q, 4096, MS_SYNC);
        write(sv[1], "d", 1);
        _exit(0);
    }
    close(sv[1]);
    int fd = memfd_create("probe-wl", MFD_CLOEXEC);
    if (fd < 0) return errno;
    ftruncate(fd, 4096);
    volatile unsigned char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (send_fd(sv[0], fd) < 0) { SAY("sendmsg SCM_RIGHTS"); return errno; }
    char c;
    read(sv[0], &c, 1);
    int st;
    wait_child(pid, &st);
    if (WEXITSTATUS(st)) { SAY("receiver step %d failed", WEXITSTATUS(st)); return -1; }
    if (p[0] != 0x77) { SAY("receiver's write through the passed memfd is not visible to the sender"); return -1; }
    return 0;
}

static int p_sysv_shm(void) {
    int id = shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0600);
    if (id < 0) return errno;
    volatile unsigned char *p = shmat(id, NULL, 0);
    if (p == (void *)-1) { SAY("shmat"); return errno; }
    // MIT-SHM marks the segment for removal once both sides attach; Linux
    // still allows later attaches until the last detach.
    if (shmctl(id, IPC_RMID, NULL) < 0) { SAY("IPC_RMID"); return errno; }
    pid_t pid = fork();
    if (pid == 0) {
        unsigned char *q = shmat(id, NULL, 0);
        if (q == (void *)-1) _exit(errno == EIDRM || errno == EINVAL ? 3 : 2);
        q[1000] = 0x42;
        _exit(0);
    }
    int st;
    wait_child(pid, &st);
    if (WEXITSTATUS(st) == 3) { SAY("shmat after IPC_RMID refused (Linux allows it)"); return -1; }
    if (WEXITSTATUS(st)) { SAY("child shmat failed"); return -1; }
    if (p[1000] != 0x42) { SAY("child's write not visible"); return -1; }
    shmdt((void *)p);
    return 0;
}

static int p_mremap(void) {
    char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p[0] = 1;
    char *q = mremap(p, 8192, 1 << 20, MREMAP_MAYMOVE);
    if (q == MAP_FAILED) return errno;
    if (q[0] != 1) return -1;
    q[4096] = 9;
    if (madvise(q, 8192, MADV_DONTNEED) < 0) { SAY("MADV_DONTNEED"); return errno; }
    if (q[4096] != 0) { SAY("MADV_DONTNEED did not zero"); return -1; }
    void *r = mmap(q, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000 /* FIXED_NOREPLACE */, -1, 0);
    if (r != MAP_FAILED && r == q) { SAY("MAP_FIXED_NOREPLACE replaced an existing mapping"); return -1; }
    return 0;
}

static sigjmp_buf segv_jmp;
static void on_segv(int s) { (void)s; siglongjmp(segv_jmp, 1); }
static int p_guard_page(void) {
    char *p = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(p + 4096, 4096, PROT_NONE);
    signal(SIGSEGV, on_segv);
    if (sigsetjmp(segv_jmp, 1) == 0) {
        volatile char c = p[4096 + 8];
        (void)c;
        SAY("read of a PROT_NONE guard page between mapped pages did not fault");
        return -1;
    }
    return 0;
}

static int p_sigaltstack(void) {
    size_t sz = getauxval(51) ? getauxval(51) * 4 : 65536;
    stack_t ss = {.ss_sp = malloc(sz), .ss_size = sz};
    CHECK_RC(sigaltstack(&ss, NULL));
    return 0;
}

// ---------------------------------------------------------------- sockets
static int p_peercred(void) {
    int sv[2];
    CHECK_RC(socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    struct ucred c;
    socklen_t l = sizeof c;
    if (getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &c, &l) < 0) return errno;
    SAY("pid=%d uid=%d (self %d)", c.pid, c.uid, getpid());
    return c.pid == getpid() ? 0 : -1;
}

// connect_and_accept: listener s already bound; connect a new socket to the
// same address without blocking, then wait for the listener to become
// readable and accept. Reports the step that fails or stalls.
static int connect_and_accept(int s, struct sockaddr *a, socklen_t len, const char *what) {
    STEP("%s listen", what);
    if (listen(s, 4) < 0) { SAY("%s: listen", what); return errno; }
    int c = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    STEP("%s connect", what);
    if (connect(c, a, len) < 0 && errno != EINPROGRESS && errno != EAGAIN) { SAY("%s: connect", what); return errno; }
    STEP("%s poll on the listening socket", what);
    struct pollfd pf = {s, POLLIN, 0};
    int pr = poll(&pf, 1, 3000);
    if (pr != 1) {
        SAY("%s: listening socket not readable after connect (poll=%d); a blocking accept() would wait here", what, pr);
        return -1;
    }
    STEP("%s accept4", what);
    int x = accept4(s, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (x < 0) { SAY("%s: accept4", what); return errno; }
    STEP("%s write/read", what);
    struct pollfd pw = {c, POLLOUT, 0};
    poll(&pw, 1, 3000);
    if (write(c, "q", 1) != 1) { SAY("%s: write", what); return errno; }
    struct pollfd pr2 = {x, POLLIN, 0};
    if (poll(&pr2, 1, 3000) != 1) { SAY("%s: accepted socket not readable after write", what); return -1; }
    char ch = 0;
    if (read(x, &ch, 1) != 1 || ch != 'q') { SAY("%s: read", what); return -1; }
    close(x); close(c);
    return 0;
}

static int p_abstract_socket(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "/tmp/.X11-unix/Xprobe%d", getpid());
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(a.sun_path + 1);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    STEP("abstract bind");
    if (bind(s, (struct sockaddr *)&a, len) < 0) { SAY("bind"); return errno; }
    return connect_and_accept(s, (struct sockaddr *)&a, len, "abstract");
}

static int p_abstract_nolistener(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "/tmp/.X11-unix/Xnone%d", getpid());
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(a.sun_path + 1);
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    STEP("connect to an abstract name nobody listens on");
    if (connect(c, (struct sockaddr *)&a, len) == 0) { SAY("connect succeeded"); return -1; }
    int e = errno;
    SAY("connect -> %s (Linux: ECONNREFUSED; libxcb falls back to the path socket on ENOENT or ECONNREFUSED)", errname(e) ? errname(e) : "E?");
    return (e == ECONNREFUSED || e == ENOENT) ? 0 : e;
}

static int p_unix_path_socket(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "/tmp/probe-sock-%d", getpid());
    unlink(a.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    STEP("path bind");
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { SAY("bind"); return errno; }
    int r = connect_and_accept(s, (struct sockaddr *)&a, sizeof a, "path");
    unlink(a.sun_path);
    return r;
}

static int p_unix_fd_pass(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "/tmp/probe-fdp-%d", getpid());
    unlink(a.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { SAY("bind"); return errno; }
    listen(s, 4);
    pid_t pid = fork();
    if (pid == 0) {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        if (connect(c, (struct sockaddr *)&a, sizeof a) < 0) _exit(2);
        int fds[2];
        pipe(fds);
        write(fds[1], "z", 1);
        if (send_fd(c, fds[0]) < 0) _exit(3);
        _exit(0);
    }
    STEP("blocking accept with a child connecting");
    int x = accept4(s, NULL, NULL, SOCK_CLOEXEC);
    if (x < 0) { SAY("accept4"); return errno; }
    STEP("recvmsg SCM_RIGHTS");
    int fd = recv_fd(x);
    int st;
    wait_child(pid, &st);
    unlink(a.sun_path);
    if (fd < 0) { SAY("recv SCM_RIGHTS failed (%d), child %d", fd, WEXITSTATUS(st)); return -1; }
    char ch = 0;
    read(fd, &ch, 1);
    return ch == 'z' ? 0 : (SAY("received pipe fd does not read back"), -1);
}

static int p_tcp_loopback(void) {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    STEP("tcp bind");
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { SAY("bind"); return errno; }
    socklen_t l = sizeof a;
    getsockname(s, (struct sockaddr *)&a, &l);
    if (listen(s, 4) < 0) return errno;
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    connect(c, (struct sockaddr *)&a, sizeof a);
    STEP("tcp poll on the listening socket");
    struct pollfd pf = {s, POLLIN, 0};
    if (poll(&pf, 1, 3000) != 1) { SAY("listening TCP socket not readable after connect"); return -1; }
    int x = accept(s, NULL, NULL);
    return x < 0 ? errno : 0;
}

static int p_netlink(void) {
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0 /* ROUTE */);
    if (s < 0) return errno;
    struct addrinfo hints = {.ai_flags = AI_ADDRCONFIG, .ai_socktype = SOCK_STREAM}, *res;
    int rc = getaddrinfo("localhost", "80", &hints, &res);
    SAY("getaddrinfo(localhost, AI_ADDRCONFIG)=%s", rc ? gai_strerror(rc) : "ok");
    return rc ? -1 : 0;
}

static int p_inet6(void) {
    int s = socket(AF_INET6, SOCK_STREAM, 0);
    if (s < 0) return errno;
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { SAY("bind ::1"); return errno; }
    return 0;
}

// ---------------------------------------------------------------- event fds
static int p_eventfds(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) { SAY("epoll_create1"); return errno; }
    int tf = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (tf < 0) { SAY("timerfd_create"); return errno; }
    struct itimerspec its = {{0, 0}, {0, 20000000}};
    timerfd_settime(tf, 0, &its, NULL);
    int ef = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (ef < 0) { SAY("eventfd"); return errno; }
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGUSR1);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    int sf = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sf < 0) { SAY("signalfd"); return errno; }
    struct epoll_event ev = {.events = EPOLLIN};
    ev.data.fd = tf; epoll_ctl(ep, EPOLL_CTL_ADD, tf, &ev);
    ev.data.fd = ef; epoll_ctl(ep, EPOLL_CTL_ADD, ef, &ev);
    ev.data.fd = sf; epoll_ctl(ep, EPOLL_CTL_ADD, sf, &ev);
    uint64_t one = 1;
    write(ef, &one, 8);
    kill(getpid(), SIGUSR1);
    int seen = 0;
    for (int i = 0; i < 10 && seen != 7; i++) {
        struct epoll_event out[4];
        int n = epoll_wait(ep, out, 4, 200);
        for (int j = 0; j < n; j++) {
            uint64_t v;
            if (out[j].data.fd == tf) { read(tf, &v, 8); seen |= 1; }
            if (out[j].data.fd == ef) { read(ef, &v, 8); seen |= 2; }
            if (out[j].data.fd == sf) { struct signalfd_siginfo si; read(sf, &si, sizeof si); seen |= 4; }
        }
    }
    SAY("timerfd=%d eventfd=%d signalfd=%d", !!(seen & 1), !!(seen & 2), !!(seen & 4));
    return seen == 7 ? 0 : -1;
}

static int p_posix_timer(void) {
    timer_t t;
    struct sigevent se = {.sigev_notify = SIGEV_NONE};
    CHECK_RC(timer_create(CLOCK_MONOTONIC, &se, &t));
    struct timespec ts;
    for (clockid_t c = 0; c <= 7; c++)
        if (clock_gettime(c, &ts) < 0) { SAY("clock_gettime(%d)", (int)c); return errno; }
    return 0;
}

static int p_pty(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) { SAY("posix_openpt"); return errno; }
    if (grantpt(m) || unlockpt(m)) { SAY("grantpt/unlockpt"); return errno; }
    char *n = ptsname(m);
    int s = open(n, O_RDWR | O_NOCTTY);
    if (s < 0) { SAY("open %s", n); return errno; }
    struct winsize ws = {24, 80, 0, 0};
    if (ioctl(m, TIOCSWINSZ, &ws) < 0) { SAY("TIOCSWINSZ"); return errno; }
    struct termios t;
    if (tcgetattr(s, &t) < 0) { SAY("tcgetattr"); return errno; }
    SAY("%s", n);
    return 0;
}

static int p_sem_open(void) {
    char name[32];
    snprintf(name, sizeof name, "/probe-%d", getpid());
    sem_t *s = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (s == SEM_FAILED) { SAY("sem_open (needs /dev/shm)"); return errno; }
    sem_post(s);
    sem_wait(s);
    sem_unlink(name);
    return 0;
}

static int p_ptrace(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (syscall(SYS_ptrace, 0 /* TRACEME */, 0, 0, 0) < 0) _exit(2);
        raise(SIGSTOP);
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    if (!WIFSTOPPED(st)) { SAY("tracee did not stop (status %#x)", st); return -1; }
    long rc = syscall(SYS_ptrace, 0x4200 /* SETOPTIONS */, pid, 0, 0x80 /* EXITKILL */ | 0x1 /* TRACESYSGOOD */);
    int e = errno;
    syscall(SYS_ptrace, 7 /* CONT */, pid, 0, 0);
    wait_child(pid, &st);
    if (rc < 0) { SAY("PTRACE_SETOPTIONS"); return e; }
    return 0;
}

// ---------------------------------------------------------------- files under /proc, /sys, /dev
static int p_paths(void) {
    static const char *paths[] = {
        "/proc/self/maps", "/proc/self/exe", "/proc/self/fd", "/proc/self/status",
        "/proc/self/stat", "/proc/self/cmdline", "/proc/self/environ", "/proc/self/auxv",
        "/proc/self/mountinfo", "/proc/self/mounts", "/proc/self/cgroup", "/proc/self/limits",
        "/proc/self/oom_score_adj", "/proc/self/task", "/proc/cpuinfo", "/proc/meminfo",
        "/proc/stat", "/proc/loadavg", "/proc/uptime", "/proc/version", "/proc/filesystems",
        "/proc/sys/kernel/osrelease", "/proc/sys/kernel/random/uuid", "/proc/sys/kernel/random/boot_id",
        "/proc/sys/kernel/pid_max", "/proc/sys/kernel/cap_last_cap", "/proc/sys/kernel/ngroups_max",
        "/proc/sys/vm/overcommit_memory", "/proc/sys/fs/file-max", "/proc/sys/fs/nr_open",
        "/sys/devices/system/cpu/online", "/sys/devices/system/cpu/possible",
        "/sys/fs/cgroup/cgroup.controllers", "/sys/kernel/mm/transparent_hugepage/enabled",
        "/dev/shm", "/dev/pts/ptmx", "/dev/fd", "/dev/stdin", "/dev/null", "/dev/urandom", "/dev/tty",
    };
    char *o = detail;
    int missing = 0;
    detail[0] = 0;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        struct stat st;
        if (stat(paths[i], &st) == 0) {
            if (S_ISREG(st.st_mode)) {
                int fd = open(paths[i], O_RDONLY);
                char b[64];
                if (fd >= 0 && read(fd, b, sizeof b) >= 0) { close(fd); continue; }
                if (fd >= 0) close(fd);
            } else
                continue;
        }
        missing++;
        size_t l = strlen(paths[i]);
        if (o + l + 2 < detail + sizeof detail) { memcpy(o, paths[i], l); o += l; *o++ = ' '; *o = 0; }
    }
    if (!missing) SAY("all present and readable");
    return missing ? -1 : 0;
}

// ---------------------------------------------------------------- driver
struct probe { const char *name; int (*fn)(void); const char *repro; };
static const struct probe probes[] = {
    {"auxv", p_auxv, "getauxval(AT_HWCAP/AT_HWCAP2/AT_MINSIGSTKSZ/AT_SYSINFO_EHDR)"},
    {"uname", p_uname, "uname()"},
    {"clone3", p_clone3, "syscall(435, &(struct clone_args){.exit_signal=SIGCHLD}, 88)"},
    {"clone3_pidfd", p_clone3_pidfd, "clone3 with CLONE_PIDFD"},
    {"posix_spawn", p_posix_spawn, "posix_spawn(/bin/true) (glibc: clone3 CLONE_VM|CLONE_VFORK)"},
    {"vfork_exec", p_vfork, "vfork()+execl(/bin/sh)"},
    {"fexecve", p_fexecve, "fexecve(open(/bin/sh)) (glibc: execveat AT_EMPTY_PATH)"},
    {"execveat", p_execveat, "syscall(281, fd, \"\", argv, envp, AT_EMPTY_PATH)"},
    {"pidfd", p_pidfd, "pidfd_open(child)+pidfd_send_signal"},
    {"threads32", p_threads, "32x pthread_create/join"},
    {"thread_64M_stack", p_thread_bigstack, "pthread_create with a 64 MiB stack"},
    {"pi_mutex", p_pi_mutex, "contended PTHREAD_PRIO_INHERIT mutex (FUTEX_LOCK_PI)"},
    {"robust_mutex", p_robust_mutex, "process-shared robust mutex, owner dies (robust list)"},
    {"cond_monotonic", p_cond_monotonic, "pthread_cond_timedwait on CLOCK_MONOTONIC"},
    {"rseq", p_rseq, "glibc __rseq_size/__rseq_offset after startup"},
    {"getcpu", p_getcpu, "sched_getcpu(); syscall(SYS_getcpu)"},
    {"affinity", p_affinity, "sched_getaffinity; sysconf(_SC_NPROCESSORS_ONLN)"},
    {"setresuid_drop", p_setresuid, "setgroups(0)+setresgid/setresuid(65534) then setuid(0) must fail"},
    {"capget", p_capget, "capget(v3)"},
    {"user_namespace", p_userns, "unshare(CLONE_NEWUSER)"},
    {"mount_namespace", p_mountns, "unshare(CLONE_NEWNS)"},
    {"pid_namespace", p_pidns, "unshare(CLONE_NEWPID)"},
    {"net_namespace", p_netns, "unshare(CLONE_NEWNET)"},
    {"seccomp", p_seccomp, "seccomp(SECCOMP_GET_ACTION_AVAIL)"},
    {"no_new_privs", p_no_new_privs, "prctl(PR_SET_NO_NEW_PRIVS,1)"},
    {"landlock", p_landlock, "landlock_create_ruleset(NULL,0,VERSION)"},
    {"io_uring", p_io_uring, "io_uring_setup(4, &params)"},
    {"prctl", p_prctl, "prctl options used by runtimes and init systems"},
    {"openat2", p_openat2, "openat2(AT_FDCWD, \"/etc\", {O_DIRECTORY, RESOLVE_NO_MAGICLINKS})"},
    {"faccessat2", p_faccessat2, "faccessat2(AT_FDCWD, \"/\", R_OK, AT_EACCESS)"},
    {"close_range", p_close_range, "close_range(a, c, 0); close_range(d, d, CLOSE_RANGE_CLOEXEC)"},
    {"statx", p_statx, "statx(AT_FDCWD, \"/\", 0, STATX_BASIC_STATS|STATX_BTIME)"},
    {"getrandom", p_getrandom, "getrandom(buf, 32, 0 / GRND_NONBLOCK / GRND_INSECURE)"},
    {"membarrier", p_membarrier, "membarrier(QUERY / REGISTER_PRIVATE_EXPEDITED / PRIVATE_EXPEDITED)"},
    {"futex_waitv", p_futex_waitv, "futex_waitv(&{val!=*uaddr, FUTEX_32}, 1, 0, &ts, CLOCK_MONOTONIC) expects EAGAIN"},
    {"epoll_pwait2", p_epoll_pwait2, "epoll_pwait2(ep, ev, 1, &1ms, NULL, 8)"},
    {"file_locks", p_locks, "fcntl F_SETLK, flock, F_OFD_SETLK, F_GETLK from a child"},
    {"fsync", p_fsync, "fsync/fdatasync on a directory; sync_file_range; syncfs"},
    {"copy_ops", p_copy_ops, "fallocate, copy_file_range, sendfile, splice"},
    {"xattr", p_xattr, "fsetxattr(fd, \"user.probe\")"},
    {"inotify", p_inotify, "inotify_add_watch(dir, IN_CREATE) then create a file"},
    {"getdents", p_getdents, "readdir(/usr/lib)"},
    {"statfs", p_statfs, "statfs(/)"},
    {"memfd_shared", p_memfd_shared, "memfd_create+MAP_SHARED, child maps and writes, parent reads; seals"},
    {"scm_rights_memfd", p_scm_memfd, "memfd passed with SCM_RIGHTS, receiver maps MAP_SHARED and writes (wl_shm)"},
    {"sysv_shm", p_sysv_shm, "shmget/shmat, IPC_RMID, child shmat and write (MIT-SHM)"},
    {"mremap_madvise", p_mremap, "mremap MAYMOVE; MADV_DONTNEED zeroes; MAP_FIXED_NOREPLACE"},
    {"guard_page", p_guard_page, "read a PROT_NONE page between two mapped pages expects SIGSEGV"},
    {"sigaltstack", p_sigaltstack, "sigaltstack(4*AT_MINSIGSTKSZ)"},
    {"so_peercred", p_peercred, "getsockopt(SO_PEERCRED) on a socketpair"},
    {"abstract_socket", p_abstract_socket, "AF_UNIX abstract \"\\0/tmp/.X11-unix/X...\": bind, listen, nonblocking connect, poll(listener), accept4"},
    {"abstract_no_listener", p_abstract_nolistener, "connect to an abstract AF_UNIX name with no listener expects ECONNREFUSED"},
    {"unix_path_socket", p_unix_path_socket, "AF_UNIX path socket: bind, listen, nonblocking connect, poll(listener), accept4"},
    {"unix_socket_fd_pass", p_unix_fd_pass, "AF_UNIX path socket, blocking accept4, SCM_RIGHTS pipe fd"},
    {"tcp_loopback_poll", p_tcp_loopback, "TCP 127.0.0.1: bind, listen, connect, poll(listener), accept"},
    {"netlink_route", p_netlink, "socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE); getaddrinfo AI_ADDRCONFIG"},
    {"inet6", p_inet6, "socket(AF_INET6)+bind(::1)"},
    {"epoll_timerfd_signalfd_eventfd", p_eventfds, "epoll over timerfd, eventfd and signalfd"},
    {"posix_timers_clocks", p_posix_timer, "timer_create; clock_gettime for clocks 0..7"},
    {"pty", p_pty, "posix_openpt/grantpt/unlockpt/ptsname, TIOCSWINSZ, tcgetattr"},
    {"sem_open", p_sem_open, "sem_open(\"/probe\", O_CREAT) (POSIX semaphore in /dev/shm)"},
    {"ptrace", p_ptrace, "PTRACE_TRACEME, SIGSTOP, PTRACE_SETOPTIONS(EXITKILL|TRACESYSGOOD)"},
    {"proc_sys_dev_paths", p_paths, "stat+read of common /proc, /sys and /dev paths"},
};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    static char fallback[160];
    progress = shared == MAP_FAILED ? fallback : shared;
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        const struct probe *p = &probes[i];
        if (argc > 1 && !strstr(p->name, argv[1]))
            continue;
        int pfd[2];
        if (pipe(pfd) < 0)
            return 1;
        progress[0] = 0;
        pid_t pid = fork();
        if (pid == 0) {
            close(pfd[0]);
            alarm(15);
            detail[0] = 0;
            int r = p->fn();
            char line[700];
            const char *res;
            char eb[16];
            if (r == 0) res = "ok";
            else if (r < 0) res = "FAIL";
            else if ((res = errname(r)) == NULL) { snprintf(eb, sizeof eb, "E%d", r); res = eb; }
            int n = snprintf(line, sizeof line, "PROBE %s %s %s | repro: %s\n", p->name, res, detail[0] ? detail : "-", p->repro);
            write(pfd[1], line, n);
            _exit(0);
        }
        close(pfd[1]);
        char buf[800];
        ssize_t n, total = 0;
        int hung = 0;
        // The child's own alarm cannot interrupt a call that the kernel never
        // returns from, so the parent also gives up after 25 s.
        for (;;) {
            struct pollfd pf = {pfd[0], POLLIN, 0};
            int pr = poll(&pf, 1, 25000);
            if (pr == 0) { hung = 1; break; }
            if (pr < 0 && errno == EINTR) continue;
            n = read(pfd[0], buf + total, sizeof buf - 1 - total);
            if (n <= 0) break;
            total += n;
        }
        buf[total] = 0;
        close(pfd[0]);
        int st = 0;
        if (hung) {
            kill(pid, SIGKILL);
            for (int w = 0; w < 50 && waitpid(pid, &st, WNOHANG) == 0; w++) usleep(100000);
            printf("PROBE %s TIMEOUT hung in the kernel; the parent killed it after 25 s%s | repro: %s\n", p->name,
                   progress[0] ? progress : "", p->repro);
            continue;
        }
        wait_child(pid, &st);
        if (total > 0)
            fputs(buf, stdout);
        else if (WIFSIGNALED(st))
            printf("PROBE %s %s signal %d | repro: %s\n", p->name,
                   WTERMSIG(st) == SIGALRM ? "TIMEOUT" : "CRASH", WTERMSIG(st), p->repro);
        else
            printf("PROBE %s CRASH exit %d | repro: %s\n", p->name, WEXITSTATUS(st), p->repro);
    }
    return 0;
}
