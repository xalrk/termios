#ifndef NATIVE_OFFLOAD_H
#define NATIVE_OFFLOAD_H

#include <stdbool.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <signal.h>
struct task;

// ============================================================================
// Native Offload — bypass emulation for selected guest binaries
// ============================================================================
//
// When guest execve() matches a registered binary name, execution is
// intercepted and routed to either:
//   1. An in-process handler function (iOS + macOS)
//   2. A native host binary via posix_spawn (macOS only)
//
// The handler receives argc/argv (with guest paths translated to host paths)
// and pipe-backed stdio fds. Output written to stdout_fd/stderr_fd is
// forwarded through the guest TTY driver, so it appears in the terminal UI.
//
// --- Quick integration guide ---
//
//   // 1. Define your handler (runs on guest thread, in-process)
//   static int my_tool_main(int argc, char **argv,
//                           int stdin_fd, int stdout_fd, int stderr_fd) {
//       dprintf(stdout_fd, "hello from native handler\n");
//       return 0; // exit code
//   }
//
//   // 2. Register it (call once at app startup, before guest runs)
//   native_offload_add_handler("mytool", my_tool_main);
//
//   // 3. Done — when guest runs `execve("/usr/bin/mytool", ...)`,
//   //    my_tool_main() is called instead of emulating the ELF binary.
//
// Notes for handler authors:
//   - argv paths starting with '/' are auto-translated to host filesystem
//   - the calling thread's working directory (only that thread's: see
//     util/fchdir.h) is the host equivalent of the guest's CWD for the run;
//     the process's working directory never moves
//   - Use dprintf(stdout_fd, ...) and dprintf(stderr_fd, ...) for output
//   - stdin_fd may be -1 if guest stdin is not backed by a real host fd
//   - Return 0 for success, non-zero for failure (becomes guest exit code)
//   - Handler runs on the guest thread; do_exit() is called after return
//
// macOS CLI also supports host binary offload:
//   ish -n ffmpeg                     # auto-detect /opt/homebrew/bin/ffmpeg
//   ish -n ffprobe=/usr/local/bin/ffprobe  # explicit path
//
// ============================================================================

#define NATIVE_OFFLOAD_MAX 32

// Handler function signature. Called in-process on the guest thread.
// Receives translated argv (guest absolute paths → host paths) and
// pipe-backed stdio fds for output.
// Must return an exit code (0 = success).
typedef int (*native_handler_func)(int argc, char **argv,
                                   int stdin_fd, int stdout_fd, int stderr_fd);

// Register an in-process handler for a guest binary name.
// When guest execve() basename matches guest_name, handler is called
// instead of emulating the binary. Takes priority over host binary lookup.
// Returns 0 on success, -1 if registry is full.
int native_offload_add_handler(const char *guest_name, native_handler_func handler);

// Legacy in-process handler with a registration context. guest_file is the
// path the guest executed, so the handler does not depend on argv[0].
typedef int (*native_context_handler_func)(void *context, const char *guest_file,
        int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);
// Forward stdout/stderr byte for byte, retrying interrupted and short writes,
// instead of the legacy carriage-return translation. Once the handler has
// returned, output still arriving is forwarded for at most two seconds, so a
// leaked duplicate of the pipe cannot keep the guest task waiting.
#define NATIVE_HANDLER_EXACT_OUTPUT (1u << 0)
// Offload only an exec of exactly /usr/local/bin/NAME, and never when the
// guest environment contains NO_OFFLOAD=1.
#define NATIVE_HANDLER_LOCAL_BIN (1u << 1)
// Pass argv exactly as the guest gave it (no host-path rewriting), leave the
// process working directory alone and skip the output-file scan. For handlers
// that treat arguments as text and open files through the guest VFS.
#define NATIVE_HANDLER_GUEST_ARGS (1u << 2)
// Returns 0 on success, -1 if the name is already registered, the registry is
// full or registration has closed.
int native_offload_add_context_handler(const char *guest_name,
        native_context_handler_func handler, void *context, unsigned flags);
// Optional, for a context handler: consulted before exec commits, with the
// first argument (or NULL). Returning false declines the offload, so the
// guest file at the executed path runs instead, as if nothing were
// registered. Returns 0 on success, -1 if the name is not a context handler.
typedef bool (*native_context_accept_func)(void *context, const char *first_argument);
int native_offload_set_context_accept(const char *guest_name, native_context_accept_func accept);
// Optional, with an accept function: called when exec fails after accepting
// (the guest file runs instead), so that the handler can give back what
// accepting took. Returns 0 on success, -1 if the name is not a context
// handler.
typedef void (*native_context_decline_func)(void *context);
int native_offload_set_context_decline(const char *guest_name, native_context_decline_func decline);

