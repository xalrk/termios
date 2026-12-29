// Calls from many threads and processes at once on the same few descriptors,
// mappings, names, and children, to see whether the emulator lives through
// it: random_calls.py runs it and reads what it prints. Every call is one that
// works; nothing it answers is looked at. Usage: races [-n CALLS] SEED [COUNT].
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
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
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

enum { FIRST = 20, SLOTS = 14, THREADS = 4, CHILDREN = 6, PAGES = 32 };
#define PAGE 4096

static struct { atomic_int made, children; } *shared;
static int calls = 200;
static bool in_emulator;
static char *arena;
static atomic_int child[CHILDREN];
static int segment = -1;
static __thread uint64_t random_state;
static __thread int depth; // 0: a thread of the first process, 1: of a child

static unsigned next(unsigned below) {
    random_state = random_state * 6364136223846793005u + 1442695040888963407u;
    return (random_state >> 33) % below;
}
static int slot(void) {
    return FIRST + next(SLOTS);
}
// A new descriptor takes a slot, and what was there is closed by that.
static void put(int fd) {
    if (fd < 0)
        return;
    dup3(fd, slot(), next(2) ? O_CLOEXEC : 0);
    if (fd < FIRST || fd >= FIRST + SLOTS)
        close(fd);
}

static void make_something(void) {
    int two[2] = {-1, -1};
    char name[64];
    struct itimerspec soon = {{0, 700000}, {0, 300000}};
    sigset_t set;
    switch (next(15)) {
        case 0: case 1: pipe2(two, O_NONBLOCK | (next(4) ? 0 : O_DIRECT)); break;
        case 2: case 3: socketpair(AF_UNIX, (int[]) {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET}[next(3)] | SOCK_NONBLOCK, 0, two); break;
        case 4: put(eventfd(next(3), EFD_NONBLOCK)); break;
        case 5:
            two[0] = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
            timerfd_settime(two[0], 0, &soon, NULL);
            break;
        case 6:
            sigemptyset(&set);
            sigaddset(&set, SIGUSR2);
            put(signalfd(-1, &set, SFD_NONBLOCK));
            break;
        case 7:
            two[0] = inotify_init1(IN_NONBLOCK);
            inotify_add_watch(two[0], next(2) ? "." : "a", IN_ALL_EVENTS);
            break;
        case 8: case 9: put(epoll_create1(0)); break;
        case 10:
            two[0] = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
            if (two[0] >= 0 && grantpt(two[0]) == 0 && unlockpt(two[0]) == 0 && ptsname_r(two[0], name, sizeof(name)) == 0)
                two[1] = open(name, O_RDWR | O_NONBLOCK | (next(3) ? O_NOCTTY : 0));
            break;
        case 11: put(open("fifo", (next(2) ? O_RDWR : O_RDONLY) | O_NONBLOCK)); break;
        case 12: put(open((const char *[]) {"a", "b", "m/a", "/dev/tty", "."}[next(5)], next(4) ? O_RDWR | O_CREAT | O_NONBLOCK | O_NOCTTY : O_RDONLY | O_NONBLOCK, 0644)); break;
        case 13: {
            struct sockaddr_un at = {AF_UNIX, "s"};
            two[0] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
            unlink("s");
            bind(two[0], (struct sockaddr *) &at, sizeof(at));
            listen(two[0], 2);
            two[1] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
            connect(two[1], (struct sockaddr *) &at, sizeof(at));
            break;
        }
        case 14: put(syscall(SYS_pidfd_open, atomic_load(&child[next(CHILDREN)]), 0)); break;
    }
    put(two[0]);
    put(two[1]);
}

