// Guest paths handed to a native program (a handler registered without
// NATIVE_HANDLER_GUEST_ARGS) go through native_offload_host_path: the program
// gets a host path inside the guest's tree or a mounted folder, or the run is
// refused. A fakefs root with a folder mounted at /mnt/f that holds host links
// to a file and a directory outside it. Usage:
//   offload-paths CASE FAKEFS_DATA FOLDER
#include <assert.h>
#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/native_offload.h"
#include "fs/real.h"
#include "fs/fd.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#undef ISH_INTERNAL

static jmp_buf exited;
static unsigned calls;
static char seen[4096], seen_cwd[4096];

static int handler(int argc, char **argv, int in, int out, int err) {
    (void) in; (void) out; (void) err;
    calls++;
    assert(argc == 2);
    snprintf(seen, sizeof(seen), "%s", argv[1]);
    assert(getcwd(seen_cwd, sizeof(seen_cwd)) != NULL);
    return 0;
}

noreturn void __wrap_do_exit(int status) {
    (void) status;
    longjmp(exited, 1);
}

// Each case: the argument, and what the program must get: a path below the
// folder (F), below the root's data directory (R), the argument itself (=),
// or no run at all (refused).
static const struct {
    const char *name, *arg, *want;
} cases[] = {
    {"abs-inside", "/mnt/f/file", "F/file"},
    {"abs-new", "/mnt/f/new.out", "F/new.out"},
    {"abs-dotdot", "/mnt/f/../../a/item", "R/a/item"},
    {"abs-link", "/mnt/f/L", "refused"},
    {"abs-through-link", "/mnt/f/D/secret", "refused"},
    {"abs-escape", "/../../outside-of-everything/x", "refused"},
    {"rel-file", "file", "="},
    {"rel-new", "new.out", "="},
    {"rel-link", "L", "refused"},
    {"rel-up", "../../a/item", "R/a/item"},
    {"rel-missing-dir", "nosuch/out", "refused"},
    {"option", "-o/../../../x", "="},
};

int main(int argc, char **argv) {
    assert(argc == 4);
    char data[PATH_MAX], folder[PATH_MAX];
    assert(realpath(argv[2], data) && realpath(argv[3], folder));
    unsigned which = 0;
    while (which < sizeof(cases) / sizeof(cases[0]) && strcmp(cases[which].name, argv[1]) != 0)
        which++;
    assert(which < sizeof(cases) / sizeof(cases[0]));
    assert(native_offload_add_handler("probe", handler) == 0);
    assert(mount_root(&fakefs, data) == 0 && become_first_process() == 0);
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);
    struct fd *cwd = generic_open("/mnt/f", O_RDONLY_ | O_DIRECTORY_, 0);
    assert(!IS_ERR(cwd));
    fs_chdir(current->fs, cwd);

    char packed[4096];
    size_t n = (size_t) snprintf(packed, sizeof(packed), "/bin/probe%c%s", '\0', cases[which].arg);
    packed[n] = '\0';
    char want[PATH_MAX];
    const char *spec = cases[which].want;
    if (spec[0] == 'F')
        snprintf(want, sizeof(want), "%s%s", folder, spec + 1);
    else if (spec[0] == 'R')
        snprintf(want, sizeof(want), "%s%s", data, spec + 1);
    else if (spec[0] == '=')
        snprintf(want, sizeof(want), "%s", cases[which].arg);
    else
        want[0] = '\0';

    int ret = 0;
    if (setjmp(exited) == 0)
        ret = native_offload_exec("[builtin]", "/bin/probe", 2, packed, "");
    bool refused = want[0] == '\0';
    printf("%-18s %-34s -> %s\n", cases[which].name, cases[which].arg,
           calls ? seen : "(refused)");
    if (refused) {
        if (calls != 0 || ret >= 0) {
            printf("FAIL: the program ran with %s\n", seen);
            return 1;
        }
    } else {
        if (calls != 1 || strcmp(seen, want) != 0) {
            printf("FAIL: want %s (ret %d)\n", want, ret);
            return 1;
        }
        if (strcmp(seen_cwd, folder) != 0) {
            printf("FAIL: working directory %s, want %s\n", seen_cwd, folder);
            return 1;
        }
    }
    printf("offload-paths-ok %s\n", cases[which].name);
    return 0;
}
