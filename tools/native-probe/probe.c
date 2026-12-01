// Native program probe: reports what an in-process native program can do on
// the device. Built as the executable of NativeProbe.framework and registered
// as the command "native-probe" through its Info.plist.
//
// Each check prints one line and reports errno on failure; no check is fatal.
// The probe ends by calling exit(7) from a secondary thread, or returns 3 from
// main when given --return.

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <crt_externs.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <netinet/in.h>

#ifndef MAP_JIT
#define MAP_JIT 0x800
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#define MARKER "native-probe-marker"

__attribute__((used, section("__PROBE,__marker")))
static const char probe_marker[] = MARKER;

static void report(const char *name, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void report(const char *name, const char *format, ...) {
    va_list args;
    va_start(args, format);
    printf("%-24s ", name);
    vprintf(format, args);
    printf("\n");
    fflush(stdout);
    va_end(args);
}

static void report_errno(const char *name, const char *call, int error) {
    report(name, "%s failed: errno %d (%s)", call, error, strerror(error));
}

// Functions that may be unavailable to iOS code at compile time are looked up
// at run time, so the probe reports their absence instead of failing to build.
static void *lookup(const char *symbol) {
    return dlsym(RTLD_DEFAULT, symbol);
}

static void check_arguments(int argc, char **argv) {
    report("argc", "%d", argc);
    for (int i = 0; i < argc; i++) {
        char name[32];
        snprintf(name, sizeof(name), "argv[%d]", i);
        report(name, "%s", argv[i]);
    }
    report("_NSGetArgc", "%d", *_NSGetArgc());
    report("_NSGetArgv[0]", "%s", (*_NSGetArgv())[0]);
    report("_NSGetProgname", "%s", *_NSGetProgname());

    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) == 0)
        report("_NSGetExecutablePath", "%s", path);
    else
        report("_NSGetExecutablePath", "buffer too small, needs %u", size);

    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != NULL)
        report("getcwd", "%s", cwd);
    else
        report_errno("getcwd", "getcwd", errno);

    const char *variables[] = {"LK_PROBE", "HOME", "TMPDIR", "PATH"};
    for (size_t i = 0; i < sizeof(variables) / sizeof(variables[0]); i++) {
        const char *value = getenv(variables[i]);
        report(variables[i], "%s", value != NULL ? value : "(unset)");
    }
    int found = 0;
    for (char **entry = *_NSGetEnviron(); *entry != NULL; entry++) {
        if (strncmp(*entry, "LK_PROBE=", 9) == 0)
            found = 1;
    }
    report("_NSGetEnviron LK_PROBE", "%s", found ? "present" : "absent");
}

static void check_terminal(void) {
    for (int fd = 0; fd < 3; fd++) {
        char name[32];
        snprintf(name, sizeof(name), "fd %d", fd);
        int tty = isatty(fd);
        const char *tty_name = tty ? ttyname(fd) : NULL;
        struct termios attributes;
        int tc = tcgetattr(fd, &attributes);
        int tc_errno = errno;
        struct winsize window;
        int ws = ioctl(fd, TIOCGWINSZ, &window);
        int ws_errno = errno;
        char tc_text[64], ws_text[64];
        if (tc == 0)
            snprintf(tc_text, sizeof(tc_text), "ok");
        else
            snprintf(tc_text, sizeof(tc_text), "errno %d (%s)", tc_errno, strerror(tc_errno));
        if (ws == 0)
            snprintf(ws_text, sizeof(ws_text), "%ux%u", window.ws_col, window.ws_row);
        else
            snprintf(ws_text, sizeof(ws_text), "errno %d (%s)", ws_errno, strerror(ws_errno));
        report(name, "isatty=%d ttyname=%s tcgetattr=%s TIOCGWINSZ=%s",
                tty, tty_name != NULL ? tty_name : "-", tc_text, ws_text);
    }
}

static void check_pty(void) {
    int (*open_pty)(int *, int *, char *, struct termios *, struct winsize *) =
            (int (*)(int *, int *, char *, struct termios *, struct winsize *)) lookup("openpty");
    if (open_pty == NULL) {
        report("openpty", "symbol not found");
        return;
    }
    int master = -1, slave = -1;
    char name[PATH_MAX] = "";
    if (open_pty(&master, &slave, name, NULL, NULL) != 0) {
        report_errno("openpty", "openpty", errno);
        return;
    }
    report("openpty", "ok, slave %s", name);
    const char message[] = "ping\n";
    if (write(master, message, sizeof(message) - 1) < 0) {
        report_errno("pty round trip", "write", errno);
    } else {
        struct pollfd poller = {.fd = slave, .events = POLLIN};
        char buffer[16] = "";
        if (poll(&poller, 1, 1000) <= 0) {
            report("pty round trip", "no data within 1 s");
        } else {
            ssize_t n = read(slave, buffer, sizeof(buffer) - 1);
            if (n < 0)
                report_errno("pty round trip", "read", errno);
            else
                report("pty round trip", "%s", strncmp(buffer, "ping", 4) == 0 ? "ok" : "mismatch");
        }
    }
    close(master);
    close(slave);
}

