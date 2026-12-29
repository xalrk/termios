// Host-linked: who owns a mounted folder. The app names the login user with
// fakefs_bind_set_owner, also after the folders are mounted, as at the first
// start, where the user is made later. A mount point becomes that user's once,
// only while it is as mounting made it, and
// only below /mnt, /media, and the user's home.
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

extern struct mount *g_fakefs_mount;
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

static char dir[] = "/tmp/host-bind-owner-XXXXXX";

static const char *folder_new(const char *name) {
    static char path[600];
    char file[700];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(mkdir(path, 0777) == 0);
    for (const char *const *f = (const char *const[]) {"seen", "unseen", NULL}; *f != NULL; f++) {
        snprintf(file, sizeof(file), "%s/%s", path, *f);
        FILE *made = fopen(file, "w");
        assert(made != NULL && fclose(made) == 0);
    }
    return path;
}

static int is(const char *path, uid_t_ uid, uid_t_ gid, mode_t_ mode) {
    struct statbuf st;
    int err = generic_statat(AT_PWD, path, &st, false);
    if (err == 0 && st.uid == uid && st.gid == gid && (st.mode & 07777) == mode)
        return 1;
    printf("  %s: error %d, %u:%u %o\n", path, err, st.uid, st.gid, st.mode & 07777);
    return 0;
}

static void chown_to(const char *path, uid_t_ uid);

static void run_sql(const char *sql) {
    db_begin_write(&g_fakefs_mount->fakefs);
    assert(sqlite3_exec(g_fakefs_mount->fakefs.db, sql, NULL, NULL, NULL) == SQLITE_OK);
    db_commit(&g_fakefs_mount->fakefs);
}

static void make_private(const char *path) {
    struct fd *fd = generic_openat(AT_PWD, path, O_WRONLY_ | O_CREAT_ | O_EXCL_, 0600);
    assert(!IS_ERR(fd));
    fd_close(fd);
}

// A second name that the host makes for a file of the guest.
static void host_link(const char *folder, const char *from, const char *to) {
    char a[700], b[700];
    snprintf(a, sizeof(a), "%s/%s", folder, from);
    snprintf(b, sizeof(b), "%s/%s", folder, to);
    assert(link(a, b) == 0);
}

static void set_mode(const char *path, mode_t_ mode) {
    assert(generic_setattrat(AT_PWD, path, make_attr(mode, mode), false) == 0);
}

