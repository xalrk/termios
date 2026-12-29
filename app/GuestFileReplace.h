//
//  GuestFileReplace.h
//
//  Files the app writes into the guest appear under their name only when they
//  are complete: they are written beside it under a temporary name, and
//  renamed at the end. A reader, or an app that iOS ends half way, never
//  leaves a cut file under the real name. No link is followed at either name.
//  Plain C, header only, so a host test can run it
//  (tests/imports/file_replace_test.c).
//

#ifndef GUEST_FILE_REPLACE_H
#define GUEST_FILE_REPLACE_H

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "misc.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "GuestRegularFile.h"

// --- Imports: a hidden name of the import's own ---

#define GUEST_PARTIAL_PREFIX ".termios-import-"
#define GUEST_PARTIAL_SUFFIX ".partial"
#define GUEST_PARTIAL_DIGITS 16
#define GUEST_PARTIAL_NAME_SIZE (sizeof(GUEST_PARTIAL_PREFIX) + GUEST_PARTIAL_DIGITS + sizeof(GUEST_PARTIAL_SUFFIX))
#define GUEST_REMOVE_MAX_DEPTH 80

static inline void guest_partial_name(uint64_t random, char out[GUEST_PARTIAL_NAME_SIZE]) {
    snprintf(out, GUEST_PARTIAL_NAME_SIZE, GUEST_PARTIAL_PREFIX "%016" PRIx64 GUEST_PARTIAL_SUFFIX, random);
}

// Whether name is exactly one that guest_partial_name makes.
static inline bool guest_partial_name_is(const char *name) {
    size_t prefix = strlen(GUEST_PARTIAL_PREFIX);
    if (strncmp(name, GUEST_PARTIAL_PREFIX, prefix) != 0)
        return false;
    const char *digits = name + prefix;
    return strspn(digits, "0123456789abcdef") == GUEST_PARTIAL_DIGITS &&
            strcmp(digits + GUEST_PARTIAL_DIGITS, GUEST_PARTIAL_SUFFIX) == 0;
}

// What becomes of the record of an unfinished import after an attempt to
// remove what it left: result is that of guest_remove_tree, folder_there
// whether the folder it was written to exists. A folder that is missing may
// be on a mount that is not there yet, so its record is kept for a while.
#define GUEST_PARTIAL_KEEP_SECONDS (30.0 * 24 * 60 * 60)
static inline bool guest_partial_record_kept(int result, bool folder_there, double age) {
    if (result == 0)
        return false;
    if (result == _ENOENT && folder_there)
        return false;
    return age >= 0 && age < GUEST_PARTIAL_KEEP_SECONDS;
}

// Whether the user is told at the next start that an import did not finish.
// The app deletes the copy iOS made for an import once the import is
// complete, so when that copy is gone only the record was left behind.
static inline bool guest_import_unfinished(bool ios_copy, bool ios_copy_there) {
    return !ios_copy || ios_copy_there;
}

// Gives the finished item at partial the name path, in the same folder,
// unless something has that name by now (_EEXIST): that is never replaced.
static inline int guest_partial_publish(const char *partial, const char *path) {
    int err = generic_renameat2(AT_PWD, partial, AT_PWD, path, RENAME_NOREPLACE_);
    if (err != _EINVAL)
        return err;
    // A filesystem without that kind of rename (a folder from the Files app):
    // the name is taken first with an empty item of the import's own, which
    // the rename then replaces. A folder that got something in it meanwhile
    // makes the rename fail, and a file is replaced only while it is still
    // empty.
    struct statbuf info, claimed;
    err = generic_statat(AT_PWD, partial, &info, false);
    if (err < 0)
        return err;
    bool folder = (info.mode & S_IFMT) == S_IFDIR;
    if (folder) {
        err = generic_mkdirat(AT_PWD, path, 0755);
        if (err < 0)
            return err;
    } else {
        struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0644);
        if (IS_ERR(fd))
            return (int) PTR_ERR(fd);
        fd_close(fd);
        err = generic_statat(AT_PWD, path, &claimed, false);
        if (err < 0)
            return err;
        if ((claimed.mode & S_IFMT) != S_IFREG || claimed.size != 0)
            return _EEXIST;
    }
    err = generic_renameat(AT_PWD, partial, AT_PWD, path);
    if (err < 0) {
        if (folder)
            generic_rmdirat(AT_PWD, path); // only while it is empty
        else if (generic_statat(AT_PWD, path, &claimed, false) == 0 && (claimed.mode & S_IFMT) == S_IFREG &&
                claimed.size == 0)
            generic_unlinkat(AT_PWD, path);
    }
    return err;
}