static void check_spawn(void) {
    typedef int (*spawn_func)(pid_t *, const char *, const posix_spawn_file_actions_t *,
            const posix_spawnattr_t *, char *const[], char *const[]);
    spawn_func spawn = (spawn_func) lookup("posix_spawn");
    char self[PATH_MAX];
    uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size) != 0)
        self[0] = '\0';
    const char *targets[] = {"/bin/sh", self};
    for (size_t i = 0; i < 2; i++) {
        char name[32];
        snprintf(name, sizeof(name), "posix_spawn %s", i == 0 ? "/bin/sh" : "self");
        if (spawn == NULL) {
            report(name, "symbol not found");
            continue;
        }
        pid_t pid = 0;
        char *argv[] = {(char *) targets[i], "--version", NULL};
        int result = spawn(&pid, targets[i], NULL, NULL, argv, *_NSGetEnviron());
        if (result != 0) {
            report(name, "returned %d (%s)", result, strerror(result));
            continue;
        }
        int status = 0;
        waitpid(pid, &status, 0);
        report(name, "ok, pid %d, wait status 0x%x", (int) pid, status);
    }

    pid_t (*fork_func)(void) = (pid_t (*)(void)) lookup("fork");
    void (*real_exit)(int) = (void (*)(int)) lookup("_exit");
    if (fork_func == NULL || real_exit == NULL) {
        report("fork", "symbol not found");
        return;
    }
    pid_t pid = fork_func();
    if (pid == 0)
        real_exit(0);
    if (pid < 0) {
        report_errno("fork", "fork", errno);
    } else {
        int status = 0;
        waitpid(pid, &status, 0);
        report("fork", "ok, child %d, wait status 0x%x", (int) pid, status);
    }
}

static void check_ipc(void) {
    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) {
        report_errno("pipe", "pipe", errno);
    } else {
        char buffer[8] = "";
        ssize_t written = write(pipe_fds[1], "abc", 3);
        ssize_t got = read(pipe_fds[0], buffer, sizeof(buffer) - 1);
        report("pipe", "write=%zd read=%zd %s", written, got, strcmp(buffer, "abc") == 0 ? "ok" : "mismatch");
        close(pipe_fds[0]);
        close(pipe_fds[1]);
    }

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        report_errno("socketpair", "socketpair", errno);
    } else {
        char buffer[8] = "";
        ssize_t written = write(pair[0], "xyz", 3);
        ssize_t got = read(pair[1], buffer, sizeof(buffer) - 1);
        report("socketpair", "write=%zd read=%zd %s", written, got, strcmp(buffer, "xyz") == 0 ? "ok" : "mismatch");
        close(pair[0]);
        close(pair[1]);
    }

    int queue = kqueue();
    if (queue < 0) {
        report_errno("kqueue", "kqueue", errno);
    } else {
        report("kqueue", "ok, fd %d", queue);
        close(queue);
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        report_errno("socket AF_INET", "socket", errno);
    } else {
        report("socket AF_INET", "ok, fd %d", sock);
        close(sock);
    }
}

static void check_memory(void) {
    int (*jit_supported)(void) = (int (*)(void)) lookup("pthread_jit_write_protect_supported_np");
    if (jit_supported == NULL)
        report("jit_write_protect", "symbol not found");
    else
        report("jit_write_protect", "supported=%d", jit_supported());

    size_t size = 16 << 10;
    void *jit = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (jit == MAP_FAILED) {
        report_errno("mmap RWX MAP_JIT", "mmap", errno);
    } else {
        report("mmap RWX MAP_JIT", "ok at %p", jit);
        munmap(jit, size);
    }
    void *rx = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) {
        report_errno("mmap RX", "mmap", errno);
    } else {
        report("mmap RX", "ok at %p", rx);
        munmap(rx, size);
    }

    const unsigned gigabytes[] = {1, 4, 16, 64, 256};
    for (size_t i = 0; i < sizeof(gigabytes) / sizeof(gigabytes[0]); i++) {
        char name[32];
        snprintf(name, sizeof(name), "reserve %u GiB", gigabytes[i]);
        size_t length = (size_t) gigabytes[i] << 30;
        void *area = mmap(NULL, length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (area == MAP_FAILED) {
            report_errno(name, "mmap", errno);
        } else {
            report(name, "ok at %p", area);
            munmap(area, length);
        }
    }

    uint64_t memsize = 0;
    size_t length = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &length, NULL, 0) == 0)
        report("hw.memsize", "%llu", (unsigned long long) memsize);
    else
        report_errno("hw.memsize", "sysctlbyname", errno);
    int ncpu = 0;
    length = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &length, NULL, 0) == 0)
        report("hw.ncpu", "%d", ncpu);
    else
        report_errno("hw.ncpu", "sysctlbyname", errno);
    unsigned char pagesize[8] = {0};
    length = sizeof(pagesize);
    if (sysctlbyname("hw.pagesize", pagesize, &length, NULL, 0) == 0) {
        long long value = 0;
        if (length == sizeof(int32_t)) {
            int32_t narrow;
            memcpy(&narrow, pagesize, sizeof(narrow));
            value = narrow;
        } else {
            int64_t wide;
            memcpy(&wide, pagesize, sizeof(wide));
            value = wide;
        }
        report("hw.pagesize", "%lld", value);
    } else
        report_errno("hw.pagesize", "sysctlbyname", errno);

    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t) &info, &count);
    if (kr == KERN_SUCCESS)
        report("resident size", "%llu", (unsigned long long) info.resident_size);
    else
        report("resident size", "task_info failed: %d", kr);
}

