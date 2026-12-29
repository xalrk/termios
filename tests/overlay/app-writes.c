// Host-linked: writes the app makes into the guest from its own threads
// (app/GuestAppWrites.h), on the fakefs root the app uses. /etc/resolv.conf
// is root's and 0644, never written through a link. A file shared into
// Termios is written by a task acting as the receiving user: a link the user
// put at ~/Inbox is refused, and a link the user swaps in below it leads
// nowhere root's. The sudo prompt's "can change" row
// (app/GuestSudoChecks.h) names a program the user could change before it
// runs as root, and only such a program. The doas rule that lets the Linux
// password make a user root exists only while "Administrator commands" is
// Off, and follows the setting both ways.
#define ISH_INTERNAL // fs/fake.h
#include <assert.h>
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
#include "app/GuestAppWrites.h"
#include "app/GuestFileReplace.h"
#include "app/GuestSudoChecks.h"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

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

static bool stat_of(const char *path, struct statbuf *info) {
    return generic_statat(AT_PWD, path, info, false) == 0;
}

static int create(const char *path) {
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0644);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    fd_close(fd);
    return 0;
}

// The owner first, then the mode: a change of owner clears the set-user-ID
// bit, as on Linux.
static int make_file(const char *path, int mode, int uid) {
    int err = create(path);
    if (err == 0)
        err = generic_setattrat(AT_PWD, path, make_attr(uid, uid), false);
    if (err == 0)
        err = generic_setattrat(AT_PWD, path, make_attr(mode, mode), false);
    return err;
}

static void make_dir(const char *path, int mode) {
    assert(generic_mkdirat(AT_PWD, path, 0755) == 0);
    assert(generic_setattrat(AT_PWD, path, make_attr(mode, mode), false) == 0);
}

static void as_root(void) {
    guest_task_act_as(current, 0, 0);
}

