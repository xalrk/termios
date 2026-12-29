// Makes system calls with likely and unlikely arguments, to see that the
// kernel lives. Only for the emulator (-g says so): on a real machine it could
// do harm, so there it prints the calls and makes none.
//
//   random_calls [-g] [-d] [-k LIST] [-n CALLS] [-t] FIRST-SEED [SEEDS]
//
// With -t two more threads make calls of their own (numbers from 10001 and
// 20001 on) with the same descriptors and memory. -d prints each call to standard error before it is made, -k LIST makes only
// those of the numbers in the list. Every seed is a process of its own, which
// is ended when it makes no progress. "done SEED" follows each. Whoever runs
// this looks at how the emulator ends: by a signal is a bug of the kernel.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define COUNT(x) ((int) (sizeof(x) / sizeof((x)[0])))
#define FDS 40
#define ARENA ((char *) 0x3000000000)
#define ARENA_SIZE 0x100000

// Arguments: f descriptor, A the current folder or a descriptor, s name,
// p memory with odd values, w memory to fill, t a time, v vectors, k a
// socket's address and K its length, m a message, M several or the flags of a
// mapping, a an address of the arena, n and N sizes, o and O offsets, i and x
// small numbers, g flags, G those of clone, S a signal, P a process, Q one to
// send signals to, c a command of fcntl, q a request of ioctl, l the address
// of a length, F of a futex.
static const struct { short number, weight; const char *name, *arguments; } calls[] = {
    {5, 2, "setxattr", "ssping"}, {6, 1, "lsetxattr", "ssping"}, {7, 2, "fsetxattr", "fsping"}, {8, 2, "getxattr", "sswn"},
    {9, 1, "lgetxattr", "sswn"}, {10, 2, "fgetxattr", "fswn"}, {11, 2, "listxattr", "swn"}, {12, 1, "llistxattr", "swn"},
    {13, 2, "flistxattr", "fwn"}, {14, 1, "removexattr", "ss"}, {15, 1, "lremovexattr", "ss"}, {16, 1, "fremovexattr", "fs"},
    {17, 2, "getcwd", "wn"}, {19, 2, "eventfd2", "ig"}, {20, 2, "epoll_create1", "g"},
    {21, 8, "epoll_ctl", "fifp"}, {22, 5, "epoll_pwait", "fwiip8"}, {23, 3, "dup", "f"}, {24, 3, "dup3", "ffg"}, {25, 10, "fcntl", "fcp"},
    {26, 1, "inotify_init1", "g"}, {27, 4, "inotify_add_watch", "fsg"}, {28, 2, "inotify_rm_watch", "fi"}, {29, 14, "ioctl", "fqp"},
    {30, 1, "ioprio_set", "iPi"}, {31, 1, "ioprio_get", "iP"}, {32, 3, "flock", "fi"}, {33, 2, "mknodat", "Asgi"}, {34, 3, "mkdirat", "Asi"},
    {35, 4, "unlinkat", "Asg"}, {36, 3, "symlinkat", "sAs"}, {37, 3, "linkat", "AsAsg"}, {39, 1, "umount2", "sg"}, {40, 1, "mount", "sssgp"},
    {43, 2, "statfs", "sw"}, {44, 2, "fstatfs", "fw"}, {45, 3, "truncate", "so"}, {46, 4, "ftruncate", "fo"},
    {47, 5, "fallocate", "fgoo"}, {48, 2, "faccessat", "Asi"}, {49, 1, "chdir", "s"}, {50, 1, "fchdir", "f"}, {52, 2, "fchmod", "fi"},
    {53, 2, "fchmodat", "Asi"}, {54, 2, "fchownat", "Asiig"}, {55, 2, "fchown", "fii"}, {56, 10, "openat", "Asgi"}, {57, 4, "close", "f"},
    {59, 2, "pipe2", "wg"}, {60, 1, "quotactl", "isiw"}, {61, 5, "getdents64", "fwn"}, {62, 5, "lseek", "foi"}, {63, 8, "read", "fwn"},
    {64, 8, "write", "fpn"}, {65, 5, "readv", "fvi"}, {66, 5, "writev", "fvi"}, {67, 4, "pread64", "fwno"}, {68, 4, "pwrite64", "fpno"},
    {69, 3, "preadv", "fvioo"}, {70, 3, "pwritev", "fvioo"}, {71, 5, "sendfile", "fflN"}, {72, 3, "pselect6", "iwwwtp"}, {73, 4, "ppoll", "pitp8"},
    {74, 3, "signalfd4", "fp8g"}, {75, 4, "vmsplice", "fvig"}, {76, 6, "splice", "flflNg"}, {77, 3, "tee", "ffng"}, {78, 2, "readlinkat", "Aswn"},
    {79, 3, "newfstatat", "Aswg"}, {80, 3, "fstat", "fw"}, {81, 1, "sync", ""}, {82, 1, "fsync", "f"}, {83, 1, "fdatasync", "f"},
    {84, 1, "sync_file_range", "foog"}, {85, 2, "timerfd_create", "ig"}, {86, 5, "timerfd_settime", "figw"}, {87, 3, "timerfd_gettime", "fw"},
    {88, 3, "utimensat", "Aspg"}, {89, 1, "acct", "s"}, {90, 1, "capget", "pw"}, {91, 1, "capset", "pp"}, {92, 1, "personality", "i"},
    {95, 4, "waitid", "iPwgw"}, {96, 1, "set_tid_address", "F"}, {97, 1, "unshare", "g"}, {98, 10, "futex", "FiitFi"},
    {99, 2, "set_robust_list", "pn"}, {100, 2, "get_robust_list", "Pww"}, {101, 1, "nanosleep", "tw"}, {102, 2, "getitimer", "iw"},
    {103, 2, "setitimer", "ipw"}, {104, 1, "kexec_load", "oopg"}, {105, 1, "init_module", "pns"}, {106, 1, "delete_module", "sg"},
    {107, 3, "timer_create", "ipw"}, {108, 3, "timer_gettime", "iw"}, {109, 2, "timer_getoverrun", "i"}, {110, 5, "timer_settime", "igpw"},
    {111, 2, "timer_delete", "i"}, {112, 1, "clock_settime", "ip"}, {113, 2, "clock_gettime", "iw"}, {114, 2, "clock_getres", "iw"},
    {115, 2, "clock_nanosleep", "igtw"}, {116, 1, "syslog", "iwn"}, {117, 6, "ptrace", "iPap"}, {118, 1, "sched_setparam", "Pp"},
    {119, 1, "sched_setscheduler", "Pip"}, {120, 1, "sched_getscheduler", "P"}, {121, 1, "sched_getparam", "Pw"}, {122, 1, "sched_setaffinity", "Pnp"},
    {123, 1, "sched_getaffinity", "Pnw"}, {124, 1, "sched_yield", ""}, {125, 1, "sched_get_priority_max", "i"},
    {127, 1, "sched_rr_get_interval", "Pw"}, {128, 1, "restart_syscall", ""}, {129, 2, "kill", "QS"}, {130, 1, "tkill", "QS"}, {131, 2, "tgkill", "QQS"},
    {132, 3, "sigaltstack", "pw"}, {133, 1, "rt_sigsuspend", "p8"}, {134, 4, "rt_sigaction", "Spw8"}, {135, 2, "rt_sigprocmask", "ipw8"},
    {136, 2, "rt_sigpending", "w8"}, {137, 2, "rt_sigtimedwait", "pwt8"}, {138, 2, "rt_sigqueueinfo", "QSp"}, {139, 1, "rt_sigreturn", ""},
    {140, 1, "setpriority", "iPi"}, {141, 1, "getpriority", "iP"}, {143, 1, "setregid", "ii"}, {145, 1, "setreuid", "ii"},
    {148, 1, "getresuid", "www"}, {149, 1, "setresgid", "iii"}, {150, 1, "getresgid", "www"},
    {151, 1, "setfsuid", "i"}, {152, 1, "setfsgid", "i"}, {153, 1, "times", "w"}, {154, 2, "setpgid", "PP"}, {155, 1, "getpgid", "P"},
    {156, 1, "getsid", "P"}, {157, 1, "setsid", ""}, {158, 2, "getgroups", "iw"}, {159, 2, "setgroups", "ip"}, {160, 1, "uname", "w"},
    {161, 1, "sethostname", "pn"}, {162, 1, "setdomainname", "pn"}, {163, 2, "getrlimit", "iw"}, {164, 1, "setrlimit", "ip"}, {165, 2, "getrusage", "iw"},
    {166, 1, "umask", "i"}, {167, 5, "prctl", "xpppp"}, {168, 1, "getcpu", "www"}, {169, 1, "gettimeofday", "ww"}, {170, 1, "settimeofday", "pp"},
    {171, 1, "adjtimex", "p"}, {179, 1, "sysinfo", "w"}, {180, 2, "mq_open", "sgip"}, {181, 1, "mq_unlink", "s"}, {182, 3, "mq_timedsend", "fpnit"},
    {183, 3, "mq_timedreceive", "fwnwt"}, {184, 2, "mq_notify", "fp"}, {185, 2, "mq_getsetattr", "fpw"}, {186, 2, "msgget", "ig"},
    {187, 4, "msgctl", "iip"}, {188, 4, "msgrcv", "iwnig"}, {189, 4, "msgsnd", "ipng"}, {190, 2, "semget", "iig"}, {191, 5, "semctl", "iiip"},
    {192, 3, "semtimedop", "ipit"}, {193, 3, "semop", "ipi"}, {194, 2, "shmget", "ing"}, {195, 4, "shmctl", "iip"}, {196, 4, "shmat", "iag"},
    {197, 3, "shmdt", "a"}, {198, 5, "socket", "iii"}, {199, 4, "socketpair", "iiiw"}, {200, 6, "bind", "fkK"}, {201, 4, "listen", "fi"},
    {202, 4, "accept", "fwl"}, {203, 6, "connect", "fkK"}, {204, 3, "getsockname", "fwl"}, {205, 3, "getpeername", "fwl"},
    {206, 8, "sendto", "fpngkK"}, {207, 8, "recvfrom", "fwngwl"}, {208, 9, "setsockopt", "fxxpK"}, {209, 8, "getsockopt", "fxxwl"},
    {210, 2, "shutdown", "fi"}, {211, 9, "sendmsg", "fmg"}, {212, 9, "recvmsg", "fmg"}, {213, 1, "readahead", "fon"}, {214, 1, "brk", "a"},
    {215, 5, "munmap", "an"}, {216, 6, "mremap", "annia"}, {217, 1, "add_key", "sspni"}, {219, 1, "keyctl", "ipppp"}, {220, 3, "clone", "Gaaaa"},
    {221, 1, "execve", "svv"}, {222, 12, "mmap", "aniMfO"}, {223, 1, "fadvise64", "fooi"}, {224, 1, "swapon", "sg"}, {225, 1, "swapoff", "s"},
    {226, 6, "mprotect", "ani"}, {227, 3, "msync", "ani"}, {228, 3, "mlock", "an"}, {229, 2, "munlock", "an"}, {230, 1, "mlockall", "i"},
    {231, 1, "munlockall", ""}, {232, 3, "mincore", "anw"}, {233, 7, "madvise", "ani"}, {234, 2, "remap_file_pages", "anioi"}, {235, 2, "mbind", "anipig"},
    {236, 1, "get_mempolicy", "wpiag"}, {237, 1, "set_mempolicy", "ipi"}, {238, 1, "migrate_pages", "Pipp"}, {239, 2, "move_pages", "Pippwi"},
    {240, 2, "rt_tgsigqueueinfo", "QQSp"}, {241, 2, "perf_event_open", "pPiifg"}, {242, 3, "accept4", "fwlg"}, {243, 6, "recvmmsg", "fMigt"},
    {260, 3, "wait4", "Pwgw"}, {261, 3, "prlimit64", "Pipw"}, {262, 1, "fanotify_init", "gi"}, {263, 1, "fanotify_mark", "fgoAs"},
    {264, 3, "name_to_handle_at", "Aswwg"}, {265, 3, "open_by_handle_at", "fpg"}, {266, 1, "clock_adjtime", "ip"}, {267, 2, "syncfs", "f"},
    {268, 1, "setns", "fg"}, {269, 5, "sendmmsg", "fMig"}, {270, 5, "process_vm_readv", "Pvivii"}, {271, 5, "process_vm_writev", "Pvivii"},
    {272, 2, "kcmp", "PPiii"}, {273, 1, "finit_module", "fsg"}, {274, 1, "sched_setattr", "Ppg"}, {275, 2, "sched_getattr", "Pwng"},
    {276, 4, "renameat2", "AsAsg"}, {277, 2, "seccomp", "igp"}, {278, 2, "getrandom", "wng"}, {279, 2, "memfd_create", "sg"}, {280, 1, "bpf", "ipn"},
    {281, 1, "execveat", "fsvvg"}, {282, 1, "userfaultfd", "g"}, {283, 2, "membarrier", "igi"}, {284, 2, "mlock2", "ang"}, {285, 6, "copy_file_range", "flflNg"},
    {286, 3, "preadv2", "fvioog"}, {287, 3, "pwritev2", "fvioog"}, {288, 1, "pkey_mprotect", "anii"}, {291, 4, "statx", "Asggw"},
    {292, 1, "io_pgetevents", "iiiwtp"}, {293, 3, "rseq", "pngi"}, {424, 3, "pidfd_send_signal", "fSpg"},
    {425, 1, "io_uring_setup", "ip"}, {428, 1, "open_tree", "Asg"}, {429, 1, "move_mount", "AsAsg"},
    {430, 1, "fsopen", "sg"}, {431, 1, "fsconfig", "fispi"}, {432, 1, "fsmount", "fgg"}, {433, 1, "fspick", "Asg"}, {434, 3, "pidfd_open", "Pg"},
    {435, 3, "clone3", "pn"}, {436, 1, "close_range", "ffg"}, {437, 4, "openat2", "Aspn"}, {438, 3, "pidfd_getfd", "ffg"}, {439, 2, "faccessat2", "Asig"},
    {440, 2, "process_madvise", "fviig"}, {441, 3, "epoll_pwait2", "fwitp8"}, {442, 1, "mount_setattr", "Asgpn"}, {443, 1, "quotactl_fd", "fiiw"},
    {444, 1, "landlock_create_ruleset", "png"}, {447, 1, "memfd_secret", "g"}, {448, 1, "process_mrelease", "fg"}, {449, 2, "futex_waitv", "piigt"},
    {451, 1, "cachestat", "fpwg"}, {452, 2, "fchmodat2", "Asig"}, {454, 2, "futex_wake", "Fgig"}, {455, 2, "futex_wait", "Fiigti"},
    {456, 2, "futex_requeue", "pgii"}, {457, 1, "statmount", "pwng"}, {458, 1, "listmount", "pwng"}, {462, 1, "mseal", "ang"},
    {470, 1, "none", "iiiiii"},
};

