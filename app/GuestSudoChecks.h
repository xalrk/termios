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
// user's, the file is writable by the user, a folder on the way is writable
// by the user (in a sticky folder only the user's own entries count, and
// those are the user's anyway), or path is a folder the user can add files
// to (sticky or not: a new Makefile or setup.py there is the user's). A
// relative or overlong path counts as changeable; a path that does not
// exist ends the walk.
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
            return ((st.mode & S_IFMT) == S_IFREG || (st.mode & S_IFMT) == S_IFDIR) && access_check(&st, AC_W) == 0;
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

#define GUEST_SUDO_ARGUMENTS 1

// One argument of a command run as root: whether it names an existing file
// or folder (relative to cwd) that a process of the user could change. For
// NAME=VALUE and --option=VALUE, the VALUE too. Words that name nothing
// (install, -m, errexit) are not files and are skipped.
static inline bool guest_sudo_argument_changeable(const char *cwd, const char *argument) {
    const char *candidates[2] = {argument, strchr(argument, '=')};
    for (int i = 0; i < 2; i++) {
        const char *value = candidates[i];
        if (value == NULL)
            continue;
        if (i == 1)
            value++;
        if (value[0] == '\0')
            continue;
        char path[MAX_PATH];
        int length = value[0] == '/' ? snprintf(path, sizeof(path), "%s", value) :
                snprintf(path, sizeof(path), "%s/%s", strcmp(cwd, "/") == 0 ? "" : cwd, value);
        if (length < 0 || (size_t) length >= sizeof(path))
            continue;
        struct statbuf info;
        if (generic_statat(AT_PWD, path, &info, true) == 0 && guest_sudo_path_changeable(path))
            return true;
    }
    return false;
}

#endif
