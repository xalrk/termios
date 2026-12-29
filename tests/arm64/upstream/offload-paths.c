// Guest paths handed to a native program (a handler registered without
// NATIVE_HANDLER_GUEST_ARGS) go through native_offload_host_path: the program
// gets a host path inside the guest's tree or a mounted folder, or the run is
// refused. A fakefs root with a folder mounted at /mnt/f that holds host links
// to a file and a directory outside it; the guest working directory is
// /mnt/f. The program runs with the folder as the working directory of its
// own thread, while the process's working directory (the app's) stays where
// it was. Usage:
//   offload-paths CASE FAKEFS_DATA FOLDER
// run from a directory that holds a file named app-only.
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/native_offload.h"
#include "kernel/native_offload_policy.h"
#include <dirent.h>
#include "fs/real.h"
#include "fs/fd.h"
#include "util/fchdir.h"
#include <fcntl.h>
#define ISH_INTERNAL
#include "fs/fake.h"
#undef ISH_INTERNAL

#define MAX_ARGS 6

static jmp_buf exited;
static unsigned calls;
static int seen_argc;
static char seen[MAX_ARGS][4096], seen_cwd[4096], seen_thread_cwd[4096], seen_process_cwd[4096];
static int open_errno; // what opening the last argument as it is gave the program
static bool open_first;

// A thread that exists before any run: it shares the process's original
// working directory, so it reports where the app's relative names go.
static pthread_mutex_t watch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t watch_cond = PTHREAD_COND_INITIALIZER;
static int watch_request, watch_done;
static char watch_cwd[4096];

static void *watcher(void *arg) {
    (void) arg;
    pthread_mutex_lock(&watch_lock);
    for (;;) {
        while (watch_request == watch_done)
            pthread_cond_wait(&watch_cond, &watch_lock);
        if (getcwd(watch_cwd, sizeof(watch_cwd)) == NULL)
            snprintf(watch_cwd, sizeof(watch_cwd), "(getcwd: %s)", strerror(errno));
        watch_done = watch_request;
        pthread_cond_broadcast(&watch_cond);
    }
    return NULL;
}

// The process's working directory, as another thread sees it.
static void process_cwd(char *out, size_t size) {
    pthread_mutex_lock(&watch_lock);
    int want = ++watch_request;
    pthread_cond_broadcast(&watch_cond);
    while (watch_done != want)
        pthread_cond_wait(&watch_cond, &watch_lock);
    snprintf(out, size, "%s", watch_cwd);
    pthread_mutex_unlock(&watch_lock);
}

static void *program_thread(void *arg) {
    (void) arg;
    if (getcwd(seen_thread_cwd, sizeof(seen_thread_cwd)) == NULL)
        snprintf(seen_thread_cwd, sizeof(seen_thread_cwd), "(getcwd: %s)", strerror(errno));
    return NULL;
}

static int handler(int argc, char **argv, int in, int out, int err) {
    (void) in; (void) out; (void) err;
    calls++;
    seen_argc = argc;
    for (int i = 1; i < argc && i <= MAX_ARGS; i++)
        snprintf(seen[i - 1], sizeof(seen[i - 1]), "%s", argv[i]);
    if (getcwd(seen_cwd, sizeof(seen_cwd)) == NULL)
        snprintf(seen_cwd, sizeof(seen_cwd), "(getcwd: %s)", strerror(errno));
    pthread_t thread;
    assert(pthread_create(&thread, NULL, program_thread, NULL) == 0);
    pthread_join(thread, NULL);
    process_cwd(seen_process_cwd, sizeof(seen_process_cwd));
    if (open_first && argc > 1) {
        int fd = open(argv[argc - 1], O_RDWR | O_CREAT, 0644);
        open_errno = fd < 0 ? errno : 0;
        if (fd >= 0)
            close(fd);
    }
    return 0;
}

noreturn void __wrap_do_exit(int status) {
    (void) status;
    longjmp(exited, 1);
}

