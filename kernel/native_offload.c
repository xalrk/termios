// Native offload: run registered guest binaries as native host processes.
// Mappings are configured via CLI: -n ffmpeg -n ffprobe=/usr/local/bin/ffprobe
// Phase 1: macOS only via posix_spawn.
//
// Path redirection is handled transparently by libfakefs_redirect.dylib,
// injected into the native process via DYLD_INSERT_LIBRARIES. This intercepts
// all filesystem calls (open, stat, access, etc.) and redirects absolute guest
// paths to the fakefs data directory. No argv-level path rewriting needed.

#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <libgen.h>
#include <limits.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <spawn.h>
#include <mach-o/dyld.h>
#define HAS_POSIX_SPAWN 1
#endif
#endif
#if defined(ISH_NATIVE_OFFLOAD_TEST_SPAWN) && !defined(__APPLE__)
#include <spawn.h>
#define HAS_POSIX_SPAWN 1
#define posix_spawn_file_actions_addchdir posix_spawn_file_actions_addchdir_np
#endif

#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/native_offload.h"
#include "kernel/native_offload_internal.h"
#include "kernel/native_offload_policy.h"
#include "kernel/fs.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "fs/tty.h"
#include "fs/fake-db.h"
#include "util/fchdir.h"
#include "fs/sock.h"
#include <fnmatch.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#ifdef ISH_INTERNAL
#include "fs/fake.h"
#else
#define ISH_INTERNAL
#include "fs/fake.h"
#undef ISH_INTERNAL
#endif

// Startup registration is single-threaded; freeze before any guest can exec.
static atomic_bool registry_frozen;
void native_offload_freeze_registry(void) {
    atomic_store_explicit(&registry_frozen, true, memory_order_release);
}

// The Linux adapter compiles the real portable path only in test fixtures.
#if !defined(__APPLE__) && !defined(ISH_NATIVE_OFFLOAD_TEST_HANDLERS)
int native_offload_add_handler(const char *name, native_handler_func handler) {
    (void)name; (void)handler; return -1;
}
int native_offload_add_cooperative_handler(const char *name,
        native_cooperative_handler_func handler) {
    (void)name; (void)handler; return -1;
}
int native_offload_add_context_handler(const char *name,
        native_context_handler_func handler, void *context, unsigned flags) {
    (void)name; (void)handler; (void)context; (void)flags; return -1;
}
int native_offload_set_context_accept(const char *name, native_context_accept_func accept) {
    (void)name; (void)accept; return -1;
}
int native_offload_set_context_decline(const char *name, native_context_decline_func decline) {
    (void)name; (void)decline; return -1;
}
int native_offload_set_path_args(const char *name, const struct native_path_args *spec) {
    (void)name; (void)spec; return -1;
}
int native_offload_add(const char *spec) { (void)spec; return -1; }
const char *native_offload_lookup_exec(const char *guest_path, const char *envp, bool *generic_out) {
    (void)guest_path; (void)envp;
    if (generic_out) *generic_out = false;
    return NULL;
}
const char *native_offload_lookup(const char *guest_path) {
    return native_offload_lookup_exec(guest_path, NULL, NULL);
}
int native_offload_exec(const char *native_path, const char *guest_file,
                        size_t argc, const char *argv, const char *envp) {
    (void)native_path; (void)guest_file; (void)argc; (void)argv; (void)envp;
    return _ENOSYS;
}
bool native_offload_forward_signal(struct task *task, int sig) {
    (void)task; (void)sig; return false;
}
const char *native_offload_handler_getenv(const char *name) { (void)name; return NULL; }
bool native_offload_handler_isatty(int fd) { (void)fd; return false; }
int native_offload_handler_then_exec(const char *path, const char *const *argv, const char *const *envp,
        bool as_root) {
    (void)path; (void)argv; (void)envp; (void)as_root; return -1;
}
long long native_offload_output_stalled_ms(void) { return 0; }
int native_offload_guest_dir(const char *host_dir, char *guest_dir, size_t size) {
    (void)host_dir; (void)guest_dir; (void)size; return NATIVE_DIR_OTHER;
}
int native_offload_guest_entry_type(int where, const char *guest_dir, const char *name, int host_type) {
    (void)where; (void)guest_dir; (void)name; return host_type;
}
#else

// --- Dynamic registry ---

struct offload_entry {
    char *guest_name;
    char *native_path;           // NULL if using handler
    native_handler_func handler; // legacy in-process execution
    native_cooperative_handler_func cooperative;
    native_context_handler_func context_handler; // legacy, with context
    native_context_accept_func context_accept;   // optional pre-commit decline
    native_context_decline_func context_decline; // gives back an accept on rollback
    void *context;
    unsigned flags;              // NATIVE_HANDLER_* for context handlers
    // native_offload_set_path_args: only these arguments are paths.
    bool path_args;
    char *path_options[NATIVE_PATH_ARGS_MAX + 1];
    int path_positions[NATIVE_PATH_ARGS_MAX];
    unsigned path_position_count;
    // The option grammar, when declared (operands != 0).
    char *value_options[NATIVE_GRAMMAR_MAX + 1];
    char *pattern_options[NATIVE_GRAMMAR_MAX + 1];
    char *decline_options[NATIVE_GRAMMAR_MAX + 1];
    char *decline_env[NATIVE_GRAMMAR_MAX + 1];
    unsigned operands;
    bool text_unchecked;
    bool map_output;
};

static struct offload_entry offload_entries[NATIVE_OFFLOAD_MAX];
static int offload_count = 0;

#ifdef HAS_POSIX_SPAWN
// Path to the redirect dylib (resolved once at startup)
static char dylib_path[PATH_MAX];
static bool dylib_found = false;

static char *auto_detect_host_path(const char *name) {
    static const char *search_dirs[] = {
        "/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/bin", NULL
    };
    char path[PATH_MAX];
    for (const char **dir = search_dirs; *dir; dir++) {
        snprintf(path, sizeof(path), "%s/%s", *dir, name);
        if (access(path, X_OK) == 0)
            return strdup(path);
    }
    return NULL;
}

// Find the redirect dylib next to the ish binary
static void resolve_dylib_path(void) {
#ifdef __APPLE__
    char exe[PATH_MAX];
    uint32_t size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0)
        return;
    char *real = realpath(exe, NULL);
    if (!real) return;
    char *dir = dirname(real);
    snprintf(dylib_path, sizeof(dylib_path), "%s/libfakefs_redirect.dylib", dir);
    free(real);
    if (access(dylib_path, F_OK) == 0)
        dylib_found = true;
    else
        fprintf(stderr, "native_offload: warning: %s not found, path redirection disabled\n",
                dylib_path);
#endif // Apple executable discovery is not modelled by the Linux spawn fixture.
}

int native_offload_add(const char *spec) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) ||
            !spec || !*spec) return -1;
    if (offload_count >= NATIVE_OFFLOAD_MAX) {
        fprintf(stderr, "native_offload: too many entries (max %d)\n", NATIVE_OFFLOAD_MAX);
        return -1;
    }

    // Resolve dylib path on first call
    if (offload_count == 0)
        resolve_dylib_path();

    const char *eq = strchr(spec, '=');
    char *guest_name, *native_path;

    if (eq) {
        guest_name = strndup(spec, eq - spec);
        const char *path = eq + 1;
        if (access(path, X_OK) != 0) {
            fprintf(stderr, "native_offload: %s: not found or not executable\n", path);
            free(guest_name);
            return -1;
        }
        native_path = strdup(path);
    } else {
        guest_name = strdup(spec);
        native_path = auto_detect_host_path(spec);
        if (!native_path) {
            fprintf(stderr, "native_offload: %s: not found in host PATH\n", spec);
            free(guest_name);
            return -1;
        }
    }

    if (!guest_name || !*guest_name || !native_path) {
        free(guest_name); free(native_path); return -1;
    }
    struct offload_entry *e = &offload_entries[offload_count++];
    e->guest_name = guest_name;
    e->native_path = native_path;
    fprintf(stderr, "native_offload: %s → %s\n", guest_name, native_path);
    return 0;
}
#else
int native_offload_add(const char *spec) {
    (void)spec;
    fprintf(stderr, "native_offload: posix_spawn not available on this platform\n");
    return -1;
}
#endif // HAS_POSIX_SPAWN

int native_offload_add_handler(const char *guest_name, native_handler_func handler) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) ||
            !guest_name || !*guest_name || !handler || offload_count >= NATIVE_OFFLOAD_MAX)
        return -1;
    char *name = strdup(guest_name);
    if (!name) return -1;
    offload_entries[offload_count++] = (struct offload_entry) {
        .guest_name = name, .handler = handler,
    };
    fprintf(stderr, "native_offload: %s → [builtin]\n", guest_name);
    return 0;
}

int native_offload_add_cooperative_handler(const char *name,
        native_cooperative_handler_func handler) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) ||
            !name || !*name || !handler || offload_count >= NATIVE_OFFLOAD_MAX) return -1;
    char *copy = strdup(name);
    if (!copy) return -1;
    offload_entries[offload_count++] = (struct offload_entry) {
        .guest_name = copy, .cooperative = handler,
    };
    return 0;
}

static struct offload_entry *offload_find(const char *guest_path);

int native_offload_add_context_handler(const char *guest_name,
        native_context_handler_func handler, void *context, unsigned flags) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) ||
            !guest_name || !*guest_name || strchr(guest_name, '/') || !handler ||
            offload_count >= NATIVE_OFFLOAD_MAX)
        return -1;
    if (offload_find(guest_name)) {
        fprintf(stderr, "native_offload: %s is already registered\n", guest_name);
        return -1;
    }
    char *name = strdup(guest_name);
    if (!name) return -1;
    offload_entries[offload_count++] = (struct offload_entry) {
        .guest_name = name, .context_handler = handler, .context = context, .flags = flags,
    };
    fprintf(stderr, "native_offload: %s → [builtin]\n", guest_name);
    return 0;
}

int native_offload_set_context_accept(const char *guest_name, native_context_accept_func accept) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) || !guest_name)
        return -1;
    struct offload_entry *e = offload_find(guest_name);
    if (!e || !e->context_handler)
        return -1;
    e->context_accept = accept;
    return 0;
}

