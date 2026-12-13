// native_offload_handler_then_exec under the Linux adapter: the handler's
// task executes the program it named, with root's ids and in secure mode
// only when asked, never while traced, and ends with status 127 when that
// exec fails, so the program that ran the handler never continues raised.
// Raised, it starts with a descriptor table and fs state of its own (none
// shared with a process of the user), descriptors 3 and up marked to close
// at the exec, and a umask with 022 set.
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/native_offload.h"
#include "fs/real.h"
#include "fs/path.h"
#include "fs/fd.h"
#include "kernel/fs.h"

static jmp_buf exited;
static int exit_status = -1;
noreturn void __wrap_do_exit(int status) {
    exit_status = status;
    longjmp(exited, 1);
}

static int exec_result, exec_calls;
static char exec_path[256], exec_args[256], exec_env[256];
static uid_t_ seen_uid, seen_euid, seen_suid, seen_gid, seen_egid;
static bool seen_secure;
static struct fdtable *seen_files;
static struct fs_info *seen_fs;
static mode_t_ seen_umask;
static bool seen_close[4];
static void join(char *out, size_t size, const char *packed, size_t count) {
    out[0] = '\0';
    for (size_t i = 0; count == (size_t) -1 ? *packed != '\0' : i < count; i++) {
        if (i > 0)
            strncat(out, " ", size - strlen(out) - 1);
        strncat(out, packed, size - strlen(out) - 1);
        packed += strlen(packed) + 1;
    }
}
int __wrap_do_execve(const char *file, size_t argc, const char *argv, const char *envp) {
    exec_calls++;
    snprintf(exec_path, sizeof(exec_path), "%s", file);
    join(exec_args, sizeof(exec_args), argv, argc);
    join(exec_env, sizeof(exec_env), envp, (size_t) -1);
    seen_uid = current->uid;
    seen_euid = current->euid;
    seen_suid = current->suid;
    seen_gid = current->gid;
    seen_egid = current->egid;
    seen_secure = exec_force_secure;
    seen_files = current->files;
    seen_fs = current->fs;
    seen_umask = current->fs->umask;
    for (int f = 0; f < 4; f++)
        seen_close[f] = (unsigned) f < current->files->size && current->files->files[f] != NULL &&
                bit_test(f, current->files->cloexec);
    return exec_result;
}

static bool as_root, ask;
static int handler(void *context, const char *file, int argc, char **argv, int in, int out, int err) {
    (void) context; (void) file; (void) argc; (void) argv; (void) in; (void) out; (void) err;
    if (!ask)
        return 3;
    const char *args[] = {"prog", "one two", NULL};
    const char *env[] = {"A=1", "B=2", NULL};
    assert(native_offload_handler_then_exec("relative/prog", args, env, as_root) == -1);
    const char *empty[] = {NULL};
    assert(native_offload_handler_then_exec("/bin/prog", empty, env, as_root) == -1);
    assert(native_offload_handler_then_exec("/bin/prog", args, env, as_root) == 0);
    // One program per run.
    assert(native_offload_handler_then_exec("/bin/other", args, env, false) == -1);
    return 3;
}

static const char packed[] = "/bin/probe\0arg\0";

static void user_ids(void) {
    current->uid = current->euid = current->suid = current->fsuid = 1000;
    current->gid = current->egid = current->sgid = current->fsgid = 1000;
    current->ptrace.traced = false;
    current->no_new_privs = false;
    exec_calls = 0;
    exit_status = -1;
}

// Runs the handler; returns what native_offload_exec returned, or -1000
// when the task ended (exit_status says how).
static int run(void) {
    if (setjmp(exited) != 0)
        return -1000;
    return native_offload_exec("[builtin]", "/bin/probe", 2, packed, "");
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(native_offload_add_context_handler("probe", handler, NULL,
            NATIVE_HANDLER_GUEST_ARGS | NATIVE_HANDLER_EXACT_OUTPUT) == 0);
    const char *none[] = {"x", NULL};
    // Outside a handler there is nothing to hand over.
    assert(native_offload_handler_then_exec("/bin/x", none, none, true) == -1);
    assert(mount_root(&realfs, argv[1]) == 0 && become_first_process() == 0);

    // A handler that names no program: the task ends with its status.
    user_ids();
    ask = false;
    assert(run() == -1000 && exit_status == (3 << 8) && exec_calls == 0);

    // A program with the caller's ids.
    user_ids();
    ask = true;
    as_root = false;
    exec_result = 0;
    assert(run() == 0);
    assert(exec_calls == 1 && strcmp(exec_path, "/bin/prog") == 0);
    assert(strcmp(exec_args, "prog one two") == 0 && strcmp(exec_env, "A=1 B=2") == 0);
    assert(seen_uid == 1000 && seen_euid == 1000 && seen_gid == 1000 && !seen_secure);

    // As root: every id, and secure mode for that exec only.
    user_ids();
    as_root = true;
    assert(run() == 0);
    assert(exec_calls == 1 && seen_uid == 0 && seen_euid == 0 && seen_suid == 0 && seen_gid == 0 &&
            seen_egid == 0 && seen_secure && !exec_force_secure);

    // Raised with a descriptor table and fs state that a process of the
    // user shares (clone with CLONE_FILES and CLONE_FS): the raised program
    // gets copies, descriptors 3 and up close at its exec, and its umask
    // has 022 set.
    user_ids();
    for (int f = 0; f < 4; f++) {
        struct fd *fd = generic_open("/", O_RDONLY_, 0);
        assert(!IS_ERR(fd) && f_install(fd, 0) == f);
    }
    struct fdtable *shared_files = current->files;
    struct fs_info *shared_fs = current->fs;
    shared_files->refcount++;
    shared_fs->refcount++;
    current->fs->umask = 0;
    assert(run() == 0 && exec_calls == 1 && seen_euid == 0);
    assert(seen_files != shared_files && seen_fs != shared_fs);
    assert(!seen_close[0] && !seen_close[1] && !seen_close[2] && seen_close[3]);
    assert(seen_umask == 022 && shared_fs->umask == 0);
    assert(!bit_test(3, shared_files->cloexec));
    // Without as_root nothing of this changes.
    user_ids();
    as_root = false;
    current->fs->umask = 0;
    struct fdtable *files = current->files;
    assert(run() == 0 && exec_calls == 1 && seen_files == files && seen_umask == 0 && !seen_close[3]);
    as_root = true;

    // A traced task never gets root: it ends with 127, ids unchanged.
    user_ids();
    current->ptrace.traced = true;
    assert(run() == -1000 && exit_status == (127 << 8) && exec_calls == 0);
    assert(current->euid == 1000 && current->uid == 1000);
    // Nor one that set no_new_privs.
    user_ids();
    current->no_new_privs = true;
    assert(run() == -1000 && exit_status == (127 << 8) && exec_calls == 0 && current->euid == 1000);

    // An exec that fails after the ids were raised ends the task: the
    // program that ran the handler never continues as root.
    user_ids();
    exec_result = _ENOENT;
    assert(run() == -1000 && exit_status == (127 << 8) && exec_calls == 1 && !exec_force_secure);

    printf("offload-then-exec-ok\n");
    return 0;
}