// Each case: the arguments, and what the program must get for each: a path
// below the folder (F), below the root's data directory (R), the argument
// itself (=), or no run at all (want[0] "refused"). A prefix before a path
// (an option, file:) is written before F or R as "pre|F/...". declared
// cases register the program with -i and --out as path options and the
// last argument as a path position.
static const struct {
    const char *name;
    const char *args[MAX_ARGS], *want[MAX_ARGS];
    bool declared, open_first;
    int open_errno; // with open_first
    bool grammar;    // registered with ripgrep's grammar (rg_grammar below)
    const char *env; // one variable of the guest environment, or NULL
} cases[] = {
    {"abs-inside", {"/mnt/f/file"}, {"F/file"}},
    {"abs-new", {"/mnt/f/new.out"}, {"F/new.out"}},
    {"abs-dotdot", {"/mnt/f/../../a/item"}, {"R/a/item"}},
    {"abs-guest-link", {"/a/sl"}, {"R/a/item"}},
    {"abs-link", {"/mnt/f/L"}, {"refused"}},
    {"abs-through-link", {"/mnt/f/D/secret"}, {"refused"}},
    {"abs-escape", {"/../../outside-of-everything/x"}, {"refused"}},
    {"word-file", {"file"}, {"F/file"}},
    {"word-new", {"new.out"}, {"="}, false, true, 0},
    {"word-value", {"4"}, {"="}},
    {"word-link", {"L"}, {"refused"}},
    // A bare name that exists only in the app's own working directory: a
    // thread of the program not working in the run's directory would open
    // it there, so the run is refused.
    {"word-app-cwd", {"app-only"}, {"refused"}},
    {"rel-new", {"./new.out"}, {"F/new.out"}},
    {"rel-up", {"../../a/item"}, {"R/a/item"}},
    {"rel-missing-dir", {"nosuch/out"}, {"refused"}},
    {"rel-filter-slash", {"fps=30000/1001"}, {"refused"}},
    {"rel-new-in-dir", {"../f/new.out"}, {"F/new.out"}},
    // A host link whose target the guest has a place for: the guest's own
    // file, never the host's.
    {"rel-host-link-guest-dir", {"X/secret"}, {"R/mnt/outside/secret"}},
    {"rel-through-link-missing", {"D/nothing"}, {"refused"}},
    // Paths inside strings that programs such as ffmpeg take apart.
    {"movie-up", {"movie=../../../Library/x"}, {"refused"}},
    {"concat-abs", {"concat:/private/var/mobile/x"}, {"refused"}},
    {"subtitles-abs", {"subtitles=/etc/x"}, {"refused"}},
    {"opt-short", {"-o/mnt/f/file"}, {"-o|F/file"}},
    {"opt-short-rel-up", {"-o../../../../Library/x"}, {"refused"}},
    {"opt-short-dotdot", {"-o.."}, {"-o|R/mnt"}},
    {"opt-long", {"--out=/mnt/f/new.out"}, {"--out=|F/new.out"}},
    {"opt-long-word", {"--in=file"}, {"--in=|F/file"}},
    {"opt-escape", {"--out=/../../outside-of-everything/x"}, {"refused"}},
    {"opt-short-link", {"-i/mnt/f/L"}, {"refused"}},
    {"opt-value", {"--threads=4"}, {"="}},
    {"opt-flag", {"-v"}, {"="}},
    {"url-file", {"file:///mnt/f/file"}, {"file://|F/file"}},
    {"url-file-link", {"file:/mnt/f/L"}, {"refused"}},
    {"url-file-host", {"file://server/x"}, {"refused"}},
    {"url-http", {"https://example.invalid/x"}, {"="}},
    // Without a declaration, a value with "/" in it refuses the run.
    {"strict-ratio", {"-r", "30000/1001", "out.mp4"}, {"refused"}},
    // With one, only declared arguments are paths; other values are text.
    {"decl-ratio", {"-r", "30000/1001", "out.mp4"}, {"=", "=", "="}, true},
    {"decl-scale", {"-vf", "scale=iw/2:ih/2", "-i", "/mnt/f/file", "out.mp4"},
        {"=", "=", "=", "F/file", "="}, true},
    {"decl-input-word", {"-i", "file", "-y", "x.mp4"}, {"=", "F/file", "=", "="}, true},
    {"decl-long", {"--out=/mnt/f/new.out", "-y", "/mnt/f/new2.out"},
        {"--out=|F/new.out", "=", "F/new2.out"}, true},
    {"decl-last-new", {"-y", "out.mp4"}, {"=", "="}, true, true, 0},
    // ".." stops at the guest's root, as in the guest.
    {"decl-input-up", {"-i", "../../../outside-of-everything", "o"}, {"=", "R/outside-of-everything", "="}, true},
    {"decl-movie-up", {"-vf", "movie=../x", "o"}, {"refused"}, true},
    {"decl-text-abs", {"-metadata", "/etc/x", "o"}, {"refused"}, true},
    {"decl-text-concat", {"concat:/etc/x", "o"}, {"refused"}, true},
    {"decl-glued-up", {"-o../x", "o"}, {"refused"}, true},
    {"decl-text-link", {"-c", "L", "o"}, {"refused"}, true},
    {"decl-last-link", {"-y", "L"}, {"refused"}, true},
    {"decl-url", {"-i", "https://example.invalid/a/b", "o"}, {"=", "=", "="}, true},
    // Relative pieces of text are walked from the run's directory: one that
    // crosses a host link (D, L) refuses the run, wherever it sits.
    {"decl-movie-link", {"-vf", "movie=D/secret", "o"}, {"refused"}, true},
    {"decl-concat-link", {"concat:D/a|D/b", "o"}, {"refused"}, true},
    {"decl-subfile-link", {"subfile,,start,0,end,0,,:D/x", "o"}, {"refused"}, true},
    {"decl-response-link", {"@D/list", "o"}, {"refused"}, true},
    {"decl-glob-link", {"-x", "L*", "o"}, {"refused"}, true},
    {"decl-text-sub", {"-vf", "movie=sub/x", "o"}, {"=", "=", "="}, true},
    {"decl-text-app-cwd", {"-vf", "movie=app-only/x", "o"}, {"refused"}, true},
    // URLs naming the phone's device services (loopback, 10.7.0.0/24, port
    // 62078), declared or not.
    {"decl-url-device", {"-i", "tcp://127.0.0.1:62078", "o"}, {"refused"}, true},
    {"url-loopback", {"http://127.1:8080/x"}, {"refused"}},
    {"url-vpn", {"--in=rtsp://10.7.0.1/s"}, {"refused"}},
    // An option grammar (ripgrep's): the pattern and option values are text
    // passed as they are, operands are paths, some options decline the run
    // (the guest's own program runs instead).
    {"rg-pattern-abs", {"/etc/x", "/mnt/f/file"}, {"=", "F/file"}, .grammar = true},
    {"rg-pattern-url", {"http://127.0.0.1:62078/", "file"}, {"=", "F/file"}, .grammar = true},
    {"rg-e-paths", {"-e", "needle", "file"}, {"=", "=", "F/file"}, .grammar = true},
    {"rg-glob", {"-g", "!D/**", "-n", "pat", "."}, {"=", "=", "=", "=", "F"}, .grammar = true},
    {"rg-dir-slash", {"pat", "sub/"}, {"=", "F/sub/"}, .grammar = true},
    {"rg-files", {"--files", "sub", "/a/sl"}, {"=", "F/sub", "R/a/item"}, .grammar = true},
    {"rg-file-option", {"-ffile", "sub"}, {"-f|F/file", "F/sub"}, .grammar = true},
    {"rg-dashdash", {"--", "-pat", "-weird"}, {"=", "=", "="}, .grammar = true},
    {"rg-path-link", {"pat", "L"}, {"refused"}, .grammar = true},
    {"rg-path-through-link", {"pat", "D/secret"}, {"refused"}, .grammar = true},
    {"rg-decline", {"-L", "pat"}, {"refused"}, .grammar = true},
    {"rg-decline-bundle", {"-iz", "pat"}, {"refused"}, .grammar = true},
    {"rg-decline-long", {"--pre=cat", "pat"}, {"refused"}, .grammar = true},
    {"rg-decline-env", {"pat", "file"}, {"refused"}, .grammar = true, .env = "RIPGREP_CONFIG_PATH=/x"},
    {"rg-other-env", {"pat", "file"}, {"=", "F/file"}, .grammar = true, .env = "TERM=xterm"},
    {"rg-unshowable", {"pat", "a\\b"}, {"refused"}, .grammar = true},
};

