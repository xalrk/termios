// Native program probe: reports what an in-process native program can do on
// the device. Built as the executable of NativeProbe.framework and registered
// as the command "native-probe" through its Info.plist.
//
// Each check prints one line and reports errno on failure; no check is fatal.
// The default run ends by calling exit(7) from a secondary thread; --return
// returns 3 from main and --exit calls exit(5) from main instead. Other modes,
// each returning from main:
//
//   --sleep SECONDS           print a line every second (for Ctrl-C tests)
//   --symbols NAME...         report whether dlsym finds each name
//   --heartbeat SECONDS FILE  append a timestamp to FILE every second, then
//                             report the largest gap between lines
//   --alloc MIB               allocate and touch memory in 64 MiB steps
//   --alloc-file MIB          the same through a MAP_SHARED file in TMPDIR,
//                             to compare the ceiling of file-backed memory
//   --locked-io SECONDS FILE  write and fsync FILE every second, reporting
//                             each failure (lock the phone meanwhile)
//   --bench SECONDS           CPU loop, sampling thermal state and low-power
//                             mode every second
//
// --json before any mode prints one {"check": ..., "result": ...} object per
// line instead of aligned text.

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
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
#include <arpa/inet.h>
#include <netinet/in.h>
#include <os/proc.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>

#ifndef MAP_JIT
#define MAP_JIT 0x800
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#define MARKER "native-probe-marker"
#define MIB ((size_t) 1 << 20)
#define ALLOC_STEP (64 * MIB)
#define ALLOC_RESERVE (96 * MIB)

__attribute__((used, section("__PROBE,__marker")))
static const char probe_marker[] = MARKER;

// --json: one {"check": NAME, "result": TEXT} object per line instead of the
// aligned text, for termios selftest.
static bool json_output;

static void json_string(const char *text) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *) text; *p; p++) {
        if (*p == '"' || *p == '\\')
            printf("\\%c", *p);
        else if (*p < 0x20)
            printf("\\u%04x", *p);
        else
            putchar(*p);
    }
    putchar('"');
}

static void report(const char *name, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void report(const char *name, const char *format, ...) {
    va_list args;
    va_start(args, format);
    if (json_output) {
        char text[4096];
        vsnprintf(text, sizeof(text), format, args);
        printf("{\"check\":");
        json_string(name);
        printf(",\"result\":");
        json_string(text);
        printf("}\n");
    } else {
        printf("%-24s ", name);
        vprintf(format, args);
        printf("\n");
    }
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

// Each step of the POSIX pseudo-terminal sequence, reported separately.
static void check_pty(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) {
        report_errno("posix_openpt", "posix_openpt", errno);
        return;
    }
    report("posix_openpt", "ok, fd %d", master);
    if (grantpt(master) != 0) {
        report_errno("grantpt", "grantpt", errno);
        close(master);
        return;
    }
    report("grantpt", "ok");
    if (unlockpt(master) != 0) {
        report_errno("unlockpt", "unlockpt", errno);
        close(master);
        return;
    }
    report("unlockpt", "ok");
    const char *name = ptsname(master);
    if (name == NULL) {
        report_errno("ptsname", "ptsname", errno);
        close(master);
        return;
    }
    report("ptsname", "%s", name);
    int slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        report_errno("open slave", "open", errno);
        close(master);
        return;
    }
    report("open slave", "ok, fd %d", slave);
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
    close(slave);
    close(master);
}

