// Host-linked: a start with a copied meta.db, which gives entries new numbers
// and links the names of one file again. It leaves the files of mounted
// folders alone, mounted at the moment or not, and keeps their entries.
#define _GNU_SOURCE
#define ISH_INTERNAL // fs/fake.h
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sqlite3.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "fs/fake.h"
#include "fs/fake-db.h"
#include "fs/fd.h"
#include "fs/path.h"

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

static char folder[600], data[600], dir[] = "/tmp/host-bind-rebuild-XXXXXX";

static const char *in(const char *base, const char *name) {
    static char paths[4][1300];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, sizeof(paths[0]), "%s/%s", base, name);
    return path;
}

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f != NULL && fputs(text, f) >= 0 && fclose(f) == 0);
}

static int holds(const char *path, const char *text) {
    char found[100] = "";
    FILE *f = fopen(path, "r");
    if (f != NULL) {
        if (fgets(found, sizeof(found), f) == NULL)
            found[0] = 0;
        fclose(f);
    }
    if (strcmp(found, text) == 0)
        return 1;
    printf("  %s holds \"%s\"\n", path, found);
    return 0;
}

static int same(const char *a, const char *b) {
    struct stat one, two;
    return stat(a, &one) == 0 && stat(b, &two) == 0 && one.st_ino == two.st_ino;
}

// The rebuild, as at a start after the system was copied: the file system is
// opened once more, and meta.db says that it had another inode number.
static void rebuild(void) {
    sqlite3 *db;
    assert(sqlite3_open_v2(in(dir, "meta.db"), &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    assert(sqlite3_exec(db, "update meta set db_inode = db_inode + 1", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    char root_path[] = "";
    struct mount *root = mount_find(root_path);
    int root_fd = open(data, O_RDONLY | O_DIRECTORY);
    assert(root_fd >= 0);
    assert(fake_db_deinit(&root->fakefs) == 0);
    assert(fake_db_init(&root->fakefs, in(dir, "meta.db"), root_fd) == 0);
    close(root_fd);
    mount_release(root);
}

static void pair(const char *a, const char *b) { // two names of a file, both seen
    put(in(folder, a), "old");
    assert(link(in(folder, a), in(folder, b)) == 0);
    struct statbuf st;
    assert(generic_statat(AT_PWD, in("/mnt/f", a), &st, false) == 0);
    assert(generic_statat(AT_PWD, in("/mnt/f", b), &st, false) == 0);
    put(in(folder, "new"), "the user's new text");
    assert(rename(in(folder, "new"), in(folder, b)) == 0);
}

int main(void) {
    alarm(60);
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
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
    fakefs_bind_set_owner(1000, 1000, "/home/u");
    assert(fakefs_bind_mount("/mnt/f", folder, false) == 0);

    fd_close(made("/mnt/f/secret", 0, 0600));
    fd_close(made("/mnt/f/script", 1000, 0755));
    pair("a", "b");
    // Termios's own files: their links are what the rebuild is for.
    fd_close(made("/one", 5, 0640));
    assert(generic_linkat(AT_PWD, "/one", AT_PWD, "/two", false) == 0);
    put(in(data, "copy"), "");
    assert(rename(in(data, "copy"), in(data, "two")) == 0);
    rebuild();
    check(holds(in(folder, "a"), "old") && holds(in(folder, "b"), "the user's new text"), "a replaced file keeps its text");
    check(!same(in(folder, "a"), in(folder, "b")), "and stays a file of its own");
    check(is("/mnt/f/secret", 0, 0600) && is("/mnt/f/script", 1000, 0755), "owners and modes in the folder stay");
    check(same(in(data, "one"), in(data, "two")) && is("/two", 5, 0640), "links outside of it are made again");

    // The same while nothing leads to the folder.
    pair("c", "d");
    char link_to[1000];
    ssize_t len = readlink(in(data, "mnt/f"), link_to, sizeof(link_to) - 1);
    assert(len > 0);
    link_to[len] = 0;
    assert(unlink(in(data, "mnt/f")) == 0);
    rebuild();
    assert(symlink(link_to, in(data, "mnt/f")) == 0);
    check(holds(in(folder, "c"), "old") && holds(in(folder, "d"), "the user's new text"), "a folder not mounted, too");
    check(is("/mnt/f/secret", 0, 0600) && is("/mnt/f/script", 1000, 0755), "and its owners and modes stay");
    check(is("/mnt/f/d", 1000, 0644), "a replaced file is the login user's");

    char cmd[sizeof(dir) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("bind-rebuild-ok\n");
    return 0;
}