// All names of one host file have one owner and mode.
static void names(void) {
    char folder[600], alias[700];
    strcpy(folder, folder_new("names"));
    assert(fakefs_bind_set_owner(1000, 1001, "/home/u") == 0);
    assert(fakefs_bind_mount("/mnt/names", folder, false) == 0);
    make_private("/mnt/names/one");
    host_link(folder, "one", "two");
    check(is("/mnt/names/two", 0, 0, 0600), "a second name shows the owner and mode of the first");
    set_mode("/mnt/names/two", 0640);
    chown_to("/mnt/names/one", 7);
    check(is("/mnt/names/one", 7, 7, 0640) && is("/mnt/names/two", 7, 7, 0640), "a change by either name holds for both");
    assert(generic_unlinkat(AT_PWD, "/mnt/names/one") == 0);
    check(is("/mnt/names/two", 7, 7, 0640), "removing one name leaves the other as it was");
    make_private("/mnt/names/one");
    check(is("/mnt/names/one", 0, 0, 0600) && is("/mnt/names/two", 7, 7, 0640), "a new file of the first name is another");
    assert(generic_renameat(AT_PWD, "/mnt/names/two", AT_PWD, "/mnt/names/three") == 0);
    host_link(folder, "three", "four");
    check(is("/mnt/names/four", 7, 7, 0640), "a name made after a rename");

    make_private("/mnt/names/old");
    run_sql("delete from bind_meta");
    host_link(folder, "old", "old2");
    assert(fakefs_bind_mount("/mnt/names", folder, false) == 0);
    check(is("/mnt/names/old2", 0, 0, 0600), "an entry without a record is found as well");
    make_private("/mnt/names/moved");
    run_sql("update bind_meta set host_dev = host_dev + 1");
    host_link(folder, "moved", "moved2");
    assert(fakefs_bind_mount("/mnt/names", folder, false) == 0);
    check(is("/mnt/names/moved2", 0, 0, 0600), "and one made when the volume had another number");

    // The same folder twice: other names for all in it, folders included.
    assert(generic_mkdirat(AT_PWD, "/mnt/names/dir", 0700) == 0);
    make_private("/mnt/names/dir/inner");
    assert(fakefs_bind_mount("/mnt/names2", folder, false) == 0 && fakefs_bind_mount("/opt/names", folder, false) == 0);
    check(is("/mnt/names2/dir", 0, 0, 0700) && is("/mnt/names2/dir/inner", 0, 0, 0600) && is("/mnt/names2/one", 0, 0, 0600),
            "a folder mounted twice shows the same in both places");
    check(is("/mnt/names/unseen", 1000, 1001, 0644) && is("/opt/names/unseen", 0, 0, 0644), "but is root's at /opt");
    assert(fakefs_bind_unmount("/mnt/names2") == 0 && fakefs_bind_unmount("/opt/names") == 0);

    // Another spelling, where the volume takes one.
    snprintf(alias, sizeof(alias), "%s/DIR/INNER", folder);
    if (access(alias, F_OK) != 0) {
        printf("  skip  other spellings (the volume tells them apart)\n");
        return;
    }
    check(is("/mnt/names/DIR", 0, 0, 0700) && is("/mnt/names/DIR/INNER", 0, 0, 0600) && is("/mnt/names/ONE", 0, 0, 0600),
            "another spelling of a name or of the folder above");
    run_sql("delete from bind_meta");
    check(is("/mnt/names/Dir", 0, 0, 0700) && is("/mnt/names/Dir/Inner", 0, 0, 0600), "also without records");
    set_mode("/mnt/names/Dir/Inner", 0604);
    check(is("/mnt/names/dir/inner", 0, 0, 0604), "a chmod by it is one of the file");
    assert(generic_renameat(AT_PWD, "/mnt/names/one", AT_PWD, "/mnt/names/ONE") == 0);
    check(is("/mnt/names/ONE", 0, 0, 0600) && is("/mnt/names/one", 0, 0, 0600), "a rename to another spelling");
    assert(generic_unlinkat(AT_PWD, "/mnt/names/DIR/INNER") == 0);
    make_private("/mnt/names/dir/inner");
    check(is("/mnt/names/DIR/INNER", 0, 0, 0600), "a new file after one spelling was removed");
}

static void chown_to(const char *path, uid_t_ uid) {
    assert(generic_setattrat(AT_PWD, path, make_attr(uid, uid), false) == 0);
    assert(generic_setattrat(AT_PWD, path, make_attr(gid, uid), false) == 0);
}

