// Tests for app/GuestFileReplace.h. The guest's file calls are answered here
// by the same calls on a folder of this machine, with failures on request:
// a full disk, a filesystem without RENAME_NOREPLACE, and a name that is
// taken between two steps. Run with tests/imports/run.sh.
// tests/overlay/app-writes.c runs the same code on the guest's own fakefs.

#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app/GuestFileReplace.h"

static int failures;
static void check(bool ok, const char *what) {
    if (!ok) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static char root[64];
static long space = -1;          // bytes that still fit, or -1
static bool plain_rename_only;   // RENAME_NOREPLACE is EINVAL
static bool rename_fails;
static const char *watched;      // its size just before each rename
static long size_at_rename;
static int unsynced;             // files written and not synced since
static int unsynced_renames;

static const char *host(const char *path) {
    static char names[4][512];
    static int next;
    char *name = names[next++ % 4];
    snprintf(name, sizeof(names[0]), "%s%s", root, path);
    return name;
}

static int at_fd(struct fd *at) {
    return at == AT_PWD ? AT_FDCWD : at->real_fd;
}
static const char *at_path(struct fd *at, const char *path) {
    return at == AT_PWD ? host(path) : path;
}
static int result(int value) {
    if (value >= 0)
        return 0;
    switch (errno) {
        case ENOENT: return _ENOENT;
        case EEXIST: return _EEXIST;
        case EISDIR: return _EISDIR;
        case ENOTEMPTY: return _ENOTEMPTY;
        case ELOOP: return _ELOOP;
        case ENOTDIR: return _ENOTDIR;
        default: return _EIO;
    }
}

static ssize_t test_write(struct fd *fd, const void *buffer, size_t size) {
    if (space == 0)
        return _ENOSPC;
    if (space > 0 && size > (size_t) space)
        size = (size_t) space;
    ssize_t n = write(fd->real_fd, buffer, size);
    if (space > 0)
        space -= n;
    unsynced = 1;
    return n;
}

static int test_fsync(struct fd *fd) {
    unsynced = 0;
    return fsync(fd->real_fd) == 0 ? 0 : _EIO;
}

struct test_fd {
    struct fd fd; // first, so that one is the other
    DIR *dir;
};

static int test_readdir(struct fd *fd, struct dir_entry *entry) {
    struct test_fd *test = (struct test_fd *) fd;
    if (test->dir == NULL)
        test->dir = fdopendir(dup(fd->real_fd));
    struct dirent *found = readdir(test->dir);
    if (found == NULL)
        return 0;
    snprintf(entry->name, sizeof(entry->name), "%s", found->d_name);
    return 1;
}

static const struct fd_ops test_ops = {.write = test_write, .readdir = test_readdir, .fsync = test_fsync};

struct fd *generic_openat(struct fd *at, const char *path, int flags, int mode) {
    int host_flags = (flags & O_WRONLY_) ? O_WRONLY : O_RDONLY;
    if (flags & O_CREAT_) host_flags |= O_CREAT;
    if (flags & O_EXCL_) host_flags |= O_EXCL;
    if (flags & O_NOFOLLOW_) host_flags |= O_NOFOLLOW;
    if (flags & O_DIRECTORY_) host_flags |= O_DIRECTORY;
    int real = openat(at_fd(at), at_path(at, path), host_flags, mode);
    if (real < 0)
        return ERR_PTR(result(-1));
    struct fd *fd = calloc(1, sizeof(struct test_fd));
    fd->real_fd = real;
    fd->ops = &test_ops;
    return fd;
}
struct fd *generic_open(const char *path, int flags, int mode) {
    return generic_openat(AT_PWD, path, flags, mode);
}
int fd_close(struct fd *fd) {
    if (((struct test_fd *) fd)->dir != NULL)
        closedir(((struct test_fd *) fd)->dir);
    close(fd->real_fd);
    free(fd);
    return 0;
}
int generic_statat(struct fd *at, const char *path, struct statbuf *out, bool follow) {
    struct stat st;
    int err = result(fstatat(at_fd(at), at_path(at, path), &st, follow ? 0 : AT_SYMLINK_NOFOLLOW));
    if (err == 0) {
        memset(out, 0, sizeof(*out));
        out->mode = st.st_mode;
        out->size = (uint64_t) st.st_size;
        out->inode = st.st_ino;
    }
    return err;
}
int generic_setattrat(struct fd *at, const char *path, struct attr attr, bool follow) {
    (void) follow;
    return attr.type == attr_mode ? result(fchmodat(at_fd(at), at_path(at, path), attr.mode, 0)) : _EINVAL;
}
int generic_unlinkat(struct fd *at, const char *path) {
    return result(unlinkat(at_fd(at), at_path(at, path), 0));
}
int generic_rmdirat(struct fd *at, const char *path) {
    return result(unlinkat(at_fd(at), at_path(at, path), AT_REMOVEDIR));
}
int generic_mkdirat(struct fd *at, const char *path, mode_t_ mode) {
    return result(mkdirat(at_fd(at), at_path(at, path), mode));
}
int generic_renameat2(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst, int flags) {
    (void) src_at, (void) dst_at;
    struct stat st;
    if (watched != NULL)
        size_at_rename = lstat(host(watched), &st) == 0 ? (long) st.st_size : -1;
    if (flags != 0) {
        if (lstat(host(dst), &st) == 0)
            return _EEXIST;
        if (plain_rename_only)
            return _EINVAL;
    }
    if (rename_fails)
        return _EIO;
    unsynced_renames += unsynced;
    return result(rename(host(src), host(dst)));
}
int generic_renameat(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst) {
    return generic_renameat2(src_at, src, dst_at, dst, 0);
}

static void put(const char *path, const char *text) {
    FILE *file = fopen(host(path), "w");
    assert(file != NULL);
    fputs(text, file);
    fclose(file);
}
static bool holds(const char *path, const char *text) {
    char buffer[256] = "";
    struct stat st;
    if (lstat(host(path), &st) != 0 || !S_ISREG(st.st_mode))
        return false;
    FILE *file = fopen(host(path), "r");
    size_t n = fread(buffer, 1, sizeof(buffer) - 1, file);
    fclose(file);
    buffer[n] = '\0';
    return strcmp(buffer, text) == 0;
}
static bool there(const char *path) {
    struct stat st;
    return lstat(host(path), &st) == 0;
}
static int entries(const char *path) {
    DIR *dir = opendir(host(path));
    int count = 0;
    while (readdir(dir) != NULL)
        count++;
    closedir(dir);
    return count - 2;
}
static unsigned mode_of(const char *path) {
    struct stat st;
    return lstat(host(path), &st) == 0 ? st.st_mode & 07777 : 0;
}

static void test_names(void) {
    char name[GUEST_PARTIAL_NAME_SIZE], other[GUEST_PARTIAL_NAME_SIZE];
    guest_partial_name(0, name);
    check(strcmp(name, ".termios-import-0000000000000000.partial") == 0, "a name has all its digits");
    check(guest_partial_name_is(name), "its own name is known");
    guest_partial_name(UINT64_MAX, other);
    check(guest_partial_name_is(other) && strcmp(name, other) != 0, "the longest name fits");
    check(!guest_partial_name_is("photo.partial"), "another program's partial file");
    check(!guest_partial_name_is(".termios-import-0000.partial"), "too few digits");
    check(!guest_partial_name_is(".termios-import-00000000000000000.partial"), "too many digits");
    check(!guest_partial_name_is(".termios-import-000000000000000G.partial"), "no digit");
    check(!guest_partial_name_is(".termios-import-0000000000000000.partial.txt"), "more after the name");
    check(!guest_partial_name_is(".termios-import-/../../etc/passwd.partial"), "a path");
}

static void test_records(void) {
    check(!guest_partial_record_kept(0, true, 10), "removed: forgotten");
    check(!guest_partial_record_kept(_ENOENT, true, 10), "already gone: forgotten");
    check(guest_partial_record_kept(_ENOENT, false, 10), "the folder is not there: tried again later");
    check(guest_partial_record_kept(_EIO, true, 10), "could not be removed: tried again later");
    check(!guest_partial_record_kept(_EIO, true, GUEST_PARTIAL_KEEP_SECONDS), "not for ever");
    check(!guest_partial_record_kept(_ENOENT, false, -5), "a date in the future: forgotten");
}

static void test_unfinished(void) {
    check(guest_import_unfinished(false, false), "a file read where it was: told");
    check(guest_import_unfinished(true, true), "the copy iOS made is still there: told");
    check(!guest_import_unfinished(true, false), "the copy iOS made is gone: the import was complete");
}

static void test_publish(void) {
    for (int plain = 0; plain < 2; plain++) {
        plain_rename_only = plain;
        put("/new", "whole");
        check(guest_partial_publish("/new", "/file") == 0 && holds("/file", "whole") && !there("/new"),
                "the finished file has its name");
        put("/new", "second");
        check(guest_partial_publish("/new", "/file") == _EEXIST && holds("/file", "whole") && holds("/new", "second"),
                "a file with the name is not replaced");
        assert(symlink("nowhere", host("/link")) == 0);
        check(guest_partial_publish("/new", "/link") == _EEXIST && there("/link") && !there("/nowhere"),
                "a link with the name is neither replaced nor followed");
        assert(mkdir(host("/folder"), 0755) == 0);
        put("/folder/inside", "x");
        check(guest_partial_publish("/folder", "/folder-2") == 0 && holds("/folder-2/inside", "x"), "a whole folder");
        assert(mkdir(host("/folder"), 0755) == 0);
        check(guest_partial_publish("/folder", "/folder-2") == _EEXIST && holds("/folder-2/inside", "x"),
                "a folder with the name is not replaced");
        rename_fails = true;
        check(guest_partial_publish("/new", "/other") < 0 && !there("/other"), "a failed rename leaves no empty file");
        check(guest_partial_publish("/folder", "/other") < 0 && !there("/other"), "a failed rename leaves no empty folder");
        rename_fails = false;
        check(guest_remove_tree("/folder-2") == 0 && guest_remove_tree("/folder") == 0 && guest_remove_tree("/file") == 0 &&
                guest_remove_tree("/link") == 0 && guest_remove_tree("/new") == 0 && entries("") == 0, "all removed");
    }
    plain_rename_only = false;
}

static void test_remove(void) {
    assert(mkdir(host("/keep"), 0755) == 0 && mkdir(host("/tree"), 0755) == 0 && mkdir(host("/tree/a"), 0755) == 0);
    put("/keep/file", "mine");
    put("/tree/a/file", "x");
    for (int i = 0; i < 100; i++) {
        char name[32];
        snprintf(name, sizeof(name), "/tree/a/%d", i);
        put(name, "x");
    }
    assert(symlink("../keep", host("/tree/link")) == 0 && symlink("../../keep/file", host("/tree/a/link")) == 0);
    check(guest_remove_tree("/tree") == 0 && !there("/tree"), "a folder with links in it is removed");
    check(holds("/keep/file", "mine"), "what the links lead to stays");
    assert(symlink("keep", host("/tree")) == 0);
    check(guest_remove_tree("/tree") == 0 && !there("/tree") && holds("/keep/file", "mine"),
            "a link at the name itself is removed, not what it leads to");
    check(guest_remove_tree("/tree") == _ENOENT, "nothing there");
    assert(guest_remove_tree("/keep") == 0);
}

static void test_replace(void) {
    assert(mkdir(host("/bin"), 0755) == 0);
    put("/bin/tool", "old version");
    assert(chmod(host("/bin/tool"), 0600) == 0);
    watched = "/bin/tool";
    check(guest_put_file_whole("/bin/tool", "new", 3, 0755) == 0 && holds("/bin/tool", "new"), "a file is replaced");
    check(unsynced_renames == 0, "its content is on the storage before it has its name");
    check(size_at_rename == 11, "the old file is whole until the new one takes its place");
    watched = NULL;
    check(mode_of("/bin/tool") == 0755 && entries("/bin") == 1, "with the mode asked for, and nothing left over");
    space = 2;
    check(guest_put_file_whole("/bin/tool", "newer", 5, 0755) == _ENOSPC, "a full disk is an error");
    space = -1;
    check(holds("/bin/tool", "new") && entries("/bin") == 1, "after a full disk the old file is whole");
    put("/bin/.tool.termios-new", "cut");
    check(guest_put_file_whole("/bin/tool", "newer", 5, 04755) == 0 && holds("/bin/tool", "newer") &&
            mode_of("/bin/tool") == 04755 && entries("/bin") == 1, "what an earlier attempt left is no obstacle");
    put("/target", "untouched");
    assert(symlink("../target", host("/bin/.tool.termios-new")) == 0);
    check(guest_put_file_whole("/bin/tool", "third", 5, 0755) == 0 && holds("/target", "untouched") &&
            holds("/bin/tool", "third"), "a link at the temporary name is not written through");
    assert(symlink("../target", host("/bin/link")) == 0);
    check(guest_put_file_whole("/bin/link", "file", 4, 0644) == 0 && holds("/bin/link", "file") &&
            holds("/target", "untouched"), "a link at the name is replaced, not written through");
    check(guest_put_file_whole("/bin/none", "", 0, 0644) == 0 && holds("/bin/none", ""), "an empty new file");
    check(guest_put_file_whole("/bin", "x", 1, 0644) == _EISDIR && there("/bin/tool"), "a folder is not replaced");
    assert(guest_remove_tree("/bin") == 0 && guest_remove_tree("/target") == 0);
}

// One launch as CurrentRoot.m does it: writes the files of version that are
// due (all, or those the last attempt left), and records the result.
static int launch(int version, const char *const *paths, size_t count, const char *content) {
    char installed[16] = "0", left[256] = "", first[32], pending[256];
    FILE *file = fopen(host(GUEST_OVERLAY_VERSION), "r");
    if (file != NULL) {
        installed[fread(installed, 1, sizeof(installed) - 1, file)] = '\0';
        fclose(file);
    }
    if (atoi(installed) >= version)
        return 0;
    file = fopen(host(GUEST_OVERLAY_PENDING), "r");
    if (file != NULL) {
        left[fread(left, 1, sizeof(left) - 1, file)] = '\0';
        fclose(file);
    }
    snprintf(first, sizeof(first), "version %d\n", version);
    bool retry = strncmp(left, first, strlen(first)) == 0;
    int failed = 0;
    strcpy(pending, first);
    for (size_t i = 0; i < count; i++) {
        if (retry && strstr(left, paths[i]) == NULL)
            continue;
        if (guest_update_file_whole(paths[i], content, strlen(content), 0755) < 0) {
            failed++;
            strcat(strcat(pending, paths[i]), "\n");
        }
    }
    guest_overlay_record(version, failed > 0 ? pending : NULL);
    return failed;
}

static void test_launch(void) {
    static const char *const paths[] = {"/bin/login-as", "/bin/other"};
    assert(mkdir(host("/bin"), 0755) == 0 && mkdir(host("/ish"), 0755) == 0);
    check(launch(1, paths, 2, "one") == 0 && holds("/bin/login-as", "one") && holds(GUEST_OVERLAY_VERSION, "1\n"),
            "a first launch writes the files and the version");
    space = 0;
    check(launch(2, paths, 2, "two") == 2 && holds("/bin/login-as", "one") && mode_of("/bin/login-as") == 0755 &&
            holds("/bin/other", "one"), "full storage: every old file stays whole");
    check(holds(GUEST_OVERLAY_VERSION, "1\n") && entries("/bin") == 2 && entries("/ish") == 1,
            "full storage: the new version is not recorded and nothing is left over");
    space = 3; // one file fits, the other and the list of what is missing do not
    check(launch(2, paths, 2, "two") == 1 && holds("/bin/login-as", "two") && holds("/bin/other", "one") &&
            holds(GUEST_OVERLAY_VERSION, "1\n"), "storage for one file: the other stays whole");
    space = -1;
    check(launch(2, paths, 2, "two") == 0 && holds("/bin/other", "two") && holds(GUEST_OVERLAY_VERSION, "2\n"),
            "with space again the next launch repairs it");

    // Something else where a file goes is refused, and only that is retried.
    assert(unlink(host("/bin/other")) == 0 && symlink("login-as", host("/bin/other")) == 0);
    check(launch(3, paths, 2, "three") == 1 && holds("/bin/login-as", "three") && there("/bin/other") &&
            holds(GUEST_OVERLAY_PENDING, "version 3\n/bin/other\n") && holds(GUEST_OVERLAY_VERSION, "2\n"),
            "a link where a file goes is refused and listed");
    check(guest_update_file_whole("/bin/other", "x", 1, 0644) == _EINVAL && guest_update_file_whole("/bin", "x", 1, 0644) ==
            _EISDIR, "a link and a folder are refused");
    assert(unlink(host("/bin/other")) == 0 && mkfifo(host("/bin/other"), 0644) == 0);
    check(launch(3, paths, 2, "three") == 1, "a FIFO is refused without waiting");
    put("/bin/login-as", "edited");
    assert(unlink(host("/bin/other")) == 0);
    check(launch(3, paths, 2, "three") == 0 && holds("/bin/other", "three") && holds("/bin/login-as", "edited") &&
            holds(GUEST_OVERLAY_VERSION, "3\n") && holds(GUEST_OVERLAY_PENDING, ""),
            "the retry writes only what was missing and empties the list");
    assert(guest_remove_tree("/bin") == 0 && guest_remove_tree("/ish") == 0);
}

int main(void) {
    alarm(30);
    snprintf(root, sizeof(root), "/tmp/termios-imports-XXXXXX");
    assert(mkdtemp(root) != NULL);
    test_names();
    test_records();
    test_unfinished();
    test_publish();
    test_remove();
    test_replace();
    test_launch();
    rmdir(root);
    printf("file replace: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