static void check_spawn(void) {
    typedef int (*spawn_func)(pid_t *, const char *, const posix_spawn_file_actions_t *,
            const posix_spawnattr_t *, char *const[], char *const[]);
    spawn_func spawn = (spawn_func) lookup("posix_spawn");
    char self[PATH_MAX];
    uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size) != 0)
        self[0] = '\0';
    // Only a permission error says something about the sandbox: iOS has no
    // /bin/sh, and the probe's own file is a library, which cannot be spawned.
    const char *targets[] = {"/bin/sh", self};
    const char *labels[] = {"spawn /bin/sh", "spawn own dylib"};
    for (size_t i = 0; i < 2; i++) {
        const char *name = labels[i];
        if (spawn == NULL) {
            report(name, "symbol not found");
            continue;
        }
        pid_t pid = 0;
        char *argv[] = {(char *) targets[i], "--version", NULL};
        int result = spawn(&pid, targets[i], NULL, NULL, argv, *_NSGetEnviron());
        if (result != 0) {
            const char *meaning = result == EPERM || result == EACCES ? "denied: process creation is blocked" :
                    i == 0 && result == ENOENT ? "no such file; says nothing about the sandbox" :
                    i == 1 ? "expected: a dylib is not an executable" : "inconclusive";
            report(name, "returned %d (%s); %s", result, strerror(result), meaning);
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

static uint64_t footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &count) != KERN_SUCCESS)
        return 0;
    return info.phys_footprint;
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
        report_errno("mmap RX anonymous", "mmap", errno);
    } else {
        report("mmap RX anonymous", "mapped at %p (not a test of whether code there can run)", rx);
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
    report("available memory", "%zu MiB", os_proc_available_memory() / MIB);
    report("physical footprint", "%llu MiB", (unsigned long long) (footprint() / MIB));
}

static void check_limits(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0)
        report("RLIMIT_NOFILE", "cur=%llu max=%llu", (unsigned long long) limit.rlim_cur,
                (unsigned long long) limit.rlim_max);
    else
        report_errno("RLIMIT_NOFILE", "getrlimit", errno);
    report("_SC_NPROCESSORS_ONLN", "%ld", sysconf(_SC_NPROCESSORS_ONLN));
    const char *variables[] = {"HOME", "TMPDIR"};
    for (size_t i = 0; i < 2; i++) {
        char name[32];
        snprintf(name, sizeof(name), "%s writable", variables[i]);
        const char *directory = getenv(variables[i]);
        if (directory == NULL)
            report(name, "unset");
        else if (access(directory, W_OK) == 0)
            report(name, "yes");
        else
            report_errno(name, "access", errno);
    }
}

static const char *const kernel_entitlements[] = {
    "com.apple.developer.kernel.increased-memory-limit",
    "com.apple.developer.kernel.extended-virtual-addressing",
};

// "true", "false" or "absent" for a Boolean entitlement in an XML plist.
static const char *boolean_entitlement(const char *plist, const char *name) {
    char key[160];
    snprintf(key, sizeof(key), "<key>%s</key>", name);
    const char *at = strstr(plist, key);
    if (at == NULL)
        return "absent";
    at += strlen(key);
    while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')
        at++;
    return strncmp(at, "<true/>", 7) == 0 ? "true" : "false";
}