static int expand(char *out, size_t size, const char *spec, const char *arg, const char *data, const char *folder) {
    const char *bar = strchr(spec, '|');
    size_t pre = bar != NULL ? (size_t) (bar - spec) : 0;
    const char *rest = bar != NULL ? bar + 1 : spec;
    if (rest[0] == 'F')
        return snprintf(out, size, "%.*s%s%s", (int) pre, spec, folder, rest + 1);
    if (rest[0] == 'R')
        return snprintf(out, size, "%.*s%s%s", (int) pre, spec, data, rest + 1);
    return snprintf(out, size, "%s", arg);
}

// lock_fchdir moves only the calling thread, and moves nothing when it
// cannot save where the thread was (here: no descriptor left).
static int lock_case(const char *name, const char *folder, const char *start_cwd) {
    int other = open(folder, O_RDONLY | O_DIRECTORY);
    assert(other >= 0);
    char here[PATH_MAX], process[PATH_MAX];
    if (strcmp(name, "lock-other-thread") == 0) {
        lock_fchdir(other);
        if (getcwd(here, sizeof(here)) == NULL)
            here[0] = '\0';
        process_cwd(process, sizeof(process));
        unlock_fchdir();
        if (strcmp(here, folder) != 0) {
            printf("FAIL: the locking thread is in %s, want %s\n", here, folder);
            return 1;
        }
        if (strcmp(process, start_cwd) != 0) {
            printf("FAIL: another thread saw the working directory move to %s\n", process);
            return 1;
        }
    } else if (strcmp(name, "lock-no-descriptor") == 0) {
        // Every free number below the limit, gaps included.
        int *spare = malloc(sizeof(int) * 65536), count = 0;
        assert(spare != NULL);
        // Leave no descriptor free for the save.
        struct rlimit limit;
        assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
        int highest = other;
        for (int fd = 0; fd < 1024; fd++)
            if (fcntl(fd, F_GETFD) >= 0)
                highest = fd;
        struct rlimit low = {(rlim_t) highest + 1 + 8, limit.rlim_max};
        assert(setrlimit(RLIMIT_NOFILE, &low) == 0);
        int fd;
        while (count < 65536 && (fd = dup(other)) >= 0)
            spare[count++] = fd;
        assert(errno == EMFILE);
        lock_fchdir(other);
        if (getcwd(here, sizeof(here)) == NULL)
            here[0] = '\0';
        unlock_fchdir();
        while (count > 0)
            close(spare[--count]);
        free(spare);
        assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
        char after[PATH_MAX];
        process_cwd(process, sizeof(process));
        if (getcwd(after, sizeof(after)) == NULL)
            after[0] = '\0';
        printf("during %s, after %s, process %s\n", here, after, process);
        if (strcmp(after, start_cwd) != 0 || strcmp(process, start_cwd) != 0) {
            printf("FAIL: a failed save left the working directory at %s (process %s)\n", after, process);
            return 1;
        }
    } else {
        return 2;
    }
    close(other);
    char after[PATH_MAX];
    if (getcwd(after, sizeof(after)) == NULL || strcmp(after, start_cwd) != 0) {
        printf("FAIL: lock_fchdir left the working directory at %s\n", after);
        return 1;
    }
    printf("offload-paths-ok %s\n", name);
    return 0;
}

