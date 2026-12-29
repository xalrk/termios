// Host-linked: extended attributes in the fakefs database (fs/fake-db.c).
//   1. a database made before they existed gains the table, and what a build
//      from before does to it (it knows no xattrs table) leaves nothing
//      behind for an inode number used again;
//   2. set, get, list and remove with Linux's flags, sizes and limits, by
//      inode: through hard links and renames, gone with the inode;
//   3. a rebuild, which gives every file a new inode number, takes them along;
//   4. a full disk is ENOSPC to the guest, never the end of the app;
//   5. nor is one during the mount: an upgrade that only adds something waits
//      for a later mount, any other and a rebuild fail the mount with ENOSPC
//      and leave the database and the files as they were.
// And without a root file system every path is missing, instead of an end.
#define _GNU_SOURCE // RTLD_NEXT
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sqlite3.h>
#include "fs/fake-db.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"

static int failures;
#define CHECK(ok) do { if (!(ok)) { printf("FAIL line %d: %s\n", __LINE__, #ok); failures++; } } while (0)

static char dir[64], db_path[128], data_path[128];
static int root_fd = -1;
static struct fakefs_db fs;

static void sql(const char *text) {
    sqlite3 *db;
    CHECK(sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK);
    char *message = NULL;
    if (sqlite3_exec(db, text, NULL, NULL, &message) != SQLITE_OK) {
        printf("FAIL sql: %s: %s\n", text, message);
        failures++;
    }
    sqlite3_free(message);
    sqlite3_close(db);
}