int native_offload_set_context_decline(const char *guest_name, native_context_decline_func decline) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) || !guest_name)
        return -1;
    struct offload_entry *e = offload_find(guest_name);
    if (!e || !e->context_handler)
        return -1;
    e->context_decline = decline;
    return 0;
}

static void free_names(char **names) {
    for (unsigned k = 0; k < NATIVE_GRAMMAR_MAX && names[k] != NULL; k++) {
        free(names[k]);
        names[k] = NULL;
    }
}

// Copies a NULL-terminated list of at most NATIVE_GRAMMAR_MAX non-empty
// names (option names start with "-").
static bool copy_names(char **out, const char *const *names, bool options) {
    unsigned n = 0;
    for (const char *const *o = names; o && *o; o++) {
        if (n == NATIVE_GRAMMAR_MAX || (*o)[0] == '\0' || (options && (*o)[0] != '-'))
            return false;
        if (!(out[n++] = strdup(*o)))
            return false;
    }
    out[n] = NULL;
    return true;
}

int native_offload_set_path_args(const char *guest_name, const struct native_path_args *spec) {
    if (atomic_load_explicit(&registry_frozen, memory_order_acquire) || !guest_name || !spec ||
            spec->position_count > NATIVE_PATH_ARGS_MAX || (spec->position_count && !spec->positions))
        return -1;
    struct offload_entry *e = offload_find(guest_name);
    if (!e || !(e->handler || e->context_handler) || e->path_args)
        return -1;
    unsigned n = 0;
    for (const char *const *o = spec->options; o && *o; o++) {
        if (n == NATIVE_PATH_ARGS_MAX || (*o)[0] != '-')
            goto fail;
        if (!(e->path_options[n++] = strdup(*o)))
            goto fail;
    }
    e->path_options[n] = NULL;
    for (unsigned k = 0; k < spec->position_count; k++) {
        if (spec->positions[k] == 0)
            goto fail;
        e->path_positions[k] = spec->positions[k];
    }
    if (spec->operands != 0 && spec->operands != NATIVE_OPERANDS_PATHS && spec->operands != NATIVE_OPERANDS_PATTERN)
        goto fail;
    if (!copy_names(e->value_options, spec->value_options, true) ||
            !copy_names(e->pattern_options, spec->pattern_options, true) ||
            !copy_names(e->decline_options, spec->decline_options, true) ||
            !copy_names(e->decline_env, spec->decline_env, false))
        goto fail;
    e->path_position_count = spec->position_count;
    e->operands = spec->operands;
    e->text_unchecked = spec->text_unchecked;
    e->map_output = spec->map_output;
    e->path_args = true;
    return 0;
fail:
    for (unsigned k = 0; k < n; k++) {
        free(e->path_options[k]);
        e->path_options[k] = NULL;
    }
    free_names(e->value_options);
    free_names(e->pattern_options);
    free_names(e->decline_options);
    free_names(e->decline_env);
    return -1;
}

static bool env_has(const char *envp, const char *entry) {
    for (const char *p = envp; p && *p; p += strlen(p) + 1)
        if (!strcmp(p, entry)) return true;
    return false;
}

// NATIVE_HANDLER_LOCAL_BIN: the exact placeholder path, never a guest binary
// elsewhere that happens to share the name.
static bool local_bin_allowed(const struct offload_entry *e, const char *guest_path,
        const char *envp) {
    static const char dir[] = "/usr/local/bin/";
    size_t n = sizeof(dir) - 1;
    return !strncmp(guest_path, dir, n) && !strcmp(guest_path + n, e->guest_name) &&
        !env_has(envp, "NO_OFFLOAD=1");
}

// Internal: find entry by guest binary basename
static struct offload_entry *offload_find(const char *guest_path) {
    if (offload_count == 0)
        return NULL;
    const char *base = strrchr(guest_path, '/');
    base = base ? base + 1 : guest_path;
    for (int i = 0; i < offload_count; i++) {
        if (strcmp(base, offload_entries[i].guest_name) == 0)
            return &offload_entries[i];
    }
    return NULL;
}

const char *native_offload_lookup_exec(const char *guest_path, const char *envp, bool *generic_out) {
    if (generic_out) *generic_out = false;
    if (guest_path == NULL) return NULL;
    // What runs on the host makes no system calls that seccomp could refuse.
    if (current != NULL && current->seccomp_mode != 0) return NULL;
    struct offload_entry *e = offload_find(guest_path);
    if (!e || !native_offload_path_allowed(e->guest_name, guest_path) ||
            native_offload_env_disabled(e->guest_name, envp))
        return NULL;
    if ((e->flags & NATIVE_HANDLER_LOCAL_BIN) && !local_bin_allowed(e, guest_path, envp))
        return NULL;
    if (generic_out) *generic_out = native_offload_name_is_generic(e->guest_name);
    // Return non-NULL to signal "offload this". For handler-only entries
    // (no native_path), return a sentinel so the caller proceeds to exec.
    return e->native_path ? e->native_path : "[builtin]";
}

const char *native_offload_lookup(const char *guest_path) {
    return native_offload_lookup_exec(guest_path, NULL, NULL);
}

// --- Shared helpers ---

extern struct mount *g_fakefs_mount;

// Get the root mount source path (works for both realfs and fakefs)
static const char *get_root_source(void) {
    if (g_fakefs_mount && g_fakefs_mount->source)
        return g_fakefs_mount->source;
    // realfs: get source from the root fd's mount
    if (current->fs && current->fs->root && current->fs->root->mount)
        return current->fs->root->mount->source;
    return NULL;
}

// The mounts a native program's working directory and arguments are on. The
// program changes host files without asking the guest's mounts, and whether an
// argument is read or written is not known here. So each of them must be
// writable, and stays so until the program has ended.
struct mount_holds {
    struct mount **list;
    size_t count, room;
};

static int mount_hold(struct mount_holds *holds, struct mount *mount) {
    if (holds == NULL)
        return 0;
    for (size_t i = 0; i < holds->count; i++)
        if (holds->list[i] == mount)
            return 0;
    if (holds->count == holds->room) {
        size_t room = holds->room ? holds->room * 2 : 4;
        struct mount **list = realloc(holds->list, room * sizeof(*list));
        if (list == NULL)
            return _ENOMEM;
        holds->list = list;
        holds->room = room;
    }
    int err = mount_write_begin(mount);
    if (err < 0)
        return err;
    mount_retain(mount);
    holds->list[holds->count++] = mount;
    return 0;
}

static void mount_holds_release(struct mount_holds *holds) {
    for (size_t i = 0; i < holds->count; i++) {
        mount_write_end(holds->list[i]);
        mount_release(holds->list[i]);
    }
    free(holds->list);
    *holds = (struct mount_holds) {0};
}

// mount_lookup for a file system with files of the host, whose mount is held.
// Negative errno otherwise: tmpfs, /proc and the like have no host path.
static int native_lookup(char *path, struct mount_holds *holds, struct mount **origin) {
    struct mount *at;
    *origin = mount_lookup(path, &at);
    int err = (*origin)->fs == &realfs || (*origin)->fs == &fakefs ? mount_hold(holds, at) : _EXDEV;
    mount_release(at);
    if (err < 0)
        mount_release(*origin);
    return err;
}

// The host path of a guest path on a host-backed mount, proven by the walk
// to cross no host link and to lie inside the guest root or a mounted
// folder (realfs_contained_host_path).
static int native_contained_host_path(const char *guest_path, char *out, size_t out_size, struct mount_holds *holds) {
    char path[MAX_PATH];
    if (strlen(guest_path) >= sizeof(path))
        return _ENAMETOOLONG;
    strcpy(path, guest_path);
    struct mount *mount;
    int err = native_lookup(path, holds, &mount);
    if (err < 0)
        return err;
    err = realfs_contained_host_path(mount, path, out, out_size);
    mount_release(mount);
    return err;
}

// The host path a native program is given for a guest path (absolute, or
// relative to the guest's working directory): resolved by the guest walk,
// which follows guest links and "..", then by the host walk, which follows
// nothing and must find the same place. A name that does not exist yet (a file the program is to
// create) gets the host path of its directory with the name appended.
// Returns 0 or a negative errno; nothing outside the guest's tree or its
// mounted folders ever comes back. With holds, the path's mount is held, and
// one that is read-only gives EROFS.
static int native_host_path(const char *guest_path, char *out, size_t out_size, bool allow_new,
        struct mount_holds *holds) {
    if (guest_path == NULL || guest_path[0] == '\0' || out == NULL || out_size == 0)
        return _ENOENT;
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, guest_path, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    err = native_contained_host_path(path, out, out_size, holds);
    if (err != _ENOENT || !allow_new)
        return err;
    char parent[MAX_PATH], host_parent[MAX_PATH];
    const char *leaf;
    if (!native_offload_split_leaf(path, parent, sizeof(parent), &leaf))
        return _ENOENT;
    err = native_contained_host_path(parent, host_parent, sizeof(host_parent), holds);
    if (err < 0)
        return err;
    return native_offload_join(out, out_size, host_parent, leaf) ? 0 : _ENAMETOOLONG;
}

int native_offload_host_path(const char *guest_path, char *out, size_t out_size) {
    return native_host_path(guest_path, out, out_size, true, NULL);
}

static __thread struct mount_holds *handler_holds;

int native_offload_handler_path(const char *guest_path, char *out, size_t out_size) {
    if (handler_holds == NULL)
        return _EINVAL;
    return native_host_path(guest_path, out, out_size, true, handler_holds);
}

bool native_offload_host_writable(const char *host_path) {
    return !fakefs_host_path_read_only(host_path);
}

// The rest of path after dir ("" for dir itself, else starting with "/"),
// or NULL when path is not dir or below it.
static const char *path_below(const char *path, const char *dir) {
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/')
        n--;
    if (strncmp(path, dir, n) != 0 || (path[n] != '/' && path[n] != '\0'))
        return NULL;
    return path + n;
}