// What a native program walking directories itself is told of them
// (native_offload_guest_dir, native_offload_guest_entry_type): the types the
// guest sees, and nothing the guest does not have. The root holds /a/item, a
// guest link /a/sl and a file made on the host only (/h/host-only); the
// folder, mounted at /mnt/f, holds file, sub/ and host links.
static int dir_types_case(const char *data, const char *folder) {
    assert(mount_root(&fakefs, data) == 0 && become_first_process() == 0);
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);
    int failed = 0;
    char host[PATH_MAX], guest[MAX_PATH];
#define EXPECT(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)
    snprintf(host, sizeof(host), "%s/a", data);
    int a = native_offload_guest_dir(host, guest, sizeof(guest));
    EXPECT("/a is in the root", a == NATIVE_DIR_ROOT && strcmp(guest, "/a") == 0);
    EXPECT("a guest link is a link", native_offload_guest_entry_type(a, guest, "sl", DT_REG) == DT_LNK);
    EXPECT("a file is a file", native_offload_guest_entry_type(a, guest, "item", DT_REG) == DT_REG);
    snprintf(host, sizeof(host), "%s/h", data);
    char h_guest[MAX_PATH];
    int h = native_offload_guest_dir(host, h_guest, sizeof(h_guest));
    EXPECT("a file the guest has", native_offload_guest_entry_type(h, h_guest, "item", DT_REG) == DT_REG);
    EXPECT("a host-only file is left out", native_offload_guest_entry_type(h, h_guest, "host-only", DT_REG) == -1);
    EXPECT("dot entries pass", native_offload_guest_entry_type(a, guest, "..", DT_DIR) == DT_DIR);
    int root = native_offload_guest_dir(data, guest, sizeof(guest));
    EXPECT("the root is \"\"", root == NATIVE_DIR_ROOT && strcmp(guest, "") == 0);
    EXPECT("/a is a directory", native_offload_guest_entry_type(root, guest, "a", DT_DIR) == DT_DIR);
    snprintf(host, sizeof(host), "%s/mnt", data);
    int mnt = native_offload_guest_dir(host, guest, sizeof(guest));
    EXPECT("the mount point (a host link) is a directory",
           mnt == NATIVE_DIR_ROOT && native_offload_guest_entry_type(mnt, guest, "f", DT_LNK) == DT_DIR);
    int f = native_offload_guest_dir(folder, guest, sizeof(guest));
    EXPECT("the folder is mounted at /mnt/f", f == NATIVE_DIR_MOUNTED && strcmp(guest, "/mnt/f") == 0);
    EXPECT("a file in the folder", native_offload_guest_entry_type(f, guest, "file", DT_REG) == DT_REG);
    EXPECT("a host link in the folder stays a link", native_offload_guest_entry_type(f, guest, "L", DT_LNK) == DT_LNK);
    snprintf(host, sizeof(host), "%s/sub", folder);
    int sub = native_offload_guest_dir(host, guest, sizeof(guest));
    EXPECT("a folder's subdirectory", sub == NATIVE_DIR_MOUNTED && strcmp(guest, "/mnt/f/sub") == 0);
    EXPECT("elsewhere has no guest path", native_offload_guest_dir("/proc", guest, sizeof(guest)) == NATIVE_DIR_OTHER);
    EXPECT("elsewhere keeps the host's type", native_offload_guest_entry_type(NATIVE_DIR_OTHER, "", "x", DT_REG) == DT_REG);
