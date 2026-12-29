// /proc/self/status, /proc/PID/status, /proc/PID/mountinfo and /proc/mounts
// as programs parse them (ps, psutil, Go and Rust runtimes, container and
// mount helpers). The program checks its own results, so the same build runs
// natively and in the guest; a read that hangs is caught by the timeout of
// the run script.
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

// The whole file, NUL-terminated, or NULL with errno set.
static char *read_file(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    size_t size = 0, cap = 4096;
    char *text = malloc(cap + 1);
    for (;;) {
        if (size == cap) {
            cap *= 2;
            text = realloc(text, cap + 1);
        }
        ssize_t got = read(fd, text + size, cap - size);
        if (got < 0) {
            int saved = errno;
            free(text);
            close(fd);
            errno = saved;
            return NULL;
        }
        if (got == 0)
            break;
        size += got;
    }
    close(fd);
    text[size] = '\0';
    return text;
}

// The value of "Name:\t<value>\n", or NULL. Also returns where the line is.
static const char *field(const char *text, const char *name, char *out, size_t size) {
    size_t n = strlen(name);
    for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (strncmp(line, name, n) == 0 && line[n] == ':' && line[n + 1] == '\t') {
            const char *value = line + n + 2;
            size_t len = strcspn(value, "\n");
            if (len >= size)
                len = size - 1;
            memcpy(out, value, len);
            out[len] = '\0';
            return line;
        }
    }
    return NULL;
}

static unsigned long long hex_field(const char *text, const char *name) {
    char value[256];
    if (!field(text, name, value, sizeof value))
        return 0;
    return strtoull(value, NULL, 16);
}

static long num_field(const char *text, const char *name) {
    char value[256];
    if (!field(text, name, value, sizeof value))
        return -1;
    return strtol(value, NULL, 10);
}

static bool all_digits(const char *s) {
    if (*s == '\0')
        return false;
    for (; *s; s++)
        if (!isdigit((unsigned char) *s))
            return false;
    return true;
}

static unsigned long long sigbit(int sig) {
    return 1ull << (sig - 1);
}

static int pipe_fds[2];

static void *blocked_reader(void *arg) {
    (void) arg;
    char c;
    while (read(pipe_fds[0], &c, 1) < 0 && errno == EINTR)
        continue;
    return NULL;
}

static void on_term(int sig) {
    (void) sig;
}

