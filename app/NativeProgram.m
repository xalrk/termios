// Native programs: Mach-O programs bundled in the app's Frameworks directory
// and run in-process when the guest executes one of their command names.
//
// A framework opts in with the Info.plist key LKNativeCommands (array of
// command names) and may set LKNativeEnvironment (dictionary of strings),
// LKNativeGuestEnvironment (array of variable names), LKNativeRepeatable and
// LKNativeFreshData (Booleans) and LKNativePathArguments (dictionary).
// Each name is registered as a legacy native offload handler, so the handler
// receives host-translated argv, the host CWD as its thread's working
// directory and pipe-backed stdout/stderr.
//
// The program's image is loaded with dlopen and its own imports of exit and of
// the process-introspection functions listed in run_program() are rebound to
// answer for the program instead of the app. Nothing else is isolated: the
// program shares the app's address space, heap, stdio streams and signal
// handlers, and a crash or abort() in it terminates the app.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <copyfile.h>
#include <crt_externs.h>
#include <dirent.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach-o/loader.h>
#include <os/log.h>
#include <stddef.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <time.h>
#include "NativeProgram.h"
#include "NativeRebind.h"
#include "NativeContain.h"
#include "NativeTurn.h"
#import "GuestPure.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/native_offload.h"
#include "kernel/native_offload_policy.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "util/fchdir.h"

#define NATIVE_ENTRY_STACK_SIZE ((size_t) 32 << 20)
#define NATIVE_STUB_DIR "/usr/local/bin"
#define NATIVE_EXIT_BUSY 125
#define NATIVE_EXIT_CANNOT_RUN 126
#define NATIVE_CANCEL_POLL_NS 100000000L
// A command started while another native program runs waits for it, until
// the running program's output has waited this long for its reader, or it
// has waited this long for its input (the two may be joined by a pipe, each
// waiting for the other), or the wait has taken NATIVE_WAIT_LIMIT_MS in all
// (time the app spent suspended not counted).
// Likewise, for a command that can still run the guest's own program, when
// the running program was cancelled this long ago and has not ended. A
// command without that way out waits for the cancelled run to end, within
// NATIVE_WAIT_LIMIT_MS.
// Then a command the guest also has as its own program runs that instead,
// and any other ends with NATIVE_EXIT_BUSY and a message.
#define NATIVE_STALL_MS 300
// An ended run's entry thread is joined before the turn passes, for at most
// this long (NativeTurn.h): after exit on another thread the entry thread
// may wait for good.
#define NATIVE_JOIN_LIMIT_MS 2000
#define NATIVE_WAIT_LIMIT_MS 60000
// The most one pass of wait_for_turn counts towards NATIVE_WAIT_LIMIT_MS.
#define NATIVE_PASS_MAX_MS 1000

typedef int (*native_entry_func)(int argc, char **argv, char **envp, char **apple);

struct native_run;

struct native_program {
    char *name;           // framework name without extension
    char *path;           // framework executable
    char **environment;   // LKNativeEnvironment as KEY=VALUE, NULL-terminated
    bool started;         // has run in this app session
    bool repeatable;      // LKNativeRepeatable: may run again after a run ends
    bool abandoned;       // a run cancelled by a guest signal is still going
    bool verbose;         // LKNativeVerbose: report rebinding on stderr
    bool path_args;       // LKNativePathArguments was given
    bool fresh_data;      // LKNativeFreshData: writable data put back before each later run
    bool data_saved;
    unsigned data_count;
    struct native_data_copy {
        uint8_t *address;
        size_t size;
        void *copy;
    } data[8];
    // Images the framework's first dlopen brought in besides its own, outside
    // the system (its dependent dylibs): rebound for threads and chdir too.
    bool dependents_scanned;
    unsigned dependent_count;
    const struct mach_header_64 *dependents[32];
    intptr_t dependent_slides[32];
    char *path_options[NATIVE_PATH_ARGS_MAX + 1];
    int path_positions[NATIVE_PATH_ARGS_MAX];
    unsigned path_position_count;
    // The option grammar of LKNativePathArguments.
    char *value_options[NATIVE_GRAMMAR_MAX + 1];
    char *pattern_options[NATIVE_GRAMMAR_MAX + 1];
    char *decline_options[NATIVE_GRAMMAR_MAX + 1];
    char *decline_env[NATIVE_GRAMMAR_MAX + 1];
    unsigned operands;
    bool text_unchecked;
    bool map_output;
    // LKNativeGuestEnvironment: variables the program reads from the guest.
    char *guest_env[NATIVE_GRAMMAR_MAX + 1];
    // LKNativeGitExcludes: HOME is git_home, an app-made directory that holds
    // only .config/git/ignore, a link to the guest's global git excludes file
    // (no HOME when it could not be made), and XDG_CONFIG_HOME is unset.
    bool git_excludes;
    char *git_home;
    char *command;        // the first command name registered for it
    struct native_run *run;
};

struct native_command {
    char *name;
    struct native_program *program;
};

// A run is never freed: threads the program leaves behind may still call the
// rebound functions, which read it.
struct native_run {
    struct native_program *program;
    const struct mach_header_64 *header;
    intptr_t slide;
    native_entry_func entry;
    int argc;
    char **argv;
    char **envp;
    char *progname;
    char *apple[2];
    pthread_t thread;
    int cwd_fd;          // the guest's working directory, for the entry thread
    bool done;
    bool entry_finished;
    bool discard_output; // ended through _exit or _Exit
    bool abandoned;      // cancelled: descriptors 0-2 stay redirected until it ends
    bool released;
    bool tty[3];         // the guest's descriptors 0-2 are terminals
    int saved[3];        // the app's descriptors 0-2 while the run has them
    int null_fd;
    int status;
    unsigned long generation; // its turn (NativeTurn.h)
};

static struct native_program programs[NATIVE_OFFLOAD_MAX];
static unsigned program_count;
static struct native_command commands[NATIVE_OFFLOAD_MAX];
static unsigned command_count;

static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t run_cond = PTHREAD_COND_INITIALIZER;
// Under run_lock. Tasks are told apart by their guest task (current).
static struct native_turn turn;
static struct native_run *latest_run;
static __thread struct native_run *entry_thread_run;
// The run the calling thread belongs to: set on the entry thread and passed
// on to every thread the program creates, so that a thread left over from an
// earlier run answers for that run, not for the program's latest one (which
// its exit would otherwise end).
static __thread struct native_run *thread_run;
// Since when (now_ms) the running program waits in a read of its standard
// input, or 0.
static _Atomic long long stdin_wait_since;
// The run holding the turn was cancelled and has not ended yet: its file
// calls fail and its directory reads end (cancelled_call), so that a search
// that writes nothing, and so never finds its output gone, still stops within
// a few files. Only that run's program can be in those calls: the turn is
// not passed on before the run has ended and this has been cleared.
static atomic_bool run_cancelled;

// Whether a rebound call is made by a cancelled run; sets errno for it.
// ECANCELED, not EINTR, which Rust's standard library retries.
static bool cancelled_call(void) {
    if (!atomic_load_explicit(&run_cancelled, memory_order_relaxed))
        return false;
    errno = ECANCELED;
    return true;
}

// The clock of the turn's time limits. CLOCK_UPTIME_RAW (mach_absolute_time)
// stops while the phone sleeps; CLOCK_MONOTONIC would go on, so that a
// lease, a join limit or a stall would be over at once when the app runs
// again. No clock stops while only the app is suspended: wait_for_turn
// counts its own waiting time for that.
static long long now_ms(void) {
    return (long long) (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
}

// --- Run lookup and completion ---

// A thread of the program knows its run (thread_run). Otherwise rebound
// functions are called from the program image, so the caller's image
// identifies the run. Fall back to the most recent run for other callers.
static struct native_run *run_for_caller(const void *caller) {
    if (thread_run != NULL)
        return thread_run;
    Dl_info info = {0};
    struct native_run *run = NULL;
    bool found = caller != NULL && dladdr(caller, &info) != 0;
    pthread_mutex_lock(&run_lock);
    for (unsigned i = 0; found && run == NULL && i < program_count; i++) {
        struct native_run *candidate = programs[i].run;
        if (candidate != NULL && (const void *) candidate->header == info.dli_fbase)
            run = candidate;
    }
    if (run == NULL)
        run = latest_run;
    pthread_mutex_unlock(&run_lock);
    return run;
}

enum stream_end { STREAMS_FLUSH, STREAMS_DISCARD, STREAMS_LEAVE };
static void restore_stdio(int saved[3], enum stream_end end);

// Joins the entry thread of a run that has ended, then gives the turn to the
// next native run. The thread still executes the program's image after its
// run has ended (its return or pthread_exit, the program's thread-local
// destructors), and the next run puts the image's writable data back
// (keep_data_fresh), so the turn waits for the join, but for at most
// NATIVE_JOIN_LIMIT_MS: after exit on another thread, the entry thread may
// be waiting inside the program for good (for a thread that exit parked).
// Such a thread, and any thread the program left running, stays behind as
// it did before the join existed: if it ever wakes up, it runs on data that
// a later run may have put back, a risk this limit accepts so that a program
// that ends that way cannot keep every later run waiting. A join that ends
// after the limit gives back nothing (the generation has moved on).
static void *reap_entry_thread(void *arg) {
    struct native_run *run = arg;
    pthread_join(run->thread, NULL);
    pthread_mutex_lock(&run_lock);
    native_turn_end(&turn, run->generation);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
    NSLog(@"native program %s: the run's thread has ended", run->program->name);
    return NULL;
}

// The run has ended: the turn passes once its entry thread, which must still
// be joinable, has been joined, or after NATIVE_JOIN_LIMIT_MS. Without a
// joiner thread the entry thread is detached and the turn passes at once.
//
// Invariant: the turn is handed on (here, by native_turn_end, or by the
// limit this sets) only after the ended run's restore_stdio has put the
// app's descriptors 0-2 back and its null_fd is closed. The next run's
// redirect_stdio saves descriptors 0-2 as the app's: handed on earlier, it
// would save this run's pipe ends, and this run's restore would then put
// the app's descriptors over the next run's pipes. Every caller of this
// function, and native_program_main's native_turn_end, comes after that
// restore.
static void pass_turn_after_entry(struct native_run *run) {
    pthread_mutex_lock(&run_lock);
    native_turn_ending(&turn, run->generation, now_ms(), NATIVE_JOIN_LIMIT_MS);
    pthread_mutex_unlock(&run_lock);
    pthread_t reaper;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int err = pthread_create(&reaper, &attr, reap_entry_thread, run);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        pthread_detach(run->thread);
        pthread_mutex_lock(&run_lock);
        native_turn_end(&turn, run->generation);
        pthread_cond_broadcast(&run_cond);
        pthread_mutex_unlock(&run_lock);
    }
}

// A cancelled run has ended, on its entry thread or through exit on another
// thread: the app gets descriptors 0-2 back, and the next native program may
// start once the entry thread has gone (reap_entry_thread), within
// NATIVE_JOIN_LIMIT_MS.
static void release_abandoned(struct native_run *run) {
    atomic_store(&run_cancelled, false);
    restore_stdio(run->saved, STREAMS_DISCARD);
    if (run->null_fd >= 0)
        close(run->null_fd);
    run->null_fd = -1;
    NSLog(@"native program %s: the cancelled run has ended", run->program->name);
    pthread_mutex_lock(&run_lock);
    run->program->abandoned = false;
    pthread_mutex_unlock(&run_lock);
    pass_turn_after_entry(run);
}

static void finish_run(struct native_run *run, int status, bool from_entry) {
    bool release = false;
    pthread_mutex_lock(&run_lock);
    if (!run->done) {
        run->done = true;
        run->status = status;
    }
    if (from_entry)
        run->entry_finished = true;
    // A cancelled run is released once, by whichever thread ends it: after
    // exit on another thread its entry thread may never finish.
    release = run->abandoned && !run->released;
    run->released = run->released || release;
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
    if (release)
        release_abandoned(run);
}