static void use_descriptor(void) {
    static __thread char buf[9000];
    int fd = slot(), other = slot(), status;
    struct epoll_event event = {.events = EPOLLIN | (next(2) ? EPOLLOUT : 0) | (next(2) ? EPOLLET : 0) | (next(4) ? 0 : EPOLLONESHOT), .data.fd = other}, got[8];
    char control[CMSG_SPACE(2 * sizeof(int))] = {0};
    struct iovec iov = {buf, 1 + next(5000)};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    switch (next(24)) {
        case 0: case 1: (void) !read(fd, buf, 1 + next(sizeof(buf) - 1)); break;
        case 2: case 3: (void) !write(fd, buf, 1 + next(sizeof(buf) - 1)); break;
        case 4: case 5: case 6: epoll_ctl(fd, EPOLL_CTL_ADD, other, &event); break;
        case 7: epoll_ctl(fd, next(2) ? EPOLL_CTL_DEL : EPOLL_CTL_MOD, other, &event); break;
        case 8: case 9: epoll_wait(fd, got, 8, next(3)); break;
        case 10: {
            struct pollfd all[SLOTS];
            for (int i = 0; i < SLOTS; i++)
                all[i] = (struct pollfd) {FIRST + i, next(2) ? POLLIN : POLLIN | POLLOUT, 0};
            poll(all, SLOTS, next(3));
            break;
        }
        case 11: case 12: close(fd); break;
        case 13: dup3(fd, other, next(2) ? O_CLOEXEC : 0); break;
        case 14: case 15: {
            struct cmsghdr *head = CMSG_FIRSTHDR(&message);
            head->cmsg_level = SOL_SOCKET;
            head->cmsg_type = SCM_RIGHTS;
            head->cmsg_len = CMSG_LEN(2 * sizeof(int));
            memcpy(CMSG_DATA(head), (int[]) {other, slot()}, 2 * sizeof(int));
            sendmsg(fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
            break;
        }
        case 16: case 17:
            if (recvmsg(fd, &message, MSG_DONTWAIT | (next(5) ? 0 : MSG_PEEK)) >= 0)
                for (struct cmsghdr *head = CMSG_FIRSTHDR(&message); head != NULL; head = CMSG_NXTHDR(&message, head))
                    if (head->cmsg_type == SCM_RIGHTS)
                        for (size_t i = 0; CMSG_LEN((i + 1) * sizeof(int)) <= head->cmsg_len; i++) {
                            memcpy(&status, CMSG_DATA(head) + i * sizeof(int), sizeof(int));
                            put(status);
                        }
            break;
        case 18: shutdown(fd, next(3)); break;
        case 19: put(accept4(fd, NULL, NULL, SOCK_NONBLOCK)); break;
        case 20: splice(fd, NULL, other, NULL, 1 + next(9000), SPLICE_F_NONBLOCK); break;
        case 21: tee(fd, other, 1 + next(9000), SPLICE_F_NONBLOCK); break;
        case 22: (void) !sendfile(fd, other, NULL, 3000); break;
        case 23:
            snprintf(buf, 64, "/proc/self/fd/%d", fd);
            put(open(buf, O_RDONLY | O_NONBLOCK | O_NOCTTY));
            break;
    }
}

static void use_terminal(void) {
    int fd = slot(), number = next(3) ? getpgrp() : getpid();
    struct termios how;
    switch (next(8)) {
        case 0: ioctl(fd, TIOCSCTTY, next(2)); break;
        case 1: ioctl(fd, TIOCNOTTY); break;
        case 2: ioctl(fd, TIOCSPGRP, &number); break;
        case 3: ioctl(fd, TIOCGPGRP, &number); break;
        case 4: ioctl(fd, TIOCSWINSZ, &(struct winsize) {next(50), next(50), 0, 0}); break;
        case 5: tcflush(fd, TCIOFLUSH); break;
        case 6:
            if (tcgetattr(fd, &how) == 0) {
                how.c_lflag ^= next(2) ? ICANON : ECHO;
                tcsetattr(fd, TCSANOW, &how);
            }
            break;
        case 7: put(ioctl(fd, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_NONBLOCK)); break;
    }
}

// What leaves a gap stays inside one of three parts with a page between them:
// in a larger gap a new thread's stack would find room, and be written over.
enum { PART = (PAGES - 2) / 3 };
static int part_page(int count) {
    return next(3) * (PART + 1) + next(PART - count + 1);
}

static void use_memory(void) {
    int page = next(PAGES), count = 1 + next(PAGES - page), fd, what = next(11);
    if (what == 3 || what == 5 || what == 9) {
        count = 1 + next(PART);
        page = part_page(count);
    }
    char *at = arena + page * PAGE;
    size_t size = (size_t) count * PAGE;
    switch (what) {
        case 0: case 1: mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); break;
        case 2: mmap(at, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0); break;
        case 3: munmap(at, size); break;
        case 4: mprotect(at, size, (int[]) {PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE, PROT_READ | PROT_EXEC}[next(4)]); break;
        case 5: mremap(at, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, arena + part_page(count) * PAGE); break;
        case 6: madvise(at, size, (int[]) {MADV_DONTNEED, MADV_WILLNEED, MADV_FREE, MADV_DONTFORK}[next(4)]); break;
        case 7:
            fd = open("a", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            (void) !ftruncate(fd, next(PAGES) * PAGE);
            mmap(at, size, PROT_READ | PROT_WRITE, (next(2) ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, fd, 0);
            close(fd);
            break;
        case 8: shmat(segment, arena + part_page(3) * PAGE, SHM_REMAP | (next(2) ? SHM_RDONLY : 0)); break; // three pages
        case 9: shmdt(at); break;
        // Touched through the kernel, so that no fault ends the process.
        case 10: {
            int two[2];
            if (pipe2(two, O_NONBLOCK | O_CLOEXEC) == 0) {
                (void) !write(two[1], at, size > 8192 ? 8192 : size);
                (void) !read(two[0], arena + next(PAGES) * PAGE, 8192);
                close(two[0]);
                close(two[1]);
            }
        }
    }
}

static void use_names(void) {
    static const char *const names[] = {"a", "b", "c", "d/a", "d/b", "m/a", "m", "d"};
    const char *one = names[next(8)], *two = names[next(8)];
    char list[2000];
    int fd;
    switch (next(11)) {
        case 0: rename(one, two); break;
        case 1: link(one, two); break;
        case 2: unlink(one); break;
        case 3: mkdir(one, 0755); break;
        case 4: rmdir(one); break;
        case 5: close(open(one, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)); break;
        case 6: symlink(one, two); break;
        case 7:
            fd = open(next(2) ? "." : "d", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            while (syscall(SYS_getdents64, fd, list, sizeof(list)) > 0)
                continue;
            close(fd);
            break;
        case 8:
            fd = open("a", O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            flock(fd, (next(2) ? LOCK_EX : LOCK_SH) | LOCK_NB);
            fcntl(fd, F_SETLK, &(struct flock) {.l_type = next(3), .l_whence = SEEK_SET, .l_start = next(10), .l_len = 5});
            close(fd);
            break;
        case 9: if (in_emulator) mount("tmpfs", "m", "tmpfs", 0, NULL); break;
        case 10: if (in_emulator) umount2("m", next(2) ? MNT_DETACH : 0); break;
    }
}

static void look_at_process(void) {
    static const char *const files[] = {"stat", "status", "maps", "smaps", "cmdline", "environ", "fd", "task", "fdinfo", "limits", "comm", "statm", "cwd", "exe"};
    char name[80], text[3000];
    int pid = next(3) ? atomic_load(&child[next(CHILDREN)]) : getpid();
    snprintf(name, sizeof(name), "/proc/%d/%s", pid, files[next(14)]);
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (syscall(SYS_getdents64, fd, text, sizeof(text)) < 0)
        for (int i = 0; i < 20 && read(fd, text, sizeof(text)) > 0; i++)
            continue;
    close(fd);
    (void) !readlink(name, text, sizeof(text));
}

static void one_call(void);

static void *short_thread(void *seed) {
    random_state = (uintptr_t) seed;
    depth = 1;
    for (int i = next(12); i >= 0; i--)
        one_call();
    return NULL;
}
static void start_thread(void) {
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 65536);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&thread, &attr, short_thread, (void *) (uintptr_t) (random_state | 1));
    pthread_attr_destroy(&attr);
}

static void a_child(void) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    depth = 1;
    random_state ^= getpid() * 77777u;
    if (next(3) == 0)
        setsid();
    if (next(6) == 0)
        ptrace(PTRACE_TRACEME, 0, 0, 0);
    if (next(3) == 0)
        for (int i = next(3); i >= 0; i--)
            start_thread();
    for (int i = next(25); i >= 0; i--)
        one_call();
    switch (next(5)) {
        case 0: case 1: execl("/proc/self/exe", "races", "end", NULL); break;
        case 2: raise(SIGKILL); break;
        case 3: syscall(SYS_exit, 0); break; // its threads go on
    }
    _exit(0);
}
static void use_children(void) {
    int at = next(CHILDREN), pid = atomic_load(&child[at]), status;
    // Outside the emulator a number may be someone else's by now.
    siginfo_t info;
    if (!in_emulator && pid > 1 && waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) < 0)
        pid = 0;
    switch (next(10)) {
        case 0: case 1: case 2:
            if (depth != 0 || atomic_fetch_add(&shared->children, 1) >= 60)
                return;
            // No memory is shared, but the descriptors may be.
            pid = next(3) ? fork() : (int) syscall(SYS_clone, (long) (CLONE_FILES | CLONE_FS | SIGCHLD), 0L, 0L, 0L, 0L);
            if (pid == 0)
                a_child();
            if (pid > 0)
                atomic_store(&child[at], pid);
            break;
        case 3: if (pid > 1) kill(pid, SIGKILL); break;
        case 4: if (pid > 1) kill(pid, next(2) ? SIGSTOP : SIGCONT); break;
        case 5: if (pid > 1) setpgid(pid, next(2) ? 0 : getpgrp()); break;
        case 6: waitpid(next(2) || pid <= 1 ? -1 : pid, &status, WNOHANG | WUNTRACED); break;
        case 7: if (pid > 1) ptrace(next(2) ? PTRACE_CONT : PTRACE_KILL, pid, 0, 0); break;
        case 8: if (pid > 1) kill(pid, SIGUSR1); break;
        case 9: if (pid > 1) put(syscall(SYS_pidfd_open, pid, 0)); break;
    }
}