int native_offload_guest_dir(const char *host_dir, char *guest_dir, size_t size) {
    const char *root = g_fakefs_mount != NULL ? g_fakefs_mount->source : NULL;
    if (root == NULL || host_dir == NULL || size == 0)
        return NATIVE_DIR_OTHER;
    // The system names the same directory with or without /private.
    const char *rest = path_below(host_dir, root);
    if (rest == NULL && strncmp(host_dir, "/private/var/", 13) == 0)
        rest = path_below(host_dir + 8, root);
    if (rest == NULL && strncmp(root, "/private/var/", 13) == 0)
        rest = path_below(host_dir, root + 8);
    if (rest != NULL) {
        // The database names the root "" and the rest "/a/b".
        while (rest[0] == '/' && rest[1] == '/')
            rest++;
        if (strcmp(rest, "/") == 0)
            rest = "";
        if (strlen(rest) >= size)
            return NATIVE_DIR_OTHER;
        strcpy(guest_dir, rest);
        return NATIVE_DIR_ROOT;
    }
    if (fakefs_bind_mount_resolve_path(host_dir, guest_dir, size))
        return NATIVE_DIR_MOUNTED;
    return NATIVE_DIR_OTHER;
}

int native_offload_guest_entry_type(int where, const char *guest_dir, const char *name, int host_type) {
    if (where == NATIVE_DIR_OTHER || g_fakefs_mount == NULL || name == NULL)
        return host_type;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return host_type;
    char path[MAX_PATH];
    if (snprintf(path, sizeof(path), "%s/%s", guest_dir, name) >= (int) sizeof(path))
        return -1;
    // Links, devices, FIFOs and sockets made in the guest are regular files
    // on the host, and a mounted folder's mount point is a host link: the
    // database has the type the guest sees (as fakefs_readdir does). An
    // entry the database lacks is not the guest's, except in a mounted
    // folder, whose entries are recorded when first looked up (and whose
    // host links are guest links).
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;
    struct ish_stat stat;
    db_begin_read(fs);
    bool known = path_read_stat(fs, path, &stat, NULL);
    db_commit(fs);
    if (known)
        return dirent_type_from_mode(stat.mode);
    return where == NATIVE_DIR_MOUNTED ? host_type : -1;
}

static void native_free_string_array(char **arr) {
    if (!arr) return;
    for (char **p = arr; *p; p++) free(*p);
    free(arr);
}

#ifdef HAS_POSIX_SPAWN
static char **build_native_argv(const char *native_path, size_t argc,
                                const char *packed_argv) {
    char **argv = calloc(argc + 1, sizeof(char *));
    if (!argv) return NULL;

    argv[0] = strdup(native_path);
    if (!argv[0]) { free(argv); return NULL; }
    const char *p = packed_argv;
    p += strlen(p) + 1; // skip guest argv[0]
    for (size_t i = 1; i < argc; i++) {
        argv[i] = strdup(p);
        if (!argv[i]) { native_free_string_array(argv); return NULL; }
        p += strlen(p) + 1;
    }
    argv[argc] = NULL;
    return argv;
}

static char **build_native_envp(const char *packed_envp) {
    // Count original entries
    size_t count = 0;
    const char *p = packed_envp;
    while (*p) { count++; p += strlen(p) + 1; }

    // +2 for DYLD_INSERT_LIBRARIES and FAKEFS_ROOT
    char **envp = calloc(count + 3, sizeof(char *));
    if (!envp) return NULL;

    static const char *skip_prefixes[] = {
        "OPENSSL_armcap=", "PYTHONMALLOC=", "PYTHONDONTWRITEBYTECODE=",
        "DYLD_INSERT_LIBRARIES=", "FAKEFS_ROOT=", // don't pass guest values
        NULL
    };

    size_t j = 0;
    p = packed_envp;
    while (*p) {
        bool skip = false;
        for (const char **sp = skip_prefixes; *sp; sp++) {
            if (strncmp(p, *sp, strlen(*sp)) == 0) { skip = true; break; }
        }
        if (!skip) {
            envp[j] = strdup(p);
            if (!envp[j]) { native_free_string_array(envp); return NULL; }
            j++;
        }
        p += strlen(p) + 1;
    }

    // Inject DYLD_INSERT_LIBRARIES + FAKEFS_ROOT for path redirection.
    // Both fakefs and realfs need this: guest absolute paths must be
    // redirected to the rootfs directory on host.
    const char *root_source = get_root_source();
    if (root_source && dylib_found) {
        char buf[PATH_MAX + 32];
        snprintf(buf, sizeof(buf), "DYLD_INSERT_LIBRARIES=%s", dylib_path);
        envp[j] = strdup(buf);
        if (!envp[j]) { native_free_string_array(envp); return NULL; }
        j++;
        snprintf(buf, sizeof(buf), "FAKEFS_ROOT=%s", root_source);
        envp[j] = strdup(buf);
        if (!envp[j]) { native_free_string_array(envp); return NULL; }
        j++;
    }

    envp[j] = NULL;
    return envp;
}
#endif // HAS_POSIX_SPAWN

// --- Signal mapping ---

static int guest_to_host_signal(int guest_sig) {
    switch (guest_sig) {
        case 1:  return SIGHUP;    case 2:  return SIGINT;
        case 3:  return SIGQUIT;   case 6:  return SIGABRT;
        case 9:  return SIGKILL;   case 13: return SIGPIPE;
        case 14: return SIGALRM;   case 15: return SIGTERM;
        case 17: return SIGCHLD;   case 18: return SIGCONT;
        case 19: return SIGSTOP;   case 20: return SIGTSTP;
        default: return guest_sig;
    }
}

bool native_offload_forward_signal(struct task *task, int sig) {
    if (!task->is_native_proxy || task->native_pid <= 0)
        return false;
    int host_sig = guest_to_host_signal(sig);
    if (host_sig > 0)
        kill(task->native_pid, host_sig);
    return true;
}

// --- Post-exec: scan for new files and register in fakefs DB ---
// Since the dylib redirects all paths transparently, we don't know exactly
// which files were created. We scan directories mentioned in argv for any
// files not yet in the DB.

static void register_file_if_new(struct fakefs_db *fs, const char *guest_path,
                                 const char *host_path) {
    struct stat st;
    if (lstat(host_path, &st) != 0)
        return;
    if (!S_ISREG(st.st_mode))
        return;

    db_begin_write(fs);
    inode_t existing = path_get_inode(fs, guest_path);
    if (existing != 0) {
        db_commit(fs);
        return;
    }

    struct ish_stat ishstat = {
        .mode = S_IFREG | (st.st_mode & 0777),
        .uid  = current->euid,
        .gid  = current->egid,
        .rdev = 0,
    };
    path_create(fs, guest_path, &ishstat);
    db_commit(fs);
    printk("native_offload: registered %s in fakefs\n", guest_path);
}

// A guest path (absolute, or relative to the working directory) as the root
// file system names it, below whichever mount the path is on: the name the
// database has. False for a path on another file system, whose files the
// database does not hold. path has room for MAX_PATH.
static bool native_database_path(const char *guest_path, char *path) {
    if (path_normalize(AT_PWD, guest_path, path, N_SYMLINK_FOLLOW) < 0)
        return false;
    struct mount *origin = mount_lookup(path, NULL);
    bool ours = origin == g_fakefs_mount;
    mount_release(origin);
    return ours;
}

// Scan a single directory (non-recursive) for unregistered files. dir is its
// name in the database.
static void scan_dir_for_new_files(struct fakefs_db *fs, const char *dir) {
    // The files of a folder the app mounted are outside the root's data.
    char host_dir[PATH_MAX];
    if (realfs_contained_host_path(g_fakefs_mount, dir, host_dir, sizeof(host_dir)) < 0)
        return;

    DIR *d = opendir(host_dir);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue; // skip . and ..
        if (ent->d_type != DT_REG && ent->d_type != DT_UNKNOWN) continue;

        char host_path[PATH_MAX], path[MAX_PATH];
        if (!native_offload_join(host_path, sizeof(host_path), host_dir, ent->d_name) ||
                snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int) sizeof(path))
            continue;
        register_file_if_new(fs, path, host_path);
    }
    closedir(d);
}

// The working directory, where programs write by relative names, and the
// directory of every path in the arguments.
static void register_new_files(size_t argc, const char *packed_argv) {
    if (!g_fakefs_mount || !g_fakefs_mount->source) return;
    struct fakefs_db *fs = &g_fakefs_mount->fakefs;

    char cwd[MAX_PATH];
    bool have_cwd = native_database_path(".", cwd);
    if (have_cwd)
        scan_dir_for_new_files(fs, cwd);

    const char *p = packed_argv;
    for (size_t i = 1; i < argc; i++) {
        p += strlen(p) + 1;
        size_t prefix;
        enum native_arg_kind kind = native_offload_split_arg(p, &prefix);
        if (kind != NATIVE_ARG_ABSOLUTE && kind != NATIVE_ARG_RELATIVE)
            continue;
        char path[MAX_PATH], parent[MAX_PATH], host_path[PATH_MAX];
        const char *leaf;
        if (!native_database_path(p + prefix, path) ||
                !native_offload_split_leaf(path, parent, sizeof(parent), &leaf))
            continue;
        if (realfs_contained_host_path(g_fakefs_mount, path, host_path, sizeof(host_path)) == 0)
            register_file_if_new(fs, path, host_path);
        // A name can be a pattern for several files. The database names the
        // root directory "".
        const char *dir = strcmp(parent, "/") == 0 ? "" : parent;
        if (!have_cwd || strcmp(dir, cwd) != 0)
            scan_dir_for_new_files(fs, dir);
    }
}

// --- CWD resolution ---

#ifdef HAS_POSIX_SPAWN
static char *get_host_cwd(int *error, struct mount_holds *holds) {
    *error = _ENOENT;
    if (!current->fs || !current->fs->pwd)
        return NULL;
    char *host_cwd = malloc(PATH_MAX);
    if (!host_cwd) { *error = _ENOMEM; return NULL; }
    // The working directory through the same contained walk as arguments.
    int err = native_host_path(".", host_cwd, PATH_MAX, true, holds);
    if (err < 0) {
        *error = err;
        free(host_cwd);
        return NULL;
    }
    *error = 0;
    return host_cwd;
}

