//
//  GuestAppWrites.h
//
//  Writes the app makes into the guest from its own threads, which act as
//  root unless they say otherwise. Root never writes by path through a
//  place a user controls: what goes into a user's home is written with that
//  user's ids, so links there lead only where the user could write anyway.
//  Plain C, header only, so a host test can run it against the guest file
//  layer (tests/overlay/app-writes.c).
//

#ifndef GUEST_APP_WRITES_H
#define GUEST_APP_WRITES_H

#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include "misc.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"

// Makes task, an unstarted task of the app's own, act as uid:gid with no
// supplementary groups, as login does: every file it makes is that user's,
// and it reaches only what that user may.
static inline void guest_task_act_as(struct task *task, int uid, int gid) {
    task->uid = task->euid = task->suid = task->fsuid = (uid_t_) uid;
    task->gid = task->egid = task->sgid = task->fsgid = (uid_t_) gid;
    task->ngroups = 0;
}

// The folder that receives files shared into Termios (~/Inbox), for the
// current task, which acts as the home's user (guest_task_act_as): made when
// missing; a link at the name is refused (_ELOOP), never followed, and so is
// anything that is not a folder (_ENOTDIR).
static inline int guest_inbox_ready(const char *inbox) {
    struct statbuf info;
    int err = generic_statat(AT_PWD, inbox, &info, false);
    if (err == 0) {
        if ((info.mode & S_IFMT) == S_IFLNK)
            return _ELOOP;
        return (info.mode & S_IFMT) == S_IFDIR ? 0 : _ENOTDIR;
    }
    if (err != _ENOENT)
        return err;
    return generic_mkdirat(AT_PWD, inbox, 0755);
}

// /etc/resolv.conf with text, for a current task acting as root. Only a
// regular file (or nothing) is replaced, by unlinking it and creating a new
// one exclusively, so a FIFO cannot block the launch and a link is never
// written through. The new file is root's and readable by all, writable by
// root only (0644: the file layer applies no umask). False when something
// else is at the path or the file cannot be made.
static inline bool guest_write_resolv_conf(const char *text, size_t length) {
    struct statbuf existing;
    int err = generic_statat(AT_PWD, "/etc/resolv.conf", &existing, false);
    if (err == 0 && (existing.mode & S_IFMT) != S_IFREG)
        return false;
    if (err == 0)
        generic_unlinkat(AT_PWD, "/etc/resolv.conf");
    struct fd *fd = generic_open("/etc/resolv.conf", O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0644);
    if (IS_ERR(fd))
        return false;
    bool written = fd->ops->write != NULL && fd->ops->write(fd, text, length) == (ssize_t) length;
    fd_close(fd);
    return written;
}

#endif
