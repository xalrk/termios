#include <string.h>
#include <sys/stat.h>
#include "debug.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "kernel/errno.h"

static struct mount adhoc_mount;

struct fd *adhoc_fd_create(const struct fd_ops *ops) {
    struct fd *fd = fd_create(ops);
    if (fd == NULL)
        return NULL;
    mount_retain(&adhoc_mount);
    fd->mount = &adhoc_mount;
    fd->stat = (struct statbuf) {};
    return fd;
}

static int adhoc_fstat(struct fd *fd, struct statbuf *stat) {
    if (fd_pipe(fd) != NULL) {
        pipe_get_stat(fd_pipe(fd), stat);
        return 0;
    }
    *stat = fd->stat;
    return 0;
}

static int adhoc_fsetattr(struct fd *fd, struct attr attr) {
    // Both ends of a pipe are one file: a new owner or mode is the other's too.
    struct statbuf stat;
    adhoc_fstat(fd, &stat);
    switch (attr.type) {
        case attr_uid:
            stat.uid = attr.uid;
            break;
        case attr_gid:
            stat.gid = attr.gid;
            break;
        case attr_mode:
            stat.mode = (stat.mode & S_IFMT) | (attr.mode & ~S_IFMT);
            break;
        case attr_size:
            return _EINVAL;
    }
    if (fd_pipe(fd) != NULL)
        pipe_set_stat(fd_pipe(fd), &stat);
    else
        fd->stat = stat;
    return 0;
}

static int adhoc_getpath(struct fd *fd, char *buf) {
    const char *type = fd_pipe(fd) != NULL ? "pipe" : "unknown"; // TODO allow this to be customized
    if (fd->stat.inode == 0)
        sprintf(buf, "anon_inode:[%s]", type);
    else
        sprintf(buf, "%s:[%lu]", type, (unsigned long) fd->stat.inode);
    return 0;
}

bool is_adhoc_fd(struct fd *fd) {
    return fd->mount == &adhoc_mount;
}

static const struct fs_ops adhoc_fs = {
    .magic = 0x09041934, // FIXME wrong for pipes and sockets
    .fstat = adhoc_fstat,
    .fsetattr = adhoc_fsetattr,
    .getpath = adhoc_getpath,
};

static struct mount adhoc_mount = {
    .fs = &adhoc_fs,
    .point = "",
};