static void check_self(void) {
    static const char *const order[] = {
        "Name", "Umask", "State", "Tgid", "Ngid", "Pid", "PPid", "TracerPid", "Uid", "Gid",
        "FDSize", "Groups", "VmSize", "VmData", "VmStk", "Threads", "SigQ", "SigPnd", "ShdPnd",
        "SigBlk", "SigIgn", "SigCgt", "CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb",
        "NoNewPrivs", "Seccomp", "Cpus_allowed", "Cpus_allowed_list",
        "voluntary_ctxt_switches", "nonvoluntary_ctxt_switches",
    };
    prctl(PR_SET_NAME, "proc-status");
    umask(027);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    signal(SIGUSR2, SIG_IGN);
    struct sigaction sa = {.sa_handler = on_term};
    sigaction(SIGTERM, &sa, NULL);
    dup2(0, 100);

    char *text = read_file("/proc/self/status");
    CHECK(text != NULL, "read /proc/self/status: %s", strerror(errno));
    if (text == NULL)
        return;
    const char *last = text;
    char value[256];
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
        const char *at = field(text, order[i], value, sizeof value);
        CHECK(at != NULL, "no %s line", order[i]);
        if (at != NULL) {
            CHECK(at >= last, "%s out of order", order[i]);
            last = at;
        }
    }
    CHECK(field(text, "Name", value, sizeof value) && strcmp(value, "proc-status") == 0, "Name %s", value);
    CHECK(field(text, "Umask", value, sizeof value) && strcmp(value, "0027") == 0, "Umask %s", value);
    CHECK(field(text, "State", value, sizeof value) && strcmp(value, "R (running)") == 0, "State %s", value);
    CHECK(num_field(text, "Pid") == getpid(), "Pid");
    CHECK(num_field(text, "Tgid") == getpid(), "Tgid");
    CHECK(num_field(text, "PPid") == getppid(), "PPid");
    CHECK(num_field(text, "TracerPid") == 0, "TracerPid");
    unsigned r, e, s, f;
    CHECK(field(text, "Uid", value, sizeof value) && sscanf(value, "%u\t%u\t%u\t%u", &r, &e, &s, &f) == 4 &&
            r == getuid() && e == geteuid(), "Uid %s", value);
    CHECK(field(text, "Gid", value, sizeof value) && sscanf(value, "%u\t%u\t%u\t%u", &r, &e, &s, &f) == 4 &&
            r == getgid() && e == getegid(), "Gid %s", value);
    CHECK(num_field(text, "FDSize") > 100, "FDSize %ld with descriptor 100 open", num_field(text, "FDSize"));
    field(text, "Groups", value, sizeof value);
    int groups = 0;
    for (char *tok = strtok(value, " "); tok; tok = strtok(NULL, " ")) {
        CHECK(all_digits(tok), "Groups entry '%s'", tok);
        groups++;
    }
    CHECK(groups == getgroups(0, NULL), "Groups: %d, getgroups: %d", groups, getgroups(0, NULL));
    unsigned long vm_size = 0, vm_data = 0, vm_stk = 0;
    CHECK(field(text, "VmSize", value, sizeof value) && sscanf(value, "%lu kB", &vm_size) == 1 && vm_size > 0,
            "VmSize '%s'", value);
    CHECK(field(text, "VmData", value, sizeof value) && sscanf(value, "%lu kB", &vm_data) == 1 && vm_data <= vm_size,
            "VmData '%s'", value);
    CHECK(field(text, "VmStk", value, sizeof value) && sscanf(value, "%lu kB", &vm_stk) == 1 && vm_stk <= vm_size,
            "VmStk '%s'", value);
    CHECK(num_field(text, "Threads") == 1, "Threads %ld", num_field(text, "Threads"));
    unsigned long queued, limit;
    CHECK(field(text, "SigQ", value, sizeof value) && sscanf(value, "%lu/%lu", &queued, &limit) == 2, "SigQ '%s'", value);
    static const char *const masks[] = {
        "SigPnd", "ShdPnd", "SigBlk", "SigIgn", "SigCgt", "CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb",
    };
    for (size_t i = 0; i < sizeof masks / sizeof masks[0]; i++) {
        CHECK(field(text, masks[i], value, sizeof value) && strlen(value) == 16 &&
                strspn(value, "0123456789abcdef") == 16, "%s '%s'", masks[i], value);
    }
    CHECK((hex_field(text, "SigPnd") | hex_field(text, "ShdPnd")) & sigbit(SIGUSR1), "SIGUSR1 not pending");
    CHECK(hex_field(text, "SigBlk") & sigbit(SIGUSR1), "SIGUSR1 not blocked");
    CHECK(hex_field(text, "SigIgn") & sigbit(SIGUSR2), "SIGUSR2 not ignored");
    CHECK(hex_field(text, "SigCgt") & sigbit(SIGTERM), "SIGTERM not caught");
    CHECK(!(hex_field(text, "SigCgt") & sigbit(SIGUSR2)), "SIGUSR2 caught");
    CHECK((geteuid() == 0) == (hex_field(text, "CapEff") != 0), "CapEff for euid %u", geteuid());
    CHECK(hex_field(text, "CapBnd") != 0, "CapBnd");
    long nnp = num_field(text, "NoNewPrivs"), seccomp = num_field(text, "Seccomp");
    CHECK(nnp == 0 || nnp == 1, "NoNewPrivs %ld", nnp);
    CHECK(seccomp >= 0 && seccomp <= 2, "Seccomp %ld", seccomp);
    cpu_set_t cpus;
    CHECK(sched_getaffinity(0, sizeof cpus, &cpus) == 0, "sched_getaffinity");
    int ncpu = CPU_COUNT(&cpus);
    field(text, "Cpus_allowed_list", value, sizeof value);
    int listed = 0;
    for (char *tok = strtok(value, ","); tok; tok = strtok(NULL, ",")) {
        int lo, hi;
        if (sscanf(tok, "%d-%d", &lo, &hi) == 2)
            listed += hi - lo + 1;
        else if (sscanf(tok, "%d", &lo) == 1)
            listed++;
    }
    CHECK(listed == ncpu, "Cpus_allowed_list counts %d, affinity %d", listed, ncpu);
    field(text, "Cpus_allowed", value, sizeof value);
    int bits = 0;
    for (char *c = value; *c; c++) {
        if (*c == ',')
            continue;
        int digit = isdigit((unsigned char) *c) ? *c - '0' : tolower((unsigned char) *c) - 'a' + 10;
        bits += __builtin_popcount(digit);
    }
    CHECK(bits == ncpu, "Cpus_allowed '%s' has %d bits, affinity %d", value, bits, ncpu);
    CHECK(num_field(text, "voluntary_ctxt_switches") >= 0, "voluntary_ctxt_switches");
    CHECK(num_field(text, "nonvoluntary_ctxt_switches") >= 0, "nonvoluntary_ctxt_switches");
    free(text);

    // A second thread is counted, and its own status names this process.
    CHECK(pipe(pipe_fds) == 0, "pipe");
    pthread_t thread;
    pthread_create(&thread, NULL, blocked_reader, NULL);
    struct timespec pause = {0, 200 * 1000000L};
    nanosleep(&pause, NULL);
    text = read_file("/proc/self/status");
    CHECK(text && num_field(text, "Threads") == 2, "Threads with a second thread: %ld", text ? num_field(text, "Threads") : -1);
    free(text);
    CHECK(write(pipe_fds[1], "x", 1) == 1, "write");
    pthread_join(thread, NULL);

    int sig;
    sigwait(&set, &sig);
    close(100);
}