static inline int guest_remove_tree_at(struct fd *at, const char *name, int depth) {
    struct statbuf info;
    int err = generic_statat(at, name, &info, false);
    if (err < 0)
        return err;
    if ((info.mode & S_IFMT) != S_IFDIR)
        return generic_unlinkat(at, name); // a link goes itself, never its target
    if (depth >= GUEST_REMOVE_MAX_DEPTH)
        return _ELOOP;
    // Opened without following a link, and emptied through the open folder:
    // a link swapped in for it leads nowhere.
    struct fd *dir = generic_openat(at, name, O_RDONLY_ | O_DIRECTORY_ | O_NOFOLLOW_ | O_NONBLOCK_, 0);
    if (IS_ERR(dir))
        return (int) PTR_ERR(dir);
    char **names = NULL;
    size_t count = 0, room = 0;
    struct dir_entry entry;
    err = dir->ops->readdir == NULL ? _ENOTDIR : 0;
    while (err == 0 && (err = dir->ops->readdir(dir, &entry)) > 0) {
        err = 0;
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        if (count == room) {
            size_t larger = room == 0 ? 32 : room * 2;
            char **grown = realloc(names, larger * sizeof(*names));
            if (grown == NULL) {
                err = _ENOMEM;
                break;
            }
            names = grown;
            room = larger;
        }
        names[count] = strdup(entry.name);
        if (names[count] == NULL)
            err = _ENOMEM;
        else
            count++;
    }
    for (size_t i = 0; i < count; i++) {
        if (err == 0) {
            err = guest_remove_tree_at(dir, names[i], depth + 1);
            if (err == _ENOENT)
                err = 0;
        }
        free(names[i]);
    }
    free(names);
    fd_close(dir);
    return err < 0 ? err : generic_rmdirat(at, name);
}

// Removes the file, link or whole folder at path, as the current task. No
// link is followed on the way down.
static inline int guest_remove_tree(const char *path) {
    return guest_remove_tree_at(AT_PWD, path, 0);
}

// --- System files: replaced in one step ---

// Puts a regular file with data at path, with exactly mode and owned by the
// current task's user, in a folder only that user can change. It is written
// under a hidden name beside path, checked for its length, handed to the
// storage and renamed over path: until then what was there stays as it was,
// also when the storage is full, the app ends or the power goes. A link at path is replaced, never written through; a
// folder there is an error. What an earlier attempt left under the hidden
// name is removed first, so two calls for one path must not overlap.
static inline int guest_put_file_whole(const char *path, const void *data, size_t length, unsigned mode) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0')
        return _EINVAL;
    char partial[MAX_PATH];
    int size = snprintf(partial, sizeof(partial), "%.*s/.%s.termios-new", (int) (slash - path), path, slash + 1);
    if (size < 0 || (size_t) size >= sizeof(partial))
        return _ENAMETOOLONG;
    struct statbuf info;
    if (generic_statat(AT_PWD, path, &info, false) == 0 && (info.mode & S_IFMT) == S_IFDIR)
        return _EISDIR;
    int err = generic_unlinkat(AT_PWD, partial);
    if (err < 0 && err != _ENOENT)
        return err;
    struct fd *fd = generic_open(partial, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, (int) (mode & 07777));
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    const char *bytes = data;
    size_t remaining = length;
    err = fd->ops->write == NULL ? _EINVAL : 0;
    while (err == 0 && remaining > 0) {
        ssize_t n = fd->ops->write(fd, bytes, remaining);
        if (n <= 0) {
            err = n < 0 ? (int) n : _EIO;
        } else {
            bytes += n;
            remaining -= (size_t) n;
        }
    }
    // Before the rename, or the new name could survive a loss of power
    // without the content.
    if (err == 0 && fd->ops->fsync != NULL)
        err = fd->ops->fsync(fd);
    fd_close(fd);
    if (err == 0)
        err = generic_setattrat(AT_PWD, partial, make_attr(mode, (mode_t_) (mode & 07777)), false);
    if (err == 0)
        err = generic_statat(AT_PWD, partial, &info, false);
    if (err == 0 && ((info.mode & S_IFMT) != S_IFREG || (uint64_t) info.size != length))
        err = _EIO;
    if (err == 0)
        err = generic_renameat(AT_PWD, partial, AT_PWD, path);
    if (err < 0)
        generic_unlinkat(AT_PWD, partial);
    return err < 0 ? err : 0;
}

// The same for a file the app updates only where it finds a regular file or
// nothing: a link (_EINVAL), a folder (_EISDIR) or anything else there is
// refused. Nothing at path is opened, so a FIFO cannot stop the app.
static inline int guest_update_file_whole(const char *path, const void *data, size_t length, unsigned mode) {
    int err = guest_regular_check(path, false);
    if (err < 0 && err != _ENOENT)
        return err;
    return guest_put_file_whole(path, data, length, mode);
}

// --- What a launch records about the app's own files ---

#define GUEST_OVERLAY_VERSION "/ish/overlay-version"
#define GUEST_OVERLAY_PENDING "/ish/overlay-pending"

// Records the end of an attempt to write the files of version. pending: the
// text for GUEST_OVERLAY_PENDING when files failed, else NULL. The version
// is recorded only without any, so the next launch tries again; a record
// that cannot be written (full storage) stays as it was, which leads there
// too. Returns 0 or the error of the record that says how it ended.
static inline int guest_overlay_record(int version, const char *pending) {
    if (pending != NULL)
        return guest_put_file_whole(GUEST_OVERLAY_PENDING, pending, strlen(pending), 0644);
    char text[16];
    int length = snprintf(text, sizeof(text), "%d\n", version);
    int err = guest_put_file_whole(GUEST_OVERLAY_VERSION, text, (size_t) length, 0644);
    if (err < 0)
        return err;
    // Empty the list, also one left by an earlier version, and put a file in
    // place of anything else found there.
    struct statbuf info;
    if (generic_statat(AT_PWD, GUEST_OVERLAY_PENDING, &info, false) == 0 &&
            ((info.mode & S_IFMT) != S_IFREG || info.size != 0))
        guest_put_file_whole(GUEST_OVERLAY_PENDING, "", 0, 0644);
    return 0;
}

#endif