static void check_image(void) {
    const struct mach_header_64 *header = (const struct mach_header_64 *) _NSGetMachExecuteHeader();
    report("_NSGetMachExecuteHeader", "%p filetype %u", (const void *) header, header->filetype);
    unsigned long size = 0;
    const uint8_t *marker = getsectiondata(header, "__PROBE", "__marker", &size);
    if (marker == NULL)
        report("getsectiondata marker", "not found");
    else
        report("getsectiondata marker", "%s", size >= sizeof(MARKER) && memcmp(marker, MARKER, sizeof(MARKER)) == 0 ?
                "ok" : "content mismatch");
    report("marker address", "%s", marker == (const uint8_t *) probe_marker ? "matches" : "differs");
    const struct section_64 *section = getsectbyname("__PROBE", "__marker");
    report("getsectbyname marker", "%s", section != NULL ? "found" : "not found");
    const char *image = _dyld_get_image_name(0);
    report("_dyld_get_image_name(0)", "%s", image != NULL ? image : "(null)");
    report("_dyld_get_image_header(0)", "%s",
            (const void *) _dyld_get_image_header(0) == (const void *) header ? "matches executable header" : "differs");
}

static void check_file(const char *name, const char *directory) {
    if (directory == NULL) {
        report(name, "no directory");
        return;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/native-probe.%d.tmp", directory, (int) getpid());
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        report_errno(name, "open", errno);
        return;
    }
    ssize_t written = write(fd, MARKER, sizeof(MARKER));
    close(fd);
    char buffer[sizeof(MARKER)] = "";
    fd = open(path, O_RDONLY);
    ssize_t got = fd >= 0 ? read(fd, buffer, sizeof(buffer)) : -1;
    if (fd >= 0)
        close(fd);
    int removed = unlink(path);
    report(name, "%s write=%zd read=%zd %s unlink=%d", path, written, got,
            got == (ssize_t) sizeof(MARKER) && memcmp(buffer, MARKER, sizeof(MARKER)) == 0 ? "ok" : "mismatch",
            removed);
}

static void *thread_body(void *arg) {
    return arg;
}

static void check_threads(void) {
    report("pthread_main_np", "%d", pthread_main_np());
    report("stack size", "%zu", pthread_get_stacksize_np(pthread_self()));
    pthread_t thread;
    int value = 42;
    int err = pthread_create(&thread, NULL, thread_body, &value);
    if (err != 0) {
        report("pthread_create", "failed: %s", strerror(err));
        return;
    }
    void *result = NULL;
    err = pthread_join(thread, &result);
    report("pthread create/join", "%s", err == 0 && result == &value ? "ok" : "failed");
}

static void *exit_thread(void *arg) {
    (void) arg;
    report("exit", "calling exit(7) from a secondary thread");
    exit(7);
}

int main(int argc, char **argv) {
    report("native-probe", "start");
    check_arguments(argc, argv);
    check_terminal();
    check_pty();
    check_spawn();
    check_ipc();
    check_memory();
    check_image();
    check_file("file in TMPDIR", getenv("TMPDIR"));
    check_file("file in cwd", ".");
    check_threads();

    if (argc > 1 && strcmp(argv[1], "--return") == 0) {
        report("return", "returning 3 from main");
        return 3;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, exit_thread, NULL) != 0) {
        report("exit", "cannot create thread; calling exit(7) directly");
        exit(7);
    }
    pthread_join(thread, NULL);
    report("exit", "exit(7) returned to the caller");
    return 1;
}
