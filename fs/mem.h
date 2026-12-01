#ifndef FS_NULL_H
#define FS_NULL_H

#include "kernel/fs.h"
#include "fs/dev.h"

extern struct dev_ops mem_dev;
// True for /dev/null, /dev/zero and /dev/full, which Linux epoll refuses.
bool mem_fd_lacks_poll(struct fd *fd);

#endif