// The app ends through exit(): one line in the system log with the state of
// the latest native run, so that such an end can be told from a signal or a
// kill, which leave no line. Read without run_lock, which the thread that
// called exit or a parked thread may hold.
static void log_exit(void) {
    struct native_run *run = latest_run;
    os_log(OS_LOG_DEFAULT, "native program: the app exits through exit(); latest run %{public}s: %{public}s",
            run != NULL ? run->program->name : "none",
            run == NULL ? "-" : !run->done ? (run->abandoned ? "cancelled, still going" : "running") :
            run->abandoned ? "cancelled, ended" : "ended");
}

static void park_thread(void) __attribute__((__noreturn__));
static void park_thread(void) {
    for (;;)
        pause();
}

// --- Replacements for the program's imports ---

static void native_exit_common(int status, const void *caller, bool flush) __attribute__((__noreturn__));
static void native_exit_common(int status, const void *caller, bool flush) {
    // stdio buffers are shared with the app and descriptors 0-2 are restored
    // when the run completes, so exit flushes now while they still reach the
    // guest; _exit and _Exit discard instead. Only stdout and stderr: flushing
    // every stream would wait for the lock of a stream another thread is
    // blocked reading. atexit handlers and static destructors do not run.
    struct native_run *run = run_for_caller(caller);
    if (flush) {
        fflush(stdout);
        fflush(stderr);
    } else if (run != NULL) {
        run->discard_output = true;
    }
    bool from_entry = run != NULL && entry_thread_run == run;
    if (pthread_main_np()) {
        // Ending or parking the main thread would freeze the whole app. The
        // run finishes and the main run loop keeps running, so touches and
        // timers still work, but the program's call never returns and main
        // queue work behind it never runs. Programs that use the main queue,
        // dispatch_main() or an async Swift main are unsupported.
        fprintf(stderr, "%s: exit called on the main thread; restart Termios\n",
                run != NULL ? run->progname : getprogname());
        fflush(stderr);
        NSLog(@"native program: exit(%d) called on the main thread; the app's main queue is now blocked", status);
        if (run != NULL)
            finish_run(run, status, false);
        for (;;)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0e10, false);
    }
    if (run != NULL)
        finish_run(run, status, from_entry);
    if (from_entry)
        pthread_exit(NULL);
    // pthread_exit aborts the process on dispatch worker threads, and there is
    // no public way to tell those from threads the program created, so any
    // other thread is parked instead. Parked threads, and any threads the
    // program left running, are leaked until the app exits.
    park_thread();
}

