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

// A file of root's at path, for a current task acting as root, in a folder
// only root can change. Only a regular file (or nothing) is replaced, by
// unlinking it and creating a new one exclusively, so a FIFO cannot block
// the app and a link is never written through. The file layer applies no
// umask: the new file has exactly mode. False when something else is at the
// path or the file cannot be made.
static inline bool guest_write_root_file(const char *path, const char *text, size_t length, int mode) {
    struct statbuf existing;
    int err = generic_statat(AT_PWD, path, &existing, false);
    if (err == 0 && (existing.mode & S_IFMT) != S_IFREG)
        return false;
    if (err == 0)
        generic_unlinkat(AT_PWD, path);
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, mode);
    if (IS_ERR(fd))
        return false;
    bool written = fd->ops->write != NULL && fd->ops->write(fd, text, length) == (ssize_t) length;
    fd_close(fd);
    return written;
}

// /etc/resolv.conf with text: root's, readable by all (0644).
static inline bool guest_write_resolv_conf(const char *text, size_t length) {
    return guest_write_root_file("/etc/resolv.conf", text, length, 0644);
}

// The doas rule that lets the Linux password make a member of wheel root.
// It exists only while "Administrator commands" is Off: then sudo hands over
// to doas. With the setting on, sudo asks on the device only (Face ID, Touch
// ID, or the device passcode in the system's own sheet, which a guest
// program cannot draw), and no rule lets the password do the same.
#define GUEST_DOAS_DIR "/etc/doas.d"
#define GUEST_DOAS_RULE GUEST_DOAS_DIR "/termios.conf"
// The rule an earlier termios-setup wrote for a user it added (with no
// terminal, one without a password): never kept.
#define GUEST_DOAS_OLD_RULE GUEST_DOAS_DIR "/termios-setup.conf"
#define GUEST_DOAS_RULE_TEXT \
    "# Written by Termios while \"Administrator commands\" is Off in Settings >\n" \
    "# Permissions: members of wheel run commands as root with their password\n" \
    "# (sudo hands over to doas). Termios removes it when the setting is on.\n" \
    "permit :wheel\n"

#define GUEST_DOAS_PROGRAM "/usr/bin/doas"

// Sets (on) or clears the set-user-ID bit of doas, when it is a regular file
// of root's: without the bit it cannot make anyone root, whatever its rules
// say. True when doas is missing or now has the bit as asked.
static inline bool guest_doas_setuid(bool on) {
    struct statbuf info;
    int err = generic_statat(AT_PWD, GUEST_DOAS_PROGRAM, &info, false);
    if (err == _ENOENT)
        return true;
    if (err < 0 || (info.mode & S_IFMT) != S_IFREG || info.uid != 0)
        return !on && err == 0 && (info.mode & 06000) == 0;
    int mode = (int) (info.mode & 07777);
    int wanted = on ? (mode | 04000) : (mode & ~06000);
    return wanted == mode ||
            generic_setattrat(AT_PWD, GUEST_DOAS_PROGRAM, make_attr(mode, (mode_t_) wanted), false) == 0;
}

// Removes an entry of /etc/doas.d (never what a link points to). True when
// it is gone.
static inline bool guest_doas_remove(const char *path) {
    int err = generic_unlinkat(AT_PWD, path);
    return err == 0 || err == _ENOENT;
}

// Makes the doas rules match the setting, for a current task acting as
// root: password_route is guest_policy_password_route ("Administrator
// commands" Off, not in safe mode). Run at each launch and whenever the
// setting changes. True when the rules match. When the route is closed and
// a rule cannot be removed, doas loses its set-user-ID bit instead (fail
// closed); opening the route gives it back.
static inline bool guest_doas_rule_sync_rules(bool password_route) {
    struct statbuf dir;
    int err = generic_statat(AT_PWD, GUEST_DOAS_DIR, &dir, false);
    if (err == 0 && ((dir.mode & S_IFMT) != S_IFDIR || dir.uid != 0))
        return false;
    if (err == _ENOENT) {
        if (!password_route)
            return true;
        if (generic_mkdirat(AT_PWD, GUEST_DOAS_DIR, 0755) < 0)
            return false;
    } else if (err < 0) {
        return false;
    }
    bool done = guest_doas_remove(GUEST_DOAS_OLD_RULE);
    // Whatever is at the rule's name goes first (a link is removed, never
    // followed), then the rule is made new.
    bool removed = guest_doas_remove(GUEST_DOAS_RULE);
    if (!password_route)
        return removed && done;
    return removed && guest_write_root_file(GUEST_DOAS_RULE, GUEST_DOAS_RULE_TEXT, strlen(GUEST_DOAS_RULE_TEXT), 0600) &&
            done;
}

static inline bool guest_doas_rule_sync(bool password_route) {
    bool synced = guest_doas_rule_sync_rules(password_route);
    if (password_route)
        return synced && guest_doas_setuid(true);
    if (!synced)
        guest_doas_setuid(false);
    return synced;
}

#endif