int main(void) {
    alarm(30);
    char dir[] = "/tmp/overlay-app-writes-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    make_fs(dir);
    char data[600];
    snprintf(data, sizeof(data), "%s/data", dir);
    assert(mount_root(&fakefs, data) == 0);
    char root_path[] = "";
    struct mount *root = mount_find(root_path);
    struct ish_stat dir_stat = {.mode = S_IFDIR | 0755};
    db_begin_write(&root->fakefs);
    path_create(&root->fakefs, "", &dir_stat);
    db_commit(&root->fakefs);
    mount_release(root);
    assert(become_first_process() == 0);
    as_root();
    struct statbuf info;
    assert(generic_mkdirat(AT_PWD, "/etc", 0755) == 0);
    assert(generic_mkdirat(AT_PWD, "/etc/profile.d", 0755) == 0);
    assert(generic_mkdirat(AT_PWD, "/home", 0755) == 0);
    assert(generic_mkdirat(AT_PWD, "/home/u", 0755) == 0);
    assert(generic_setattrat(AT_PWD, "/home/u", make_attr(uid, 1000), false) == 0);
    assert(generic_setattrat(AT_PWD, "/home/u", make_attr(gid, 1000), false) == 0);

    printf("resolv.conf:\n");
    // An earlier launch's file, writable by everyone.
    struct fd *old = generic_open("/etc/resolv.conf", O_WRONLY_ | O_CREAT_ | O_EXCL_, 0666);
    assert(!IS_ERR(old));
    fd_close(old);
    check(guest_write_resolv_conf("nameserver 192.0.2.1\n", 21), "written");
    check(stat_of("/etc/resolv.conf", &info) && info.uid == 0 && (info.mode & 07777) == 0644,
            "root's, 0644: other users cannot redirect root's lookups");
    assert(generic_unlinkat(AT_PWD, "/etc/resolv.conf") == 0);
    assert(generic_symlinkat("/etc/profile.d/x", AT_PWD, "/etc/resolv.conf") == 0);
    check(!guest_write_resolv_conf("x\n", 2) && !stat_of("/etc/profile.d/x", &info), "a link is not written through");

    printf("inbox:\n");
    // The user made ~/Inbox a link to a folder of root's.
    guest_task_act_as(current, 1000, 1000);
    assert(generic_symlinkat("/etc/profile.d", AT_PWD, "/home/u/Inbox") == 0);
    check(guest_inbox_ready("/home/u/Inbox") == _ELOOP, "a linked ~/Inbox is refused");
    assert(generic_unlinkat(AT_PWD, "/home/u/Inbox") == 0);
    check(guest_inbox_ready("/home/u/Inbox") == 0 && stat_of("/home/u/Inbox", &info) && info.uid == 1000 &&
            (info.mode & S_IFMT) == S_IFDIR, "a missing ~/Inbox is made, the user's");
    check(create("/home/u/Inbox/shared.txt") == 0 && stat_of("/home/u/Inbox/shared.txt", &info) &&
            info.uid == 1000 && info.gid == 1000, "a shared file is the user's as made");
    // A folder in the import swapped for a link to root's folder: the
    // write is the user's, so it is refused there.
    assert(generic_symlinkat("/etc/profile.d", AT_PWD, "/home/u/Inbox/dir") == 0);
    check(create("/home/u/Inbox/dir/evil.sh") == _EACCES && !stat_of("/etc/profile.d/evil.sh", &info),
            "a swapped-in link leads nowhere root's");
    // What the same write did as root, as imports did before.
    as_root();
    check(create("/home/u/Inbox/dir/evil.sh") == 0 && stat_of("/etc/profile.d/evil.sh", &info),
            "as root the same write lands in /etc/profile.d");

    printf("sudo prompt:\n");
    make_dir("/usr", 0755);
    make_dir("/usr/local", 0755);
    make_dir("/usr/local/bin", 0755);
    make_dir("/opt", 0777);
    make_dir("/tmp", 01777);
    make_dir("/home/u/bin", 0755);
    assert(generic_setattrat(AT_PWD, "/home/u/bin", make_attr(uid, 1000), false) == 0);
    assert(make_file("/usr/local/bin/tool", 0755, 0) == 0);
    assert(make_file("/home/u/bin/tool", 0755, 1000) == 0);
    assert(make_file("/opt/tool", 0755, 0) == 0);
    assert(make_file("/tmp/tool", 0755, 0) == 0);
    assert(make_file("/etc/open-tool", 0777, 0) == 0);
    assert(generic_symlinkat("/home/u/bin/tool", AT_PWD, "/usr/local/bin/linked") == 0);
    guest_task_act_as(current, 1000, 1000);
    check(!guest_sudo_path_changeable("/usr/local/bin/tool"), "a program of root's in root's folders: no row");
    check(guest_sudo_path_changeable("/home/u/bin/tool"), "a program in the user's home: named");
    check(guest_sudo_path_changeable("/opt/tool"), "a program in a folder everyone can write: named");
    check(!guest_sudo_path_changeable("/tmp/tool"), "root's program in a sticky folder: no row");
    check(guest_sudo_path_changeable("/etc/open-tool"), "a program everyone can write: named");
    check(guest_sudo_path_changeable("/usr/local/bin/linked"), "root's link to the user's program: named");
    check(guest_sudo_path_changeable("tool"), "a relative path: named");
    check(!guest_sudo_path_changeable("/usr/local/bin/missing"), "a missing program: no row");
    // The folder it runs in: make, git, python3 -m, npm and pip install .
    // read what is there.
    check(guest_sudo_path_changeable("/home/u"), "the user's folder as the working folder: named");
    check(guest_sudo_path_changeable("/opt"), "a folder everyone can write as the working folder: named");
    check(guest_sudo_path_changeable("/tmp"), "/tmp as the working folder (anyone can add a Makefile): named");
    check(!guest_sudo_path_changeable("/usr/local/bin"), "a folder of root's as the working folder: no row");
    // Every argument that names a file or folder, not only the first.
#ifndef GUEST_SUDO_ARGUMENTS
    check(false, "every argument that names a file or folder: not checked at this commit");
#else
    check(guest_sudo_argument_changeable("/home/u/bin", "tool"), "a relative argument in the user's folder: named");
    check(!guest_sudo_argument_changeable("/usr/local/bin", "."), "\".\" in a folder of root's: no row");
    check(guest_sudo_argument_changeable("/home/u", "."), "\".\" in the user's folder: named");
    check(!guest_sudo_argument_changeable("/usr/local/bin", "install"), "a word that names nothing: no row");
    check(!guest_sudo_argument_changeable("/", "errexit"), "an option's value that names nothing: no row");
    check(guest_sudo_argument_changeable("/", "/home/u/bin/tool"), "a later operand of the user's: named");
    check(guest_sudo_argument_changeable("/", "A=/home/u/bin/tool"), "NAME=VALUE naming a file of the user's: named");
    check(guest_sudo_argument_changeable("/", "--prefix=/home/u"), "--option=VALUE naming the user's folder: named");
    check(!guest_sudo_argument_changeable("/", "/usr/local/bin/tool"), "an operand of root's: no row");
#endif
    as_root();

    printf("doas rule:\n");
    // As an earlier setup left it: login-as's rule, and termios-setup's
    // rule for a user it added without a password.
    make_dir("/etc/doas.d", 0755);
    assert(make_file("/etc/doas.d/termios.conf", 0600, 0) == 0);
    assert(make_file("/etc/doas.d/termios-setup.conf", 0400, 0) == 0);
    check(guest_doas_rule_sync(false) && !stat_of(GUEST_DOAS_RULE, &info) && !stat_of(GUEST_DOAS_OLD_RULE, &info),
            "approval on: no rule lets the password make a user root");
    check(guest_doas_rule_sync(true) && stat_of(GUEST_DOAS_RULE, &info) && info.uid == 0 &&
            (info.mode & 07777) == 0600 && (info.mode & S_IFMT) == S_IFREG, "approval Off: the rule is root's, 0600");
    char rule[256] = {0};
    struct fd *fd = generic_open(GUEST_DOAS_RULE, O_RDONLY_, 0);
    assert(!IS_ERR(fd));
    ssize_t got = fd->ops->read(fd, rule, sizeof(rule) - 1);
    fd_close(fd);
    check(got > 0 && strstr(rule, "\npermit :wheel\n") != NULL && strstr(rule, "nopass") == NULL,
            "approval Off: members of wheel, with the password");
    check(guest_doas_rule_sync(true) && stat_of(GUEST_DOAS_RULE, &info), "Off again: the rule stays");
    check(guest_doas_rule_sync(false) && !stat_of(GUEST_DOAS_RULE, &info), "on again: the rule is removed");
    // A link at the rule's name is removed, never written through.
    assert(generic_symlinkat("/etc/profile.d/doas", AT_PWD, GUEST_DOAS_RULE) == 0);
    check(guest_doas_rule_sync(true) && stat_of(GUEST_DOAS_RULE, &info) && (info.mode & S_IFMT) == S_IFREG &&
            !stat_of("/etc/profile.d/doas", &info), "a link at the rule's name is not written through");
    assert(guest_doas_rule_sync(false));
    // No /etc/doas.d (doas not installed yet): on leaves it so, Off makes it.
    assert(generic_rmdirat(AT_PWD, "/etc/doas.d") == 0);
    check(guest_doas_rule_sync(false) && !stat_of("/etc/doas.d", &info), "on, no doas yet: nothing is made");
    check(guest_doas_rule_sync(true) && stat_of(GUEST_DOAS_RULE, &info), "Off, no doas yet: the rule is ready");
    assert(guest_doas_rule_sync(false));
    // A rule that cannot be removed (here a folder with a file at its
    // name) while approval is on: doas loses its set-user-ID bit, so the
    // password makes nobody root.
    make_dir("/usr/bin", 0755);
    assert(make_file("/usr/bin/doas", 04755, 0) == 0 && stat_of("/usr/bin/doas", &info) && (info.mode & 07777) == 04755);
    make_dir("/etc/doas.d/termios.conf", 0755);
    assert(make_file("/etc/doas.d/termios.conf/x.conf", 0600, 0) == 0);
    bool synced = guest_doas_rule_sync(false);
    check(!synced && stat_of("/usr/bin/doas", &info) && (info.mode & 06000) == 0,
            "a rule that cannot be removed: doas is no longer set-user-ID");
    assert(generic_unlinkat(AT_PWD, "/etc/doas.d/termios.conf/x.conf") == 0);
    assert(generic_rmdirat(AT_PWD, "/etc/doas.d/termios.conf") == 0);
    check(guest_doas_rule_sync(true) && stat_of("/usr/bin/doas", &info) && (info.mode & 07777) == 04755 &&
            stat_of(GUEST_DOAS_RULE, &info), "approval Off again: doas is set-user-ID and the rule is back");
    check(guest_doas_rule_sync(false) && !stat_of(GUEST_DOAS_RULE, &info), "and on again: the rule is gone");

    // A system file is replaced in one step (app/GuestFileReplace.h): the new
    // one has the mode asked for and is root's, and nothing is left beside it.
    make_dir("/usr/libexec", 0755);
    assert(make_file("/usr/libexec/tool", 0600, 0) == 0);
    check(guest_put_file_whole("/usr/libexec/tool", "text", 4, 0755) == 0 && stat_of("/usr/libexec/tool", &info) &&
            info.size == 4 && (info.mode & 07777) == 0755 && info.uid == 0 &&
            !stat_of("/usr/libexec/.tool.termios-new", &info), "a system file is replaced in one step");
    // A finished import takes a name only when it is free.
    assert(make_file("/usr/libexec/new", 0644, 0) == 0);
    check(guest_partial_publish("/usr/libexec/new", "/usr/libexec/tool") == _EEXIST &&
            stat_of("/usr/libexec/tool", &info) && info.size == 4, "a file with the name is not replaced");
    check(guest_partial_publish("/usr/libexec/new", "/usr/libexec/tool-2") == 0 &&
            stat_of("/usr/libexec/tool-2", &info) && !stat_of("/usr/libexec/new", &info), "a free name is taken");
    // What an unfinished import left is removed without following its links.
    make_dir("/usr/libexec/left", 0755);
    make_dir("/usr/libexec/left/sub", 0755);
    assert(make_file("/usr/libexec/left/sub/file", 0644, 0) == 0);
    assert(generic_symlinkat("/usr/libexec/tool", AT_PWD, "/usr/libexec/left/link") == 0);
    check(guest_remove_tree("/usr/libexec/left") == 0 && !stat_of("/usr/libexec/left", &info) &&
            stat_of("/usr/libexec/tool", &info), "an unfinished folder is removed, what its links lead to is not");

    char command[700];
    snprintf(command, sizeof(command), "rm -rf '%s'", dir);
    if (system(command) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures > 0) {
        printf("app-writes: %d failure(s)\n", failures);
        return 1;
    }
    printf("app-writes: ok\n");
    return 0;
}
