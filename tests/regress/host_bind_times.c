// Host-linked, with statx wrapped: the host moves the time a file was made
// back when the time it was changed is set to an earlier one, as APFS does. A
// file of a mounted folder keeps its owner and mode then.
#define _GNU_SOURCE
#define ISH_INTERNAL // fs/fake.h
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "fs/fake.h"
#include "fs/fake-db.h"
#include "fs/fd.h"
#include "fs/path.h"

int __real_statx(int dir_fd, const char *path, int flags, unsigned mask, struct statx *buf);

int __wrap_statx(int dir_fd, const char *path, int flags, unsigned mask, struct statx *buf) {
    int result = __real_statx(dir_fd, path, flags, mask | STATX_MTIME, buf);
    if (result == 0 && (buf->stx_mtime.tv_sec < buf->stx_btime.tv_sec))
        buf->stx_btime = buf->stx_mtime;
    return result;
}

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// A fresh fakefs directory (data/ and meta.db with the fakefsify schema).
static void make_fs(const char *dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/data", dir);
    assert(mkdir(path, 0777) == 0);
    snprintf(path, sizeof(path), "%s/meta.db", dir);
    sqlite3 *db;
    assert(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK);
    const char *schema =
        "pragma journal_mode=wal;"
        "create table meta (id integer unique default 0, db_inode integer);"
        "insert into meta (db_inode) values (0);"
        "create table stats (inode integer primary key, stat blob);"
        "create table paths (path blob primary key, inode integer references stats(inode));"
        "create index inode_to_path on paths (inode, path);"
        "pragma user_version=3;";
    assert(sqlite3_exec(db, schema, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
}

static int is(const char *path, uid_t_ uid, mode_t_ mode) {
    struct statbuf st;
    int err = generic_statat(AT_PWD, path, &st, false);
    if (err == 0 && st.uid == uid && (st.mode & 07777) == mode)
        return 1;
    printf("  %s: error %d, %u %o\n", path, err, st.uid, st.mode & 07777);
    return 0;
}

static struct fd *made(const char *path, uid_t_ uid, mode_t_ mode) {
    struct fd *fd = generic_openat(AT_PWD, path, O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
    assert(!IS_ERR(fd));
    assert(generic_setattrat(AT_PWD, path, make_attr(uid, uid), false) == 0);
    assert(generic_setattrat(AT_PWD, path, make_attr(mode, mode), false) == 0);
    assert(is(path, uid, mode));
    return fd;
}

int main(void) {
    alarm(60);
    char dir[] = "/tmp/host-bind-times-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
    char data[600], folder[600];
    snprintf(data, sizeof(data), "%s/data", dir);
    snprintf(folder, sizeof(folder), "%s/folder", dir);
    assert(mkdir(folder, 0777) == 0);
    assert(mount_root(&fakefs, data) == 0);
    char root_path[] = "";
    struct mount *root = mount_find(root_path);
    struct ish_stat dir_stat = {.mode = S_IFDIR | 0755};
    db_begin_write(&root->fakefs);
    path_create(&root->fakefs, "", &dir_stat);
    db_commit(&root->fakefs);
    mount_release(root);
    assert(become_first_process() == 0);
    assert(generic_mkdirat(AT_PWD, "/mnt", 0755) == 0);
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);

    const struct timespec old = {.tv_sec = 946684800}, older = {.tv_sec = 915148800};
    struct fd *fd = made("/mnt/f/script", 7, 0755);
    assert(generic_utime(AT_PWD, "/mnt/f/script", old, old, false) == 0);
    check(is("/mnt/f/script", 7, 0755), "an earlier time, set by path");
    assert(generic_utime(AT_PWD, "/mnt/f/script", older, older, false) == 0);
    check(is("/mnt/f/script", 7, 0755), "and a still earlier one");
    fd_close(fd);
    fd = made("/mnt/f/private", 0, 0600);
    assert(fd->mount->fs->futime(fd, old, old) == 0);
    check(is("/mnt/f/private", 0, 0600), "an earlier time, set by descriptor");
    fd_close(fd);
    assert(generic_mkdirat(AT_PWD, "/mnt/f/dir", 0700) == 0 && is("/mnt/f/dir", 0, 0700));
    assert(generic_utime(AT_PWD, "/mnt/f/dir", old, old, false) == 0);
    check(is("/mnt/f/dir", 0, 0700), "an earlier time of a folder");

    char cmd[sizeof(dir) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("bind-times-ok\n");
    return 0;
}