// The app's entitlements, read from the code signature of the app executable
// as the app itself does, and the app-group container they lead to. Also
// reports the two kernel entitlements, which a re-signing tool may drop.
static void check_app_group(void) {
    bool kernel_reported = false;
    const char *(*image_name)(uint32_t) = (const char *(*)(uint32_t)) lookup("_dyld_get_image_name");
    const char *path = image_name != NULL ? image_name(0) : NULL;
    if (path == NULL) {
        report("app group", "cannot find the app executable");
        return;
    }
    int fd = open(path, O_RDONLY);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        report_errno("app group", "open", errno);
        if (fd >= 0)
            close(fd);
        return;
    }
    size_t size = (size_t) info.st_size;
    const uint8_t *file = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) {
        report_errno("app group", "mmap", errno);
        return;
    }
    char group[256] = "";
    const char *problem = "no code signature";
    const struct mach_header_64 *header = (const struct mach_header_64 *) file;
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; size >= sizeof(*header) && header->magic == MH_MAGIC_64 && i < header->ncmds; i++) {
        if (command->cmd == LC_CODE_SIGNATURE) {
            const struct linkedit_data_command *signature = (const struct linkedit_data_command *) command;
            if ((size_t) signature->dataoff + signature->datasize > size)
                break;
            const uint8_t *blob = file + signature->dataoff;
            uint32_t count = ntohl(((const uint32_t *) blob)[2]);
            problem = "no entitlements";
            for (uint32_t j = 0; j < count && 12 + 8 * (j + 1) <= signature->datasize; j++) {
                uint32_t offset = ntohl(((const uint32_t *) (blob + 12 + 8 * j))[1]);
                if (offset + 8 > signature->datasize ||
                        ntohl(*(const uint32_t *) (blob + offset)) != 0xfade7171)
                    continue;
                uint32_t length = ntohl(((const uint32_t *) (blob + offset))[1]);
                if (length < 8 || offset + length > signature->datasize)
                    continue;
                char *plist = strndup((const char *) blob + offset + 8, length - 8);
                const char *key = plist != NULL ? strstr(plist, "com.apple.security.application-groups") : NULL;
                const char *start = key != NULL ? strstr(key, "<string>") : NULL;
                const char *end = start != NULL ? strstr(start, "</string>") : NULL;
                problem = "no application-groups entitlement";
                if (start != NULL && end != NULL && (size_t) (end - start - 8) < sizeof(group)) {
                    memcpy(group, start + 8, (size_t) (end - start - 8));
                    group[end - start - 8] = '\0';
                }
                for (size_t k = 0; plist != NULL && k < 2; k++)
                    report(kernel_entitlements[k] + strlen("com.apple.developer.kernel."), "%s",
                            boolean_entitlement(plist, kernel_entitlements[k]));
                kernel_reported = plist != NULL;
                free(plist);
            }
            break;
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    munmap((void *) file, size);
    for (size_t k = 0; !kernel_reported && k < 2; k++)
        report(kernel_entitlements[k] + strlen("com.apple.developer.kernel."), "unknown (%s)", problem);
    if (group[0] == '\0') {
        report("app group", "%s", problem);
        return;
    }
    report("app group", "%s", group);

    Class manager_class = objc_getClass("NSFileManager");
    if (manager_class == Nil) {
        report("app group container", "NSFileManager not loaded");
        return;
    }
    id manager = ((id (*)(Class, SEL)) objc_msgSend)(manager_class, sel_registerName("defaultManager"));
    CFStringRef identifier = CFStringCreateWithCString(NULL, group, kCFStringEncodingUTF8);
    id url = ((id (*)(id, SEL, CFStringRef)) objc_msgSend)(manager,
            sel_registerName("containerURLForSecurityApplicationGroupIdentifier:"), identifier);
    CFRelease(identifier);
    char container[PATH_MAX];
    if (url == nil)
        report("app group container", "does not resolve");
    else if (CFURLGetFileSystemRepresentation((CFURLRef) (void *) url, true, (UInt8 *) container, sizeof(container)))
        report("app group container", "%s", container);
    else
        report("app group container", "resolves, path unavailable");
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
    Dl_info self;
    if (dladdr((const void *) &probe_marker, &self) == 0)
        report("_dyld_get_image_header(0)", "dladdr failed");
    else
        report("_dyld_get_image_header(0)", "%s", (const void *) _dyld_get_image_header(0) == self.dli_fbase ?
                "is this image (per dladdr)" : "is another image");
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

// What arrives on stdin: the native-program contract passes a host pipe,
// file or socket, and /dev/null for anything else.
// How many descriptors the process can actually hold (dup until failure,
// stopping at 8192).
static void check_fd_limit(void) {
    enum { cap = 8192 };
    int *fds = calloc(cap, sizeof(int));
    int count = 0, error = 0;
    while (fds != NULL && count < cap) {
        int fd = dup(2);
        if (fd < 0) {
            error = errno;
            break;
        }
        fds[count++] = fd;
    }
    for (int i = 0; i < count; i++)
        close(fds[i]);
    free(fds);
    if (count == cap)
        report("open files", "at least %d more descriptors", count);
    else
        report("open files", "%d more descriptors, then %s", count, strerror(error));
}

// BGContinuedProcessingTask (iOS 26) must be registered by the app at launch
// with an identifier from BGTaskSchedulerPermittedIdentifiers, so a framework
// program can only report whether the API exists.
static void check_continued_processing(void) {
    dlopen("/System/Library/Frameworks/BackgroundTasks.framework/BackgroundTasks", RTLD_LAZY);
    bool present = objc_getClass("BGContinuedProcessingTaskRequest") != Nil;
    report("continued processing", "%s", present ? "API present; a trial needs an identifier registered by the app "
            "at launch, so it is not run here" : "API absent (iOS 26 or later)");
}

static void check_stdin(void) {
    struct stat info;
    if (fstat(0, &info) != 0) {
        report_errno("stdin", "fstat", errno);
        return;
    }
    const char *type = S_ISFIFO(info.st_mode) ? "fifo" : S_ISREG(info.st_mode) ? "file" :
            S_ISSOCK(info.st_mode) ? "socket" : S_ISCHR(info.st_mode) ? "character device" : "other";
    struct pollfd ready = {.fd = 0, .events = POLLIN};
    long bytes = -1;
    if (poll(&ready, 1, 200) > 0) {
        char buffer[256];
        bytes = (long) read(0, buffer, sizeof(buffer));
    }
    report("stdin", "%s, %ld bytes readable at once", type, bytes);
}

static void check_debugger(void) {
    struct kinfo_proc process;
    size_t length = sizeof(process);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    if (sysctl(mib, 4, &process, &length, NULL, 0) != 0)
        report_errno("debugger attached", "sysctl", errno);
    else
        report("debugger attached", "%s", (process.kp_proc.p_flag & P_TRACED) ? "yes" : "no");
}

// Linux programs assume 4 KiB pages; iOS uses 16 KiB, so a file mapping at a
// 4 KiB offset that is not a multiple of the page size fails.
static void check_page_mapping(void) {
    long page = sysconf(_SC_PAGESIZE);
    report("page size", "%ld", page);
    const char *tmp = getenv("TMPDIR");
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/native-probe-map.%d", tmp != NULL ? tmp : ".", (int) getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, 65536) != 0) {
        report_errno("4 KiB-offset mapping", "open", errno);
        if (fd >= 0)
            close(fd);
        unlink(path);
        return;
    }
    void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 4096);
    if (map == MAP_FAILED) {
        report_errno("4 KiB-offset mapping", "mmap", errno);
    } else {
        report("4 KiB-offset mapping", "works");
        munmap(map, 4096);
    }
    close(fd);
    unlink(path);
}

