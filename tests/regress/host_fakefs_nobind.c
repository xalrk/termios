// Host-linked, with pthread_rwlock_rdlock wrapped: on a fakefs root with no
// folder mounted, file operations skip the table of mounted folders and its
// lock (each took it several times); with a folder mounted, paths below it
// still reach the folder, and after the unmount the lock is skipped again.
#define ISH_INTERNAL // fs/fake.h
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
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

int __real_pthread_rwlock_rdlock(pthread_rwlock_t *lock);
static atomic_int read_locks;
int __wrap_pthread_rwlock_rdlock(pthread_rwlock_t *lock) {
    atomic_fetch_add(&read_locks, 1);
    return __real_pthread_rwlock_rdlock(lock);
}

#define LOOPS 200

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

// Read locks taken by LOOPS stats of path; *ok is whether they all succeeded.
static int stat_locks(const char *path, bool *ok) {
    struct statbuf st;
    *ok = true;
    int before = atomic_load(&read_locks);
    for (int i = 0; i < LOOPS; i++)
        if (generic_statat(AT_PWD, path, &st, true) < 0)
            *ok = false;
    return atomic_load(&read_locks) - before;
}

int main(void) {
    alarm(60);
    char dir[] = "/tmp/host-fakefs-nobind-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
    char data[600], folder[600], inner[700];
    snprintf(data, sizeof(data), "%s/data", dir);
    snprintf(folder, sizeof(folder), "%s/folder", dir);
    snprintf(inner, sizeof(inner), "%s/inner", folder);
    assert(mkdir(folder, 0777) == 0);
    FILE *f = fopen(inner, "w");
    assert(f != NULL && fputs("inner\n", f) >= 0 && fclose(f) == 0);

    // The root's own entry first: the first process opens it.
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
    struct fd *file = generic_open("/file", O_WRONLY_ | O_CREAT_, 0644);
    assert(!IS_ERR(file));
    fd_close(file);

    bool ok;
    int locks = stat_locks("/file", &ok);
    char what[200];
    snprintf(what, sizeof(what), "no folder mounted: %d stats took %d read locks", LOOPS, locks);
    check(ok && locks < LOOPS / 2, what);

    check(fakefs_bind_mount("/mnt/f", folder, false) == 0, "a folder mounts");
    struct statbuf st;
    check(generic_statat(AT_PWD, "/mnt/f/inner", &st, true) == 0 && st.size == 6,
            "a file in the mounted folder is found");
    // With a folder mounted every lookup consults the table: this shows
    // that the count above sees its lock.
    locks = stat_locks("/file", &ok);
    snprintf(what, sizeof(what), "a folder mounted: %d stats took %d read locks", LOOPS, locks);
    check(ok && locks >= LOOPS, what);

    check(fakefs_bind_unmount("/mnt/f") == 0, "the folder unmounts");
    check(generic_statat(AT_PWD, "/mnt/f/inner", &st, true) < 0, "its file is gone after the unmount");
    locks = stat_locks("/file", &ok);
    snprintf(what, sizeof(what), "unmounted again: %d stats took %d read locks", LOOPS, locks);
    check(ok && locks < LOOPS / 2, what);

    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("fakefs-nobind-ok\n");
    return 0;
}