// Optional, for a legacy handler without NATIVE_HANDLER_GUEST_ARGS: which
// arguments are paths. Without it, every argument that could be a path is
// treated as one, and the run is refused when it does not resolve inside the
// guest's tree, so values such as "-r 30000/1001" or "scale=iw/2:ih/2" refuse
// the run. With it, only the arguments it names are resolved that way; every
// other argument is text, passed as it is unless it holds an absolute path or
// a ".." component (see native_offload_text_allowed in
// native_offload_policy.h), which refuses the run.
//   options: NULL-terminated option names whose value is a path: the next
//            argument ("-i FILE"), or for a name starting with "--" also the
//            text after "=" ("--output=FILE").
//   positions: argument indexes that are paths, from 1; a negative index
//            counts from the end (-1 is the last argument).
//
// Optionally the program's option grammar (native_offload_grammar_roles in
// native_offload_policy.h), which replaces positions: operands says which
// operands are paths, value_options name the other options that take a
// value, and pattern_options the options after which every operand is a
// path. decline_options, and decline_env (variable names) set in the guest
// environment, make exec run the guest file instead (for a placeholder that
// runs the guest's own program of the same name). With text_unchecked,
// arguments that are not paths are text the program never opens, passed as
// they are without the checks above. With map_output, each host path given
// to the program appears in its stdout and stderr as the text typed for it,
// and any other host path inside the guest root as its guest path.
#define NATIVE_PATH_ARGS_MAX 16
#define NATIVE_GRAMMAR_MAX 64
struct native_path_args {
    const char *const *options;
    const int *positions;
    unsigned position_count;
    const char *const *value_options;
    const char *const *pattern_options;
    const char *const *decline_options;
    const char *const *decline_env;
    unsigned operands; // 0 (positions), NATIVE_OPERANDS_PATHS or NATIVE_OPERANDS_PATTERN
    bool text_unchecked;
    bool map_output;
};
// Copies the declaration. Returns 0, or -1 when the name is not a legacy
// handler, the declaration is too large (NATIVE_PATH_ARGS_MAX options or
// positions, NATIVE_GRAMMAR_MAX names in another list) or registration has
// closed.
int native_offload_set_path_args(const char *guest_name, const struct native_path_args *spec);

// For a legacy handler while it runs, on its own thread: a variable of the
// guest environment the command was executed with (NULL when unset), and
// whether the guest's descriptor 0, 1 or 2 is a terminal.
const char *native_offload_handler_getenv(const char *name);
bool native_offload_handler_isatty(int fd);
// For a context handler while it runs, on its own thread: once the handler
// returns, its task executes PATH with argv and envp (NULL-ended) in place of
// ending, as a program calling execve would. With as_root the task first gets
// the ids of root (user, group, saved and file system ids; no supplementary
// groups) and the program starts in secure mode (AT_SECURE), unless the task
// is traced or has no_new_privs set, which ends it. When the exec fails the
// task ends with status 127: the program that executed the handler never
// continues, raised or not. Returns 0, or -1 outside a handler, for a
// relative path, a second call or no memory.
int native_offload_handler_then_exec(const char *path, const char *const *argv, const char *const *envp,
        bool as_root);

// How long, in milliseconds, output of a legacy handler with
// NATIVE_HANDLER_EXACT_OUTPUT has been waiting for its guest reader (a full
// pipe), or 0 when none is waiting.
long long native_offload_output_stalled_ms(void);

// For a native program that walks directories itself: what the guest has
// of a host directory it reached and of its entries. host_dir is resolved
// (absolute, no links, "." or ".."). native_offload_guest_dir writes the
// guest path of the directory and returns NATIVE_DIR_ROOT (in the guest's
// root file system), NATIVE_DIR_MOUNTED (in a mounted folder) or
// NATIVE_DIR_OTHER (no guest path known). native_offload_guest_entry_type
// returns the type (DT_*) the guest sees for the entry name of that
// directory, given the host's, or -1 when the guest has no such entry.
// Callable from any thread.
#define NATIVE_DIR_OTHER 0
#define NATIVE_DIR_ROOT 1
#define NATIVE_DIR_MOUNTED 2
int native_offload_guest_dir(const char *host_dir, char *guest_dir, size_t size);
int native_offload_guest_entry_type(int where, const char *guest_dir, const char *name, int host_type);

// Explicit guest filesystem context for cooperative handlers. Owned by
// the calling guest thread; never use it from an unregistered host worker or
// after returning. Opens preserve guest VFS metadata/mount/path semantics and
// return guest struct fd objects, not host paths. File I/O is not deadline-safe.
struct native_fs_context;
struct fd;
struct native_fs_context *native_fs_context_create(void);
void native_fs_context_destroy(struct native_fs_context *context);
struct fd *native_fs_open(struct native_fs_context *context, const char *path,
        int flags, int mode);