static struct shared {
    volatile int at;    // the number of the call that is being made
    atomic_int made;    // calls begun by all threads
    volatile int tid[3];
    volatile int pid;
} *shared;
static bool show, harmless = true, threads;
static unsigned long long seed;
static __thread uint32_t state;

static uint32_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15u;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9u;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebu;
    return (uint32_t) ((x ^ (x >> 31)) >> 16);
}
static uint32_t next(void) {
    return mix(seed * 1000003 + state++);
}
#define ONE_OF(...) (((const long[]) {__VA_ARGS__})[next() % (sizeof((long[]) {__VA_ARGS__}) / sizeof(long))])

static int fds[FDS];
static char *memory; // 64 KB, then a page that can be read only, then nothing
static int children[2];

static bool inside(const void *at, long size) {
    return (const char *) at >= memory && (const char *) at <= memory + 0x10000 - size;
}

static long odd_number(void) {
    switch (next() % 8) {
        case 0: return 0;
        case 1: return -1;
        case 2: return 1L << (next() % 64);
        case 3: return (1L << (next() % 63)) - 1;
        case 4: return -(1L << (next() % 40));
        case 5: return ONE_OF(0x7fffffff, 0x80000000, 0xffffffff, 0x100000000, 0x7fffffffffffffff, 1L << 63, 0x7ffff000, 0x7fffffff000);
        case 6: return (long) (memory + next() % 0x10000);
        default: return next() % 300;
    }
}