static void native_exit(int status) __attribute__((__noreturn__));
static void native_exit(int status) {
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native__exit(int status) __attribute__((__noreturn__));
static void native__exit(int status) {
    native_exit_common(status, __builtin_return_address(0), false);
}

static void native__Exit(int status) __attribute__((__noreturn__));
static void native__Exit(int status) {
    native_exit_common(status, __builtin_return_address(0), false);
}

// abort ends the run with the status a shell reports for SIGABRT, instead
// of the app. Buffered output is discarded, as with _exit.
static void native_abort(void) __attribute__((__noreturn__));
static void native_abort(void) {
    native_exit_common(128 + SIGABRT, __builtin_return_address(0), false);
}

// err(3) and friends: print as the system versions do, with the program's
// name, then end the run instead of calling the real exit.
static void native_err_print(const void *caller, const char *format, va_list args, bool with_code, int code) {
    struct native_run *run = run_for_caller(caller);
    fprintf(stderr, "%s: ", run != NULL ? run->progname : getprogname());
    if (format != NULL)
        vfprintf(stderr, format, args);
    if (with_code)
        fprintf(stderr, "%s%s", format != NULL ? ": " : "", strerror(code));
    fputc('\n', stderr);
}

static void native_verr(int status, const char *format, va_list args) __attribute__((__noreturn__));
static void native_verr(int status, const char *format, va_list args) {
    int code = errno;
    native_err_print(__builtin_return_address(0), format, args, true, code);
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native_err(int status, const char *format, ...) __attribute__((__noreturn__));
static void native_err(int status, const char *format, ...) {
    int code = errno;
    va_list args;
    va_start(args, format);
    native_err_print(__builtin_return_address(0), format, args, true, code);
    va_end(args);
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native_verrc(int status, int code, const char *format, va_list args) __attribute__((__noreturn__));
static void native_verrc(int status, int code, const char *format, va_list args) {
    native_err_print(__builtin_return_address(0), format, args, true, code);
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native_errc(int status, int code, const char *format, ...) __attribute__((__noreturn__));
static void native_errc(int status, int code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    native_err_print(__builtin_return_address(0), format, args, true, code);
    va_end(args);
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native_verrx(int status, const char *format, va_list args) __attribute__((__noreturn__));
static void native_verrx(int status, const char *format, va_list args) {
    native_err_print(__builtin_return_address(0), format, args, false, 0);
    native_exit_common(status, __builtin_return_address(0), true);
}

static void native_errx(int status, const char *format, ...) __attribute__((__noreturn__));
static void native_errx(int status, const char *format, ...) {
    va_list args;
    va_start(args, format);
    native_err_print(__builtin_return_address(0), format, args, false, 0);
    va_end(args);
    native_exit_common(status, __builtin_return_address(0), true);
}

// SIGPIPE stays ignored (the app relies on EPIPE): setting it to SIG_IGN, as
// the Rust runtime does at start, changes nothing and is allowed; any other
// disposition is refused. SIGUSR1 is used by the emulator, and SIGSEGV and
// SIGBUS belong to the app's fault handler. Other signals pass through.
static bool reserved_signal(int signo, void (*handler)(int)) {
    if (signo == SIGPIPE)
        return handler != SIG_IGN;
    return signo == SIGUSR1 || signo == SIGSEGV || signo == SIGBUS;
}

static void (*native_signal(int signo, void (*handler)(int)))(int) {
    if (reserved_signal(signo, handler)) {
        errno = EINVAL;
        return SIG_ERR;
    }
    return signal(signo, handler);
}

static int native_sigaction(int signo, const struct sigaction *action, struct sigaction *previous) {
    if (action != NULL && reserved_signal(signo,
            (action->sa_flags & SA_SIGINFO) ? SIG_DFL : action->sa_handler)) {
        errno = EINVAL;
        return -1;
    }
    return sigaction(signo, action, previous);
}

// The standard streams are the app's; closing them must not close the app's
// descriptors or leave the streams unusable for later runs.
static int native_fclose(FILE *stream) {
    if (stream == stdin || stream == stdout || stream == stderr)
        return stream == stdin ? 0 : fflush(stream);
    return fclose(stream);
}

// Descriptors 0-2 are pipes to the app's forwarders; what the program asks
// about them is answered for the guest's own descriptors, so that it colours
// and lays out output for a terminal as the guest's program would.
static int native_isatty(int fd) {
    struct native_run *run = fd >= 0 && fd < 3 ? run_for_caller(__builtin_return_address(0)) : NULL;
    if (run == NULL)
        return isatty(fd);
    if (run->tty[fd])
        return 1;
    errno = ENOTTY;
    return 0;
}

// The program's environment (run->envp): the app's, with the variables of
// LKNativeGuestEnvironment taken from the guest.
static char *native_getenv(const char *name) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    if (run == NULL || name == NULL)
        return getenv(name);
    size_t n = strlen(name);
    for (char **variable = run->envp; *variable != NULL; variable++)
        if (strncmp(*variable, name, n) == 0 && (*variable)[n] == '=')
            return *variable + n + 1;
    return NULL;
}

// Notes when the program waits for its standard input, which a command
// waiting to start may be the writer of.
static ssize_t native_read(int fd, void *buffer, size_t size) {
    if (cancelled_call())
        return -1;
    if (fd != 0)
        return read(fd, buffer, size);
    atomic_store(&stdin_wait_since, now_ms());
    ssize_t n = read(fd, buffer, size);
    int error = errno;
    atomic_store(&stdin_wait_since, 0);
    errno = error;
    return n;
}

// A file mapped once the run is cancelled could be searched to its end
// without a call that could fail, so a cancelled run maps no more files. A
// file mapped before is read to its end (see docs/NATIVE_PROGRAMS.md).
static void *native_mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset) {
    if (fd >= 0 && !(flags & MAP_ANON) && cancelled_call())
        return MAP_FAILED;
    return mmap(address, length, protection, flags, fd, offset);
}

// --- Directory walks as the guest sees them ---
//
// Links, FIFOs and devices made in the guest are small regular files on the
// host, a mounted folder's mount point is a host link, and the host may hold
// files the guest does not have. readdir answers each entry's type from the
// guest's file system and leaves out entries the guest does not have, so a
// program that trusts d_type (as Rust's walkers do) walks what the guest
// would.

struct native_dir {
    DIR *dir;
    int where; // NATIVE_DIR_*
    char guest[MAX_PATH];
};

#define NATIVE_DIRS_MAX 256
static pthread_mutex_t dirs_lock = PTHREAD_MUTEX_INITIALIZER;
static struct native_dir *dirs[NATIVE_DIRS_MAX];

static struct native_dir *native_dir_find(DIR *dir) {
    struct native_dir *found = NULL;
    pthread_mutex_lock(&dirs_lock);
    for (unsigned i = 0; i < NATIVE_DIRS_MAX && found == NULL; i++)
        if (dirs[i] != NULL && dirs[i]->dir == dir)
            found = dirs[i];
    pthread_mutex_unlock(&dirs_lock);
    return found;
}

static void native_dir_note(DIR *dir) {
    char host[PATH_MAX];
    if (fcntl(dirfd(dir), F_GETPATH, host) < 0)
        return;
    struct native_dir *info = malloc(sizeof(*info));
    if (info == NULL)
        return;
    info->dir = dir;
    info->where = native_offload_guest_dir(host, info->guest, sizeof(info->guest));
    if (info->where == NATIVE_DIR_OTHER) {
        free(info);
        return;
    }
    pthread_mutex_lock(&dirs_lock);
    unsigned i = 0;
    while (i < NATIVE_DIRS_MAX && dirs[i] != NULL)
        i++;
    if (i < NATIVE_DIRS_MAX)
        dirs[i] = info;
    pthread_mutex_unlock(&dirs_lock);
    if (i == NATIVE_DIRS_MAX) {
        NSLog(@"native program: too many open directories; one is read as the host has it");
        free(info);
    }
}

static DIR *native_opendir(const char *path) {
    if (cancelled_call())
        return NULL;
    int fd = native_contain_openat(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
    if (dir == NULL && fd >= 0)
        native_contain_close(fd);
    if (dir != NULL) {
        int error = errno;
        native_dir_note(dir);
        errno = error;
    }
    return dir;
}

static DIR *native_fdopendir(int fd) {
    if (cancelled_call())
        return NULL;
    if (fd >= 0 && !native_contain_fd_allowed(fd)) {
        errno = ENOENT;
        return NULL;
    }
    DIR *dir = fdopendir(fd);
    if (dir != NULL) {
        int error = errno;
        native_dir_note(dir);
        errno = error;
    }
    return dir;
}

static struct dirent *native_readdir(DIR *dir) {
    // A cancelled run's directories end here (errno left alone: no error).
    if (atomic_load_explicit(&run_cancelled, memory_order_relaxed))
        return NULL;
    struct native_dir *info = native_dir_find(dir);
    for (;;) {
        struct dirent *entry = readdir(dir);
        if (entry == NULL || info == NULL)
            return entry;
        // The end of the directory leaves errno alone, so the lookup must too.
        int error = errno;
        int type = native_offload_guest_entry_type(info->where, info->guest, entry->d_name, entry->d_type);
        errno = error;
        if (type < 0)
            continue;
        entry->d_type = (uint8_t) type;
        return entry;
    }
}

static int native_closedir(DIR *dir) {
    pthread_mutex_lock(&dirs_lock);
    for (unsigned i = 0; i < NATIVE_DIRS_MAX; i++) {
        if (dirs[i] != NULL && dirs[i]->dir == dir) {
            free(dirs[i]);
            dirs[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&dirs_lock);
    return closedir(dir);
}

// --- Files: only the guest's ---
//
// Every import that takes a path is answered inside the guest's root file
// system and its mounted folders (NativeContain.h); a path elsewhere is
// missing, and nothing in a folder mounted read-only changes. Imports the
// loader cannot answer that way fail instead (contained_imports below).

static bool native_path_allowed(const char *resolved) {
    char guest[MAX_PATH];
    return native_offload_guest_dir(resolved, guest, sizeof(guest)) != NATIVE_DIR_OTHER;
}

static int native_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (mode_t) va_arg(args, int);
        va_end(args);
    }
    if (cancelled_call())
        return -1;
    return native_contain_openat(AT_FDCWD, path, flags, mode);
}

static int native_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = (mode_t) va_arg(args, int);
        va_end(args);
    }
    if (cancelled_call())
        return -1;
    return native_contain_openat(dirfd, path, flags, mode);
}

static int native_stat(const char *path, struct stat *st) {
    if (cancelled_call())
        return -1;
    return native_contain_fstatat(AT_FDCWD, path, st, 0);
}

static int native_lstat(const char *path, struct stat *st) {
    if (cancelled_call())
        return -1;
    return native_contain_fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

static int native_fstatat(int dirfd, const char *path, struct stat *st, int flag) {
    if (cancelled_call())
        return -1;
    return native_contain_fstatat(dirfd, path, st, flag);
}

static char *native_realpath(const char *path, char *resolved) {
    if (cancelled_call())
        return NULL;
    return native_contain_realpath(path, resolved);
}

static ssize_t native_readlink(const char *path, char *buffer, size_t size) {
    if (cancelled_call())
        return -1;
    return native_contain_readlinkat(AT_FDCWD, path, buffer, size);
}

static ssize_t native_readlinkat(int dirfd, const char *path, char *buffer, size_t size) {
    if (cancelled_call())
        return -1;
    return native_contain_readlinkat(dirfd, path, buffer, size);
}

static int native_access(const char *path, int mode) {
    if (cancelled_call())
        return -1;
    return native_contain_faccessat(AT_FDCWD, path, mode, 0);
}

static int native_faccessat(int dirfd, const char *path, int mode, int flag) {
    if (cancelled_call())
        return -1;
    return native_contain_faccessat(dirfd, path, mode, flag);
}

static int native_unlink(const char *path) {
    if (cancelled_call())
        return -1;
    return native_contain_unlinkat(AT_FDCWD, path, 0);
}

static int native_unlinkat(int dirfd, const char *path, int flag) {
    if (cancelled_call())
        return -1;
    return native_contain_unlinkat(dirfd, path, flag);
}

// Calls that change a file through a descriptor, which one open for reading
// is enough for.
static bool native_change_refused(int fd) {
    if (!native_contain_fd_read_only(fd))
        return false;
    errno = EROFS;
    return true;
}

static int native_fchmod(int fd, mode_t mode) {
    return native_change_refused(fd) ? -1 : fchmod(fd, mode);
}

static int native_fchown(int fd, uid_t uid, gid_t gid) {
    return native_change_refused(fd) ? -1 : fchown(fd, uid, gid);
}

static int native_fchflags(int fd, unsigned flags) {
    return native_change_refused(fd) ? -1 : fchflags(fd, flags);
}

static int native_futimes(int fd, const struct timeval times[2]) {
    return native_change_refused(fd) ? -1 : futimes(fd, times);
}

static int native_futimens(int fd, const struct timespec times[2]) {
    return native_change_refused(fd) ? -1 : futimens(fd, times);
}

static int native_fsetattrlist(int fd, void *list, void *buffer, size_t size, uint32_t options) {
    return native_change_refused(fd) ? -1 : fsetattrlist(fd, list, buffer, size, options);
}

static int native_fsetxattr(int fd, const char *name, const void *value, size_t size, u_int32_t position, int options) {
    return native_change_refused(fd) ? -1 : fsetxattr(fd, name, value, size, position, options);
}

static int native_fremovexattr(int fd, const char *name, int options) {
    return native_change_refused(fd) ? -1 : fremovexattr(fd, name, options);
}

static int native_fcopyfile(int from, int to, copyfile_state_t state, copyfile_flags_t flags) {
    return native_change_refused(to) ? -1 : fcopyfile(from, to, state, flags);
}

// A socket with a path makes a file.
static int native_bind(int fd, const struct sockaddr *address, socklen_t size) {
    if (address != NULL && size >= offsetof(struct sockaddr, sa_data) && address->sa_family == AF_UNIX) {
        errno = EACCES;
        return -1;
    }
    return bind(fd, address, size);
}

// Path functions not answered inside the guest's files: they fail. Called
// with any arguments; only the return register matters.
static int native_refuse(void) {
    errno = EACCES;
    return -1;
}

static void *native_refuse_pointer(void) {
    errno = EACCES;
    return NULL;
}

// For functions that return the error.
static int native_refuse_spawn(void) {
    return EPERM;
}

static void *native_dlsym(void *handle, const char *symbol);

// Imports rebound in the program's image and its dependent dylibs. An image
// that imports one of them where no pointer slot could be rewritten does not
// run.
static const struct {
    const char *name;
    void *replacement;
} contained_imports[] = {
    {"open", (void *) native_open},
    {"open$NOCANCEL", (void *) native_open},
    {"openat", (void *) native_openat},
    {"openat$NOCANCEL", (void *) native_openat},
    {"stat", (void *) native_stat},
    {"stat64", (void *) native_stat},
    {"lstat", (void *) native_lstat},
    {"lstat64", (void *) native_lstat},
    {"fstatat", (void *) native_fstatat},
    {"fstatat64", (void *) native_fstatat},
    {"realpath", (void *) native_realpath},
    {"realpath$DARWIN_EXTSN", (void *) native_realpath},
    {"readlink", (void *) native_readlink},
    {"readlinkat", (void *) native_readlinkat},
    {"access", (void *) native_access},
    {"faccessat", (void *) native_faccessat},
    {"unlink", (void *) native_unlink},
    {"unlinkat", (void *) native_unlinkat},
    {"fchmod", (void *) native_fchmod},
    {"fchown", (void *) native_fchown},
    {"fchflags", (void *) native_fchflags},
    {"futimes", (void *) native_futimes},
    {"futimens", (void *) native_futimens},
    {"fsetattrlist", (void *) native_fsetattrlist},
    {"fsetxattr", (void *) native_fsetxattr},
    {"fremovexattr", (void *) native_fremovexattr},
    {"fcopyfile", (void *) native_fcopyfile},
    {"bind", (void *) native_bind},
    {"dlsym", (void *) native_dlsym},
    // Programs and roots: never from the app process.
    {"execv", (void *) native_refuse}, {"execve", (void *) native_refuse},
    {"execvp", (void *) native_refuse}, {"execvP", (void *) native_refuse},
    {"execl", (void *) native_refuse}, {"execle", (void *) native_refuse},
    {"execlp", (void *) native_refuse}, {"fexecve", (void *) native_refuse},
    {"posix_spawn", (void *) native_refuse_spawn}, {"posix_spawnp", (void *) native_refuse_spawn},
    {"chroot", (void *) native_refuse},
    // Path functions not answered inside the guest's files, and library
    // functions that walk or open paths inside the system library, where
    // the rebinding does not reach.
    {"fopen", (void *) native_refuse_pointer}, {"freopen", (void *) native_refuse_pointer},
    {"opendir$INODE64", (void *) native_refuse_pointer}, {"__opendir2", (void *) native_refuse_pointer},
    {"__opendir2$INODE64", (void *) native_refuse_pointer},
    {"scandir", (void *) native_refuse}, {"scandir_b", (void *) native_refuse},
    {"glob", (void *) native_refuse}, {"glob_b", (void *) native_refuse},
    {"fts_open", (void *) native_refuse_pointer}, {"fts_open_b", (void *) native_refuse_pointer},
    {"ftw", (void *) native_refuse}, {"nftw", (void *) native_refuse},
    {"mkdir", (void *) native_refuse}, {"mkdirat", (void *) native_refuse},
    {"rmdir", (void *) native_refuse}, {"rename", (void *) native_refuse},
    {"renameat", (void *) native_refuse}, {"renamex_np", (void *) native_refuse},
    {"renameatx_np", (void *) native_refuse}, {"symlink", (void *) native_refuse},
    {"symlinkat", (void *) native_refuse}, {"link", (void *) native_refuse},
    {"linkat", (void *) native_refuse}, {"truncate", (void *) native_refuse},
    {"chmod", (void *) native_refuse}, {"fchmodat", (void *) native_refuse},
    {"lchmod", (void *) native_refuse}, {"chown", (void *) native_refuse},
    {"lchown", (void *) native_refuse}, {"fchownat", (void *) native_refuse},
    {"chflags", (void *) native_refuse}, {"lchflags", (void *) native_refuse},
    {"utimes", (void *) native_refuse}, {"lutimes", (void *) native_refuse},
    {"utimensat", (void *) native_refuse}, {"utime", (void *) native_refuse},
    {"mkfifo", (void *) native_refuse}, {"mkfifoat", (void *) native_refuse},
    {"mknod", (void *) native_refuse}, {"mknodat", (void *) native_refuse},
    {"statfs", (void *) native_refuse}, {"statfs64", (void *) native_refuse},
    {"statvfs", (void *) native_refuse}, {"pathconf", (void *) native_refuse},
    {"getattrlist", (void *) native_refuse}, {"getattrlistat", (void *) native_refuse},
    {"setattrlist", (void *) native_refuse}, {"setattrlistat", (void *) native_refuse},
    {"getxattr", (void *) native_refuse}, {"setxattr", (void *) native_refuse},
    {"listxattr", (void *) native_refuse}, {"removexattr", (void *) native_refuse},
    {"clonefile", (void *) native_refuse}, {"clonefileat", (void *) native_refuse},
    {"copyfile", (void *) native_refuse}, {"searchfs", (void *) native_refuse},
    {"exchangedata", (void *) native_refuse}, {"undelete", (void *) native_refuse},
    {"revoke", (void *) native_refuse}, {"mount", (void *) native_refuse},
    {"unmount", (void *) native_refuse}, {"mkstemp", (void *) native_refuse},
    {"mkstemps", (void *) native_refuse}, {"mkostemp", (void *) native_refuse},
    {"mkostemps", (void *) native_refuse}, {"mkdtemp", (void *) native_refuse_pointer},
    {"mktemp", (void *) native_refuse_pointer}, {"tmpfile", (void *) native_refuse_pointer},
    {"tempnam", (void *) native_refuse_pointer}, {"tmpnam", (void *) native_refuse_pointer},
    {"creat", (void *) native_refuse}, {"creat$NOCANCEL", (void *) native_refuse},
    {"openx_np", (void *) native_refuse}, {"open_dprotected_np", (void *) native_refuse},
    {"openat_dprotected_np", (void *) native_refuse}, {"guarded_open_np", (void *) native_refuse},
    {"guarded_open_dprotected_np", (void *) native_refuse},
    {"remove", (void *) native_refuse}, {"removefile", (void *) native_refuse},
    {"removefileat", (void *) native_refuse}, {"fclonefileat", (void *) native_refuse},
    {"mkdirx_np", (void *) native_refuse}, {"mkfifox_np", (void *) native_refuse},
    {"mkpath_np", (void *) native_refuse_spawn}, {"mkpathat_np", (void *) native_refuse_spawn},
    {"mkdtempat_np", (void *) native_refuse_pointer}, {"mkstempsat_np", (void *) native_refuse},
    {"mkostempsat_np", (void *) native_refuse}, {"mkstemp_dprotected_np", (void *) native_refuse},
    {"chmodx_np", (void *) native_refuse}, {"fchmodx_np", (void *) native_refuse},
    {"acl_set_file", (void *) native_refuse}, {"acl_set_link_np", (void *) native_refuse},
    {"acl_set_fd", (void *) native_refuse}, {"acl_set_fd_np", (void *) native_refuse},
};
#define CONTAINED_IMPORT_COUNT (sizeof(contained_imports) / sizeof(contained_imports[0]))

// A function looked up by name is answered like an import of that name.
static void *native_dlsym(void *handle, const char *symbol) {
    for (size_t i = 0; symbol != NULL && i < CONTAINED_IMPORT_COUNT; i++) {
        if (strcmp(symbol, contained_imports[i].name) == 0)
            return contained_imports[i].replacement;
    }
    return dlsym(handle, symbol);
}

// Rebinds the contained imports in one image. Returns false (with the name
// in *missed) when the image imports one whose slots were not all reached.
static bool rebind_contained(const struct mach_header_64 *header, intptr_t slide, const char **missed) {
    struct native_rebinding rebindings[CONTAINED_IMPORT_COUNT];
    for (size_t i = 0; i < CONTAINED_IMPORT_COUNT; i++)
        rebindings[i] = (struct native_rebinding) {contained_imports[i].name, contained_imports[i].replacement, NULL, 0, 0};
    int result = native_rebind_image(header, slide, rebindings, CONTAINED_IMPORT_COUNT);
    for (size_t i = 0; i < CONTAINED_IMPORT_COUNT; i++) {
        if (rebindings[i].imported != 0 && rebindings[i].matched == 0) {
            *missed = rebindings[i].name;
            return false;
        }
    }
    if (result != 0) {
        *missed = "(the symbol tables)";
        return false;
    }
    return true;
}

static struct mach_header_64 *native_NSGetMachExecuteHeader(void) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return (struct mach_header_64 *) (run != NULL ? run->header : &_mh_execute_header);
}

static int native_NSGetExecutablePath(char *buf, uint32_t *bufsize) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    if (run == NULL)
        return _NSGetExecutablePath(buf, bufsize);
    size_t length = strlen(run->program->path) + 1;
    if (*bufsize < length) {
        *bufsize = (uint32_t) length;
        return -1;
    }
    memcpy(buf, run->program->path, length);
    return 0;
}

static int *native_NSGetArgc(void) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return run != NULL ? &run->argc : _NSGetArgc();
}