static void use_signals(void) {
    struct itimerval soon = {{0, 0}, {0, 200 + next(800)}};
    static int word;
    struct timespec moment = {0, 300000};
    timer_t timer;
    sigset_t set;
    switch (next(7)) {
        case 0: setitimer(ITIMER_REAL, &soon, NULL); break;
        case 1: kill(getpid(), next(2) ? SIGUSR1 : SIGUSR2); break;
        case 2:
            if (timer_create(CLOCK_MONOTONIC, NULL, &timer) == 0) {
                timer_settime(timer, 0, &(struct itimerspec) {{0, 100000}, {0, 100000}}, NULL);
                sched_yield();
                timer_delete(timer);
            }
            break;
        case 3: syscall(SYS_futex, &word, 0 /* wait */, 0, &moment, NULL, 0); break;
        case 4: syscall(SYS_futex, &word, 1 /* wake */, 9, NULL, NULL, 0); break;
        case 5:
            sigemptyset(&set);
            sigaddset(&set, SIGUSR2);
            sigprocmask(next(2) ? SIG_BLOCK : SIG_UNBLOCK, &set, NULL);
            break;
        case 6: sigemptyset(&set); sigaddset(&set, SIGUSR2); sigtimedwait(&set, NULL, &moment); break;
    }
}