#undef EXPECT
    if (failed)
        return 1;
    printf("offload-paths-ok dir-types\n");
    return 0;
}

// The guest's own mounts. The program changes host files, which know nothing of
// them: an argument or a working directory on a read-only mount refuses the
// run, the others stay writable while it runs, and a file made under a bind
// mount gets its name in the root's database, where the guest looks for it.

#define STRINGS 0x100000 // guest memory for the strings of a system call

static int guest_mount(const char *source, const char *point, dword_t flags) {
    assert(user_write_string(STRINGS, source) == 0 && user_write_string(STRINGS + 0x1000, point) == 0 &&
            user_write_string(STRINGS + 0x2000, "") == 0);
    return (int) sys_mount(STRINGS, STRINGS + 0x1000, STRINGS + 0x2000, flags, STRINGS + 0x2000);
}

// Weak, as an earlier commit's code, which lacks it, can be tested too.
extern bool native_offload_host_writable(const char *host_path) __attribute__((weak));

static const char *remounted; // made read-only while the program runs
static int remount_result;

// Makes the file its last argument names.
static int making_handler(int argc, char **argv, int in, int out, int err) {
    (void) in; (void) out; (void) err;
    calls++;
    snprintf(seen[0], sizeof(seen[0]), "%s", argv[1]);
    if (remounted != NULL)
        remount_result = guest_mount("", remounted, MS_REMOUNT_ | MS_BIND_ | MS_READONLY_);
    int fd = open(argv[argc - 1], O_WRONLY | O_CREAT, 0644);
    if (fd < 0)
        return 1;
    close(fd);
    return 0;
}