static void *idle_thread(void *arg) {
    pthread_mutex_lock((pthread_mutex_t *) arg);
    pthread_mutex_unlock((pthread_mutex_t *) arg);
    return NULL;
}

// How many extra threads the process may create (up to 1024 are tried).
static void check_thread_limit(void) {
    enum { tries = 1024 };
    pthread_t *threads = calloc(tries, sizeof(pthread_t));
    pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 << 10);
    pthread_mutex_lock(&gate);
    int created = 0, error = 0;
    while (threads != NULL && created < tries) {
        error = pthread_create(&threads[created], &attr, idle_thread, &gate);
        if (error != 0)
            break;
        created++;
    }
    pthread_mutex_unlock(&gate);
    for (int i = 0; i < created; i++)
        pthread_join(threads[i], NULL);
    pthread_attr_destroy(&attr);
    free(threads);
    if (created == tries)
        report("thread limit", "at least %d more threads", created);
    else
        report("thread limit", "%d more threads, then %s", created, strerror(error));
    int max = 0;
    size_t length = sizeof(max);
    if (sysctlbyname("kern.num_taskthreads", &max, &length, NULL, 0) == 0)
        report("kern.num_taskthreads", "%d", max);
}

static void check_kqueue_events(void) {
    int queue = kqueue();
    if (queue < 0) {
        report_errno("kqueue events", "kqueue", errno);
        return;
    }
    struct kevent change;
    EV_SET(&change, getpid(), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
    report("EVFILT_PROC on self", "%s", kevent(queue, &change, 1, NULL, 0, NULL) == 0 ? "registered" : strerror(errno));
    EV_SET(&change, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    kevent(queue, &change, 1, NULL, 0, NULL);
    EV_SET(&change, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    kevent(queue, &change, 1, NULL, 0, NULL);
    struct kevent event;
    struct timespec timeout = {0, 200000000};
    int got = kevent(queue, NULL, 0, &event, 1, &timeout);
    report("EVFILT_USER round trip", "%s", got == 1 && event.filter == EVFILT_USER ? "ok" : "no event");
    close(queue);
}

// The longest Unix-socket path that binds in TMPDIR (sun_path is 104 bytes).
static void check_unix_socket_path(void) {
    const char *tmp = getenv("TMPDIR");
    if (tmp == NULL) {
        report("unix socket path", "TMPDIR unset");
        return;
    }
    size_t base = strlen(tmp);
    struct sockaddr_un address;
    size_t longest = 0;
    for (size_t extra = 4; base + 1 + extra < sizeof(address.sun_path); extra += 4) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%0*d", tmp, (int) extra, 0);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        memset(&address, 0, sizeof(address));
        address.sun_family = AF_UNIX;
        strncpy(address.sun_path, path, sizeof(address.sun_path) - 1);
        bool ok = fd >= 0 && bind(fd, (struct sockaddr *) &address, sizeof(address)) == 0;
        if (fd >= 0)
            close(fd);
        unlink(path);
        if (!ok)
            break;
        longest = strlen(path);
    }
    report("unix socket path", "TMPDIR is %zu bytes long; paths up to %zu bytes bind (limit %zu)", base, longest,
            sizeof(address.sun_path) - 1);
}

static void *exit_thread(void *arg) {
    (void) arg;
    report("exit", "calling exit(7) from a secondary thread");
    exit(7);
}

static double wall_clock(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (double) now.tv_sec + (double) now.tv_nsec / 1e9;
}

static int check_symbols(int count, char **names) {
    for (int i = 0; i < count; i++) {
        const char *name = names[i];
        void *address = dlsym(RTLD_DEFAULT, name);
        const char *found = name;
        if (address == NULL && name[0] == '_') {
            found = name + 1;
            address = dlsym(RTLD_DEFAULT, found);
        }
        if (address != NULL)
            report("symbol", "%s: found as %s at %p", name, found, address);
        else
            report("symbol", "%s: not found", name);
    }
    return 0;
}

// Wall-clock time keeps running while iOS suspends the app, so the largest
// gap between lines shows how long the program was stopped.
static int heartbeat(int argc, char **argv) {
    long seconds = argc == 2 ? strtol(argv[0], NULL, 10) : 0;
    if (seconds <= 0) {
        report("heartbeat", "usage: --heartbeat SECONDS FILE");
        return 2;
    }
    int fd = open(argv[1], O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        report_errno("heartbeat", "open", errno);
        return 1;
    }
    double start = wall_clock(), previous = start, largest = 0;
    long lines = 0;
    report("heartbeat", "writing to %s for %ld s", argv[1], seconds);
    for (;;) {
        double now = wall_clock();
        if (lines > 0 && now - previous > largest)
            largest = now - previous;
        char line[64];
        int length = snprintf(line, sizeof(line), "%.3f\n", now);
        if (write(fd, line, (size_t) length) < 0) {
            report_errno("heartbeat", "write", errno);
            break;
        }
        previous = now;
        lines++;
        if (now - start >= (double) seconds)
            break;
        struct timespec pause = {.tv_sec = 1, .tv_nsec = 0};
        while (nanosleep(&pause, &pause) != 0 && errno == EINTR)
            ;
    }
    close(fd);
    report("heartbeat", "%ld lines over %.0f s, largest gap %.1f s", lines, previous - start, largest);
    return 0;
}

// Stops short of the cap when less than ALLOC_RESERVE would remain, so that a
// measurement does not get the app terminated for exceeding its memory limit.
static int allocate(int argc, char **argv) {
    long cap = argc == 1 ? strtol(argv[0], NULL, 10) : 0;
    if (cap <= 0) {
        report("alloc", "usage: --alloc MIB");
        return 2;
    }
    size_t steps = ((size_t) cap * MIB + ALLOC_STEP - 1) / ALLOC_STEP;
    char **blocks = calloc(steps, sizeof(char *));
    if (blocks == NULL) {
        report_errno("alloc", "calloc", errno);
        return 1;
    }
    report("alloc", "start: available %zu MiB, footprint %llu MiB",
            os_proc_available_memory() / MIB, (unsigned long long) (footprint() / MIB));
    size_t done = 0;
    while (done < steps) {
        size_t available = os_proc_available_memory();
        if (available < ALLOC_STEP + ALLOC_RESERVE) {
            report("alloc", "stopping at %zu MiB: only %zu MiB available", done * ALLOC_STEP / MIB, available / MIB);
            break;
        }
        char *block = malloc(ALLOC_STEP);
        if (block == NULL) {
            report_errno("alloc", "malloc", errno);
            break;
        }
        for (size_t offset = 0; offset < ALLOC_STEP; offset += 4096)
            block[offset] = (char) offset;
        blocks[done++] = block;
        report("alloc", "%zu MiB touched, available %zu MiB, footprint %llu MiB", done * ALLOC_STEP / MIB,
                os_proc_available_memory() / MIB, (unsigned long long) (footprint() / MIB));
    }
    for (size_t i = 0; i < done; i++)
        free(blocks[i]);
    free(blocks);
    report("alloc", "freed; available %zu MiB", os_proc_available_memory() / MIB);
    return 0;
}

// The file-backed counterpart of --alloc: one MAP_SHARED mapping of a file in
// TMPDIR, grown and touched in the same steps. Dirty file pages can be
// written back and evicted, so the ceiling may differ from anonymous memory.
static int allocate_file(int argc, char **argv) {
    long cap = argc == 1 ? strtol(argv[0], NULL, 10) : 0;
    const char *tmp = getenv("TMPDIR");
    if (cap <= 0 || tmp == NULL) {
        report("alloc-file", "%s", cap <= 0 ? "usage: --alloc-file MIB" : "TMPDIR unset");
        return 2;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/native-probe-alloc.%d", tmp, (int) getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        report_errno("alloc-file", "open", errno);
        return 1;
    }
    unlink(path);
    size_t size = (size_t) cap * MIB;
    if (ftruncate(fd, (off_t) size) != 0) {
        report_errno("alloc-file", "ftruncate", errno);
        close(fd);
        return 1;
    }
    char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        report_errno("alloc-file", "mmap", errno);
        close(fd);
        return 1;
    }
    report("alloc-file", "start: available %zu MiB, footprint %llu MiB",
            os_proc_available_memory() / MIB, (unsigned long long) (footprint() / MIB));
    size_t done = 0;
    while (done + ALLOC_STEP <= size) {
        size_t available = os_proc_available_memory();
        if (available < ALLOC_STEP + ALLOC_RESERVE) {
            report("alloc-file", "stopping at %zu MiB: only %zu MiB available", done / MIB, available / MIB);
            break;
        }
        for (size_t offset = 0; offset < ALLOC_STEP; offset += 4096)
            map[done + offset] = (char) offset;
        done += ALLOC_STEP;
        report("alloc-file", "%zu MiB touched, available %zu MiB, footprint %llu MiB", done / MIB,
                os_proc_available_memory() / MIB, (unsigned long long) (footprint() / MIB));
    }
    munmap(map, size);
    close(fd);
    report("alloc-file", "unmapped; available %zu MiB", os_proc_available_memory() / MIB);
    return 0;
}

// Writes FILE every second so the phone can be locked meanwhile. A file with
// complete data protection becomes unwritable about ten seconds after
// locking; CompleteUntilFirstUserAuthentication stays writable.
static int locked_io(int argc, char **argv) {
    long seconds = argc == 2 ? strtol(argv[0], NULL, 10) : 0;
    if (seconds <= 0) {
        report("locked-io", "usage: --locked-io SECONDS FILE");
        return 2;
    }
    int fd = open(argv[1], O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        report_errno("locked-io", "open", errno);
        return 1;
    }
#ifdef F_GETPROTECTIONCLASS
    report("locked-io", "protection class %d (3 is until first unlock)", fcntl(fd, F_GETPROTECTIONCLASS));
#endif
    close(fd);
    double start = wall_clock();
    long writes = 0, failures = 0;
    report("locked-io", "writing %s every second for %ld s; lock the phone now", argv[1], seconds);
    while (wall_clock() - start < (double) seconds) {
        double now = wall_clock();
        int out = open(argv[1], O_WRONLY | O_APPEND);
        char line[64];
        int length = snprintf(line, sizeof(line), "%.3f\n", now);
        int error = 0;
        if (out < 0)
            error = errno;
        else if (write(out, line, (size_t) length) < 0 || fsync(out) != 0)
            error = errno;
        if (out >= 0)
            close(out);
        if (error != 0) {
            if (failures++ < 20)
                report("locked-io", "at %.0f s: %s", now - start, strerror(error));
        } else {
            writes++;
        }
        struct timespec pause = {.tv_sec = 1, .tv_nsec = 0};
        while (nanosleep(&pause, &pause) != 0 && errno == EINTR)
            ;
    }
    report("locked-io", "%ld writes succeeded, %ld failed", writes, failures);
    return failures == 0 ? 0 : 1;
}

static long process_info_long(const char *selector) {
    Class info = objc_getClass("NSProcessInfo");
    if (info == Nil)
        return -1;
    id process = ((id (*)(Class, SEL)) objc_msgSend)(info, sel_registerName("processInfo"));
    return ((long (*)(id, SEL)) objc_msgSend)(process, sel_registerName(selector));
}

// A fixed integer workload per second of wall time, with the thermal state
// (0 nominal to 3 critical) and low-power mode sampled alongside.
static int bench(int argc, char **argv) {
    long seconds = argc == 1 ? strtol(argv[0], NULL, 10) : 0;
    if (seconds <= 0 || seconds > 600) {
        report("bench", "usage: --bench SECONDS (1 to 600)");
        return 2;
    }
    volatile uint64_t sink = 0;
    double best = 0, total = 0;
    for (long second = 0; second < seconds; second++) {
        double begin = wall_clock();
        uint64_t rounds = 0, x = 0x9e3779b97f4a7c15ull;
        while (wall_clock() - begin < 1.0) {
            for (int i = 0; i < 100000; i++) {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
            }
            rounds++;
        }
        sink += x;
        double rate = (double) rounds * 0.1 / (wall_clock() - begin);
        total += rate;
        if (rate > best)
            best = rate;
        char name[32];
        snprintf(name, sizeof(name), "bench %lds", second + 1);
        report(name, "%.1f M rounds/s, thermal %ld, low power %ld", rate, process_info_long("thermalState"),
                process_info_long("isLowPowerModeEnabled"));
    }
    report("bench", "best %.1f, mean %.1f M rounds/s", best, total / (double) seconds);
    (void) sink;
    return 0;
}

static int sleep_loop(int argc, char **argv) {
    long seconds = argc == 1 ? strtol(argv[0], NULL, 10) : 0;
    if (seconds <= 0) {
        report("sleep", "usage: --sleep SECONDS");
        return 2;
    }
    for (long i = 1; i <= seconds; i++) {
        sleep(1);
        report("sleep", "%ld of %ld s", i, seconds);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--json") == 0) {
        json_output = true;
        argv[1] = argv[0];
        argv++;
        argc--;
    }
    report("native-probe", "start");
    if (argc > 1 && strcmp(argv[1], "--symbols") == 0)
        return check_symbols(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--heartbeat") == 0)
        return heartbeat(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--alloc") == 0)
        return allocate(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--sleep") == 0)
        return sleep_loop(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--alloc-file") == 0)
        return allocate_file(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--locked-io") == 0)
        return locked_io(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--bench") == 0)
        return bench(argc - 2, argv + 2);
    if (argc > 1 && strcmp(argv[1], "--return") != 0 && strcmp(argv[1], "--exit") != 0) {
        report("usage", "native-probe [--json] [--return | --exit | --symbols NAME... | --heartbeat SECONDS FILE | "
                "--alloc MIB | --alloc-file MIB | --locked-io SECONDS FILE | --bench SECONDS | --sleep SECONDS]");
        return 2;
    }
    check_arguments(argc, argv);
    check_terminal();
    check_pty();
    check_spawn();
    check_ipc();
    check_memory();
    check_image();
    check_file("file in TMPDIR", getenv("TMPDIR"));
    check_file("file in cwd", ".");
    check_file("file in HOME", getenv("HOME"));
    check_limits();
    check_fd_limit();
    check_continued_processing();
    check_app_group();
    check_stdin();
    check_debugger();
    check_page_mapping();
    check_thread_limit();
    check_kqueue_events();
    check_unix_socket_path();
    check_threads();

    if (argc > 1 && strcmp(argv[1], "--return") == 0) {
        report("return", "returning 3 from main");
        return 3;
    }
    if (argc > 1 && strcmp(argv[1], "--exit") == 0) {
        report("exit", "calling exit(5) from main");
        exit(5);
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