static void one_call(void) {
    atomic_fetch_add(&shared->made, 1);
    unsigned what = next(100);
    if (what < 18) make_something();
    else if (what < 52) use_descriptor();
    else if (what < 57) use_terminal();
    else if (what < 67) use_memory();
    else if (what < 75) use_names();
    else if (what < 82) look_at_process();
    else if (what < 93) use_children();
    else if (what < 98) use_signals();
    else if (what < 99) syscall(SYS_close_range, slot(), FIRST + SLOTS - 1, 0);
    else if (depth == 0) start_thread();
}

static void on_signal(int sig) {
    (void) sig;
}
static void *calls_of(void *seed) {
    random_state = (uintptr_t) seed;
    for (int i = 0; i < calls; i++)
        one_call();
    return NULL;
}
static void run_seed(unsigned long long seed) {
    struct sigaction act = {.sa_handler = on_signal, .sa_flags = seed % 2 ? SA_RESTART : 0};
    int often[] = {SIGUSR1, SIGUSR2, SIGALRM, SIGHUP, SIGPIPE, SIGWINCH, SIGTTIN, SIGTTOU, SIGTSTP, SIGCHLD, SIGIO};
    for (size_t i = 0; i < sizeof(often) / sizeof(*often); i++)
        sigaction(often[i], &act, NULL);
    setsid();
    arena = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    segment = shmget(IPC_PRIVATE, 3 * PAGE, 0600);
    // Gone with its last attachment; Linux takes new ones until then.
    void *held = shmat(segment, NULL, 0);
    shmctl(segment, IPC_RMID, NULL);
    mkdir("d", 0755);
    mkdir("m", 0755);
    mkfifo("fifo", 0644);
    pthread_t thread[THREADS];
    for (int i = 0; i < THREADS; i++)
        pthread_create(&thread[i], NULL, calls_of, (void *) (uintptr_t) (seed * 1000003 + i * 7919 + 1));
    // Some end with calls under way.
    if (seed % 3 == 0) {
        usleep(20000 + seed % 7 * 10000);
        if (seed % 2)
            execl("/proc/self/exe", "races", "end", NULL);
        _exit(0);
    }
    for (int i = 0; i < THREADS; i++)
        pthread_join(thread[i], NULL);
    shmdt(held);
}