int main(void) {
    alarm(60);
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
    char data[600], late[600], early[600], again[600];
    snprintf(data, sizeof(data), "%s/data", dir);
    strcpy(late, folder_new("late"));
    strcpy(early, folder_new("early"));
    strcpy(again, folder_new("again"));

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

    assert(fakefs_bind_mount("/mnt/late", late, false) == 0);
    assert(fakefs_bind_mount("/mnt/touched", again, false) == 0);
    assert(generic_setattrat(AT_PWD, "/mnt/touched", make_attr(mode, 0700), false) == 0);
    check(is("/mnt/late", 0, 0, 0755) && is("/mnt/late/seen", 0, 0, 0644), "without a login user all is root's");
    check(fakefs_bind_set_owner(-1, -1, NULL) == _EINVAL && is("/mnt/late", 0, 0, 0755), "no user has the id -1");
    check(fakefs_bind_set_owner(0, 7, NULL) == 0 && is("/mnt/late", 0, 0, 0755), "root as login user changes nothing");
    check(fakefs_bind_set_owner(1000, 1001, "/home/u") == 0 && is("/mnt/late", 1000, 1001, 0755),
            "a folder mounted before the user was made becomes theirs");
    check(is("/mnt/late/unseen", 1000, 1001, 0644), "so do files the guest has not seen");
    check(is("/mnt/late/seen", 0, 0, 0644), "a file it has seen stays root's");
    check(is("/mnt/touched", 0, 0, 0700), "a mount point root has changed stays root's");
    check(is("/mnt", 0, 0, 0755), "the directory above stays root's");
    assert(fakefs_bind_mount("/mnt/early", early, true) == 0);
    check(is("/mnt/early", 1000, 1001, 0555) && is("/mnt/early/seen", 1000, 1001, 0444),
            "a folder mounted later, read-only, is theirs without write permission");

    chown_to("/mnt/late", 0);
    check(fakefs_bind_set_owner(1000, 1001, "/home/u") == 0 && is("/mnt/late", 0, 0, 0755), "a chown to root stays");
    assert(fakefs_bind_mount("/mnt/late", late, true) == 0);
    check(is("/mnt/late", 0, 0, 0555), "also when the folder is mounted again read-only");
    assert(fakefs_bind_mount("/mnt/late", late, false) == 0);
    check(is("/mnt/late", 0, 0, 0755), "and read-write");
    assert(fakefs_bind_mount("/mnt/touched", again, false) == 0 && fakefs_bind_set_owner(1000, 1001, "/home/u") == 0);
    check(is("/mnt/touched", 0, 0, 0755), "the changed one too, though mounting resets its mode");
    check(fakefs_bind_set_owner(1002, 1002, NULL) == 0 && is("/mnt/early", 1000, 1001, 0555),
            "another login user does not take over a mount point");

    assert(fakefs_bind_unmount("/mnt/late") == 0 && fakefs_bind_mount("/mnt/late", late, false) == 0);
    check(is("/mnt/late", 1002, 1002, 0755) && is("/mnt/late/seen", 1002, 1002, 0644),
            "unmounting forgets the owner with the rest of the metadata");

    // Only below /mnt, /media, and the user's home, by whole components.
    static const struct {
        const char *point;
        int theirs;
    } places[] = {
        {"/media/x", 1}, {"/home/u/x", 1}, {"/mnt/deep/x", 1}, {"/opt/x", 0}, {"/mntx", 0}, {"/home/u2", 0},
        {"/home/v/x", 0}, {"/srv", 0}, {"/usr/local/x", 0},
    };
    const char *const made[] = {"/media", "/home", "/home/u", "/home/v", "/mnt/deep", "/opt", "/usr", "/usr/local"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++)
        assert(generic_mkdirat(AT_PWD, made[i], 0755) == 0);
    assert(fakefs_bind_set_owner(1000, 1001, "/home/u/") == 0);
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        char name[32], file[64];
        snprintf(name, sizeof(name), "place%zu", i);
        snprintf(file, sizeof(file), "%s/seen", places[i].point);
        assert(fakefs_bind_mount(places[i].point, folder_new(name), false) == 0);
        uid_t_ uid = places[i].theirs ? 1000 : 0, gid = places[i].theirs ? 1001 : 0;
        check(is(places[i].point, uid, gid, 0755) && is(file, uid, gid, 0644), places[i].point);
    }
    // Homes that do not count, and one that does, for folders mounted before.
    const char *const homes[] = {"/", "/home", "/root", "/opt", "/home/../opt", "home/v", "", NULL};
    for (size_t i = 0; i < sizeof(homes) / sizeof(homes[0]); i++) {
        assert(fakefs_bind_set_owner(1000, 1001, homes[i]) == 0);
        check(is("/opt/x", 0, 0, 0755) && is("/opt/x/unseen", 0, 0, 0644) && is("/home/v/x", 0, 0, 0755),
                homes[i] != NULL ? homes[i] : "no home");
    }
    check(fakefs_bind_set_owner(1000, 1001, "/home/v") == 0 && is("/home/v/x", 1000, 1001, 0755),
            "a place that did not count before can count later");

    // A link on the way leads elsewhere: one of the guest, and one of the host.
    assert(generic_symlinkat("/opt", AT_PWD, "/mnt/y") == 0);
    char host[700];
    snprintf(host, sizeof(host), "%s/mnt/h", data);
    assert(symlink("../opt", host) == 0);
    const char *const linked[] = {"/mnt/y", "/mnt/y/z", "/mnt/h/z"};
    for (size_t i = 0; i < sizeof(linked) / sizeof(linked[0]); i++) {
        char name[32];
        snprintf(name, sizeof(name), "linked%zu", i);
        int err = fakefs_bind_mount(linked[i], folder_new(name), false);
        struct ish_stat entry = {0};
        ino_t inode;
        db_begin_read(&g_fakefs_mount->fakefs);
        path_read_stat(&g_fakefs_mount->fakefs, linked[i], &entry, &inode);
        db_commit(&g_fakefs_mount->fakefs);
        printf("  %s: mounting answers %d\n", linked[i], err);
        check(entry.uid == 0 && entry.gid == 0, linked[i]);
    }

    names();

    char cmd[sizeof(dir) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures != 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("bind-owner-ok\n");
    return 0;
}