static char ***native_NSGetArgv(void) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return run != NULL ? &run->argv : _NSGetArgv();
}

static char ***native_NSGetEnviron(void) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return run != NULL ? &run->envp : _NSGetEnviron();
}

static char **native_NSGetProgname(void) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return run != NULL ? &run->progname : _NSGetProgname();
}

static const struct mach_header_64 *program_header(const struct mach_header_64 *header,
        const void *caller) {
    if (header != &_mh_execute_header)
        return header;
    struct native_run *run = run_for_caller(caller);
    return run != NULL ? run->header : header;
}

static uint8_t *native_getsectiondata(const struct mach_header_64 *header,
        const char *segname, const char *sectname, unsigned long *size) {
    return getsectiondata(program_header(header, __builtin_return_address(0)),
            segname, sectname, size);
}

static uint8_t *native_getsegmentdata(const struct mach_header_64 *header,
        const char *segname, unsigned long *size) {
    return getsegmentdata(program_header(header, __builtin_return_address(0)),
            segname, size);
}

static const struct segment_command_64 *find_segment(const struct mach_header_64 *header,
        const char *segname) {
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *) command;
            if (strncmp(segment->segname, segname, sizeof(segment->segname)) == 0)
                return segment;
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    return NULL;
}

static const struct section_64 *find_section(const struct mach_header_64 *header,
        const char *segname, const char *sectname) {
    const struct segment_command_64 *segment = find_segment(header, segname);
    if (segment == NULL)
        return NULL;
    const struct section_64 *sections = (const struct section_64 *) (segment + 1);
    for (uint32_t i = 0; i < segment->nsects; i++) {
        if (strncmp(sections[i].sectname, sectname, sizeof(sections[i].sectname)) == 0)
            return &sections[i];
    }
    return NULL;
}

static const struct segment_command_64 *native_getsegbyname(const char *segname) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return find_segment(run != NULL ? run->header : &_mh_execute_header, segname);
}

static const struct section_64 *native_getsectbyname(const char *segname, const char *sectname) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    return find_section(run != NULL ? run->header : &_mh_execute_header, segname, sectname);
}

// Like the system getsectdata, this returns the section's unslid address.
static char *native_getsectdata(const char *segname, const char *sectname, unsigned long *size) {
    struct native_run *run = run_for_caller(__builtin_return_address(0));
    const struct section_64 *section = find_section(
            run != NULL ? run->header : &_mh_execute_header, segname, sectname);
    if (section == NULL)
        return NULL;
    *size = (unsigned long) section->size;
    return (char *) (uintptr_t) section->addr;
}

static const struct mach_header *native_dyld_get_image_header(uint32_t index) {
    struct native_run *run = index == 0 ? run_for_caller(__builtin_return_address(0)) : NULL;
    return run != NULL ? (const struct mach_header *) run->header : _dyld_get_image_header(index);
}

static const char *native_dyld_get_image_name(uint32_t index) {
    struct native_run *run = index == 0 ? run_for_caller(__builtin_return_address(0)) : NULL;
    return run != NULL ? run->program->path : _dyld_get_image_name(index);
}

static intptr_t native_dyld_get_image_vmaddr_slide(uint32_t index) {
    struct native_run *run = index == 0 ? run_for_caller(__builtin_return_address(0)) : NULL;
    return run != NULL ? run->slide : _dyld_get_image_vmaddr_slide(index);
}

// --- Loading and running ---

#ifndef SG_READ_ONLY
#define SG_READ_ONLY 0x10
#endif

// LKNativeFreshData: the image's writable segments as they are after loading
// (fixups applied, static initialisers run), saved before the first run and
// copied back before each later run, so that the program's static variables
// start as they did the first time. Segments made read-only after fixups
// (__DATA_CONST) are left alone; imports are rebound after this. Memory the
// earlier runs allocated and kept in those variables is leaked. Returns false
// when the segments cannot be saved.
static bool keep_data_fresh(struct native_program *program, const struct mach_header_64 *header, intptr_t slide) {
    if (program->data_saved) {
        for (unsigned i = 0; i < program->data_count; i++)
            memcpy(program->data[i].address, program->data[i].copy, program->data[i].size);
        return true;
    }
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *) command;
            if ((segment->initprot & VM_PROT_WRITE) && !(segment->flags & SG_READ_ONLY) &&
                    strncmp(segment->segname, "__DATA_CONST", sizeof(segment->segname)) != 0 &&
                    segment->vmsize > 0) {
                void *copy = program->data_count < 8 ? malloc((size_t) segment->vmsize) : NULL;
                if (copy == NULL) {
                    for (unsigned j = 0; j < program->data_count; j++)
                        free(program->data[j].copy);
                    program->data_count = 0;
                    return false;
                }
                uint8_t *address = (uint8_t *) (uintptr_t) (slide + (intptr_t) segment->vmaddr);
                memcpy(copy, address, (size_t) segment->vmsize);
                program->data[program->data_count++] = (struct native_data_copy) {
                    address, (size_t) segment->vmsize, copy,
                };
            }
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    program->data_saved = true;
    return true;
}

static bool find_image(const char *path, const struct mach_header_64 **header, intptr_t *slide) {
    char wanted[PATH_MAX];
    if (realpath(path, wanted) == NULL)
        return false;
    const char *wanted_base = strrchr(wanted, '/');
    wanted_base = wanted_base != NULL ? wanted_base + 1 : wanted;
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; i++) {
        const char *name = _dyld_get_image_name(i);
        if (name == NULL)
            continue;
        const char *base = strrchr(name, '/');
        if (strcmp(base != NULL ? base + 1 : name, wanted_base) != 0)
            continue;
        char resolved[PATH_MAX];
        if (strcmp(realpath(name, resolved) != NULL ? resolved : name, wanted) != 0)
            continue;
        *header = (const struct mach_header_64 *) _dyld_get_image_header(i);
        *slide = _dyld_get_image_vmaddr_slide(i);
        return *header != NULL && (*header)->magic == MH_MAGIC_64;
    }
    return false;
}

static native_entry_func find_entry(void *handle, const struct mach_header_64 *header) {
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_MAIN) {
            const struct entry_point_command *main_command = (const struct entry_point_command *) command;
            return (native_entry_func) ((uintptr_t) header + (uintptr_t) main_command->entryoff);
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    return (native_entry_func) dlsym(handle, "main");
}

// --- Working directories of the program's threads ---
//
// The kernel does not give a new thread the per-thread working directory of
// the thread that creates it, so threads the program creates with
// pthread_create start in the directory of the thread that created them, as
// the program expects; chdir and fchdir move only the calling thread. Threads
// made for the program by system libraries (dispatch queues) work in the
// app's directory.

int pthread_chdir_np(const char *path);
int pthread_fchdir_np(int fd);

// Set on threads that run the program (the entry thread and threads made by
// the rebound pthread_create). Only those may change their directory: a
// dispatch worker would keep it when the pool reuses it for the app.
static __thread bool native_thread;

struct native_thread_start {
    void *(*routine)(void *);
    void *arg;
    int cwd;
    struct native_run *run; // the creator's
};

static void *native_thread_trampoline(void *pointer) {
    struct native_thread_start start = *(struct native_thread_start *) pointer;
    free(pointer);
    int saved;
    bool entered = thread_cwd_enter(start.cwd, &saved) == 0;
    close(start.cwd);
    if (!entered) {
        // Anywhere else, the program's names would resolve in the app's
        // directory: the thread does nothing.
        NSLog(@"native program: a new thread could not enter its working directory");
        return NULL;
    }
    native_thread = true;
    thread_run = start.run;
    return start.routine(start.arg);
}

static int native_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
        void *(*routine)(void *), void *arg) {
    struct native_thread_start *start = malloc(sizeof(*start));
    if (start == NULL)
        return EAGAIN;
    *start = (struct native_thread_start) {routine, arg, open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC),
            run_for_caller(__builtin_return_address(0))};
    if (start->cwd < 0) {
        free(start);
        return EAGAIN;
    }
    int err = pthread_create(thread, attr, native_thread_trampoline, start);
    if (err != 0) {
        close(start->cwd);
        free(start);
    }
    return err;
}

