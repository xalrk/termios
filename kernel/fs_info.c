#include "kernel/fs.h"
#include "fs/fd.h"

struct fs_info *fs_info_new() {
    struct fs_info *fs = malloc(sizeof(struct fs_info));
    if (fs == NULL)
        return NULL;
    fs->refcount = 1;
    fs->umask = 0;
    fs->pwd = fs->root = NULL;
    lock_init(&fs->lock);
    return fs;
}

// Under fs->lock: a chdir or chroot in a thread sharing fs (CLONE_FS) may
// swap pwd or root and drop the reference that the copy would take.
struct fs_info *fs_info_copy(struct fs_info *fs) {
    struct fs_info *new_fs = fs_info_new();
    if (new_fs == NULL)
        return NULL;
    lock(&fs->lock);
    new_fs->umask = fs->umask;
    new_fs->pwd = fs->pwd != NULL ? fd_retain(fs->pwd) : NULL;
    new_fs->root = fs->root != NULL ? fd_retain(fs->root) : NULL;
    unlock(&fs->lock);
    return new_fs;
}

void fs_info_release(struct fs_info *fs) {
    if (--fs->refcount == 0) {
        if (fs->pwd != NULL)
            fd_close(fs->pwd);
        if (fs->root != NULL)
            fd_close(fs->root);
        free(fs);
    }
}