// Holds the mounts of the paths in the arguments, which the program gets as
// they are.
static int hold_argument_mounts(size_t argc, const char *packed_argv, struct mount_holds *holds) {
    const char *p = packed_argv;
    for (size_t i = 1; i < argc; i++) {
        p += strlen(p) + 1;
        size_t prefix;
        enum native_arg_kind kind = native_offload_split_arg(p, &prefix);
        if (kind != NATIVE_ARG_ABSOLUTE && kind != NATIVE_ARG_RELATIVE && kind != NATIVE_ARG_WORD)
            continue;
        char path[MAX_PATH];
        if (path_normalize(AT_PWD, p + prefix, path, N_SYMLINK_FOLLOW) < 0)
            continue;
        struct mount *mount;
        int err = native_lookup(path, holds, &mount);
        if (err == 0)
            mount_release(mount);
        else if (err != _EXDEV)
            return err;
    }
    return 0;
}
#endif // HAS_POSIX_SPAWN

// --- Pipe forwarding for stdout/stderr ---
// Two modes:
// 1. Guest fd mode (iOS): reads from pipe, writes via fd->ops->write (TTY driver)
// 2. Host fd mode (macOS posix_spawn): reads from pipe, writes to host real_fd

struct pipe_fwd {
    int pipe_rd;
    int dest_fd;        // host fd (macOS posix_spawn path)
    struct fd *guest_fd; // guest fd (iOS handler path), NULL if using dest_fd
    // The file written, when the one who started the command is not root: it
    // then loses its set-user-ID bit, as with a write of that user's. This
    // thread has no task to ask.
    struct fd *drop_priv;
    bool exact;          // NATIVE_HANDLER_EXACT_OUTPUT
    atomic_bool *stop;   // exact mode: set once the handler has returned
    // Exact mode: host paths shown as typed (map_output). Owned by the
    // handler's caller, which joins this thread before freeing them.
    const struct native_path_pair *pairs;
    unsigned pair_count;
};

#define EXACT_DRAIN_MS 2000
#define EXACT_POLL_MS 100

// On Darwin a clock that stops while the phone sleeps (CLOCK_UPTIME_RAW, as
// mach_absolute_time), so that a stall or a drain deadline does not count
// that time; CLOCK_MONOTONIC there goes on during sleep.
static long long monotonic_ms(void) {
#ifdef __APPLE__
    return (long long) (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
#endif
}

// Forwarders inside a guest write, and since when the first of them is.
static atomic_int writers_waiting;
static atomic_llong writers_waiting_since;

long long native_offload_output_stalled_ms(void) {
    long long since = atomic_load(&writers_waiting_since);
    if (atomic_load(&writers_waiting) == 0 || since == 0)
        return 0;
    long long now = monotonic_ms();
    return now > since ? now - since : 0;
}

static ssize_t forward_write(struct pipe_fwd *fwd, const char *buf, size_t len) {
    if (fwd->drop_priv)
        fd_priv_drop(fwd->drop_priv);
    ssize_t w;
    if (fwd->guest_fd && fd_rw_allowed(fwd->guest_fd, true) < 0) {
        errno = EBADF;
        w = -1;
    } else {
        w = fwd->guest_fd ? fwd->guest_fd->ops->write(fwd->guest_fd, buf, len) :
            write(fwd->dest_fd, buf, len);
    }
    int saved = errno;
    // Set again during the write.
    if (fwd->drop_priv)
        fd_priv_drop(fwd->drop_priv);
    errno = saved;
    return w;
}

static void pipe_fwd_free(struct pipe_fwd *fwd) {
    if (fwd->guest_fd)
        fd_close(fwd->guest_fd);
    if (fwd->drop_priv)
        fd_close(fwd->drop_priv);
    free(fwd);
}

// Writes every byte unless the destination fails for good. Interrupted and
// would-block writes are retried until the drain deadline, if one is set.
static bool forward_write_exact(struct pipe_fwd *fwd, const char *buf, size_t len,
        const long long *deadline) {
    while (len > 0) {
        ssize_t w;
        bool retry;
        if (fwd->guest_fd) {
            if (atomic_fetch_add(&writers_waiting, 1) == 0)
                atomic_store(&writers_waiting_since, monotonic_ms());
            w = forward_write(fwd, buf, len);
            if (atomic_fetch_sub(&writers_waiting, 1) == 1)
                atomic_store(&writers_waiting_since, 0);
            retry = w == _EINTR || w == _EAGAIN;
        } else {
            w = forward_write(fwd, buf, len);
            retry = w < 0 && (errno == EINTR || errno == EAGAIN);
        }
        if (retry) {
            if (*deadline && monotonic_ms() > *deadline) return false;
            usleep(1000);
            continue;
        }
        if (w <= 0) return false;
        buf += w;
        len -= (size_t) w;
    }
    return true;
}

struct forward_emit {
    struct pipe_fwd *fwd;
    const long long *deadline;
    bool broken;
};

static void forward_emit_piece(const char *piece, size_t length, void *data) {
    struct forward_emit *emit = data;
    if (!emit->broken && !forward_write_exact(emit->fwd, piece, length, emit->deadline))
        emit->broken = true;
}

#define LOG_HOLD_MAX 2048

// The app's log lines are taken out first (native_offload_drop_log), then
// host paths are shown as typed; each stage may hold back the end of what
// was read until more output decides. Returns how many bytes at the end of
// buf stay held.
static size_t forward_exact_chunk(struct pipe_fwd *fwd, struct forward_emit *emit, const char *tag,
        char *buf, size_t total, bool final, bool release_log) {
    size_t kept = total;
    size_t log_held = native_offload_drop_log(tag, buf, &kept, final || release_log, LOG_HOLD_MAX);
    size_t ready = kept - log_held, map_held = 0;
    if (fwd->pair_count == 0)
        forward_emit_piece(buf, ready, emit);
    else
        map_held = native_offload_map_output(fwd->pairs, fwd->pair_count, buf, ready, final,
                forward_emit_piece, emit);
    size_t held = map_held + log_held;
    memmove(buf, buf + kept - held, held);
    return held;
}

static void forward_exact(struct pipe_fwd *fwd) {
    // Held back at most: the longest host path, and a log line in progress.
    size_t longest = 0;
    for (unsigned k = 0; k < fwd->pair_count; k++)
        if (fwd->pairs[k].from_length > longest)
            longest = fwd->pairs[k].from_length;
    size_t held = 0;
    char *buf = malloc(4096 + longest + LOG_HOLD_MAX);
    if (buf == NULL) {
        // Forwarded as the program wrote it.
        char plain[4096];
        for (;;) {
            ssize_t n = read(fwd->pipe_rd, plain, sizeof(plain));
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) break;
            forward_write_exact(fwd, plain, (size_t) n, &(long long) {0});
        }
        return;
    }
    char tag[64];
#ifdef __APPLE__
    snprintf(tag, sizeof(tag), "%s[%d:", getprogname(), (int) getpid());
#else
    snprintf(tag, sizeof(tag), "ish[%d:", (int) getpid());
#endif
    long long deadline = 0;
    struct forward_emit emit = {.fwd = fwd, .deadline = &deadline}; // keeps draining once broken
    for (;;) {
        if (!deadline && atomic_load(fwd->stop))
            deadline = monotonic_ms() + EXACT_DRAIN_MS;
        if (deadline && monotonic_ms() > deadline) break;
        struct pollfd ready = {.fd = fwd->pipe_rd, .events = POLLIN};
        int r = poll(&ready, 1, EXACT_POLL_MS);
        if (r < 0 && errno != EINTR) break;
        if (r == 0 && held > 0) {
            // A log line is written whole: what waited a poll interval is
            // the program's, unless it may be a host path.
            held = forward_exact_chunk(fwd, &emit, tag, buf, held, false, true);
            continue;
        }
        if (r <= 0) continue;
        ssize_t n = read(fwd->pipe_rd, buf + held, 4096);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) break;
        held = forward_exact_chunk(fwd, &emit, tag, buf, held + (size_t) n, false, false);
    }
    if (held > 0)
        forward_exact_chunk(fwd, &emit, tag, buf, held, true, true);
    free(buf);
}

static void *pipe_forward_thread(void *arg) {
    struct pipe_fwd *fwd = arg;
    if (fwd->exact) {
        forward_exact(fwd);
        close(fwd->pipe_rd);
        pipe_fwd_free(fwd);
        return NULL;
    }
    char buf[4096];
    ssize_t n;
    while ((n = read(fwd->pipe_rd, buf, sizeof(buf))) > 0) {
        // Replace \r not followed by \n with \n (progress bar lines)
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\r') {
                if (i + 1 < n && buf[i + 1] == '\n')
                    continue; // \r\n is fine, keep both
                buf[i] = '\n';
            }
        }
        if (fwd->guest_fd && fwd->guest_fd->ops->write) {
            // iOS path: write through guest fd ops (TTY driver → Terminal UI)
            ssize_t written = 0;
            while (written < n) {
                ssize_t w = forward_write(fwd, buf + written, n - written);
                if (w <= 0) break;
                written += w;
            }
        } else {
            // macOS path: write to host real_fd
            ssize_t written = 0;
            while (written < n) {
                ssize_t w = forward_write(fwd, buf + written, n - written);
                if (w <= 0) {
                    if (w < 0 && errno == EINTR) continue;
                    break;
                }
                written += w;
            }
        }
    }
    close(fwd->pipe_rd);
    pipe_fwd_free(fwd);
    return NULL;
}