static int native_chdir(const char *path) {
    if (!native_thread) {
        errno = EACCES;
        return -1;
    }
    int fd = native_contain_openat(AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int result = pthread_fchdir_np(fd);
    native_contain_close(fd);
    return result;
}

static int native_fchdir(int fd) {
    if (fd < 0) { // -1 would mean "back to the app's directory"
        errno = EBADF;
        return -1;
    }
    if (!native_thread) {
        errno = EACCES;
        return -1;
    }
    if (!native_contain_fd_allowed(fd)) {
        errno = ENOENT;
        return -1;
    }
    return pthread_fchdir_np(fd);
}

static char **copy_strings(char *const *strings, size_t count) {
    char **copy = calloc(count + 1, sizeof(char *));
    if (copy == NULL)
        return NULL;
    for (size_t i = 0; i < count; i++) {
        copy[i] = strdup(strings[i]);
        if (copy[i] == NULL)
            return NULL; // leaked with the run on this unlikely path
    }
    return copy;
}

static void *entry_thread(void *arg) {
    struct native_run *run = arg;
    entry_thread_run = run;
    thread_run = run;
    pthread_setname_np(run->program->name);
    // The program resolves relative names in the guest's working directory,
    // as this thread's own; the app's stays where it is.
    int saved;
    bool entered = thread_cwd_enter(run->cwd_fd, &saved) == 0;
    int error = errno;
    native_thread = entered;
    close(run->cwd_fd);
    run->cwd_fd = -1;
    if (!entered) {
        fprintf(stderr, "%s: cannot enter the working directory: %s\n", run->progname, strerror(error));
        fflush(stderr);
        finish_run(run, NATIVE_EXIT_CANNOT_RUN, true);
        return NULL;
    }
    int status = run->entry(run->argc, run->argv, run->envp, run->apple);
    fflush(stdout);
    fflush(stderr);
    finish_run(run, status, true);
    return NULL;
}

// Runs a stdio operation only if the stream's lock is free, so that a thread
// left behind by an earlier run, blocked inside the stream, cannot hang us.
static void stream_operation(FILE *stream, int (*operation)(FILE *)) {
    if (ftrylockfile(stream) != 0)
        return;
    operation(stream);
    funlockfile(stream);
}

static int clear_stream(FILE *stream) {
    clearerr(stream);
    return 0;
}

// --- The app's NSLog while a program has descriptors 0-2 ---
//
// NSLog also writes to stderr when it is a pipe, which during a run is the
// guest's. While a run holds the descriptors, NSLog goes to the system log and
// to the app's own stderr instead, so no line of it, nor of a multi-line
// message, reaches the program's output. Lines of other writers to stderr
// still do (docs/NATIVE_PROGRAMS.md).
//
// The hook goes in once, at startup, and stays; between runs it logs as NSLog
// does. Foundation's log function is not swapped while other threads may be
// inside NSLog: swapped back on the thread of a cancelled run while its guest
// thread was in NSLog, the app ended with a fault right after.

typedef void (*native_log_function)(const char *string, unsigned length, BOOL banner);
static native_log_function previous_log_function;
// While a run holds descriptors 0-2: diverted, and app_stderr is the run's
// copy of the app's stderr (-1 when the app had none).
static bool diverted;
static int app_stderr = -1;
// Held while a line is written, and while app_stderr changes: a line goes
// whole to the app's stderr, never to a closed descriptor, to whatever file
// took its number, or to the guest's pipe.
static pthread_mutex_t app_stderr_lock = PTHREAD_MUTEX_INITIALIZER;

static void native_log(const char *string, unsigned length, BOOL banner) {
    pthread_mutex_lock(&app_stderr_lock);
    int fd = diverted ? app_stderr : STDERR_FILENO;
    if (!diverted && previous_log_function != NULL) {
        previous_log_function(string, length, banner);
        pthread_mutex_unlock(&app_stderr_lock);
        return;
    }
    os_log(OS_LOG_DEFAULT, "%{public}.*s", (int) length, string);
    // Between runs, the app's stderr with NSLog's banner; during a run, the
    // app's own stderr (often /dev/null) without it, never the guest's pipe.
    char prefix[128] = "";
    if (!diverted) {
        struct timeval now;
        struct tm local;
        uint64_t thread = 0;
        gettimeofday(&now, NULL);
        localtime_r(&now.tv_sec, &local);
        pthread_threadid_np(NULL, &thread);
        snprintf(prefix, sizeof(prefix), "%04d-%02d-%02d %02d:%02d:%02d.%03d %s[%d:%llu] ",
                local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min,
                local.tm_sec, (int) (now.tv_usec / 1000), getprogname(), (int) getpid(),
                (unsigned long long) thread);
    }
    if (fd >= 0) {
        struct iovec lines[3] = {{prefix, strlen(prefix)}, {(void *) string, length}, {(void *) "\n", 1}};
        ssize_t ignored = writev(fd, lines, length > 0 && string[length - 1] == '\n' ? 2 : 3);
        (void) ignored;
    }
    pthread_mutex_unlock(&app_stderr_lock);
}

// At startup, before guest threads log.
static void install_app_log(void) {
    native_log_function (*get)(void) = (native_log_function (*)(void)) dlsym(RTLD_DEFAULT,
            "_NSLogCStringFunction");
    void (*set)(native_log_function) = (void (*)(native_log_function)) dlsym(RTLD_DEFAULT,
            "_NSSetLogCStringFunction");
    if (get == NULL || set == NULL)
        return;
    previous_log_function = get();
    set(native_log);
}

// Called with the run's saved descriptors in place (redirect_stdio), before
// descriptor 2 becomes the guest's.
static void divert_app_log(int saved_stderr) {
    pthread_mutex_lock(&app_stderr_lock);
    diverted = true;
    app_stderr = saved_stderr;
    pthread_mutex_unlock(&app_stderr_lock);
}

// After descriptor 2 is the app's again, before the saved copy closes.
static void restore_app_log(void) {
    pthread_mutex_lock(&app_stderr_lock);
    diverted = false;
    app_stderr = -1;
    pthread_mutex_unlock(&app_stderr_lock);
}

// Descriptors 0, 1 and 2 are process-wide: while a program runs, anything else
// in the app that writes to stdout or stderr goes to the guest as well.
static bool redirect_stdio(const int fds[3], int saved[3]) {
    stream_operation(stdout, fflush);
    stream_operation(stderr, fflush);
    for (int i = 0; i < 3; i++) {
        // A closed descriptor (EBADF) is restored as closed; any other failure
        // stops here, before a descriptor is replaced.
        saved[i] = fcntl(i, F_DUPFD_CLOEXEC, 3);
        if (saved[i] < 0 && errno != EBADF) {
            int error = errno;
            for (int j = 0; j < i; j++) {
                if (saved[j] >= 0)
                    close(saved[j]);
                saved[j] = -2;
            }
            saved[i] = -2;
            for (int j = i + 1; j < 3; j++)
                saved[j] = -2;
            errno = error;
            return false;
        }
    }
    divert_app_log(saved[2]);
    for (int i = 0; i < 3; i++) {
        if (dup2(fds[i], i) < 0)
            return false;
    }
    // Earlier runs may have left buffered input, end-of-file or error state.
    stream_operation(stdin, fpurge);
    stream_operation(stdin, clear_stream);
    stream_operation(stdout, clear_stream);
    stream_operation(stderr, clear_stream);
    return true;
}

// saved[i] == -2 means nothing was replaced; -1 means it was closed before.
static void restore_stdio(int saved[3], enum stream_end end) {
    if (end != STREAMS_LEAVE) {
        stream_operation(stdout, end == STREAMS_DISCARD ? fpurge : fflush);
        stream_operation(stderr, end == STREAMS_DISCARD ? fpurge : fflush);
    }
    for (int i = 0; i < 3; i++) {
        if (saved[i] == -2)
            continue;
        if (saved[i] >= 0) {
            dup2(saved[i], i);
            if (i == 2)
                restore_app_log(); // before the saved descriptor closes
            close(saved[i]);
        } else {
            close(i);
        }
        saved[i] = -1;
    }
    restore_app_log();
}

// environment: the program's (NULL-terminated, taken over by the run).
static int run_program(struct native_program *program, const char *command,
        int argc, char **argv, char **environment, int stdin_fd, int stdout_fd, int stderr_fd,
        bool *still_running) {
    uint32_t images_before = _dyld_image_count();
    void *handle = dlopen(program->path, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL) {
        const char *error = dlerror();
        dprintf(stderr_fd, "%s: %s\n", command, error != NULL ? error : "cannot load native program");
        return NATIVE_EXIT_CANNOT_RUN;
    }
    // The image is never closed, since leaked threads may still execute it.
    struct native_run *run = calloc(1, sizeof(*run));
    if (run == NULL) {
        dprintf(stderr_fd, "%s: out of memory\n", command);
        return NATIVE_EXIT_CANNOT_RUN;
    }
    run->program = program;
    run->null_fd = -1;
    pthread_mutex_lock(&run_lock);
    run->generation = turn.generation; // this task holds the turn
    pthread_mutex_unlock(&run_lock);
    for (int i = 0; i < 3; i++)
        run->tty[i] = native_offload_handler_isatty(i);
    if (!find_image(program->path, &run->header, &run->slide)) {
        dprintf(stderr_fd, "%s: cannot find the loaded image of %s\n", command, program->path);
        return NATIVE_EXIT_CANNOT_RUN;
    }
    if (program->fresh_data && !keep_data_fresh(program, run->header, run->slide)) {
        NSLog(@"native program %s: cannot save its writable data; later runs keep their state", program->name);
        program->fresh_data = false;
    }
    // Dependent dylibs loaded with the framework (not system libraries, not
    // the program's own image), remembered at the first load: they create
    // threads and change directory on the program's behalf.
    if (!program->dependents_scanned) {
        program->dependents_scanned = true;
        uint32_t images_after = _dyld_image_count();
        for (uint32_t i = images_before; i < images_after && program->dependent_count < 32; i++) {
            const char *name = _dyld_get_image_name(i);
            const struct mach_header_64 *header = (const struct mach_header_64 *) _dyld_get_image_header(i);
            if (name == NULL || header == NULL || header == run->header ||
                    strncmp(name, "/usr/lib/", 9) == 0 || strncmp(name, "/System/", 8) == 0)
                continue;
            program->dependent_slides[program->dependent_count] = _dyld_get_image_vmaddr_slide(i);
            program->dependents[program->dependent_count++] = header;
        }
    }
    run->entry = find_entry(handle, run->header);
    if (run->entry == NULL) {
        dprintf(stderr_fd, "%s: %s has neither LC_MAIN nor an exported main\n", command, program->name);
        return NATIVE_EXIT_CANNOT_RUN;
    }

    run->argc = argc;
    run->argv = copy_strings(argv, (size_t) argc);
    run->envp = environment;
    const char *base = strrchr(argv[0], '/');
    run->progname = strdup(base != NULL ? base + 1 : argv[0]);
    if (asprintf(&run->apple[0], "executable_path=%s", program->path) < 0)
        run->apple[0] = NULL;
    if (run->argv == NULL || run->envp == NULL || run->progname == NULL || run->apple[0] == NULL) {
        dprintf(stderr_fd, "%s: out of memory\n", command);
        return NATIVE_EXIT_CANNOT_RUN;
    }

    pthread_mutex_lock(&run_lock);
    program->run = run;
    latest_run = run;
    pthread_mutex_unlock(&run_lock);

    struct native_rebinding rebindings[] = {
        {"exit", (void *) native_exit, NULL, 0},
        {"_exit", (void *) native__exit, NULL, 0},
        {"_Exit", (void *) native__Exit, NULL, 0},
        {"fclose", (void *) native_fclose, NULL, 0},
        {"signal", (void *) native_signal, NULL, 0},
        {"sigaction", (void *) native_sigaction, NULL, 0},
        {"err", (void *) native_err, NULL, 0},
        {"verr", (void *) native_verr, NULL, 0},
        {"errc", (void *) native_errc, NULL, 0},
        {"verrc", (void *) native_verrc, NULL, 0},
        {"errx", (void *) native_errx, NULL, 0},
        {"verrx", (void *) native_verrx, NULL, 0},
        {"abort", (void *) native_abort, NULL, 0},
        {"_NSGetMachExecuteHeader", (void *) native_NSGetMachExecuteHeader, NULL, 0},
        {"_NSGetExecutablePath", (void *) native_NSGetExecutablePath, NULL, 0},
        {"_NSGetArgc", (void *) native_NSGetArgc, NULL, 0},
        {"_NSGetArgv", (void *) native_NSGetArgv, NULL, 0},
        {"_NSGetEnviron", (void *) native_NSGetEnviron, NULL, 0},
        {"_NSGetProgname", (void *) native_NSGetProgname, NULL, 0},
        {"getsectiondata", (void *) native_getsectiondata, NULL, 0},
        {"getsegmentdata", (void *) native_getsegmentdata, NULL, 0},
        {"getsectbyname", (void *) native_getsectbyname, NULL, 0},
        {"getsegbyname", (void *) native_getsegbyname, NULL, 0},
        {"getsectdata", (void *) native_getsectdata, NULL, 0},
        {"_dyld_get_image_header", (void *) native_dyld_get_image_header, NULL, 0},
        {"_dyld_get_image_name", (void *) native_dyld_get_image_name, NULL, 0},
        {"_dyld_get_image_vmaddr_slide", (void *) native_dyld_get_image_vmaddr_slide, NULL, 0},
        {"pthread_create", (void *) native_pthread_create, NULL, 0},
        {"chdir", (void *) native_chdir, NULL, 0},
        {"fchdir", (void *) native_fchdir, NULL, 0},
        {"isatty", (void *) native_isatty, NULL, 0},
        {"getenv", (void *) native_getenv, NULL, 0},
        {"read", (void *) native_read, NULL, 0},
        {"mmap", (void *) native_mmap, NULL, 0},
        {"opendir", (void *) native_opendir, NULL, 0},
        {"fdopendir", (void *) native_fdopendir, NULL, 0},
        {"readdir", (void *) native_readdir, NULL, 0},
        {"closedir", (void *) native_closedir, NULL, 0},
    };
    size_t rebinding_count = sizeof(rebindings) / sizeof(rebindings[0]);
    int rebind_result = native_rebind_image(run->header, run->slide, rebindings, rebinding_count);
    NSMutableString *summary = [NSMutableString string];
    for (size_t i = 0; i < rebinding_count; i++)
        [summary appendFormat:@" %s=%u", rebindings[i].name, rebindings[i].matched];
    NSLog(@"native program %s: rebind %s:%@", program->name, rebind_result == 0 ? "ok" : "failed", summary);
    if (program->verbose) {
        dprintf(stderr_fd, "%s: rebind %s; slots/imports:", command, rebind_result == 0 ? "ok" : "failed");
        for (size_t i = 0; i < rebinding_count; i++) {
            if (rebindings[i].matched != 0 || rebindings[i].imported != 0)
                dprintf(stderr_fd, " %s=%u/%u", rebindings[i].name, rebindings[i].matched, rebindings[i].imported);
        }
        dprintf(stderr_fd, "\n");
    }
    if (rebind_result != 0) {
        dprintf(stderr_fd, "%s: cannot rebind the imports of %s\n", command, program->name);
        return NATIVE_EXIT_CANNOT_RUN;
    }
    // The dependent dylibs: their threads start in their creator's
    // directory, their chdir moves one thread, their exit ends the run.
    for (unsigned d = 0; d < program->dependent_count; d++) {
        struct native_rebinding dependent[] = {
            {"pthread_create", (void *) native_pthread_create, NULL, 0, 0},
            {"chdir", (void *) native_chdir, NULL, 0, 0},
            {"fchdir", (void *) native_fchdir, NULL, 0, 0},
            {"exit", (void *) native_exit, NULL, 0, 0},
            {"_exit", (void *) native__exit, NULL, 0, 0},
            {"_Exit", (void *) native__Exit, NULL, 0, 0},
        };
        if (native_rebind_image(program->dependents[d], program->dependent_slides[d], dependent,
                sizeof(dependent) / sizeof(dependent[0])) != 0)
            NSLog(@"native program %s: cannot rebind a dependent library", program->name);
    }
    // An exit function the image imports but that was not rewritten would end
    // the whole app; refuse to run rather than risk it.
    for (size_t i = 0; i < 3; i++) {
        if (rebindings[i].imported != 0 && rebindings[i].matched == 0) {
            dprintf(stderr_fd, "%s: cannot intercept %s in %s\n", command, rebindings[i].name, program->name);
            return NATIVE_EXIT_CANNOT_RUN;
        }
    }
    // Likewise a path function that would reach files outside the guest's.
    const char *missed = NULL;
    bool contained = rebind_contained(run->header, run->slide, &missed);
    for (unsigned d = 0; contained && d < program->dependent_count; d++)
        contained = rebind_contained(program->dependents[d], program->dependent_slides[d], &missed);
    if (!contained) {
        dprintf(stderr_fd, "%s: cannot intercept %s in %s\n", command, missed, program->name);
        return NATIVE_EXIT_CANNOT_RUN;
    }

    int null_fd = -1;
    int fds[3] = {stdin_fd, stdout_fd, stderr_fd};
    for (int i = 0; i < 3; i++) {
        if (fds[i] >= 0)
            continue;
        if (null_fd < 0)
            null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        fds[i] = null_fd;
    }
    int *saved = run->saved;
    if (!redirect_stdio(fds, saved)) {
        int error = errno;
        restore_stdio(saved, STREAMS_FLUSH);
        if (null_fd >= 0)
            close(null_fd);
        dprintf(stderr_fd, "%s: cannot redirect standard descriptors: %s\n", command, strerror(error));
        return NATIVE_EXIT_CANNOT_RUN;
    }

    // This thread works in the guest's working directory for the run (the
    // offload set it as the thread's own); the entry thread takes it over
    // and closes the descriptor.
    run->cwd_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (run->cwd_fd < 0) {
        int error = errno;
        restore_stdio(saved, STREAMS_FLUSH);
        if (null_fd >= 0)
            close(null_fd);
        dprintf(stderr_fd, "%s: cannot open the working directory: %s\n", command, strerror(error));
        return NATIVE_EXIT_CANNOT_RUN;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, NATIVE_ENTRY_STACK_SIZE);
    int err = pthread_create(&run->thread, &attr, entry_thread, run);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        close(run->cwd_fd);
        run->cwd_fd = -1;
        restore_stdio(saved, STREAMS_FLUSH);
        if (null_fd >= 0)
            close(null_fd);
        dprintf(stderr_fd, "%s: cannot start thread: %s\n", command, strerror(err));
        return NATIVE_EXIT_CANNOT_RUN;
    }
    // The program is now running; most runtimes cannot be started a second
    // time, so only programs marked repeatable run again. Later runs reuse the
    // loaded image and its static state. Failures before this point leave the
    // program runnable.
    pthread_mutex_lock(&run_lock);
    program->started = true;
    pthread_mutex_unlock(&run_lock);

    // The guest task waits here until main returns or the program calls exit.
    // Ctrl-C, SIGTERM, SIGHUP, SIGQUIT or SIGKILL sent to the guest task
    // cancels the run instead: the command returns at once, and the
    // program's threads, which cannot be stopped safely, find their output
    // gone (a pipe with no reader) and their input at its end, so a program
    // that ends on a failed write stops at its next one. Until it has ended
    // the app's descriptors 0-2 stay redirected, and the next native program
    // waits until its entry thread has been joined (release_abandoned), or,
    // when the run has not ended within NATIVE_STALL_MS, runs the guest's own
    // program instead if it can (wait_for_turn).
    struct native_cancel cancel;
    bool cancellable = native_cancel_begin(current, &cancel);
    int signo = 0;
    pthread_mutex_lock(&run_lock);
    while (!run->done) {
        if (cancellable && (signo = native_cancel_signal(&cancel)) != 0)
            break;
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += NATIVE_CANCEL_POLL_NS;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&run_cond, &run_lock, &deadline);
    }
    bool abandoned = !run->done;
    if (abandoned) {
        // Under the lock, so that the run cannot end and give the
        // descriptors back before they point at the dead ends.
        run->abandoned = true;
        program->abandoned = true;
        native_turn_abandon(&turn, run->generation, now_ms());
        atomic_store(&run_cancelled, true);
        run->null_fd = null_fd;
        int dead[2];
        int input = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (pipe(dead) == 0) {
            close(dead[0]);
            dup2(dead[1], 1);
            dup2(dead[1], 2);
            close(dead[1]);
        }
        if (input >= 0) {
            dup2(input, 0);
            close(input);
        }
    }
    // From here an abandoned run, its descriptors included, is the entry
    // thread's (release_abandoned): this thread reads nothing of it.
    int status = run->status;
    bool discard = run->discard_output;
    pthread_mutex_unlock(&run_lock);
    if (cancellable)
        signo = native_cancel_finish(current, &cancel);
    // An entry thread that has finished is past the program's code but its
    // exit (its thread-local destructors may still block). A run ended by
    // exit on another thread leaves its entry thread in the image, maybe for
    // good. Either way the turn waits for the join within a limit
    // (pass_turn_after_entry), and the guest task, which a signal cannot get
    // out of pthread_join, does not join. An abandoned run's thread stays
    // joinable, and release_abandoned passes the turn on when it ends. Other
    // threads of the program stay behind, as they always did.
    if (abandoned) {
        *still_running = true;
        NSLog(@"native program %s: run cancelled by signal %d; it ends at its next write", program->name, signo);
        return 128 + (signo != 0 ? signo : SIGINT_);
    }
    restore_stdio(saved, discard ? STREAMS_DISCARD : STREAMS_FLUSH);
    if (null_fd >= 0)
        close(null_fd);
    // Only now may the turn pass (see pass_turn_after_entry).
    pass_turn_after_entry(run);
    *still_running = true;
    return status & 0xff;
}

