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
#include "util/fchdir.h"
#include <fcntl.h>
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
// or no run at all (refused). A prefix before a path (an option, file:)
// is written before F or R as "pre|F/...".
static const struct {
    const char *name, *arg, *want;
} cases[] = {
    {"abs-inside", "/mnt/f/file", "F/file"},
    {"abs-new", "/mnt/f/new.out", "F/new.out"},
    {"abs-dotdot", "/mnt/f/../../a/item", "R/a/item"},
    {"abs-guest-link", "/a/sl", "R/a/item"},
    {"abs-link", "/mnt/f/L", "refused"},
    {"abs-through-link", "/mnt/f/D/secret", "refused"},
    {"abs-escape", "/../../outside-of-everything/x", "refused"},
    {"word-file", "file", "F/file"},
    {"word-new", "new.out", "="},
    {"word-value", "4", "="},
    {"word-link", "L", "refused"},
    {"rel-new", "./new.out", "F/new.out"},
    {"rel-up", "../../a/item", "R/a/item"},
    {"rel-missing-dir", "nosuch/out", "refused"},
    {"rel-filter-slash", "fps=30000/1001", "refused"},
    {"rel-new-in-dir", "../f/new.out", "F/new.out"},
    // A host link whose target the guest has a place for: the guest's own
    // file, never the host's.
    {"rel-host-link-guest-dir", "X/secret", "R/mnt/outside/secret"},
    {"rel-through-link-missing", "D/nothing", "refused"},
    // Paths inside strings that programs such as ffmpeg take apart.
    {"movie-up", "movie=../../../Library/x", "refused"},
    {"concat-abs", "concat:/private/var/mobile/x", "refused"},
    {"subtitles-abs", "subtitles=/etc/x", "refused"},
    {"opt-short", "-o/mnt/f/file", "-o|F/file"},
    {"opt-short-rel-up", "-o../../../../Library/x", "refused"},
    {"opt-short-dotdot", "-o..", "-o|R/mnt"},
    {"opt-long", "--out=/mnt/f/new.out", "--out=|F/new.out"},
    {"opt-long-word", "--in=file", "--in=|F/file"},
    {"opt-escape", "--out=/../../outside-of-everything/x", "refused"},
    {"opt-short-link", "-i/mnt/f/L", "refused"},
    {"opt-value", "--threads=4", "="},
    {"opt-flag", "-v", "="},
    {"url-file", "file:///mnt/f/file", "file://|F/file"},
    {"url-file-link", "file:/mnt/f/L", "refused"},
    {"url-file-host", "file://server/x", "refused"},
    {"url-http", "https://example.invalid/x", "="},
};


int main(int argc, char **argv) {
    assert(argc == 4);
    char data[PATH_MAX], folder[PATH_MAX], start_cwd[PATH_MAX];
    assert(getcwd(start_cwd, sizeof(start_cwd)) != NULL);
    // A temporary change of directory (FIFOs and socket nodes on realfs)
    // puts the process's working directory back.
    int other = open(argv[3], O_RDONLY | O_DIRECTORY);
    assert(other >= 0);
    lock_fchdir(other);
    unlock_fchdir();
    close(other);
    char after[PATH_MAX];
    if (getcwd(after, sizeof(after)) == NULL || strcmp(after, start_cwd) != 0) {
        printf("FAIL: lock_fchdir left the working directory at %s\n", after);
        return 1;
    }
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
    const char *spec = cases[which].want, *bar = strchr(spec, '|');
    size_t pre = bar != NULL ? (size_t) (bar - spec) : 0;
    const char *rest = bar != NULL ? bar + 1 : spec;
    if (rest[0] == 'F')
        snprintf(want, sizeof(want), "%.*s%s%s", (int) pre, spec, folder, rest + 1);
    else if (rest[0] == 'R')
        snprintf(want, sizeof(want), "%.*s%s%s", (int) pre, spec, data, rest + 1);
    else if (rest[0] == '=')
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
        // The program runs in the process's working directory, unmoved.
        if (strcmp(seen_cwd, start_cwd) != 0) {
            printf("FAIL: working directory %s, want %s (unchanged)\n", seen_cwd, start_cwd);
            return 1;
        }
    }
    printf("offload-paths-ok %s\n", cases[which].name);
    return 0;
}