// Transfer pipe_rd ownership only on successful thread creation. The caller
// still owns it on every failure, including a failed pthread_create.
static int start_pipe_forward(int pipe_rd, struct fd *guest, bool use_guest_ops,
        pthread_t *tid, atomic_bool *stop, const struct native_path_pair *pairs, unsigned pair_count) {
    struct pipe_fwd *fwd = malloc(sizeof(*fwd));
    if (!fwd) return _ENOMEM;
    *fwd = (struct pipe_fwd) {
        .pipe_rd = pipe_rd, .dest_fd = use_guest_ops ? -1 : guest->real_fd,
        .guest_fd = use_guest_ops ? fd_retain(guest) : NULL,
        .drop_priv = fs_superuser() ? NULL : fd_retain(guest),
        .exact = stop != NULL, .stop = stop,
        .pairs = stop != NULL ? pairs : NULL, .pair_count = stop != NULL ? pair_count : 0,
    };
    int err = pthread_create(tid, NULL, pipe_forward_thread, fwd);
    if (err) {
        pipe_fwd_free(fwd);
        errno = err; // pthread APIs return errno values rather than setting it.
        return errno_map();
    }
    return 0;
}

// Snapshot only stdio that survives exec, with references held until cleanup.
// An undersized fdtable and CLOEXEC stdio must not become stale borrowed fds.
static void retain_exec_stdio(struct fd *stdio[3]) {
    lock(&current->files->lock);
    for (unsigned i = 0; i < 3; i++) {
        struct fd *fd = fdtable_get(current->files, i);
        if (fd && !bit_test(i, current->files->cloexec)) stdio[i] = fd_retain(fd);
    }
    unlock(&current->files->lock);
}

struct offload_pipe {
    int ends[2];
    pthread_t thread;
    bool started;
    bool exact;
    atomic_bool stop;
    const struct native_path_pair *pairs; // exact only; outlives the forwarder
    unsigned pair_count;
};

static void finish_offload_pipe(struct offload_pipe *pipe) {
    if (pipe->ends[1] >= 0) close(pipe->ends[1]);
    atomic_store(&pipe->stop, true);
    if (pipe->started) {
        // No output was produced on a setup failure, so EOF releases the reader.
        // Successful handlers still require a separate bounded-sink contract.
        int err = pthread_join(pipe->thread, NULL);
        if (err) die("native_offload: cannot join owned forwarder: %s", strerror(err));
    } else if (pipe->ends[0] >= 0) {
        close(pipe->ends[0]);
    }
    pipe->ends[0] = pipe->ends[1] = -1;
    pipe->started = false;
}

static int prepare_offload_pipe(struct offload_pipe *out, struct fd *guest,
        bool use_guest_ops) {
    if (!guest) return 0;
    if (pipe(out->ends) < 0) return errno_map();
    for (unsigned i = 0; i < 2; i++) {
        // Reserve stdio numbers for spawn actions, even if host 0/1/2 were
        // closed. Internal endpoints must never survive an unrelated exec.
        if (out->ends[i] < 3) {
            int moved = fcntl(out->ends[i], F_DUPFD_CLOEXEC, 3);
            if (moved < 0) return errno_map();
            close(out->ends[i]);
            out->ends[i] = moved;
        } else if (fcntl(out->ends[i], F_SETFD, FD_CLOEXEC) < 0) {
            return errno_map();
        }
    }
    int err = start_pipe_forward(out->ends[0], guest, use_guest_ops, &out->thread,
        out->exact ? &out->stop : NULL, out->pairs, out->pair_count);
    if (err < 0) return err;
    out->started = true;
    return 0;
}

// --- Exec semantics (shared by posix_spawn and in-process handler) ---

// The part of an execve that can fail, called while the caller can still
// give up: as a guest execve, the other threads end (before the
// close-on-exec descriptors close), and the signal actions become the
// process's own. A group exit or another thread's execve already under way
// is _EAGAIN: this thread is being ended, and nothing has changed.
static int begin_exec_semantics(void) {
    int err = exec_end_other_threads();
    if (err < 0)
        return err;
    // Another thread may have set a seccomp filter for this one too since
    // native_offload_lookup_exec looked. Now none is left that could: the
    // guest's own file runs instead, under the filter.
    if (current->seccomp_mode != 0)
        return _ENOEXEC;
    return sighand_unshare();
}

// The rest, once begin_exec_semantics has succeeded.
static void apply_exec_semantics(const char *guest_file) {
    lock(&current->general_lock);
    const char *base = strrchr(guest_file, '/');
    base = base ? base + 1 : guest_file;
    strncpy(current->comm, base, sizeof(current->comm));
    unlock(&current->general_lock);
    update_thread_name();

    // A new program: neither a message queue nor the end of a child signals
    // it as the one before it asked.
    ipc_exec_group(current->group);
    lock(&pids_lock);
    current->group->exec_count++;
    unlock(&pids_lock);

    current->did_exec = true;
    vfork_notify(current);
    fdtable_do_cloexec(current->files);

    if (current->sighand) {
        lock(&current->sighand->lock);
        for (int sig = 0; sig < NUM_SIGS; sig++) {
            struct sigaction_ *action = &current->sighand->action[sig];
            if (action->handler != SIG_IGN_)
                action->handler = SIG_DFL_;
        }
        current->altstack = 0;
        current->altstack_size = 0;
        unlock(&current->sighand->lock);
    }
}

// --- In-process handler execution (works on both macOS and iOS) ---

// Host stdin is passed only for a guest fd really backed by a host pipe,
// regular file or socket. Other guest fds have no meaningful real_fd: it is
// zero-filled for in-memory fds, and a device node keeps the host fd of its
// placeholder file.
static int host_backed_stdin(struct fd *fd) {
    if (!fd || fd_pipe(fd) != NULL || fd->real_fd < 3 || !fd->mount || !fd->mount->fs || !fd->mount->fs->fstat)
        return -1;
    struct statbuf guest;
    struct stat host;
    if (fd->mount->fs->fstat(fd, &guest) < 0 || fstat(fd->real_fd, &host) < 0)
        return -1;
    unsigned type = guest.mode & S_IFMT;
    if (type != (unsigned) (host.st_mode & S_IFMT))
        return -1;
    return type == S_IFREG || type == S_IFIFO || type == S_IFSOCK ? fd->real_fd : -1;
}