static struct native_program *find_command(const char *name) {
    for (unsigned i = 0; i < command_count; i++) {
        if (strcmp(commands[i].name, name) == 0)
            return commands[i].program;
    }
    return NULL;
}

// Whether the guest has its own program of the command's name, which the
// placeholder runs when the app does not run the command.
static bool guest_has_own(const struct native_program *program) {
    static const char *const dirs[] = {"/usr/bin/", "/bin/"};
    for (unsigned i = 0; i < 2 && program->command != NULL; i++) {
        char path[MAX_PATH];
        struct statbuf stat;
        snprintf(path, sizeof(path), "%s%s", dirs[i], program->command);
        if (generic_statat(AT_PWD, path, &stat, true) == 0 && (stat.mode & S_IFMT) == S_IFREG && (stat.mode & 0111))
            return true;
    }
    return false;
}

// Waits, with run_lock held, until the turn is free for this task (no run,
// and no other command's reservation in force). Returns 0, or the guest
// signal that cancelled the wait, or -1 when waiting looks like a deadlock
// or has lasted too long (see NATIVE_STALL_MS). The predicate is checked
// again after every wake-up; nothing is handed to a waiter, so one that
// gives up takes nothing with it. fallback: the caller can still run the
// guest's own program, so a cancelled run is waited for only NATIVE_STALL_MS.
static int wait_for_turn(bool fallback) {
    struct native_cancel cancel;
    bool cancellable = native_cancel_begin(current, &cancel);
    long long last = now_ms(), waited = 0;
    int result = 0;
    while (!native_turn_free_for(&turn, current, now_ms())) {
        if (cancellable && (result = native_cancel_signal(&cancel)) != 0)
            break;
        long long reading = atomic_load(&stdin_wait_since);
        if (native_offload_output_stalled_ms() >= NATIVE_STALL_MS ||
                (fallback && native_turn_abandoned_ms(&turn, now_ms()) >= NATIVE_STALL_MS) ||
                (reading != 0 && now_ms() - reading >= NATIVE_STALL_MS) ||
                waited >= NATIVE_WAIT_LIMIT_MS) {
            result = -1;
            break;
        }
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += NATIVE_CANCEL_POLL_NS;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&run_cond, &run_lock, &deadline);
        // A pass takes about NATIVE_CANCEL_POLL_NS: a much longer one spent
        // its time suspended, which does not count.
        long long now = now_ms();
        waited += now - last < NATIVE_PASS_MAX_MS ? now - last : NATIVE_PASS_MAX_MS;
        last = now;
    }
    if (cancellable) {
        // native_cancel_finish takes the task's signal lock, never held
        // around run_lock elsewhere.
        int signo = native_cancel_finish(current, &cancel);
        if (result == 0)
            result = signo;
    }
    return result;
}