static long vm_field(const char *name) {
    char *text = read_file("/proc/self/status");
    char value[256];
    unsigned long kb = 0;
    bool ok = text && field(text, name, value, sizeof value) && sscanf(value, "%lu kB", &kb) == 1;
    free(text);
    return ok ? (long) kb : -1;
}

// A lazily committed 1 GiB mapping counts in VmSize and VmData whole, as on
// Linux, before and after some of it is written.
static void check_vm_reservation(void) {
    long size0 = vm_field("VmSize"), data0 = vm_field("VmData");
    size_t len = 1ul << 30;
    char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(p != MAP_FAILED, "mmap 1 GiB");
    if (p == MAP_FAILED)
        return;
    long size1 = vm_field("VmSize"), data1 = vm_field("VmData");
    for (size_t off = 0; off < (16ul << 20); off += 4096)
        p[off] = 1;
    long size2 = vm_field("VmSize"), data2 = vm_field("VmData");
    printf("vm: VmSize +%ld kB, VmData +%ld kB for 1 GiB; after writing 16 MiB +%ld, +%ld\n",
            size1 - size0, data1 - data0, size2 - size0, data2 - data0);
    CHECK(size1 - size0 >= 1048576 && size1 - size0 < 1048576 + 65536, "VmSize grew %ld kB for 1 GiB", size1 - size0);
    CHECK(data1 - data0 >= 1048576 && data1 - data0 < 1048576 + 65536, "VmData grew %ld kB for 1 GiB", data1 - data0);
    CHECK(size2 - size1 < 65536 && size2 >= size1 - 65536, "VmSize changed by %ld kB when pages were written", size2 - size1);
    munmap(p, len);
    long size3 = vm_field("VmSize");
    CHECK(size3 - size0 < 65536, "VmSize %ld kB above the start after munmap", size3 - size0);
}

// Another process's status, stopped and sleeping, and after it is gone.
static void check_child(void) {
    pid_t child = fork();
    if (child == 0) {
        prctl(PR_SET_NAME, "proc-child");
        raise(SIGSTOP);
        char c;
        _exit(read(pipe_fds[0], &c, 1) == 1 ? 0 : 1);
    }
    int status;
    waitpid(child, &status, WUNTRACED);
    char path[64], value[256];
    snprintf(path, sizeof path, "/proc/%d/status", child);
    char *text = read_file(path);
    CHECK(text != NULL, "read %s: %s", path, strerror(errno));
    if (text != NULL) {
        CHECK(field(text, "Name", value, sizeof value) && strcmp(value, "proc-child") == 0, "child Name %s", value);
        CHECK(field(text, "State", value, sizeof value) && strcmp(value, "T (stopped)") == 0, "stopped child State %s", value);
        CHECK(num_field(text, "Pid") == child, "child Pid");
        CHECK(num_field(text, "PPid") == getpid(), "child PPid");
        free(text);
    }
    kill(child, SIGCONT);
    // The child goes on to block in read(): wait up to 10 s for "S".
    struct timespec pause = {0, 50 * 1000000L};
    bool sleeping = false;
    value[0] = '\0';
    for (int i = 0; i < 200 && !sleeping; i++) {
        nanosleep(&pause, NULL);
        text = read_file(path);
        sleeping = text != NULL && field(text, "State", value, sizeof value) && strcmp(value, "S (sleeping)") == 0;
        free(text);
    }
    CHECK(sleeping, "child blocked in read: State %s", value);
    snprintf(path, sizeof path, "/proc/%d/mountinfo", child);
    text = read_file(path);
    char *own = read_file("/proc/self/mountinfo");
    CHECK(text && own && strcmp(text, own) == 0, "child mountinfo differs from own");
    free(text);
    free(own);
    CHECK(write(pipe_fds[1], "x", 1) == 1, "write");
    waitpid(child, &status, 0);
    snprintf(path, sizeof path, "/proc/%d/status", child);
    text = read_file(path);
    CHECK(text == NULL && errno == ENOENT, "status of a reaped child: %s", text ? "read" : strerror(errno));
    free(text);
}

