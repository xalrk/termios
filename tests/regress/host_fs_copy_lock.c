// Host-linked, with fd_retain wrapped: a copy of a task's file-system
// information (fork without CLONE_FS) takes its references to the working
// and root directories under fs->lock. Without the lock a chdir or chroot in
// a thread sharing that information could drop the directory between the
// read of the pointer and the new reference.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/real.h"

struct fd *__real_fd_retain(struct fd *fd);

static struct fs_info *watched;
static int retains, retains_unlocked;

// Whether this thread holds watched->lock: a default mutex refuses trylock
// to its owner (and nothing else runs here).
struct fd *__wrap_fd_retain(struct fd *fd) {
    if (watched != NULL && (fd == watched->pwd || fd == watched->root)) {
        retains++;
        if (pthread_mutex_trylock(&watched->lock.m) == 0) {
            pthread_mutex_unlock(&watched->lock.m);
            retains_unlocked++;
        }
    }
    return __real_fd_retain(fd);
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-fs-copy-lock-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());

    watched = current->fs;
    struct fs_info *copy = fs_info_copy(current->fs);
    watched = NULL;
    assert(copy != NULL);
    int ok = retains == 2 && retains_unlocked == 0 && copy->pwd == current->fs->pwd &&
        copy->root == current->fs->root;
    fs_info_release(copy);
    printf("  %s  the copy took %d directory reference(s), %d without fs->lock\n",
        ok ? "PASS" : "FAIL", retains, retains_unlocked);

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (!ok) {
        printf("fs-copy-lock: 1 failure(s)\n");
        return 1;
    }
    puts("fs-copy-lock-ok");
    return 0;
}