// Runs the program with one or two arguments in cwd: whether it ran.
static bool run_in(const char *cwd, const char *first, const char *second) {
    static char packed[4096], env[2];
    struct fd *dir = generic_open(cwd, O_RDONLY_ | O_DIRECTORY_, 0);
    assert(!IS_ERR(dir));
    fs_chdir(current->fs, dir);
    memset(packed, 0, sizeof(packed));
    size_t n = (size_t) snprintf(packed, sizeof(packed), "/bin/probe") + 1;
    n += (size_t) snprintf(packed + n, sizeof(packed) - n, "%s", first) + 1;
    if (second != NULL)
        snprintf(packed + n, sizeof(packed) - n, "%s", second);
    calls = 0;
    if (setjmp(exited) == 0)
        native_offload_exec("[builtin]", "/bin/probe", second != NULL ? 3 : 2, packed, env);
    return calls == 1;
}

static bool guest_has(const char *path) {
    struct statbuf stat;
    return generic_statat(AT_PWD, path, &stat, true) == 0;
}

static int mounts_case(const char *data, const char *folder) {
    char inner[PATH_MAX], host[PATH_MAX];
    snprintf(inner, sizeof(inner), "%s/sub", folder);
    assert(native_offload_add_handler("probe", making_handler) == 0);
    assert(mount_root(&fakefs, data) == 0 && become_first_process() == 0);
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);
    assert(fakefs_bind_mount("/mnt/r", inner, true) == 0);
    write_wrlock(&current->mem->lock);
    assert(pt_map_nothing(current->mem, STRINGS >> PAGE_BITS, 4, P_READ | P_WRITE) == 0);
    write_wrunlock(&current->mem->lock);
    assert(generic_mkdirat(AT_PWD, "/b", 0755) == 0 && generic_mkdirat(AT_PWD, "/c", 0755) == 0);
    assert(guest_mount("/a", "/b", MS_BIND_) == 0 && guest_mount("/a", "/c", MS_BIND_) == 0);
    int failed = 0;
