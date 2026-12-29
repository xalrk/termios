// Host-linked, with symlinkat wrapped: when a folder is mounted, the guest
// sees the mount point as mounted from the moment its host link exists. A
// rename of the point made right after the link is created is refused with
// EBUSY (it would move the link), and the folder is reachable through it.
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

int __real_symlinkat(const char *target, int dir_fd, const char *path);

// Set: the next link creation is followed by guest calls on the point.
static int probe_after_link;
static int rename_result = 1, stat_result = 1;

int __wrap_symlinkat(const char *target, int dir_fd, const char *path) {
    int result = __real_symlinkat(target, dir_fd, path);
    if (result == 0 && probe_after_link) {
        probe_after_link = 0;
        struct statbuf st;
        stat_result = generic_statat(AT_PWD, "/mnt/f/inner", &st, true);
        rename_result = generic_renameat(AT_PWD, "/mnt/f", AT_PWD, "/mnt/g");
    }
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

int main(void) {
    alarm(60);
    char dir[] = "/tmp/host-bind-mount-link-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
    char data[600], folder[600], inner[700];
    snprintf(data, sizeof(data), "%s/data", dir);
    snprintf(folder, sizeof(folder), "%s/folder", dir);
    snprintf(inner, sizeof(inner), "%s/inner", folder);
    assert(mkdir(folder, 0777) == 0);
    FILE *f = fopen(inner, "w");
    assert(f != NULL && fputs("inner\n", f) >= 0 && fclose(f) == 0);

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

    probe_after_link = 1;
    check(fakefs_bind_mount("/mnt/f", folder, false) == 0, "a folder mounts");
    check(rename_result == _EBUSY, "a rename of the point once its link exists is refused with EBUSY");
    check(stat_result == 0, "the folder is reachable through the point once its link exists");
    struct statbuf st;
    check(generic_statat(AT_PWD, "/mnt/f/inner", &st, true) == 0 && st.size == 6,
            "the folder is reachable after the mount");
    check(generic_statat(AT_PWD, "/mnt/g", &st, true) < 0, "nothing was moved to the new name");
    check(fakefs_bind_unmount("/mnt/f") == 0, "the folder unmounts");

    char cmd[sizeof(dir) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("bind-mount-link-ok\n");
    return 0;
}