// Reads of a process's files while it exits: each read ends, with the
// contents or an error.
static void check_exit_race(void) {
    static const char *const files[] = {"status", "mountinfo", "stat"};
    int ok = 0, gone = 0;
    for (int i = 0; i < 300; i++) {
        pid_t child = fork();
        if (child == 0) {
            if (i % 2)
                sched_yield();
            _exit(0);
        }
        char path[64];
        snprintf(path, sizeof path, "/proc/%d/%s", child, files[i % 3]);
        char *text = read_file(path);
        if (text != NULL)
            ok++;
        // Linux gives EINVAL for the mountinfo of a process whose mount
        // namespace is already gone.
        else if (errno == ENOENT || errno == ESRCH || errno == EINVAL)
            gone++;
        else
            CHECK(false, "read %s: %s", path, strerror(errno));
        free(text);
        waitpid(child, NULL, 0);
    }
    CHECK(ok + gone == 300, "exit race: %d read, %d gone", ok, gone);
}

struct mountinfo_line {
    int id, parent;
    unsigned major, minor;
    char point[512], type[64];
};

static void unescape(char *s) {
    char *out = s;
    for (char *in = s; *in; in++) {
        if (in[0] == '\\' && isdigit((unsigned char) in[1]) && isdigit((unsigned char) in[2]) && isdigit((unsigned char) in[3])) {
            *out++ = (char) ((in[1] - '0') * 64 + (in[2] - '0') * 8 + (in[3] - '0'));
            in += 3;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

static void check_mounts(void) {
    char *text = read_file("/proc/self/mountinfo");
    CHECK(text != NULL, "read /proc/self/mountinfo: %s", strerror(errno));
    if (text == NULL)
        return;
    static struct mountinfo_line lines[256];
    int n = 0;
    for (char *line = strtok(text, "\n"); line && n < 256; line = strtok(NULL, "\n")) {
        struct mountinfo_line *m = &lines[n];
        char root[512], opts[256];
        int used = 0;
        if (sscanf(line, "%d %d %u:%u %511s %511s %255s %n", &m->id, &m->parent, &m->major, &m->minor,
                    root, m->point, opts, &used) != 7) {
            CHECK(false, "mountinfo line '%s'", line);
            continue;
        }
        const char *sep = strstr(line + used, "- ");
        if (sep != line + used)
            sep = strstr(line + used, " - ");
        CHECK(sep != NULL, "no separator in '%s'", line);
        if (sep == NULL)
            continue;
        sep += sep[0] == ' ' ? 3 : 2;
        char source[512], super[256];
        CHECK(sscanf(sep, "%63s %511s %255s", m->type, source, super) == 3, "after the separator: '%s'", sep);
        CHECK(strncmp(opts, "rw", 2) == 0 || strncmp(opts, "ro", 2) == 0, "mount options '%s'", opts);
        unescape(m->point);
        for (int i = 0; i < n; i++)
            CHECK(lines[i].id != m->id, "mount id %d twice", m->id);
        n++;
    }
    int root = -1, proc = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(lines[i].point, "/") == 0)
            root = i;
        if (strcmp(lines[i].point, "/proc") == 0 && strcmp(lines[i].type, "proc") == 0)
            proc = i;
    }
    CHECK(root >= 0, "no mount at /");
    CHECK(proc >= 0, "no proc mount at /proc");
    struct stat st;
    if (root >= 0 && stat("/", &st) == 0)
        CHECK(lines[root].major == major(st.st_dev) && lines[root].minor == minor(st.st_dev),
                "/ is %u:%u in mountinfo, %u:%u by stat", lines[root].major, lines[root].minor,
                major(st.st_dev), minor(st.st_dev));
    for (int i = 0; i < n; i++) {
        if (strcmp(lines[i].point, "/") == 0)
            continue;
        bool found = false;
        for (int j = 0; j < n; j++)
            found |= lines[j].id == lines[i].parent;
        CHECK(found, "parent %d of %s not listed", lines[i].parent, lines[i].point);
    }
    free(text);

    char *mounts = read_file("/proc/mounts");
    char *self = read_file("/proc/self/mounts");
    CHECK(mounts && self && strcmp(mounts, self) == 0, "/proc/mounts and /proc/self/mounts differ");
    CHECK(mounts && strstr(mounts, " / ") && strstr(mounts, " /proc proc "), "/proc/mounts lacks / or /proc");
    free(mounts);
    free(self);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    check_self();
    check_vm_reservation();
    check_child();
    check_exit_race();
    check_mounts();
    if (failures) {
        printf("proc-status: %d failure(s)\n", failures);
        return 1;
    }
    printf("proc-status-ok\n");
    return 0;
}