#define EXPECT(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } else printf("ok: %s\n", what); } while (0)
    snprintf(host, sizeof(host), "%s/a/item", data);
    remounted = "/b";
    EXPECT("a run through a writable bind mount", run_in("/", "/b/item", "/b/out") && strcmp(seen[0], host) == 0);
    EXPECT("the mount stays writable during it", remount_result == _EBUSY);
    remounted = NULL;
    EXPECT("its output is there under both names", guest_has("/a/out") && guest_has("/b/out"));
    EXPECT("a run in a bind mount", run_in("/c", "item", "word"));
    EXPECT("its output is there", guest_has("/a/word") && guest_has("/c/word"));
    EXPECT("an output with .. in its name", run_in("/mnt", "/a/item", "../c/./dots") && guest_has("/a/dots"));
    EXPECT("an output in an option", run_in("/", "--out=/c/item", "/h/other") && guest_has("/h/other"));
    EXPECT("an output in the root directory", run_in("/", "/a/item", "top") && guest_has("/top"));
    EXPECT("an output in a mounted folder", run_in("/", "/a/item", "/mnt/f/made") && guest_has("/mnt/f/made"));
    snprintf(host, sizeof(host), "%s/made", folder);
    unlink(host);

    EXPECT("the mount can be made read-only after it",
            guest_mount("", "/b", MS_REMOUNT_ | MS_BIND_ | MS_READONLY_) == 0);
    EXPECT("no run with an argument on it", !run_in("/", "/b/item", "/h/no") && !run_in("/", "/h/item", "/b/no"));
    EXPECT("nor with a relative one", !run_in("/a", "../b/item", "no"));
    EXPECT("nor with one in an option or a URL", !run_in("/", "--in=/b/item", "no") && !run_in("/", "file:///b/item", "no"));
    EXPECT("nor in it", !run_in("/b", "/h/item", "/h/no") && !run_in("/b", "item", NULL));
    EXPECT("a run beside it", run_in("/", "/a/item", "/a/beside") && guest_has("/b/beside"));
    // The first argument's mount was held when the second refused the run.
    EXPECT("a refused run holds nothing", !run_in("/", "/c/item", "/b/no") &&
            guest_mount("", "/c", MS_REMOUNT_ | MS_BIND_ | MS_READONLY_) == 0);
    EXPECT("nothing was made", !guest_has("/a/no") && !guest_has("/h/no") && !guest_has("/no"));

    // A folder the app mounted read-only can be read natively.
    snprintf(host, sizeof(host), "%s/sub/x", folder);
    EXPECT("a run that reads a read-only folder", run_in("/", "/mnt/r/x", "/h/copy") && strcmp(seen[0], host) == 0);
    // Its host path tells the program's own calls that it is.
    char beside[PATH_MAX];
    snprintf(beside, sizeof(beside), "%s/file", folder);
    snprintf(inner + strlen(inner), sizeof(inner) - strlen(inner), "/x");
    snprintf(host, sizeof(host), "%s/a/item", data);
    EXPECT("only a file in it may not be changed", native_offload_host_writable != NULL &&
            !native_offload_host_writable(inner) && native_offload_host_writable(beside) &&
            native_offload_host_writable(host));