// Before exec commits. An accepted command reserves the turn for its task
// until its run starts (NativeTurn.h), so no other command takes it in
// between. When another native program has the turn, a command that the
// guest also has as its own program waits for it, and runs the guest's own
// program instead when waiting looks like a deadlock (wait_for_turn). A
// command without one is accepted without waiting: it waits after the
// commit, and says why when the turn does not come. Declining on a signal
// lets the signal end the guest program at once.
static bool native_program_accept(void *context, const char *first_argument) {
    (void) first_argument;
    struct native_program *program = context;
    pthread_mutex_lock(&run_lock);
    bool reserved = native_turn_reserve(&turn, current, now_ms());
    pthread_mutex_unlock(&run_lock);
    if (reserved || !guest_has_own(program))
        return true;
    pthread_mutex_lock(&run_lock);
    int result = wait_for_turn(true);
    if (result == 0)
        native_turn_reserve(&turn, current, now_ms());
    pthread_mutex_unlock(&run_lock);
    return result == 0;
}

// Exec failed after native_program_accept (a refused argument, a working
// directory without a host directory): the reservation is given back at once
// instead of lapsing after NATIVE_TURN_LEASE_MS, which stays the backstop.
static void native_program_decline(void *context) {
    (void) context;
    pthread_mutex_lock(&run_lock);
    native_turn_unreserve(&turn, current);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
}

// The start of a regular guest file, for the git configuration: opened
// without waiting (a FIFO cannot hold the run) and following guest links, as
// the guest's rg would open it.
static long read_guest_head(void *context, const char *path, char *buffer, size_t size) {
    (void) context;
    struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_, 0);
    if (IS_ERR(fd))
        return -1;
    long length = -1;
    struct statbuf stat;
    if (fd->mount->fs->fstat(fd, &stat) == 0 && (stat.mode & S_IFMT) == S_IFREG && fd->ops->read != NULL) {
        size_t used = 0;
        ssize_t n;
        while (used < size && (n = fd->ops->read(fd, buffer + used, size - used)) > 0)
            used += (size_t) n;
        length = (long) used;
    }
    fd_close(fd);
    return length;
}

// LKNativeGitExcludes: points git_home/.config/git/ignore at the host path
// of the global excludes file the guest's rg would read, worked out in guest
// paths (guest links and ".." resolve inside the guest), or removes it when
// there is none. The program gets git_home as HOME and no XDG_CONFIG_HOME,
// so it finds that file and no other configuration. Runs on the guest
// task's thread, one run at a time.
static void prepare_git_home(const struct native_program *program) {
    char link[PATH_MAX];
    if (snprintf(link, sizeof(link), "%s/.config/git/ignore", program->git_home) >= (int) sizeof(link))
        return;
    unlink(link);
    char guest[MAX_PATH], host[PATH_MAX];
    if (!native_git_global_excludes(native_offload_handler_getenv("HOME"),
            native_offload_handler_getenv("XDG_CONFIG_HOME"), read_guest_head, NULL, guest, sizeof(guest)))
        return;
    if (native_offload_host_path(guest, host, sizeof(host)) == 0 && symlink(host, link) != 0)
        NSLog(@"native program %s: cannot link the git excludes file: %s", program->name, strerror(errno));
}

static bool git_home_variable(const struct native_program *program, const char *variable) {
    return program->git_excludes &&
        (strncmp(variable, "HOME=", 5) == 0 || strncmp(variable, "XDG_CONFIG_HOME=", 16) == 0);
}

// The program's environment: the app's, where each variable named in
// LKNativeGuestEnvironment is the guest's (a value starting with "/" is a
// guest path and given as its host path, or left out without one or on a
// read-only mount), and
// with LKNativeGitExcludes HOME is git_home.
static char **program_environment(const struct native_program *program) {
    char **app = *_NSGetEnviron();
    size_t count = 0, guest = 0;
    while (app[count] != NULL)
        count++;
    while (program->guest_env[guest] != NULL)
        guest++;
    char **environment = calloc(count + guest + 2, sizeof(char *));
    if (environment == NULL)
        return NULL;
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        bool replaced = git_home_variable(program, app[i]);
        for (size_t g = 0; g < guest && !replaced; g++) {
            size_t length = strlen(program->guest_env[g]);
            replaced = strncmp(app[i], program->guest_env[g], length) == 0 && app[i][length] == '=';
        }
        if (!replaced && (environment[n] = strdup(app[i])) != NULL)
            n++;
    }
    if (program->git_home != NULL) {
        prepare_git_home(program);
        if (asprintf(&environment[n], "HOME=%s", program->git_home) >= 0)
            n++;
    }
    for (size_t g = 0; g < guest; g++) {
        if (program->git_excludes && (strcmp(program->guest_env[g], "HOME") == 0 ||
                strcmp(program->guest_env[g], "XDG_CONFIG_HOME") == 0))
            continue;
        const char *value = native_offload_handler_getenv(program->guest_env[g]);
        char host[PATH_MAX];
        if (value != NULL && value[0] == '/')
            value = native_offload_handler_path(value, host, sizeof(host)) == 0 ? host : NULL;
        if (value != NULL && asprintf(&environment[n], "%s=%s", program->guest_env[g], value) >= 0)
            n++;
    }
    return environment;
}

// The registration context is the program, so argv[0] (exec -a, a login
// shell's "-name") does not matter; the executed path names the command.
static int native_program_main(void *context, const char *guest_file, int argc, char **argv,
                               int stdin_fd, int stdout_fd, int stderr_fd) {
    struct native_program *program = context;
    const char *command = strrchr(guest_file, '/');
    command = command != NULL ? command + 1 : guest_file;
    // The command's reservation becomes the turn. Without one (a program
    // the guest does not have, or a reservation that lapsed) the command
    // waits for the turn; it cannot run the guest's program any more, so it
    // ends with an error when waiting looks like a deadlock or lasts too long.
    pthread_mutex_lock(&run_lock);
    int waited = native_turn_free_for(&turn, current, now_ms()) ? 0 : wait_for_turn(false);
    const char *refusal = NULL;
    if (waited == 0 && program->started && !program->repeatable)
        refusal = "this native program already ran; restart the app to run it again";
    unsigned long generation = 0;
    bool overdue = false;
    if (waited == 0 && refusal == NULL)
        native_turn_start(&turn, current, now_ms(), &generation, &overdue);
    else
        native_turn_unreserve(&turn, current);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
    if (overdue)
        NSLog(@"native program %s: the previous run's thread was not joined within %d ms; starting anyway",
                program->name, NATIVE_JOIN_LIMIT_MS);
    if (waited < 0) {
        dprintf(stderr_fd, "%s: another native program is running and is not finishing; "
                "try again when it has ended\n", command);
        return NATIVE_EXIT_BUSY;
    }
    if (waited != 0)
        return 128 + waited;
    if (refusal != NULL) {
        dprintf(stderr_fd, "%s: %s\n", command, refusal);
        return NATIVE_EXIT_BUSY;
    }
    char **environment = program_environment(program);
    bool still_running = false;
    int status = environment == NULL ? NATIVE_EXIT_CANNOT_RUN :
        run_program(program, command, argc, argv, environment, stdin_fd, stdout_fd, stderr_fd, &still_running);
    // A run whose thread was started keeps the turn until that thread has
    // been joined (within NATIVE_JOIN_LIMIT_MS once the run has ended); one
    // that never started gives it up here.
    if (!still_running) {
        pthread_mutex_lock(&run_lock);
        native_turn_end(&turn, generation);
        pthread_cond_broadcast(&run_cond);
        pthread_mutex_unlock(&run_lock);
    }
    return status;
}

// --- Discovery at startup ---

// The placeholder runs when the app does not run the command: NO_OFFLOAD=1,
// arguments the program does not take, or a program that cannot start. It
// then runs the guest's own program of the same name in /usr/bin or /bin,
// when one is installed. For ffmpeg and ffprobe it has no "#!" line: exec
// treats a shebang script at a system path with those names as the user's
// own program and would not offload it. Other names get "#!/bin/sh", so that
// programs that exec it directly (without a shell) can run it too; the
// "Termios-managed" marker keeps it replaceable by managed installs
// (guest_managed_decision) after that line.
void native_command_install_stub(const char *name) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s/%s", NATIVE_STUB_DIR, name);
    struct statbuf existing;
    if (generic_statat(AT_PWD, path, &existing, false) == 0)
        return;
    if (generic_statat(AT_PWD, NATIVE_STUB_DIR, &existing, true) < 0) {
        generic_mkdirat(AT_PWD, "/usr", 0755);
        generic_mkdirat(AT_PWD, "/usr/local", 0755);
        generic_mkdirat(AT_PWD, NATIVE_STUB_DIR, 0755);
    }
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0755);
    if (IS_ERR(fd)) {
        NSLog(@"native command: cannot create %s: %ld", path, (long) PTR_ERR(fd));
        return;
    }
    char script[1024];
    int length = snprintf(script, sizeof(script),
            "%s"
            "# Placeholder for the command '%s' provided by the app (Termios-managed).\n"
            "# Reaching this script means the app did not run the command; the\n"
            "# guest's own program of the same name runs instead when installed.\n"
            "for p in /usr/bin/%s /bin/%s; do [ -x \"$p\" ] && exec \"$p\" \"$@\"; done\n"
            "echo '%s: command provided by the app is unavailable' >&2\n"
            "exit 127\n",
            native_offload_name_is_generic(name) ? "" : "#!/bin/sh\n", name, name, name, name);
    if (length > 0 && (size_t) length < sizeof(script))
        fd->ops->write(fd, script, (size_t) length);
    fd_close(fd);
    generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_mode, .mode = 0755}, false);
}

// Logs once per path that the app leaves a guest file alone.
static void leave_once(const char *path, const char *why) {
    // Main thread only, like the installers that call it.
    static NSMutableSet<NSString *> *logged;
    if (logged == nil)
        logged = [NSMutableSet set];
    NSString *key = @(path);
    if ([logged containsObject:key])
        return;
    [logged addObject:key];
    NSLog(@"native command: leaving %s alone: %s", path, why);
}

// Whether a guest path may receive one of the app's managed files. A guest
// program can put anything there, and this runs at launch: so the decision
// starts from lstat, a link is never followed, only a small regular file is
// opened (non-blocking, so a FIFO swapped in meanwhile cannot hold the
// launch) and at most GUEST_MANAGED_HEAD bytes are read.
static enum guest_managed_verdict managed_verdict(const char *path) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, false);
    if (err == _ENOENT)
        return GUEST_MANAGED_CREATE;
    if (err < 0) {
        leave_once(path, "cannot inspect it");
        return GUEST_MANAGED_LEAVE;
    }
    bool regular = (stat.mode & S_IFMT) == S_IFREG;
    if (!regular || stat.size > GUEST_MANAGED_READ_LIMIT) {
        leave_once(path, regular ? "too large to be ours" : "not a regular file");
        return GUEST_MANAGED_LEAVE;
    }
    struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
    if (IS_ERR(fd)) {
        leave_once(path, "cannot open it");
        return GUEST_MANAGED_LEAVE;
    }
    char head[GUEST_MANAGED_HEAD];
    ssize_t n = -1;
    struct statbuf opened;
    if (fd->mount->fs->fstat(fd, &opened) == 0 && (opened.mode & S_IFMT) == S_IFREG && fd->ops->read != NULL)
        n = fd->ops->read(fd, head, sizeof(head));
    fd_close(fd);
    enum guest_managed_verdict verdict = guest_managed_decision(true, n >= 0, (unsigned long long) stat.size,
            n >= 0 ? head : NULL, n >= 0 ? (size_t) n : 0);
    if (verdict == GUEST_MANAGED_LEAVE)
        leave_once(path, "not written by Termios");
    return verdict;
}