static int some_fd(void) {
    if (next() % 20 == 0)
        return ONE_OF(-1, -100, 1000, 0x7fffffff, 60, 61, 62, 63);
    return fds[next() % FDS];
}

// Somewhere in the memory, near its end at times; now and then nowhere.
static char *place(int size, bool align) {
    switch (next() % 24) {
        case 0: return NULL;
        case 1: return memory + 0x11000 - next() % 40;         // the end of what can be read
        case 2: return memory + 0x10000 - next() % (size + 1); // the end of what can be written
        case 3: return (char *) odd_number();
        case 4: return ARENA + next() % ARENA_SIZE;
        default: {
            size_t at = next() % (0x10000 - size);
            return memory + (align ? at & ~7ul : at);
        }
    }
}

static const char *some_name(void) {
    static const char *const names[] = {
        "a", "a", "b", "c", "d", "d", "d/a", "d/b", "d/e", "l", "l/a", "fifo", "socket", "", ".", "..", "d/..", "a/", "nope/a", "/proc/self/maps",
        "/proc/self/mem", "/proc/self/status", "/proc/self/fd/3", "/proc/self/fd", "/proc/self", "/proc/self/environ", "/proc/self/exe",
        "/proc/self/oom_score_adj", "/proc/self/pagemap", "/proc/self/task", "/proc/sys/kernel/pid_max", "/proc/mounts", "/dev/null", "/dev/zero",
        "/dev/ptmx", "/dev/tty", "/dev/shm/x", "user.a", "user.b", "security.capability", "trusted.x", "tmpfs", "proc", "x", "/proc/net/tcp",
        "/proc/self/coredump_filter", "/proc/self/comm", "/proc/self/clear_refs", "/proc/self/uid_map", "/proc/self/smaps", "/proc/self/stat",
    };
    const char *name = names[next() % COUNT(names)];
    char *at = place(4200, false);
    if (!inside(at, 4200))
        at = memory + next() % 0x8000;
    if (next() % 60 == 0) {
        int length = ONE_OF(255, 256, 4095, 4096, 4199);
        memset(at, next() % 2 ? 'x' : '/', length);
        at[length] = 0;
    } else {
        strcpy(at, name);
    }
    return at;
}