// Isolated cooperative execution scaffold. Register before guest execution
// starts, at app startup only. No production handler is enabled by default.
// Unlike the legacy contract, argv is raw guest argv, host CWD is untouched and
// all filesystem access uses native_handler_fs(context). No host path rewriting
// or post-hoc directory/metadata scan takes place. The context is borrowed until
// return, guest-thread owned, and must not escape to workers. Open fds are owned
// by the handler and must be closed before return. Poll native_handler_check at
// bounded intervals. All handler-owned workers must be joined before return;
// the framework creates no workers and never uses pthread_cancel. Filesystem
// opens/disk I/O are NOT deadline-safe. Unsupported stdio is refused precommit.
// Execution refuses a multi-thread guest group or an exiting group.
struct native_handler_context;
typedef int (*native_cooperative_handler_func)(int argc, char **argv,
        struct native_handler_context *context);
int native_offload_add_cooperative_handler(const char *guest_name,
        native_cooperative_handler_func handler);
struct native_fs_context *native_handler_fs(struct native_handler_context *context);
// Streams: connected TCP sockets only (actual guest socket fdops, INET/INET6).
// No shared O_NONBLOCK mutation, borrowed host fd, TTY/file/pipe fallback or
// Unix-socket SCM bypass. Closed/CLOEXEC stdio returns EBADF. Darwin output must
// already have SO_NOSIGPIPE; it is checked, not silently changed. Linux uses
// MSG_NOSIGNAL. All calls execute on the owning guest thread, not workers.
#define NATIVE_IO_CHUNK 4096
#define NATIVE_IO_BYTES (1024 * 1024) // stdin and combined stdout/stderr budgets
#define NATIVE_IO_WAIT_MS 250        // maximum per-call retry deadline
#define NATIVE_HANDLER_MS 5000      // checkpoints/stream calls, not a watchdog
int native_handler_check(struct native_handler_context *context);
int native_handler_signal(struct native_handler_context *context);
ssize_t native_handler_read(struct native_handler_context *context, void *buf,
        size_t size, unsigned wait_ms);
ssize_t native_handler_write(struct native_handler_context *context, unsigned stream,
        const void *buf, size_t size, unsigned wait_ms);
// Short transfers must be handled by the caller. Fatal I/O/time/budget errors
// are sticky and force nonzero guest exit even if ignored; signal status wins.
// Invalid calls (wrong context/stream/size) do not mutate context state.

// Opt-in locked signal-token lifecycle, independent of any stream backend.
struct native_cancel { atomic_int signal; };
int native_cancel_signal(const struct native_cancel *cancel);
bool native_cancel_begin(struct task *task, struct native_cancel *cancel);
int native_cancel_finish(struct task *task, struct native_cancel *cancel);
bool native_cancel_request(struct task *task, int sig);
// Caller holds sighand->lock; task/token lifetimes remain owned by executor.
bool native_cancel_request_locked(struct task *task, int sig);

// Internal startup boundary; called before launching/running the first guest.
void native_offload_freeze_registry(void);

// Register a host binary offload (macOS CLI only, uses posix_spawn).
// spec is "name" or "name=/host/path". Returns 0 on success.
int native_offload_add(const char *spec);

// Check if a guest binary should be offloaded.
// Returns native host path, "[builtin]" for handler-only, or NULL.
const char *native_offload_lookup(const char *guest_path);

// The host path to give a native program for a guest path (absolute, or
// relative to the current task's working directory), proven to lie inside
// the guest's tree or a mounted folder without crossing a host link. A name
// that does not exist yet gets its directory's host path with the name
// appended. Returns 0 or a negative errno (see native_offload_policy.h for
// how arguments use it).
int native_offload_host_path(const char *guest_path, char *out, size_t out_size);

// The same for a path the running handler hands to its program besides the
// arguments, on the handler's thread. As for an argument, the mount it is on
// must be writable (EROFS) and stays so until the handler has returned.
int native_offload_handler_path(const char *guest_path, char *out, size_t out_size);

// Whether a resolved host path may be changed: not in a folder the app
// mounted read-only. The guest's own read-only mounts are not seen in a host
// path; a program whose arguments lead through one does not run natively.
bool native_offload_host_writable(const char *host_path);

// Exec-aware lookup: restrict ffmpeg/ffprobe to exact system bin paths and
// honour packed-env opt-outs. Exec separately rejects generic shebang scripts.
const char *native_offload_lookup_exec(const char *guest_path, const char *envp,
                                       bool *generic_out);

// Execute the offloaded binary (handler or posix_spawn).
// Takes over the current guest task and calls do_exit(). Does not return
// on success. Returns negative errno on failure.
int native_offload_exec(const char *native_path,
                        const char *guest_file,
                        size_t argc, const char *argv,
                        const char *envp);

// Forward a signal to the native process backing a proxy task.
// Returns true if the signal was forwarded.
bool native_offload_forward_signal(struct task *task, int sig);

#endif