// The guest working directory's host directory, opened by the contained
// walk (no host link followed). Returns a descriptor or a negative errno;
// tmpfs, /proc and the like have none.
static int native_host_cwd_fd(struct mount_holds *holds) {
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, ".", path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct mount *mount;
    err = native_lookup(path, holds, &mount);
    if (err < 0)
        return err;
    int fd = realfs_host_openat(mount, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    mount_release(mount);
    return fd;
}

// A word passed as text is opened, if the program opens it, in the guest
// working directory's host directory (the run's working directory). It must
// not be a host link there, which the program would follow.
static bool native_word_is_host_link(int cwd_fd, const char *word) {
    struct stat info;
    return fstatat(cwd_fd, word, &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(info.st_mode);
}

// A name that exists relative to the process's own working directory (the
// app's): a thread of the program that does not work in the run's
// directory, such as one a system library made, would open it there (F4).
static bool native_name_in_app_cwd(const char *name, size_t length) {
    char component[MAX_NAME + 1];
    size_t n = 0;
    while (n < length && name[n] != '/')
        n++;
    if (n == 0 || n > MAX_NAME || (n == 1 && name[0] == '.'))
        return false;
    memcpy(component, name, n);
    component[n] = '\0';
    struct stat info;
    return fstatat(AT_FDCWD, component, &info, AT_SYMLINK_NOFOLLOW) == 0;
}

static bool native_has_glob(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (s[i] == '*' || s[i] == '?' || s[i] == '[')
            return true;
    return false;
}

// Whether a relative piece of text, opened by the program from the run's
// directory, would cross a host link: each component is looked at without
// following anything, down to the first that does not exist; a component
// with glob characters is matched against its directory's entries, and any
// link among the matches counts (F3).
static bool native_piece_crosses_link(int cwd_fd, const char *piece, size_t length) {
    int dir = dup(cwd_fd);
    if (dir < 0)
        return true;
    bool crosses = false;
    size_t start = 0;
    while (start < length) {
        size_t end = start;
        while (end < length && piece[end] != '/')
            end++;
        size_t n = end - start;
        bool last = end >= length;
        if (n == 0 || (n == 1 && piece[start] == '.')) {
            start = end + 1;
            continue;
        }
        if (n > MAX_NAME) {
            crosses = true;
            break;
        }
        char component[MAX_NAME + 1];
        memcpy(component, piece + start, n);
        component[n] = '\0';
        if (native_has_glob(component, n)) {
            int list = dup(dir);
            DIR *entries = list >= 0 ? fdopendir(list) : NULL;
            if (entries == NULL) {
                if (list >= 0)
                    close(list);
                crosses = true;
                break;
            }
            struct dirent *entry;
            while (!crosses && (entry = readdir(entries)) != NULL) {
                struct stat info;
                if (fnmatch(component, entry->d_name, FNM_PERIOD) == 0 &&
                        fstatat(dir, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(info.st_mode))
                    crosses = true;
            }
            closedir(entries);
            break; // what the pattern matches is not walked further
        }
        struct stat info;
        if (fstatat(dir, component, &info, AT_SYMLINK_NOFOLLOW) < 0)
            break; // nothing there: nothing to follow
        if (S_ISLNK(info.st_mode)) {
            crosses = true;
            break;
        }
        if (last || !S_ISDIR(info.st_mode))
            break;
        int next = openat(dir, component, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) {
            crosses = true;
            break;
        }
        close(dir);
        dir = next;
        start = end + 1;
    }
    close(dir);
    return crosses;
}

struct native_text_check {
    int cwd_fd;
    bool unsafe;
};

static bool native_text_piece_ok(const char *piece, size_t length, void *data) {
    struct native_text_check *check = data;
    if (native_piece_crosses_link(check->cwd_fd, piece, length) || native_name_in_app_cwd(piece, length)) {
        check->unsafe = true;
        return false;
    }
    return true;
}

// Text a declared program gets as it is: every piece between separators
// stays inside the run's directory as the program would resolve it, and
// names nothing in the app's own directory.
static bool native_text_safe_here(int cwd_fd, const char *text) {
    struct native_text_check check = {.cwd_fd = cwd_fd};
    native_offload_text_tokens(text, native_text_piece_ok, &check);
    return !check.unsafe;
}

// Whether a URL in arg names the phone's device services: the rules of
// native_offload_url_refused, with the phone's interface addresses (its
// Wi-Fi address names it too). When they cannot be read, any URL is refused.
static bool native_url_names_device(const char *arg) {
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) < 0)
        return true;
    size_t count = 0;
    for (struct ifaddrs *i = list; i != NULL; i = i->ifa_next)
        count++;
    struct net_policy_addr *locals = calloc(count ? count : 1, sizeof(*locals));
    bool refused = true;
    if (locals != NULL) {
        size_t n = 0;
        for (struct ifaddrs *i = list; i != NULL; i = i->ifa_next) {
            if (i->ifa_addr == NULL)
                continue;
            if (i->ifa_addr->sa_family == AF_INET) {
                locals[n].family = AF_INET;
                memcpy(locals[n++].bytes, &((struct sockaddr_in *) i->ifa_addr)->sin_addr, 4);
            } else if (i->ifa_addr->sa_family == AF_INET6) {
                locals[n].family = AF_INET6;
                memcpy(locals[n++].bytes, &((struct sockaddr_in6 *) i->ifa_addr)->sin6_addr, 16);
            }
        }
        refused = native_offload_arg_names_device(arg, locals, n);
        free(locals);
    }
    freeifaddrs(list);
    return refused;
}

// The argument the program gets for guest argument i, or NULL with *err set
// (the run is refused, or out of memory).
// With a grammar, role and grammar_prefix are what native_offload_grammar_roles
// found for it; otherwise role is -1.
static char *native_handler_arg(const struct offload_entry *entry, int cwd_fd, int argc,
        const char *const *args, int i, int role, size_t grammar_prefix, struct mount_holds *holds, int *err) {
    const char *arg = args[i];
    size_t prefix = 0;
    enum native_arg_kind kind;
    *err = _ENOMEM;
    if (role == NATIVE_ROLE_TEXT && entry->text_unchecked)
        return strdup(arg); // declared as text the program never opens
    if (role == NATIVE_ROLE_PATH) {
        // A path as the program reads it: "-" is its standard input, and a
        // name starting with "-" (after "--") is a name, not an option.
        prefix = grammar_prefix;
        const char *value = arg + prefix;
        if (strcmp(value, "-") == 0 || value[0] == '\0')
            return strdup(arg);
        kind = value[0] == '/' ? NATIVE_ARG_ABSOLUTE :
            native_offload_is_word(value) ? NATIVE_ARG_WORD : NATIVE_ARG_RELATIVE;
    } else if (role == NATIVE_ROLE_TEXT) {
        if (!native_offload_text_allowed(arg) || !native_text_safe_here(cwd_fd, arg)) {
            *err = _EACCES;
            return NULL;
        }
        return strdup(arg);
    } else if (entry->path_args) {
        if (!native_offload_arg_declared((const char *const *) entry->path_options, entry->path_positions,
                entry->path_position_count, argc, args, i, &prefix)) {
            // Text by declaration: passed as it is, unless it names a place
            // outright ("/x", "movie=/x", "-o../x"), or a piece of it would
            // cross a host link from the run's directory ("movie=L/x") or
            // names something in the app's directory.
            if (!native_offload_text_allowed(arg) || !native_text_safe_here(cwd_fd, arg)) {
                *err = _EACCES;
                return NULL;
            }
            return strdup(arg);
        }
        size_t inner;
        kind = native_offload_split_arg(arg + prefix, &inner);
        prefix += inner;
    } else {
        kind = native_offload_split_arg(arg, &prefix);
    }
    if (kind == NATIVE_ARG_KEEP)
        return strdup(arg);
    // Every guest path, also in an option or a file: URL, goes through the
    // contained walk and the program gets the host path it found; one that
    // cannot be resolved inside the guest's tree refuses the run (see
    // native_offload_policy.h).
    if (kind == NATIVE_ARG_REFUSE) {
        *err = _EACCES;
        return NULL;
    }
    const char *path = arg + prefix;
    char host_path[PATH_MAX];
    // A word that names nothing stays text (a value such as "4"); a path may
    // name a file the program is to create.
    int resolved = native_host_path(path, host_path, sizeof(host_path), kind != NATIVE_ARG_WORD, holds);
    enum native_arg_action action = native_offload_path_action(kind, resolved);
    // A word that names something the walk could not take (a host link
    // leading out, a read-only mount) is no text: refuse. Nor is one that is a host link in the
    // working directory although the guest sees nothing there.
    if (action == NATIVE_ARG_PASS) {
        struct statbuf stat;
        if (generic_statat(AT_PWD, path, &stat, false) != _ENOENT || native_word_is_host_link(cwd_fd, path) ||
                (native_has_glob(path, strlen(path)) && !native_text_safe_here(cwd_fd, path)))
            action = NATIVE_ARG_REFUSE_RUN;
        // A thread the run's directory does not reach would open the word
        // in the app's directory: it must name nothing there (F4).
        if (native_name_in_app_cwd(path, strlen(path)))
            action = NATIVE_ARG_REFUSE_RUN;
    }
    if (action == NATIVE_ARG_REFUSE_RUN) {
        *err = resolved < 0 ? resolved : _EACCES;
        return NULL;
    }
    if (action == NATIVE_ARG_PASS)
        return strdup(arg);
    size_t host_length = strlen(host_path);
    // Output shown as typed: "dir/" stays "dir/" (the program joins names
    // to it as given), so its host path keeps the slash.
    bool slash = entry->map_output && path[0] != '\0' && path[strlen(path) - 1] == '/' &&
        host_length > 0 && host_path[host_length - 1] != '/';
    char *out = malloc(prefix + host_length + slash + 1);
    if (out != NULL) {
        memcpy(out, arg, prefix);
        memcpy(out + prefix, host_path, host_length + 1);
        if (slash)
            memcpy(out + prefix + host_length, "/", 2);
    }
    return out;
}

static __thread const char *handler_envp;
static __thread bool handler_tty[3];

const char *native_offload_handler_getenv(const char *name) {
    size_t n = name != NULL ? strlen(name) : 0;
    for (const char *p = handler_envp; n > 0 && p != NULL && *p; p += strlen(p) + 1)
        if (strncmp(p, name, n) == 0 && p[n] == '=')
            return p + n + 1;
    return NULL;
}

bool native_offload_handler_isatty(int fd) {
    return fd >= 0 && fd < 3 && handler_tty[fd];
}

// What a context handler asked its task to execute once it returns
// (native_offload_handler_then_exec), instead of ending.
struct handler_next_exec {
    char *path;
    char *argv; // NUL-separated
    size_t argc;
    char *envp; // NUL-separated, ending with an empty string
    bool as_root;
};
static __thread bool handler_running;
static __thread struct handler_next_exec *handler_next;

static void handler_next_free(struct handler_next_exec *next) {
    if (next == NULL)
        return;
    free(next->path);
    free(next->argv);
    free(next->envp);
    free(next);
}

// Joins strings, each with its NUL, plus a final empty string when
// terminate is set. NULL when out of memory.
static char *join_strings(const char *const *list, size_t *count, bool terminate) {
    size_t size = 1, n = 0;
    for (; list[n] != NULL; n++)
        size += strlen(list[n]) + 1;
    char *out = malloc(size);
    if (out == NULL)
        return NULL;
    char *p = out;
    for (size_t i = 0; i < n; i++) {
        size_t length = strlen(list[i]) + 1;
        memcpy(p, list[i], length);
        p += length;
    }
    if (terminate)
        *p = '\0';
    if (count != NULL)
        *count = n;
    return out;
}

int native_offload_handler_then_exec(const char *path, const char *const *argv, const char *const *envp,
        bool as_root) {
    if (!handler_running || handler_next != NULL || path == NULL || path[0] != '/' || argv == NULL ||
            argv[0] == NULL || envp == NULL)
        return -1;
    struct handler_next_exec *next = calloc(1, sizeof(*next));
    if (next == NULL)
        return -1;
    next->path = strdup(path);
    next->argv = join_strings(argv, &next->argc, false);
    next->envp = join_strings(envp, NULL, true);
    next->as_root = as_root;
    if (next->path == NULL || next->argv == NULL || next->envp == NULL) {
        handler_next_free(next);
        return -1;
    }
    handler_next = next;
    return 0;
}

// Runs what the handler asked for. With as_root the task gets the ids of
// root first, and the program starts in secure mode. Returns 0 once the new
// program is in place; on an error the caller ends the task, so the program
// that executed the handler never runs again with raised ids.
static int handler_next_run(struct handler_next_exec *next) {
    if (next->as_root) {
        // A tracer could change the raised program; a task that gave up
        // raising its ids keeps that promise.
        if (current->ptrace.traced || current->no_new_privs)
            return _EPERM;
        // A process of the user that shares the descriptor table or the
        // root, working directory and umask (CLONE_FILES, CLONE_FS) must not
        // reach into the raised program: both become this task's own first.
        int unshared = exec_unshare_files_fs(true);
        if (unshared < 0)
            return unshared;
        // As sudo does: the raised program keeps standard input, output
        // and error only (the rest close at the exec below), and the files
        // it makes are not writable by group or others unless it asks.
        struct fdtable *table = current->files;
        lock(&table->lock);
        for (fd_t f = 3; (unsigned) f < table->size; f++)
            if (table->files[f] != NULL)
                bit_set(f, table->cloexec);
        unlock(&table->lock);
        current->fs->umask |= 022;
        current->uid = current->euid = current->suid = current->fsuid = 0;
        current->gid = current->egid = current->sgid = current->fsgid = 0;
        current->ngroups = 0;
    }
    exec_force_secure = next->as_root;
    int err = do_execve(next->path, next->argc, next->argv, next->envp);
    exec_force_secure = false;
    return err;
}

// Whether a guest descriptor is a terminal: TCGETS works on it, as isatty
// asks.
static bool guest_fd_isatty(struct fd *fd) {
    if (fd == NULL || fd->ops == NULL || fd->ops->ioctl_size == NULL || fd->ops->ioctl == NULL)
        return false;
    ssize_t size = fd->ops->ioctl_size(TCGETS_);
    char termios[256];
    if (size <= 0 || (size_t) size > sizeof(termios))
        return false;
    return fd->ops->ioctl(fd, TCGETS_, termios) == 0;
}

static bool env_set(const char *envp, const char *name) {
    size_t n = strlen(name);
    for (const char *p = envp; p && *p; p += strlen(p) + 1)
        if (strncmp(p, name, n) == 0 && p[n] == '=')
            return true;
    return false;
}

// Adds from -> to, copying both, unless from is empty. False without memory.
static bool add_pair(struct native_path_pair *pairs, unsigned *count, const char *from, const char *to) {
    if (from[0] == '\0')
        return true;
    char *f = strdup(from), *t = strdup(to);
    if (f == NULL || t == NULL) {
        free(f);
        free(t);
        return false;
    }
    pairs[*count] = (struct native_path_pair) {f, t, strlen(f), strlen(t)};
    (*count)++;
    return true;
}

static void free_pairs(struct native_path_pair *pairs, unsigned count) {
    for (unsigned k = 0; pairs != NULL && k < count; k++) {
        free((char *) pairs[k].from);
        free((char *) pairs[k].to);
    }
    free(pairs);
}

static int exec_handler(const struct offload_entry *entry, const char *guest_file,
                        size_t argc, const char *argv, const char *envp) {
    native_handler_func handler = entry ? entry->handler : NULL;
    bool exact = entry && (entry->flags & NATIVE_HANDLER_EXACT_OUTPUT);
    bool guest_args = entry && (entry->flags & NATIVE_HANDLER_GUEST_ARGS);
    if (!entry || !(handler || entry->context_handler) || !guest_file || !argv || argc == 0 || argc > INT_MAX ||
            argc > SIZE_MAX / sizeof(char *) - 1) return _EINVAL;
    // A handler without NATIVE_HANDLER_GUEST_ARGS reads and writes host files
    // with no guest permission check (a native program recursing through a
    // folder): only root, which those checks would not stop, may run one.
    // Anyone else gets the guest file (for a placeholder, the guest's own
    // program of the same name).
    if (!guest_args && current->euid != 0)
        return _ENOEXEC;
    const char *root_source = get_root_source();
    bool host_paths = !guest_args && root_source;
    bool grammar = host_paths && entry->path_args && entry->operands != 0;
    char **handler_argv = calloc(argc + 1, sizeof(char *));
    const char **args = calloc(argc + 1, sizeof(char *));
    unsigned char *roles = grammar ? calloc(argc + 1, 1) : NULL;
    size_t *prefixes = grammar ? calloc(argc + 1, sizeof(size_t)) : NULL;
    bool map = grammar && entry->map_output && exact;
    struct native_path_pair *pairs = map ? calloc(argc + 2, sizeof(*pairs)) : NULL;
    unsigned pair_count = 0;
    struct fd *stdio[3] = {0};
    struct offload_pipe output[2] = {
        {.ends = {-1, -1}, .exact = exact}, {.ends = {-1, -1}, .exact = exact},
    };
    int cwd_fd = -1, saved_cwd = -1;
    struct mount_holds holds = {0};
    bool accepted = false;
    int err = _ENOMEM;
    if (!handler_argv || !args || (grammar && (!roles || !prefixes)) || (map && !pairs)) goto rollback;
    const char *p = argv;
    for (size_t i = 0; i < argc; i++) {
        args[i] = p;
        p += strlen(p) + 1;
    }
    // Declined before anything is committed: the caller runs the guest file
    // (for a placeholder, the guest's own program of the same name).
    if (grammar) {
        struct native_grammar g = {
            .path_options = (const char *const *) entry->path_options,
            .value_options = (const char *const *) entry->value_options,
            .pattern_options = (const char *const *) entry->pattern_options,
            .decline_options = (const char *const *) entry->decline_options,
            .operands = entry->operands,
        };
        err = _ENOEXEC;
        if (!native_offload_grammar_roles(&g, (int) argc, args, roles, prefixes))
            goto rollback;
        for (char *const *name = entry->decline_env; *name != NULL; name++)
            if (env_set(envp, *name))
                goto rollback;
        // A path the output could not show as typed (in a JSON string).
        for (size_t i = 1; entry->map_output && i < argc; i++)
            if (roles[i] == NATIVE_ROLE_PATH && !native_offload_path_showable(args[i] + prefixes[i]))
                goto rollback;
    }
    if (entry->context_accept && !entry->context_accept(entry->context, argc > 1 ? args[1] : NULL)) {
        err = _ENOEXEC;
        goto rollback;
    }
    accepted = entry->context_accept != NULL;
    // The program runs with the guest working directory's host directory as
    // the working directory of its thread, never the process's: a name it
    // opens as it is resolves where the guest's would. No host directory
    // (tmpfs, /proc): no run, as a name would resolve elsewhere. Nor on a
    // mount that is read-only, which the program would write to.
    if (host_paths) {
        cwd_fd = native_host_cwd_fd(&holds);
        if (cwd_fd < 0) { err = cwd_fd; cwd_fd = -1; goto rollback; }
    }
    for (size_t i = 0; i < argc; i++) {
        bool unchecked = grammar && i > 0 && roles[i] == NATIVE_ROLE_TEXT && entry->text_unchecked;
        // The program's own sockets are outside the guest network policy:
        // no URL argument may name the phone's device services (F5). Text
        // declared never opened is no URL the program uses.
        if (host_paths && i > 0 && !unchecked && !sock_device_services_allowed() &&
                strstr(args[i], "://") != NULL && native_url_names_device(args[i])) {
            err = _EPERM;
            goto rollback;
        }
        if (host_paths && i > 0) {
            handler_argv[i] = native_handler_arg(entry, cwd_fd, (int) argc, args, (int) i,
                    grammar ? roles[i] : -1, grammar ? prefixes[i] : 0, &holds, &err);
        } else {
            handler_argv[i] = strdup(args[i]);
            err = _ENOMEM;
        }
        if (!handler_argv[i]) goto rollback;
        if (map && i > 0 && roles[i] == NATIVE_ROLE_PATH && strcmp(handler_argv[i], args[i]) != 0 &&
                !add_pair(pairs, &pair_count, handler_argv[i] + prefixes[i], args[i] + prefixes[i])) {
            err = _ENOMEM;
            goto rollback;
        }
    }
    // Any other host path in the guest's root (a file the program found on
    // its own, such as an ignore file in a parent directory) as its guest path.
    if (map) {
        char root[PATH_MAX];
        if (snprintf(root, sizeof(root), "%s/", root_source) < (int) sizeof(root) &&
                !add_pair(pairs, &pair_count, root, "/")) {
            err = _ENOMEM;
            goto rollback;
        }
    }
    output[0].pairs = output[1].pairs = pairs;
    output[0].pair_count = output[1].pair_count = pair_count;
    retain_exec_stdio(stdio);
    if (stdio[1] && !stdio[1]->ops->write) { err = _EBADF; goto rollback; }
    if (stdio[2] && !stdio[2]->ops->write) { err = _EBADF; goto rollback; }
    err = prepare_offload_pipe(&output[0], stdio[1], true);
    if (err < 0) goto rollback;
    err = prepare_offload_pipe(&output[1], stdio[2], true);
    if (err < 0) goto rollback;
    err = begin_exec_semantics();
    if (err < 0) goto rollback;
    // As Linux does at every execve, the descriptor table becomes the
    // program's own; so do the root, working directory and umask, as for a
    // program that raises its ids. A handler may ask before it raises (sudo):
    // what it showed (the working folder) must be what the raised program
    // gets, so no process sharing them (CLONE_FILES, CLONE_FS) may change
    // them while it asks.
    err = exec_unshare_files_fs(true);
    if (err < 0) goto rollback;
    if (cwd_fd >= 0) {
        if (thread_cwd_enter(cwd_fd, &saved_cwd) < 0) { err = errno_map(); goto rollback; }
        close(cwd_fd);
        cwd_fd = -1;
    }
    // No fallible setup remains. CLOEXEC stdio was excluded from the snapshot.
    apply_exec_semantics(guest_file);
    int stdin_fd = host_backed_stdin(stdio[0]), feed_err;
    // A guest pipe reaches the program through a host one.
    struct pipe_feed *feed = stdio[0] != NULL && fd_pipe(stdio[0]) != NULL ?
        pipe_feed_start(stdio[0], &stdin_fd, &feed_err) : NULL;
    handler_envp = envp;
    handler_holds = &holds;
    for (unsigned i = 0; i < 3; i++)
        handler_tty[i] = guest_fd_isatty(stdio[i]);
    current->in_handler = true;
    handler_running = entry->context_handler != NULL;
    int ret = entry->context_handler ?
        entry->context_handler(entry->context, guest_file, (int)argc, handler_argv,
            stdin_fd, output[0].ends[1], output[1].ends[1]) :
        handler((int)argc, handler_argv, stdin_fd, output[0].ends[1], output[1].ends[1]);
    handler_envp = NULL;
    handler_holds = NULL;
    current->in_handler = false;
    handler_running = false;
    if (feed != NULL)
        pipe_feed_stop(feed);
    struct handler_next_exec *next = handler_next;
    handler_next = NULL;
    if (host_paths)
        thread_cwd_leave(saved_cwd);
    finish_offload_pipe(&output[0]);
    finish_offload_pipe(&output[1]);
    for (unsigned i = 0; i < 3; i++) if (stdio[i]) fd_close(stdio[i]);
    native_free_string_array(handler_argv);
    free(args);
    free(roles);
    free(prefixes);
    free_pairs(pairs, pair_count);
    if (!guest_args)
        register_new_files(argc, argv);
    mount_holds_release(&holds);
    if (next != NULL) {
        int next_err = handler_next_run(next);
        handler_next_free(next);
        if (next_err == 0)
            return 0;
        ret = 127;
    }
    do_exit((ret & 0xff) << 8);
    __builtin_unreachable();

rollback:
    // Forwarders have no producer yet; closing writes releases any started
    // reader with EOF. Unstarted pipe ends and retained references stay ours.
    finish_offload_pipe(&output[0]);
    finish_offload_pipe(&output[1]);
    for (unsigned i = 0; i < 3; i++) if (stdio[i]) fd_close(stdio[i]);
    if (cwd_fd >= 0) close(cwd_fd);
    mount_holds_release(&holds);
    // What accepting took (a native program's reservation of its turn) is
    // given back now, not when it lapses.
    if (accepted && entry->context_decline)
        entry->context_decline(entry->context);
    native_free_string_array(handler_argv);
    free(args);
    free(roles);
    free(prefixes);
    free_pairs(pairs, pair_count);
    return err;
}

// --- Explicit guest-context execution; isolated from all legacy host paths ---
static int exec_cooperative(native_cooperative_handler_func handler,
        const char *guest_file, size_t argc, const char *argv) {
    if (!handler || !guest_file || !argv || argc == 0 || argc > INT_MAX ||
            argc > SIZE_MAX / sizeof(char *) - 1) return _EINVAL;
    // A sibling exit_group could detach resources from an in-process caller.
    lock(&pids_lock);
    lock(&current->group->lock);
    bool alone = !current->group->doing_group_exit;
    struct task *peer;
    list_for_each_entry(&current->group->threads, peer, group_links)
        if (peer != current) alone = false;
    unlock(&current->group->lock);
    unlock(&pids_lock);
    if (!alone) return _EBUSY;

    char **args = calloc(argc + 1, sizeof(char *));
    if (!args) return _ENOMEM;
    struct native_handler_context context = {
        .owner = current, .thread = pthread_self(),
    };
    int err = _ENOMEM;
    const char *p = argv;
    for (size_t i = 0; i < argc; i++) {
        args[i] = strdup(p);
        if (!args[i]) goto rollback;
        p += strlen(p) + 1;
    }
    context.fs = native_fs_context_create();
    if (IS_ERR(context.fs)) { err = PTR_ERR(context.fs); goto rollback; }
    retain_exec_stdio(context.stdio);
    for (unsigned i = 0; i < 3; i++) {
        err = native_io_admit(context.stdio[i], i != 0);
        if (err < 0) goto rollback;
    }
    err = native_io_init(&context);
    if (err < 0) goto rollback;
    err = begin_exec_semantics();
    if (err < 0) goto rollback;
    // Publish before exec action reset so ignored/blocked pending signals keep
    // their original admission meaning. No further fallible setup remains.
    if (!native_cancel_begin(current, &context.cancel)) { err = _EBUSY; goto rollback; }
    apply_exec_semantics(guest_file);
    int ret = native_handler_check(&context) ? 0 : handler((int)argc, args, &context);
    // A callback that forgot its final checkpoint must not report success after
    // the deadline. This still cannot preempt a callback that never returns.
    native_handler_check(&context);
    // Token stays published through cleanup; no forwarding workers to abandon.
    for (unsigned i = 0; i < 3; i++) if (context.stdio[i]) fd_close(context.stdio[i]);
    native_fs_context_destroy(context.fs);
    native_free_string_array(args);
    int sig = native_cancel_finish(current, &context.cancel);
    int status = (ret & 0xff) << 8;
    if (context.io_error && !status) status = 1 << 8;
    if (sig) status = sig;
    do_exit(status);
    __builtin_unreachable();
rollback:
    for (unsigned i = 0; i < 3; i++) if (context.stdio[i]) fd_close(context.stdio[i]);
    native_fs_context_destroy(context.fs);
    native_free_string_array(args);
    return err;
}

// --- posix_spawn execution (macOS only) ---

#ifdef HAS_POSIX_SPAWN
static int exec_posix_spawn(const char *native_path, const char *guest_file,
                            size_t argc, const char *argv, const char *envp) {
    if (!native_path || !guest_file || !argv || !envp || argc == 0 ||
            argc > INT_MAX || argc > SIZE_MAX / sizeof(char *) - 1) return _EINVAL;
    // A host program has no guest permission checks: root only (exec_handler).
    if (current->euid != 0)
        return _ENOEXEC;
    char **native_argv = build_native_argv(native_path, argc, argv);
    if (!native_argv) return _ENOMEM;
    char **native_envp = build_native_envp(envp);
    if (!native_envp) { native_free_string_array(native_argv); return _ENOMEM; }
    struct fd *stdio[3] = {0};
    struct offload_pipe output[2] = {
        {.ends = {-1, -1}}, {.ends = {-1, -1}},
    };
    char *host_cwd = NULL;
    struct mount_holds holds = {0};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attrs;
    bool actions_live = false, attrs_live = false;
    int err = _ENOMEM, host_err, stdin_fd = -1;
    struct pipe_feed *feed = NULL;
    retain_exec_stdio(stdio);
    if (current->fs && current->fs->pwd) {
        host_cwd = get_host_cwd(&err, &holds);
        if (!host_cwd) goto spawn_rollback;
    }
    err = hold_argument_mounts(argc, argv, &holds);
    if (err < 0) goto spawn_rollback;
    // Refuse non-host-backed output, rather than silently redirecting it to
    // inherited host stdio. The portable handler path serves guest-only sinks.
    for (unsigned i = 0; i < 3; i++)
        if (stdio[i] && stdio[i]->real_fd < 0 && !fd_pipe(stdio[i])) { err = _EBADF; goto spawn_rollback; }
    if (stdio[0] && fd_pipe(stdio[0])) {
        feed = pipe_feed_start(stdio[0], &stdin_fd, &err);
        if (feed == NULL) goto spawn_rollback;
    }
    err = prepare_offload_pipe(&output[0], stdio[1], stdio[1] && fd_pipe(stdio[1]));
    if (err < 0) goto spawn_rollback;
    err = prepare_offload_pipe(&output[1], stdio[2], stdio[2] && fd_pipe(stdio[2]));
    if (err < 0) goto spawn_rollback;
#define SPAWN_CHECK(call) do { \
    host_err = (call); \
    if (host_err) { errno = host_err; err = errno_map(); goto spawn_rollback; } \
} while (0)
    SPAWN_CHECK(posix_spawn_file_actions_init(&actions));
    actions_live = true;
    SPAWN_CHECK(posix_spawnattr_init(&attrs));
    attrs_live = true;
    if (stdio[0]) SPAWN_CHECK(posix_spawn_file_actions_adddup2(&actions, feed ? stdin_fd : stdio[0]->real_fd, 0));
    else SPAWN_CHECK(posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0));
    for (unsigned i = 0; i < 2; i++) {
        if (output[i].started) {
            SPAWN_CHECK(posix_spawn_file_actions_adddup2(&actions, output[i].ends[1], i + 1));
            SPAWN_CHECK(posix_spawn_file_actions_addclose(&actions, output[i].ends[0]));
            SPAWN_CHECK(posix_spawn_file_actions_addclose(&actions, output[i].ends[1]));
        } else {
            SPAWN_CHECK(posix_spawn_file_actions_addopen(&actions, i + 1, "/dev/null", O_WRONLY, 0));
        }
    }
    if (host_cwd) SPAWN_CHECK(posix_spawn_file_actions_addchdir(&actions, host_cwd));
    // Before the native program exists: past here nothing gives up.
    err = begin_exec_semantics();
    if (err < 0) goto spawn_rollback;
    pid_t native_pid;
    SPAWN_CHECK(posix_spawn(&native_pid, native_path, &actions, &attrs, native_argv, native_envp));