static int remove_one(const char *name, const struct stat *st, int type, struct FTW *at) {
    (void) st, (void) type, (void) at;
    remove(name);
    return 0;
}
static int first_child(void) {
    char name[64], list[32] = "";
    snprintf(name, sizeof(name), "/proc/self/task/%d/children", getpid());
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    (void) !read(fd, list, sizeof(list) - 1);
    close(fd);
    if (fd >= 0)
        return atoi(list);
    // Without that file: the first process there is besides this one.
    DIR *all = opendir("/proc");
    int pid = 0;
    for (struct dirent *one; all != NULL && pid <= 1 && (one = readdir(all)) != NULL;)
        pid = atoi(one->d_name);
    if (all != NULL)
        closedir(all);
    return pid > 1 ? pid : 0;
}
static void show_status(int pid) {
    char name[64], text[1200];
    snprintf(name, sizeof(name), "/proc/%d/task", pid);
    DIR *all = opendir(name);
    for (struct dirent *one; all != NULL && (one = readdir(all)) != NULL;) {
        if (atoi(one->d_name) == 0)
            continue;
        snprintf(name, sizeof(name), "/proc/%d/task/%d/stat", pid, atoi(one->d_name));
        int fd = open(name, O_RDONLY | O_CLOEXEC);
        ssize_t len = fd >= 0 ? read(fd, text, sizeof(text)) : 0;
        close(fd);
        printf("thread: %.*s\n", (int) (len > 0 ? len : 0), text);
    }
    if (all != NULL)
        closedir(all);
    static const char *const files[] = {"stat", "wchan", "syscall"};
    for (int i = 0; i < 3; i++) {
        snprintf(name, sizeof(name), "/proc/%d/%s", pid, files[i]);
        int fd = open(name, O_RDONLY | O_CLOEXEC);
        ssize_t len = fd >= 0 ? read(fd, text, sizeof(text)) : 0;
        close(fd);
        if (len > 0)
            printf("%s: %.*s\n", files[i], (int) len, text);
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "end"))
        return 0;
    int option;
    bool stay = false;
    // Those of random_calls that mean nothing here are taken too.
    while ((option = getopt(argc, argv, "dgk:n:t")) != -1) {
        if (option == 'n')
            calls = atoi(optarg);
        else if (option == 'd')
            stay = true;
        else if (option == '?')
            return 2;
    }
    if (optind >= argc)
        return 2;
    if (access("/proc/self", F_OK) < 0) {
        mkdir("/proc", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
    }
    in_emulator = access("/proc/ish", F_OK) == 0;
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    unsigned long long first = strtoull(argv[optind], NULL, 0), count = argc - optind > 1 ? strtoull(argv[optind + 1], NULL, 0) : 1;
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    for (unsigned long long seed = first; seed < first + count; seed++) {
        char folder[64];
        snprintf(folder, sizeof(folder), "races-%llu", seed);
        mkdir(folder, 0755);
        shared->made = shared->children = 0;
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            if (chdir(folder) < 0)
                _exit(1);
            run_seed(seed);
            _exit(0);
        }
        // Thirty seconds without a new call: something does not come back.
        int last = -1, still = 0, status;
        while (waitpid(pid, &status, WNOHANG) == 0 && still < 3000) {
            usleep(10000);
            int made = shared->made;
            still = made == last ? still + 1 : 0;
            last = made;
            if (still > 20)
                kill(pid, SIGCONT);
        }
        if (still == 3000) {
            printf("LEFT %llu: a call does not come back\n", seed);
            show_status(pid);
            fflush(stdout);
            while (stay)
                pause();
        }
        kill(pid, SIGKILL);
        int waits = 0;
        for (; waits < 1500; waits++) {
            pid_t got = waitpid(-1, &status, WNOHANG | __WALL);
            if (got < 0)
                break;
            if (got == 0) {
                int left = in_emulator && getpid() == 1 ? -1 : first_child();
                if (left != 0 && left != 1)
                    kill(left, SIGKILL);
                usleep(2000);
            }
        }
        if (waits == 1500) {
            printf("LEFT %llu: a process does not end after SIGKILL\n", seed);
            show_status(first_child());
            fflush(stdout);
            while (stay)
                pause();
        }
        for (int i = 0; in_emulator && i < 50; i++) {
            char name[80];
            snprintf(name, sizeof(name), "%s/m", folder);
            if (umount2(name, MNT_DETACH) < 0)
                break;
        }
        nftw(folder, remove_one, 20, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
        printf("done %llu at %d\n", seed, shared->made);
        fflush(stdout);
    }
    return 0;
}