static long *some_time(void) {
    long *time = (void *) place(16, true);
    if (inside(time, 16)) {
        long first = next() % 8 ? 0 : odd_number(), second = next() % 8 ? ONE_OF(0, 1, 1000, 100000) : odd_number();
        memcpy(time, (long[2]) {first, second}, 16);
    }
    return time;
}

static struct iovec *vectors(void) {
    char *at = place(256, true);
    if (inside(at, 256)) {
        for (int i = 0; i < 16; i++) {
            struct iovec one = {.iov_base = place(256, false)};
            one.iov_len = next() % 20 == 0 ? odd_number() : ONE_OF(0, 1, 8, 100, 255, 4096, 5000);
            memcpy(at + i * sizeof(one), &one, sizeof(one));
        }
    }
    return (void *) at;
}

static __thread int address_length;
static char *address(void) {
    char *at = place(130, true);
    address_length = ONE_OF(16, 16, 16, 110, 28, 2, 3, 0, 128, 129, -1);
    if (!inside(at, 130))
        return at;
    switch (next() % 6) {
        case 0: case 1: case 2: {
            struct sockaddr_un un = {.sun_family = AF_UNIX};
            strcpy(un.sun_path, next() % 2 ? "socket" : "other");
            if (next() % 4 == 0)
                un.sun_path[0] = 0;
            memcpy(at, &un, sizeof(un));
            address_length = ONE_OF(9, 9, 9, 2, 3, 110, 108);
            break;
        }
        case 3: case 4: {
            struct sockaddr_in in = {.sin_family = AF_INET, .sin_port = htons(next() % 3 ? 0 : 40000 + next() % 50), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
            memcpy(at, &in, sizeof(in));
            address_length = 16;
            break;
        }
        default: {
            short family = ONE_OF(0, 1, 2, 10, 16, 17, 99);
            memcpy(at, &family, 2);
        }
    }
    return at;
}

static char *message(int count) {
    struct mmsghdr *all = (void *) (memory + (next() % 0x8000 & ~7u));
    for (int i = 0; i < count; i++) {
        struct msghdr *msg = &all[i].msg_hdr, head = {.msg_iov = vectors(), .msg_iovlen = next() % 30 ? ONE_OF(0, 1, 1, 2, 5) : odd_number()};
        if (next() % 3 == 0) {
            head.msg_name = address();
            head.msg_namelen = address_length;
        }
        if (next() % 2 == 0) {
            char *control = memory + 0x9000 + (next() % 0x4000 & ~7u);
            struct cmsghdr *item = (void *) control;
            item->cmsg_level = next() % 8 ? SOL_SOCKET : ONE_OF(0, 6, 17, 41);
            item->cmsg_type = next() % 8 ? 1 : ONE_OF(2, 3, 29, 8);
            int n = ONE_OF(0, 1, 1, 2, 3, 12, 253, 254);
            for (int k = 0; k < n; k++)
                ((int *) CMSG_DATA(item))[k] = some_fd();
            item->cmsg_len = next() % 20 ? CMSG_LEN(n * 4) : (size_t) odd_number();
            head.msg_control = control;
            head.msg_controllen = next() % 20 ? CMSG_SPACE(n * 4) : (size_t) ONE_OF(0, 1, 15, 16, 17, 24, 40, 70000, -1);
        }
        head.msg_flags = next();
        *msg = head;
    }
    return (char *) all;
}

static long argument(char kind) {
    if (next() % 40 == 0 && kind != 'Q')
        return odd_number();
    switch (kind) {
        case 'f': return some_fd();
        case 'A': return next() % 3 ? AT_FDCWD : some_fd();
        case 's': return (long) some_name();
        case 'p': {
            char *at = place(256, true);
            if (inside(at, 256)) {
                long words[16] = {0};
                switch (next() % 4) {
                    case 0: for (int i = 0; i < 16; i++) words[i] = odd_number(); break;
                    case 1: for (int i = 0; i < 32; i++) ((int *) words)[i] = next() % 5 ? next() % 64 : (unsigned) some_fd(); break;
                    case 2: break;
                    default: for (int i = 0; i < 16; i++) words[i] = next() % 3 ? next() % 20 : (long) place(64, true);
                }
                memcpy(at, words, sizeof(words));
            }
            return (long) at;
        }
        case 'w': return (long) place(4096, next() % 4);
        case 't': return next() % 4 ? (long) some_time() : 0;
        case 'v': return (long) vectors();
        case 'k': return (long) address();
        case 'K': return address_length;
        case 'm': return (long) message(1);
        case 'M': return (long) message(5);
        case 'j': return ONE_OF(0x21, 0x22, 0x01, 0x02, 0x31, 0x32, 0x12, 0x100022, 0x1022, 0x4022, 0x2022, 0x11, 0x122);
        case 'a': return (long) ARENA + (next() % (ARENA_SIZE >> 12) << 12) + (next() % 12 ? 0 : next() % 4096);
        case 'n': return next() % 16 ? ONE_OF(0, 1, 4, 7, 8, 16, 24, 100, 512, 4095, 4096, 4097, 0x2000, 0x5000, 0x10000, 0x11000) : odd_number();
        case 'N': return next() % 16 ? ONE_OF(0, 1, 100, 4096, 70000, 1000000) : odd_number();
        case 'o': return next() % 6 ? ONE_OF(0, 0, 1, 10, 100, 4095, 4096, 5000, 65536, 100000) : odd_number();
        case 'O': return next() % 12 ? ONE_OF(0, 0, 0x1000, 0x2000, 0x10000) : odd_number();
        case 'i': return next() % 12 ? next() % ONE_OF(2, 4, 8, 16, 40) : odd_number();
        case 'x': return next() % 12 ? next() % ONE_OF(8, 40, 80, 300) : odd_number();
        case 'g': {
            long flags = 0;
            for (int n = next() % 5; n > 0; n--)
                flags |= 1l << (next() % (next() % 8 ? 24 : 64));
            return flags;
        }
        case 'G': return (next() % 3 ? 0 : next() & 0x7e7e0000 & ~CLONE_VFORK) | (next() % 2 ? SIGCHLD : 0) | (next() % 6 ? 0 : CLONE_VM);
        case 'S': return next() % 12 ? next() % 66 : odd_number();
        case 'P': return next() % 12 ? ONE_OF(0, shared->pid, children[0], children[1], children[0], 1, 32000) : odd_number();
        case 'Q': return ONE_OF(shared->pid, children[0], children[1], children[0], 32000);
        case 'c': return next() % 12 ? (next() % 3 ? next() % 17 : ONE_OF(36, 37, 38, 1024, 1025, 1026, 1029, 1030, 1031, 1032, 1033, 1034)) : odd_number();
        case 'q':
            return next() % 4 ? ONE_OF(0x5401, 0x5402, 0x5403, 0x5404, 0x5409, 0x540a, 0x540b, 0x540e, 0x540f, 0x5410, 0x5411, 0x5412, 0x5413, 0x5414,
                    0x541b, 0x5420, 0x5421, 0x5422, 0x5423, 0x5424, 0x5429, 0x5450, 0x5451, 0x5452, 0x80045430, 0x40045431, 0x5441, 0x8901, 0x8904,
                    0x8906, 0x8910, 0x8912, 0x8913, 0x8915, 0x8927, 0x8933, 0x80086601, 0x40086602, 0xc020660b, 0x40049409, 0x40045436,
                    0x80081272, 0x1260, 0x5405, 0x5406, 0x40045435) :
                ONE_OF(0x5400, 0x8900, 0x6600, 0x1200, 0xb700, 0x40081200) + next() % 80;
        case 'l': {
            char *at = place(8, true);
            long length = next() % 8 ? ONE_OF(0, 4, 8, 16, 100, 4096) : odd_number();
            if (inside(at, 8))
                memcpy(at, &length, 8);
            return next() % 3 ? (long) at : 0;
        }
        case 'F': return (long) memory + 0x8000 + next() % 4 * 4 + (next() % 20 == 0);
        case '8': return 8;
        default: return 0;
    }
}

static void on_poke(int sig) {
    (void) sig;
}

static void open_all(void) {
    int two[2], n = 0;
#define ADD(call) do { int added = (call); if (n < FDS) fds[n++] = added; } while (0)
#define ADD_TWO(call) do { two[0] = two[1] = -1; (void) !(call); ADD(two[0]); ADD(two[1]); } while (0)
    ADD(open("a", O_RDWR | O_CREAT, 0644));
    (void) !write(fds[0], memory, 5000);
    ADD(open("b", O_RDWR | O_CREAT | O_APPEND, 0644));
    ADD(open("a", O_RDONLY));
    ADD(open("d", O_RDONLY | O_DIRECTORY));
    ADD(open("a", O_PATH));
    ADD(open("fifo", O_RDWR | O_NONBLOCK));
    ADD_TWO(pipe(two));
    ADD_TWO(pipe2(two, O_NONBLOCK));
    ADD(eventfd(3, EFD_NONBLOCK));
    ADD(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK));
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    ADD(signalfd(-1, &set, SFD_NONBLOCK));
    ADD(inotify_init1(IN_NONBLOCK));
    ADD(epoll_create1(0));
    ADD(epoll_create1(0));
    ADD_TWO(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, two));
    ADD_TWO(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, two));
    ADD_TWO(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, two));
    ADD(socket(AF_UNIX, SOCK_STREAM, 0));
    ADD(socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0));
    ADD(socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0));
    ADD(socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, 0));
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in in = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(in);
    (void) !bind(listener, (void *) &in, len);
    listen(listener, 3);
    getsockname(listener, (void *) &in, &len);
    (void) !connect(client, (void *) &in, len);
    ADD(listener);
    ADD(client);
    ADD(syscall(SYS_memfd_create, "memory", 3));
    (void) !ftruncate(fds[n - 1], 10000);
    int terminal = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
    ADD(terminal);
    char name[64];
    if (terminal >= 0 && unlockpt(terminal) == 0 && ptsname_r(terminal, name, sizeof(name)) == 0)
        ADD(open(name, O_RDWR | O_NOCTTY | O_NONBLOCK));
    ADD(open("/proc/self/maps", O_RDONLY));
    ADD(open("/proc/self/mem", O_RDWR));
    ADD(open("/dev/zero", O_RDWR));
    ADD(open("/proc", O_RDONLY | O_DIRECTORY));
    ADD(syscall(434 /* pidfd_open */, children[0], 0));
    while (n < FDS)
        ADD(100 + n);
}