#undef SPAWN_CHECK
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attrs);
    native_free_string_array(native_argv);
    native_free_string_array(native_envp);
    free(host_cwd);
    // All forwarders are live before the child exists; no fallible setup can
    // strand a child or force a return after guest exec commitment.
    for (unsigned i = 0; i < 2; i++) {
        if (output[i].ends[1] >= 0) close(output[i].ends[1]);
        output[i].ends[1] = -1;
    }
    current->native_pid = native_pid;
    current->is_native_proxy = true;
    apply_exec_semantics(guest_file);
    int status;
    while (true) {
        pid_t ret = waitpid(native_pid, &status, 0);
        if (ret == native_pid) break;
        if (ret < 0 && errno == EINTR) continue;
        // Returning with a live child would violate ownership. An unexpected
        // wait failure is fatal to this execution, never a setup rollback.
        if (ret < 0) die("native_offload: cannot reap child: %s", strerror(errno));
    }
    if (feed) pipe_feed_stop(feed);
    finish_offload_pipe(&output[0]);
    finish_offload_pipe(&output[1]);
    for (unsigned i = 0; i < 3; i++) if (stdio[i]) fd_close(stdio[i]);
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) << 8 :
        WIFSIGNALED(status) ? WTERMSIG(status) : 1 << 8;
    register_new_files(argc, argv);
    mount_holds_release(&holds);
    current->is_native_proxy = false;
    current->native_pid = 0;
    do_exit(exit_code);
    __builtin_unreachable();