static long number(const char *text) {
    sqlite3 *db;
    sqlite3_stmt *stmt;
    long res = -1;
    sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL);
    if (sqlite3_prepare_v2(db, text, -1, &stmt, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        res = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return res;
}

static void start(void) {
    memset(&fs, 0, sizeof(fs));
    int err = fake_db_init(&fs, db_path, root_fd);
    if (err != 0) {
        printf("FAIL fake_db_init: %d\n", err);
        exit(1);
    }
}
static void stop(void) {
    CHECK(fake_db_deinit(&fs) == SQLITE_OK);
}

static inode_t make_file(const char *path) {
    int fd = openat(root_fd, path + 1, O_WRONLY | O_CREAT, 0666);
    CHECK(fd >= 0);
    close(fd);
    struct ish_stat stat = {.mode = S_IFREG | 0644, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(&fs);
    inode_t inode = path_create(&fs, path, &stat);
    db_commit(&fs);
    return inode;
}
static inode_t inode_of(const char *path) {
    db_begin_read(&fs);
    inode_t inode = path_get_inode(&fs, path);
    db_commit(&fs);
    return inode;
}

static int set(inode_t inode, const char *name, const void *value, size_t size, int flags) {
    db_begin_write(&fs);
    return (int) db_finish(&fs, inode_xattr_set(&fs, inode, name, value, size, flags));
}
static int drop(inode_t inode, const char *name) {
    db_begin_write(&fs);
    return (int) db_finish(&fs, inode_xattr_remove(&fs, inode, name));
}
static ssize_t get(inode_t inode, const char *name, void *value, size_t size) {
    db_begin_read(&fs);
    return db_finish(&fs, inode_xattr_get(&fs, inode, name, value, size));
}
static ssize_t list(inode_t inode, char *names, size_t size) {
    db_begin_read(&fs);
    return db_finish(&fs, inode_xattr_list(&fs, inode, names, size, NULL));
}
static bool has(inode_t inode, const char *name, const char *value) {
    char got[64];
    ssize_t size = get(inode, name, got, sizeof(got));
    return size == (ssize_t) strlen(value) && memcmp(got, value, size) == 0;
}

static void upgrade(void) {
    sql("create table meta (id integer unique default 0, db_inode integer);"
        "insert into meta (db_inode) values (0);"
        "create table stats (inode integer primary key, stat blob);"
        "create table paths (path blob primary key, inode integer references stats(inode));"
        "create index inode_to_path on paths (inode, path);"
        "pragma user_version=3;");
    start();
    CHECK(number("pragma user_version") == 5);
    inode_t old = make_file("/old");
    CHECK(set(old, "user.a", "1", 1, 0) == 0);
    stop();
    // Every version leaves the number of a newer one as it is.
    sql("pragma foreign_keys=true; delete from paths; delete from stats;");
    CHECK(number("select count(*) from xattrs") == 0);
    start();
    CHECK(make_file("/new") == old && list(old, NULL, 0) == 0);
    stop();
}

static void calls(void) {
    start();
    inode_t f = make_file("/f"), other = make_file("/other");
    char names[64], big[XATTR_SIZE_MAX_], back[XATTR_SIZE_MAX_];
    CHECK(get(f, "user.a", NULL, 0) == _ENODATA);
    CHECK(list(f, NULL, 0) == 0 && list(f, names, sizeof(names)) == 0);
    CHECK(set(f, "user.a", "one", 3, XATTR_REPLACE_) == _ENODATA);
    CHECK(set(f, "user.a", "one", 3, XATTR_CREATE_) == 0);
    CHECK(set(f, "user.a", "two", 3, XATTR_CREATE_) == _EEXIST && has(f, "user.a", "one"));
    CHECK(set(f, "user.a", "three", 5, XATTR_REPLACE_) == 0 && has(f, "user.a", "three"));
    CHECK(get(f, "user.a", NULL, 0) == 5 && get(f, "user.a", back, 4) == _ERANGE);
    CHECK(set(f, "user.empty", "", 0, 0) == 0 && get(f, "user.empty", back, 9) == 0);
    CHECK(list(f, NULL, 0) == 18 && list(f, names, 17) == _ERANGE && list(f, names, 18) == 18);
    CHECK(list(other, NULL, 0) == 0 && get(other, "user.a", NULL, 0) == _ENODATA);
    CHECK(drop(f, "user.b") == _ENODATA && drop(f, "user.empty") == 0 && list(f, NULL, 0) == 7);
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = (char) (i * 7);
    CHECK(set(f, "user.big", big, sizeof(big), 0) == 0);
    CHECK(get(f, "user.big", back, sizeof(back)) == sizeof(back) && memcmp(big, back, sizeof(big)) == 0);
    // A file holds a megabyte of values, and as many names as a list can tell.
    int held = 0;
    for (int i = 0; i < 32; i++) {
        char name[32];
        snprintf(name, sizeof(name), "user.big%d", i);
        int err = set(f, name, big, sizeof(big), 0);
        CHECK(err == 0 || err == _ENOSPC);
        held += err == 0;
    }
    CHECK(held == 14 && has(f, "user.a", "three"));
    int named = 0;
    for (int i = 0; i < 400; i++) {
        char name[XATTR_NAME_MAX_ + 1];
        snprintf(name, sizeof(name), "user.%0250d", i);
        named += set(other, name, "", 0, 0) == 0;
    }
    CHECK(named == XATTR_LIST_MAX_ / 256 && list(other, NULL, 0) == XATTR_LIST_MAX_);

    // By inode: every hard link has them, a rename keeps them, and the last
    // name's end is theirs.
    db_begin_write(&fs);
    path_link(&fs, "/f", "/g");
    path_rename(&fs, "/f", "/h");
    db_commit(&fs);
    CHECK(inode_of("/g") == f && inode_of("/h") == f && has(f, "user.a", "three"));
    db_begin_write(&fs);
    path_unlink(&fs, "/g");
    inode_try_cleanup(&fs, f);
    db_commit(&fs);
    CHECK(has(f, "user.a", "three"));
    db_begin_write(&fs);
    path_unlink(&fs, "/h");
    inode_try_cleanup(&fs, f);
    path_unlink(&fs, "/other");
    inode_try_cleanup(&fs, other);
    db_commit(&fs);
    CHECK(number("select count(*) from xattrs") == 0);
    CHECK(make_file("/again") >= f && list(inode_of("/again"), NULL, 0) == 0);
    stop();
}

static void rebuild(void) {
    start();
    inode_t a = make_file("/a"), b = make_file("/b");
    CHECK(set(a, "user.name", "a", 1, 0) == 0 && set(b, "user.name", "b", 1, 0) == 0 &&
            set(b, "trusted.t", "", 0, 0) == 0);
    CHECK(linkat(root_fd, "a", root_fd, "a2", 0) == 0);
    db_begin_write(&fs);
    path_link(&fs, "/a", "/a2");
    db_commit(&fs);
    stop();
    long before = number("select count(*) from xattrs");
    sql("update meta set db_inode = 1"); // as after a copy to another disk
    start();
    CHECK(inode_of("/a") != a && inode_of("/a") == inode_of("/a2"));
    CHECK(has(inode_of("/a"), "user.name", "a") && has(inode_of("/b"), "user.name", "b"));
    CHECK(get(inode_of("/b"), "trusted.t", NULL, 0) == 0);
    stop();
    CHECK(before == 3 && number("select count(*) from xattrs") == 3);
    CHECK(number("select count(*) from sqlite_master where name like '%_old'") == 0);
}

static void full_disk(void) {
    sql("vacuum"); // no free pages from before
    start();
    inode_t f = make_file("/full");
    CHECK(set(f, "user.kept", "kept", 4, 0) == 0);
    char value[60000] = {0}, name[32], limit[64];
    snprintf(limit, sizeof(limit), "pragma max_page_count = %ld", number("pragma page_count") + 20);
    CHECK(sqlite3_exec(fs.db, limit, NULL, NULL, NULL) == SQLITE_OK);
    int err = 0;
    for (int i = 0; i < 10 && err == 0; i++) {
        snprintf(name, sizeof(name), "user.%d", i);
        err = set(f, name, value, sizeof(value), 0);
    }
    CHECK(err == _ENOSPC);
    CHECK(get(f, name, NULL, 0) == _ENODATA && has(f, "user.kept", "kept"));
    CHECK(set(f, "user.kept", "more", 4, 0) == 0 && has(f, "user.kept", "more"));
    CHECK(inode_of("/full") == f);
    stop();
}

// The database file has at most this many pages while a mount runs (0: no
// limit). The mount's own call of sqlite3_open_v2 comes here and sets it.
// (sqlite3_auto_extension would do, but Apple's SQLite does not have it.)
static long page_limit;
int sqlite3_open_v2(const char *path, sqlite3 **db, int flags, const char *vfs) {
    int (*real)(const char *, sqlite3 **, int, const char *);
    *(void **) &real = dlsym(RTLD_NEXT, "sqlite3_open_v2");
    int err = real(path, db, flags, vfs);
    if (err == SQLITE_OK && page_limit != 0) {
        char text[64];
        snprintf(text, sizeof(text), "pragma max_page_count = %ld", page_limit);
        err = sqlite3_exec(*db, text, NULL, NULL, NULL);
    }
    return err;
}
static int start_limited(long room) {
    page_limit = number("pragma page_count") + room;
    memset(&fs, 0, sizeof(fs));
    int err = fake_db_init(&fs, db_path, root_fd);
    page_limit = 0;
    return err;
}
static ino_t host_inode(const char *path) {
    struct stat stat;
    return fstatat(root_fd, path + 1, &stat, 0) == 0 ? stat.st_ino : 0;
}

static void full_disk_mount(void) {
    // From version 3 only additions: they wait.
    sql("drop table xattrs; drop table bind_meta; drop trigger if exists xattrs_cleanup;"
        "drop trigger if exists bind_meta_cleanup; delete from paths; delete from stats; pragma user_version=3; vacuum;");
    CHECK(start_limited(0) == 0);
    CHECK(number("pragma user_version") == 3);
    sqlite3_exec(fs.db, "pragma max_page_count = 1000000", NULL, NULL, NULL);
    inode_t f = make_file("/early");
    CHECK(set(f, "user.a", "1", 1, 0) == _ENOSPC && set(f, "user.a", "1", 1, XATTR_REPLACE_) == _ENODATA);
    CHECK(get(f, "user.a", NULL, 0) == _ENODATA && list(f, NULL, 0) == 0 && drop(f, "user.a") == _ENODATA);
    CHECK(inode_of("/early") == f);
    stop();
    start();
    CHECK(number("pragma user_version") == 5);
    CHECK(inode_of("/early") == f && set(f, "user.a", "1", 1, 0) == 0);

    // Hard links and enough files for a rebuild to need space.
    db_begin_write(&fs);
    path_link(&fs, "/early", "/link");
    db_commit(&fs);
    int fd = openat(root_fd, "link", O_WRONLY | O_CREAT, 0666); // a copy, as after a move to another disk
    close(fd);
    for (int i = 0; i < 300; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/file-with-a-name-of-some-length-%d", i);
        make_file(path);
    }
    stop();
    sql("vacuum");
    long paths = number("select count(*) from paths");
    sql("update meta set db_inode = 1");
    ino_t link_before = host_inode("/link");
    CHECK(start_limited(2) == _ENOSPC && fs.db == NULL);
    CHECK(number("select count(*) from paths") == paths && number("select count(*) from xattrs") == 1);
    CHECK(number("select count(*) from sqlite_master where name like '%_old'") == 0);
    CHECK(number("select db_inode from meta") == 1);
    CHECK(host_inode("/link") != 0 && (host_inode("/link") == link_before || host_inode("/link") == host_inode("/early")));
    start();
    CHECK(number("select count(*) from paths") == paths);
    CHECK(host_inode("/link") == host_inode("/early"));
    CHECK(inode_of("/link") == inode_of("/early") && inode_of("/early") == host_inode("/early"));
    CHECK(has(inode_of("/link"), "user.a", "1"));
    stop();

    // A version that changes what is there is needed: the mount fails.
    sql("drop index inode_to_path; pragma user_version=0; vacuum;");
    CHECK(start_limited(0) == _ENOSPC && fs.db == NULL);
    CHECK(number("pragma user_version") == 0 && number("select count(*) from paths") == paths);
    start();
    CHECK(number("pragma user_version") == 5 && number("select count(*) from paths") == paths);
    stop();
}

static void no_root(void) {
    struct statbuf stat;
    CHECK(generic_statat(AT_PWD, "/etc/resolv.conf", &stat, true) == _ENOENT);
    CHECK(generic_open("/etc/resolv.conf", O_RDONLY_, 0) == ERR_PTR(_ENOENT));
    CHECK(IS_ERR(generic_open("/etc/resolv.conf", O_WRONLY_ | O_CREAT_ | O_EXCL_, 0644)));
    CHECK(generic_mkdirat(AT_PWD, "/etc", 0755) < 0 && generic_unlinkat(AT_PWD, "/etc") < 0);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    no_root();
    strcpy(dir, "/tmp/fakefs-xattr-XXXXXX");
    if (mkdtemp(dir) == NULL)
        return 1;
    snprintf(db_path, sizeof(db_path), "%s/meta.db", dir);
    snprintf(data_path, sizeof(data_path), "%s/data", dir);
    mkdir(data_path, 0777);
    root_fd = open(data_path, O_RDONLY | O_DIRECTORY);
    upgrade();
    calls();
    rebuild();
    full_disk();
    full_disk_mount();
    char command[128];
    snprintf(command, sizeof(command), "rm -rf '%s'", dir);
    if (system(command) != 0)
        printf("could not remove %s\n", dir);
    if (failures == 0)
        printf("fakefs-xattr-ok\n");
    return failures != 0;
}