static bool wanted(const char *list, int number) {
    if (list == NULL)
        return true;
    while (*list) {
        char *end;
        long from = strtol(list, &end, 10), to = from;
        if (*end == '-')
            to = strtol(end + 1, &end, 10);
        if (number >= from && number <= to)
            return true;
        list = *end ? end + 1 : end;
    }
    return false;
}

static void one_call(int number) {
    int total = 0, which = 0;
    for (int i = 0; i < COUNT(calls); i++)
        total += calls[i].weight;
    state = number * 1024;
    int at = next() % total;
    for (; at >= calls[which].weight; which++)
        at -= calls[which].weight;
    long arg[6] = {0};
    const char *kinds = calls[which].arguments;
    int nr = calls[which].number;
    for (int i = 0; kinds[i] && i < 6; i++)
        arg[i] = argument(nr == 222 && i == 3 ? 'j' : kinds[i]);
    if (show)
        fprintf(stderr, "%d %s(%#lx, %#lx, %#lx, %#lx, %#lx, %#lx)\n", number, calls[which].name, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5]);
    if (harmless)
        return;
    // Not the limits of the process that looks after this one.
    if (nr == 261 && arg[0] == 1)
        arg[0] = 0;
    long result = syscall(nr, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5]);
    // The new process or thread has done its part.
    if (result == 0 && (nr == 220 || nr == 435))
        syscall(SYS_exit, 0);
    if (show)
        fprintf(stderr, "    %d = %ld%s%s\n", number, result, result == -1 ? " " : "", result == -1 ? strerror(errno) : "");
    // What it made takes the place of another descriptor.
    if (result > 12 && result < 1000 && fcntl((int) result, F_GETFD) >= 0)
        fds[next() % FDS] = (int) result;
}