spawn_rollback:
    if (attrs_live) posix_spawnattr_destroy(&attrs);
    if (actions_live) posix_spawn_file_actions_destroy(&actions);
    if (feed) pipe_feed_stop(feed);
    finish_offload_pipe(&output[0]);
    finish_offload_pipe(&output[1]);
    for (unsigned i = 0; i < 3; i++) if (stdio[i]) fd_close(stdio[i]);
    free(host_cwd);
    mount_holds_release(&holds);
    native_free_string_array(native_argv);
    native_free_string_array(native_envp);
    return err;
}
#endif // HAS_POSIX_SPAWN

// --- Main exec dispatcher ---

int native_offload_exec(const char *native_path,
                        const char *guest_file,
                        size_t argc, const char *argv,
                        const char *envp) {
    // Check for in-process handler first (works on iOS and macOS)
    struct offload_entry *entry = offload_find(guest_file);
    if (entry && entry->cooperative)
        return exec_cooperative(entry->cooperative, guest_file, argc, argv);
    if (entry && (entry->handler || entry->context_handler))
        return exec_handler(entry, guest_file, argc, argv, envp);

#ifdef HAS_POSIX_SPAWN
    // posix_spawn path (macOS only, native_path must be valid)
    if (!native_path || strcmp(native_path, "[builtin]") == 0)
        return _ENOEXEC;

    return exec_posix_spawn(native_path, guest_file, argc, argv, envp);
#else
    (void)native_path;
    return _ENOEXEC;
#endif
}

#endif // __APPLE__
