//
//  GuestSudoChecks.h
//
//  What the sudo prompt says about the files of the command it shows
//  (app/GuestSudo.m). Plain C, header only, so a host test can run it
//  against the guest file layer (tests/overlay/app-writes.c).
//

#ifndef GUEST_SUDO_CHECKS_H
#define GUEST_SUDO_CHECKS_H

#include <stdbool.h>
#include <string.h>
#include "misc.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/stat.h"

// Whether a process of the current task's user could change what path names
// before it runs: the file, a link on the way or a folder on the way is the
// user's, the file is writable by the user, or a folder on the way is
// writable by the user (in a sticky folder only the user's own entries
// count, and those are the user's anyway). A relative or overlong path
// counts as changeable; a path that does not exist ends the walk.
static inline bool guest_sudo_walk_changeable(const char *path) {
    if (path[0] != '/')
        return true;
    size_t length = strlen(path);
    char prefix[MAX_PATH];
    if (length >= sizeof(prefix))
        return true;
    for (size_t end = 1; end <= length; end++) {
        if (end < length && path[end] != '/')
            continue;
        memcpy(prefix, path, end);
        prefix[end] = '\0';
        struct statbuf st;
        if (generic_statat(AT_PWD, prefix, &st, false) < 0)
            return false;
        if (st.uid == current->euid)
            return true;
        bool last = end == length;
        if (last)
            return (st.mode & S_IFMT) == S_IFREG && access_check(&st, AC_W) == 0;
        if ((st.mode & S_IFMT) == S_IFDIR && !(st.mode & S_ISVTX) && access_check(&st, AC_W) == 0)
            return true;
    }
    return false;
}

// The path as typed and as resolved, links followed.
static inline bool guest_sudo_path_changeable(const char *typed) {
    if (guest_sudo_walk_changeable(typed))
        return true;
    char resolved[MAX_PATH];
    return path_normalize(AT_PWD, typed, resolved, N_SYMLINK_FOLLOW) == 0 && resolved[0] == '/' &&
            guest_sudo_walk_changeable(resolved);
}

#endif