static const char *keep;
static int number_of_calls = 200;

static void *make_calls(void *which) {
    int first = (int) (long) which * 10000;
    shared->tid[(long) which] = syscall(SYS_gettid);
    struct sigaction poke = {.sa_handler = on_poke};
    sigset_t none;
    sigemptyset(&none);
    for (int number = first + 1; number <= first + number_of_calls; number++) {
        if (!wanted(keep, number))
            continue;
        shared->at = number;
        atomic_fetch_add(&shared->made, 1);
        sigaction(SIGUSR1, &poke, NULL);
        sigprocmask(SIG_SETMASK, &none, NULL);
        one_call(number);
    }
    shared->tid[(long) which] = 0;
    return NULL;
}

static void run_seed(void) {
    shared->pid = getpid();
    for (int i = 0; i < 2; i++) {
        children[i] = harmless ? 30000 + i : fork();
        if (children[i] == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            for (int n = 0; n < 60; n++)
                usleep(100000);
            _exit(0);
        }
    }
    memory = mmap((void *) 0x2000000000, 0x12000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    for (int i = 0; i < 0x11000 / 8; i++)
        ((long *) memory)[i] = i % 3 ? i % 50 : (long) memory + i;
    mprotect(memory + 0x10000, 0x1000, PROT_READ);
    munmap(memory + 0x11000, 0x1000);
    mmap(ARENA, ARENA_SIZE / 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    mkdir("d", 0755);
    mkfifo("fifo", 0644);
    (void) !symlink("d", "l");
    state = 1;
    open_all();
    pthread_t more[2];
    for (long i = 0; threads && i < 2; i++)
        pthread_create(&more[i], NULL, make_calls, (void *) (i + 1));
    make_calls(NULL);
    for (int i = 0; threads && i < 2; i++)
        pthread_join(more[i], NULL);
}

static int remove_one(const char *name, const struct stat *st, int type, struct FTW *at) {
    (void) st, (void) type, (void) at;
    remove(name);
    return 0;
}

static void end_children(void) {
    // The first process of the emulator, which may have lost its /proc.
    if (!harmless && getpid() == 1) {
        kill(-1, SIGKILL);
        return;
    }
    char list[256], task[64];
    snprintf(task, sizeof(task), "/proc/self/task/%d/children", getpid());
    int file = open(task, O_RDONLY);
    ssize_t len = file >= 0 ? read(file, list, sizeof(list) - 1) : 0;
    close(file);
    list[len > 0 ? len : 0] = 0;
    for (char *at = strtok(list, " "); at != NULL; at = strtok(NULL, " "))
        if (atoi(at) > 1)
            kill(atoi(at), SIGKILL);
}

// Those that do not end; with -d it stays, to be looked at from outside.
static void show_children(void) {
    char name[64], line[600];
    printf("LEFT %llu: a process does not end after SIGKILL\n", seed);
    snprintf(name, sizeof(name), "/proc/self/task/%d/children", getpid());
    int file = open(name, O_RDONLY);
    ssize_t len = file >= 0 ? read(file, line, sizeof(line) - 1) : 0;
    close(file);
    line[len > 0 ? len : 0] = 0;
    printf("children (%d): %s\n", file, line);
    char *next = line;
    for (int pid; (pid = strtol(next, &next, 10)) > 0;) {
        char status[600];
        snprintf(name, sizeof(name), "/proc/%d/stat", pid);
        file = open(name, O_RDONLY);
        len = file >= 0 ? read(file, status, sizeof(status) - 1) : 0;
        close(file);
        printf("%.*s\n", (int) (len > 0 ? len : 0), status);
    }
    fflush(stdout);
    while (show)
        pause();
}

int main(int argc, char **argv) {
    int option;
    while ((option = getopt(argc, argv, "dgk:n:t")) != -1) {
        switch (option) {
            case 'd': show = true; break;
            case 'g': harmless = false; break;
            case 'k': keep = optarg; break;
            case 'n': number_of_calls = atoi(optarg); break;
            case 't': threads = true; break;
            default: return 2;
        }
    }
    if (optind >= argc)
        return 2;
    if (!harmless && access("/proc/self", F_OK) < 0) {
        mkdir("/proc", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
    }
    // The emulator has this file and no other kernel does.
    if (access("/proc/ish", F_OK) < 0)
        harmless = true;
    if (harmless)
        show = true;
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    unsigned long long first = strtoull(argv[optind], NULL, 0);
    unsigned long long count = argc - optind > 1 ? strtoull(argv[optind + 1], NULL, 0) : 1;
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    for (seed = first; seed < first + count; seed++) {
        char folder[64];
        snprintf(folder, sizeof(folder), "rc-%llu", seed);
        mkdir(folder, 0755);
        shared->at = shared->made = 0;
        memset((void *) shared->tid, 0, sizeof(shared->tid));
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            if (chdir(folder) < 0)
                _exit(1);
            run_seed();
            _exit(0);
        }
        // Wakes it from every wait, and ends it when one call takes a second.
        int last = -1, still = 0, status;
        for (int n = 0; n < 2000; n++) {
            if (waitpid(pid, &status, WNOHANG) != 0)
                break;
            usleep(still ? 20000 : 2000);
            still = shared->made == last ? still + 1 : 0;
            last = shared->made;
            if (still > 1) {
                for (int i = 0; i < 3; i++)
                    if (shared->tid[i] > 0)
                        syscall(SYS_tgkill, pid, shared->tid[i], SIGUSR1);
                kill(pid, SIGCONT);
            }
            if (still > 50)
                break;
        }
        kill(pid, SIGKILL);
        // What it leaves comes to this process, whatever its group.
        int waits = 0;
        for (; waits < 1000; waits++) {
            pid_t got = waitpid(-1, &status, WNOHANG | __WALL);
            if (got < 0)
                break;
            if (got == 0) {
                end_children();
                usleep(2000);
            }
        }
        if (waits == 1000)
            show_children();
        nftw(folder, remove_one, 20, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
        printf("done %llu at %d\n", seed, shared->made);
        fflush(stdout);
    }
    return 0;
}