#undef EXPECT
    if (failed)
        return 1;
    printf("offload-paths-ok mounts\n");
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 4);
    char data[PATH_MAX], folder[PATH_MAX], start_cwd[PATH_MAX];
    assert(getcwd(start_cwd, sizeof(start_cwd)) != NULL);
    assert(realpath(argv[2], data) && realpath(argv[3], folder));
    pthread_t watch;
    assert(pthread_create(&watch, NULL, watcher, NULL) == 0);
    if (strcmp(argv[1], "dir-types") == 0)
        return dir_types_case(data, folder);
    if (strcmp(argv[1], "mounts") == 0)
        return mounts_case(data, folder);
    if (strncmp(argv[1], "lock-", 5) == 0) {
        int status = lock_case(argv[1], folder, start_cwd);
        assert(status != 2);
        return status;
    }
    unsigned which = 0;
    while (which < sizeof(cases) / sizeof(cases[0]) && strcmp(cases[which].name, argv[1]) != 0)
        which++;
    assert(which < sizeof(cases) / sizeof(cases[0]));
    assert(native_offload_add_handler("probe", handler) == 0);
    if (cases[which].grammar) {
        static const char *const options[] = {"-f", "--file", "--ignore-file", NULL};
        static const char *const values[] = {"-A", "-e", "--regexp", "-g", "--glob", "-m", NULL};
        static const char *const pattern[] = {"-e", "--regexp", "-f", "--file", "--files", NULL};
        static const char *const decline[] = {"-L", "--follow", "-z", "--pre", NULL};
        static const char *const decline_env[] = {"RIPGREP_CONFIG_PATH", NULL};
        struct native_path_args spec = {
            .options = options, .value_options = values, .pattern_options = pattern,
            .decline_options = decline, .decline_env = decline_env, .operands = NATIVE_OPERANDS_PATTERN,
            .text_unchecked = true, .map_output = true,
        };
        assert(native_offload_set_path_args("probe", &spec) == 0);
    } else if (cases[which].declared) {
#ifdef NATIVE_PATH_ARGS_MAX
        static const char *const options[] = {"-i", "--out", NULL};
        static const int positions[] = {-1};
        struct native_path_args spec = {.options = options, .positions = positions, .position_count = 1};
        assert(native_offload_set_path_args("probe", &spec) == 0);
#else
        printf("FAIL: no path declarations in this tree\n");
        return 1;
#endif
    }
    open_first = cases[which].open_first;
    assert(mount_root(&fakefs, data) == 0 && become_first_process() == 0);
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);
    struct fd *cwd = generic_open("/mnt/f", O_RDONLY_ | O_DIRECTORY_, 0);
    assert(!IS_ERR(cwd));
    fs_chdir(current->fs, cwd);

    char packed[4096];
    size_t n = (size_t) snprintf(packed, sizeof(packed), "/bin/probe");
    unsigned count = 0;
    for (; count < MAX_ARGS && cases[which].args[count] != NULL; count++) {
        packed[n++] = '\0';
        n += (size_t) snprintf(packed + n, sizeof(packed) - n, "%s", cases[which].args[count]);
    }
    packed[n++] = '\0';
    packed[n] = '\0';
    bool refused = strcmp(cases[which].want[0], "refused") == 0;

    char env[256] = {0}; // packed: "NAME=VALUE\0\0"
    if (cases[which].env != NULL)
        snprintf(env, sizeof(env) - 1, "%s", cases[which].env);
    int ret = 0;
    if (setjmp(exited) == 0)
        ret = native_offload_exec("[builtin]", "/bin/probe", count + 1, packed, env);
    printf("%-24s", cases[which].name);
    for (unsigned i = 0; i < count; i++)
        printf(" %s", cases[which].args[i]);
    printf("\n  ->");
    if (calls == 0)
        printf(" (refused)");
    for (int i = 1; calls && i < seen_argc && i <= MAX_ARGS; i++)
        printf(" %s", seen[i - 1]);
    printf("\n");
    if (refused) {
        if (calls != 0 || ret >= 0) {
            printf("FAIL: the program ran\n");
            return 1;
        }
    } else {
        if (calls != 1 || seen_argc != (int) count + 1) {
            printf("FAIL: the program did not run with %u arguments (ret %d)\n", count, ret);
            return 1;
        }
        for (unsigned i = 0; i < count; i++) {
            char want[PATH_MAX];
            expand(want, sizeof(want), cases[which].want[i], cases[which].args[i], data, folder);
            if (strcmp(seen[i], want) != 0) {
                printf("FAIL: argument %u is %s, want %s\n", i + 1, seen[i], want);
                return 1;
            }
        }
        // The program's thread, and a thread it makes, work in the guest's
        // working directory; the process's stays where it was.
        if (strcmp(seen_cwd, folder) != 0) {
            printf("FAIL: the program's working directory is %s, want %s\n", seen_cwd, folder);
            return 1;
        }
        if (strcmp(seen_thread_cwd, folder) != 0) {
            printf("FAIL: a thread the program made is in %s, want %s\n", seen_thread_cwd, folder);
            return 1;
        }
        if (strcmp(seen_process_cwd, start_cwd) != 0) {
            printf("FAIL: the process's working directory moved to %s during the run\n", seen_process_cwd);
            return 1;
        }
        if (cases[which].open_first) {
            char made[PATH_MAX];
            const char *last = seen[count - 1];
            snprintf(made, sizeof(made), "%s/%s", folder, last);
            bool in_folder = access(made, F_OK) == 0;
            unlink(made);
            if (open_errno != cases[which].open_errno || !in_folder) {
                printf("FAIL: opening %s as it is gave %s; in the folder: %s\n", last,
                       open_errno ? strerror(open_errno) : "success", in_folder ? "yes" : "no");
                return 1;
            }
            char app[PATH_MAX];
            snprintf(app, sizeof(app), "%s/app-only", start_cwd);
            if (access(app, F_OK) != 0) {
                printf("FAIL: the program changed the app's directory\n");
                return 1;
            }
        }
    }
    char after[PATH_MAX];
    if (getcwd(after, sizeof(after)) == NULL || strcmp(after, start_cwd) != 0) {
        printf("FAIL: after the run the working directory is %s, want %s\n", after, start_cwd);
        return 1;
    }
    printf("offload-paths-ok %s\n", cases[which].name);
    return 0;
}