void native_command_install_managed(const char *path, const void *content, size_t length, bool executable) {
    enum guest_managed_verdict verdict = managed_verdict(path);
    if (verdict == GUEST_MANAGED_LEAVE)
        return;
    // Parent directories, as for the placeholders.
    char parent[MAX_PATH];
    snprintf(parent, sizeof(parent), "%s", path);
    for (char *slash = strchr(parent + 1, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
        *slash = '\0';
        generic_mkdirat(AT_PWD, parent, 0755);
        *slash = '/';
    }
    // Replaced by unlinking and creating anew, exclusively: whatever the
    // guest puts there in between makes the create fail rather than be
    // written through.
    if (verdict == GUEST_MANAGED_REPLACE)
        generic_unlinkat(AT_PWD, path);
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, executable ? 0755 : 0644);
    if (IS_ERR(fd)) {
        NSLog(@"native command: cannot write %s: %ld", path, (long) PTR_ERR(fd));
        return;
    }
    if (fd->ops->write != NULL)
        fd->ops->write(fd, content, length);
    fd_close(fd);
    generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_mode, .mode = executable ? 0755 : 0644}, false);
}

bool native_command_exists(const char *path) {
    struct statbuf stat;
    return generic_statat(AT_PWD, path, &stat, false) == 0;
}

static bool valid_command_name(id object) {
    if (![object isKindOfClass:NSString.class])
        return false;
    NSString *name = object;
    if (name.length == 0 || name.length > 64 || [name hasPrefix:@"."])
        return false;
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
            @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-"];
    return [name rangeOfCharacterFromSet:allowed.invertedSet].location == NSNotFound;
}

static char **environment_from_plist(id object, NSString *framework) {
    if (object == nil)
        return NULL;
    if (![object isKindOfClass:NSDictionary.class]) {
        NSLog(@"native program %@: LKNativeEnvironment is not a dictionary", framework);
        return NULL;
    }
    NSDictionary *dictionary = object;
    NSArray *keys = dictionary.allKeys;
    for (id key in keys) {
        if (![key isKindOfClass:NSString.class]) {
            NSLog(@"native program %@: LKNativeEnvironment has a non-string key", framework);
            return NULL;
        }
    }
    keys = [keys sortedArrayUsingSelector:@selector(compare:)];
    char **environment = calloc(keys.count + 1, sizeof(char *));
    if (environment == NULL)
        return NULL;
    size_t count = 0;
    for (NSString *key in keys) {
        id value = dictionary[key];
        if (key.length == 0 || [key containsString:@"="] || ![value isKindOfClass:NSString.class]) {
            NSLog(@"native program %@: ignoring environment entry %@", framework, key);
            continue;
        }
        char *entry = strdup([NSString stringWithFormat:@"%@=%@", key, value].UTF8String);
        if (entry != NULL)
            environment[count++] = entry;
    }
    return environment;
}

// A plist array of at most max strings into out (NULL-terminated); option
// names must start with "-". A missing value is an empty list.
static bool names_from_plist(char **out, id value, unsigned max, bool options) {
    out[0] = NULL;
    if (value == nil)
        return true;
    if (![value isKindOfClass:NSArray.class])
        return false;
    unsigned count = 0;
    for (id name in (NSArray *) value) {
        if (![name isKindOfClass:NSString.class] || [name length] == 0 || (options && ![name hasPrefix:@"-"]) ||
                count == max)
            return false;
        out[count] = strdup([name UTF8String]);
        if (out[count++] == NULL)
            return false;
        out[count] = NULL;
    }
    return true;
}

// LKNativePathArguments: {Options: [option names], Positions: [integers]},
// or with an option grammar {Options, Values, PatternOptions, Operands:
// "paths" | "after-pattern", Decline, DeclineEnvironment, TextUnchecked,
// ShowTypedPaths} (see docs/NATIVE_PROGRAMS.md).
static bool path_args_from_plist(struct native_program *program, id value, NSString *framework) {
    (void) framework;
    if (![value isKindOfClass:NSDictionary.class])
        return false;
    NSDictionary *dictionary = value;
    id positions = dictionary[@"Positions"];
    if (positions != nil && ![positions isKindOfClass:NSArray.class])
        return false;
    if (!names_from_plist(program->path_options, dictionary[@"Options"], NATIVE_PATH_ARGS_MAX, true) ||
            !names_from_plist(program->value_options, dictionary[@"Values"], NATIVE_GRAMMAR_MAX, true) ||
            !names_from_plist(program->pattern_options, dictionary[@"PatternOptions"], NATIVE_GRAMMAR_MAX, true) ||
            !names_from_plist(program->decline_options, dictionary[@"Decline"], NATIVE_GRAMMAR_MAX, true) ||
            !names_from_plist(program->decline_env, dictionary[@"DeclineEnvironment"], NATIVE_GRAMMAR_MAX, false))
        return false;
    unsigned count = 0;
    for (id position in (NSArray *) positions) {
        if (![position isKindOfClass:NSNumber.class] || [position intValue] == 0 || count == NATIVE_PATH_ARGS_MAX)
            return false;
        program->path_positions[count++] = [position intValue];
    }
    program->path_position_count = count;
    id operands = dictionary[@"Operands"];
    if ([operands isEqual:@"paths"])
        program->operands = NATIVE_OPERANDS_PATHS;
    else if ([operands isEqual:@"after-pattern"])
        program->operands = NATIVE_OPERANDS_PATTERN;
    else if (operands != nil)
        return false;
    id unchecked = dictionary[@"TextUnchecked"], typed = dictionary[@"ShowTypedPaths"];
    program->text_unchecked = [unchecked isKindOfClass:NSNumber.class] && [unchecked boolValue];
    program->map_output = [typed isKindOfClass:NSNumber.class] && [typed boolValue];
    program->path_args = true;
    return true;
}

void native_programs_init(void) {
    native_contain_allowed = native_path_allowed;
    native_contain_writable = native_offload_host_writable;
    install_app_log();
    atexit(log_exit);
    @autoreleasepool {
        NSString *directory = NSBundle.mainBundle.privateFrameworksPath;
        if (directory == nil)
            return;
        NSArray<NSString *> *entries = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:directory error:nil]
                sortedArrayUsingSelector:@selector(compare:)];
        for (NSString *entry in entries) {
            if (![entry.pathExtension isEqualToString:@"framework"])
                continue;
            NSString *bundle = [directory stringByAppendingPathComponent:entry];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
                    [bundle stringByAppendingPathComponent:@"Info.plist"]];
            id names = info[@"LKNativeCommands"];
            if (names == nil)
                continue;
            NSString *framework = entry.stringByDeletingPathExtension;
            if (![names isKindOfClass:NSArray.class]) {
                NSLog(@"native program %@: LKNativeCommands is not an array", framework);
                continue;
            }
            if (program_count >= NATIVE_OFFLOAD_MAX)
                break;
            NSString *executable = info[@"CFBundleExecutable"];
            if (![executable isKindOfClass:NSString.class])
                executable = framework;
            struct native_program *program = &programs[program_count];
            program->name = strdup(framework.UTF8String);
            program->path = strdup([bundle stringByAppendingPathComponent:executable].fileSystemRepresentation);
            program->environment = environment_from_plist(info[@"LKNativeEnvironment"], framework);
            id repeatable = info[@"LKNativeRepeatable"];
            program->repeatable = [repeatable isKindOfClass:NSNumber.class] && [repeatable boolValue];
            id fresh = info[@"LKNativeFreshData"];
            program->fresh_data = [fresh isKindOfClass:NSNumber.class] && [fresh boolValue];
            id verbose = info[@"LKNativeVerbose"];
            program->verbose = [verbose isKindOfClass:NSNumber.class] && [verbose boolValue];
            id git = info[@"LKNativeGitExcludes"];
            program->git_excludes = [git isKindOfClass:NSNumber.class] && [git boolValue];
            if (program->git_excludes) {
                NSString *home = [NSTemporaryDirectory() stringByAppendingPathComponent:
                        [@"native-home" stringByAppendingPathComponent:framework]];
                NSString *git_dir = [home stringByAppendingPathComponent:@".config/git"];
                if ([NSFileManager.defaultManager createDirectoryAtPath:git_dir withIntermediateDirectories:YES
                        attributes:nil error:nil])
                    program->git_home = strdup(home.fileSystemRepresentation);
                else
                    NSLog(@"native program %@: cannot create its home; it runs without one", framework);
            }
            if (!names_from_plist(program->guest_env, info[@"LKNativeGuestEnvironment"], NATIVE_GRAMMAR_MAX, false)) {
                NSLog(@"native program %@: LKNativeGuestEnvironment is not valid; the app's environment is used", framework);
                program->guest_env[0] = NULL;
            }
            if (info[@"LKNativePathArguments"] != nil && !path_args_from_plist(program, info[@"LKNativePathArguments"], framework)) {
                NSLog(@"native program %@: LKNativePathArguments is not valid; every argument is checked as a path", framework);
                program->path_args = false;
                program->operands = 0;
                program->text_unchecked = program->map_output = false;
            }
            if (program->name == NULL || program->path == NULL)
                break;

            unsigned registered = 0;
            for (id object in (NSArray *) names) {
                if (!valid_command_name(object)) {
                    NSLog(@"native program %@: ignoring command name %@", framework, object);
                    continue;
                }
                NSString *name = object;
                if (find_command(name.UTF8String) != NULL) {
                    NSLog(@"native program %@: command %@ is already registered", framework, name);
                    continue;
                }
                char *command = strdup(name.UTF8String);
                if (command == NULL || command_count >= NATIVE_OFFLOAD_MAX ||
                        native_offload_add_context_handler(command, native_program_main, program,
                                NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN) != 0) {
                    NSLog(@"native program %@: cannot register %@", framework, name);
                    free(command);
                    continue;
                }
                if (program->path_args) {
                    struct native_path_args spec = {
                        .options = (const char *const *) program->path_options,
                        .positions = program->path_positions,
                        .position_count = program->path_position_count,
                        .value_options = (const char *const *) program->value_options,
                        .pattern_options = (const char *const *) program->pattern_options,
                        .decline_options = (const char *const *) program->decline_options,
                        .decline_env = (const char *const *) program->decline_env,
                        .operands = program->operands,
                        .text_unchecked = program->text_unchecked,
                        .map_output = program->map_output,
                    };
                    if (native_offload_set_path_args(command, &spec) != 0)
                        NSLog(@"native program %@: cannot declare the path arguments of %@", framework, name);
                }
                if (native_offload_set_context_accept(command, native_program_accept) != 0 ||
                        native_offload_set_context_decline(command, native_program_decline) != 0)
                    NSLog(@"native program %@: cannot set the start check of %@", framework, name);
                if (program->command == NULL)
                    program->command = command;
                commands[command_count++] = (struct native_command) {
                    .name = command, .program = program,
                };
                native_command_install_stub(command);
                registered++;
            }
            if (registered == 0) {
                free(program->name);
                free(program->path);
                for (char **variable = program->environment; variable != NULL && *variable != NULL; variable++)
                    free(*variable);
                free(program->environment);
                *program = (struct native_program) {0};
                continue;
            }
            // Set once here, while startup is single-threaded, rather than per
            // run while emulator threads may be reading the environment.
            for (char **variable = program->environment; variable != NULL && *variable != NULL; variable++) {
                const char *equals = strchr(*variable, '=');
                char *name = strndup(*variable, (size_t) (equals - *variable));
                if (name == NULL || setenv(name, equals + 1, 1) != 0)
                    NSLog(@"native program %@: cannot set %s", framework, *variable);
                free(name);
            }
            NSLog(@"native program %@: %u command(s) from %s", framework, registered, program->path);
            program_count++;
        }
    }
}

#endif
