// Host-linked: the app's reads and writes of guest files
// (app/GuestRegularFile.h), which the overlay uses at launch, on the main
// thread. A FIFO at the path is refused without waiting in open(), a link
// at the path is refused or replaced and never written through (unless the
// rule follows links), and a directory is left alone. Run with "fakefs"
// (the root the app uses) or "realfs" as the one argument.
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
#include "fs/real.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "app/GuestRegularFile.h"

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

static bool content_is(const char *path, const char *text) {
    char buf[64];
    ssize_t n = guest_regular_read(path, buf, sizeof(buf));
    return n == (ssize_t) strlen(text) && memcmp(buf, text, (size_t) n) == 0;
}

static int type_of(const char *path) {
    struct statbuf stat;
    return generic_statat(AT_PWD, path, &stat, false) == 0 ? (int) (stat.mode & S_IFMT) : -1;
}

static ssize_t put(const char *path, const char *text, enum guest_file_rule rule) {
    return guest_regular_write(path, text, strlen(text), 0644, rule);
}

int main(int argc, char **argv) {
    // A wait in open() ends the test here instead of hanging the job.
    alarm(30);
    bool fake = argc > 1 && strcmp(argv[1], "fakefs") == 0;
    char dir[] = "/tmp/overlay-regular-file-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    if (fake) {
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
    } else {
        assert(mount_root(&realfs, dir) == 0);
    }
    assert(become_first_process() == 0);
    printf("%s:\n", fake ? "fakefs" : "realfs");

    // A missing file is created; a regular file is replaced whole.
    char big[64];
    check(guest_regular_read("/missing", big, sizeof(big)) == _ENOENT, "a missing file reads as ENOENT");
    check(put("/file", "first version\n", GUEST_FILE_NO_LINK) == 14 && content_is("/file", "first version\n"),
            "a missing file is created");
    check(put("/file", "second\n", GUEST_FILE_NO_LINK) == 7 && content_is("/file", "second\n"),
            "a regular file is emptied and written");
    check(guest_regular_read("/file", big, 7) == _ENAMETOOLONG, "a file that fills the buffer says so");

    // A FIFO: refused at once, never opened in a way that waits.
    check(generic_mknodat_excl(AT_PWD, "/fifo", S_IFIFO | 0644, 0) == 0 && type_of("/fifo") == S_IFIFO,
            "a FIFO is made");
    check(guest_regular_read("/fifo", big, sizeof(big)) == _EINVAL, "a FIFO is not read");
    check(put("/fifo", "x", GUEST_FILE_NO_LINK) == _EINVAL && type_of("/fifo") == S_IFIFO,
            "a FIFO is not written, and stays");
    check(put("/fifo", "x", GUEST_FILE_FOLLOW) == _EINVAL, "a FIFO is not written when links are followed");
    // Should a FIFO appear after the check, the open does not wait and the
    // descriptor is refused.
    check(PTR_ERR(guest_regular_only(generic_open("/fifo", O_RDONLY_ | O_NONBLOCK_, 0))) == _EINVAL,
            "a FIFO opened for reading without waiting is refused");
    struct fd *w = guest_regular_only(generic_open("/fifo", O_WRONLY_ | O_NONBLOCK_, 0));
    check(IS_ERR(w) && (PTR_ERR(w) == _ENXIO || PTR_ERR(w) == _EINVAL),
            "a FIFO opened for writing without waiting is refused");
    check(put("/fifo", "record\n", GUEST_FILE_REPLACE) == 7 && type_of("/fifo") == S_IFREG &&
            content_is("/fifo", "record\n"), "a record is made new in place of a FIFO");

    // A link: never written through unless links are followed.
    assert(put("/target", "target\n", GUEST_FILE_NO_LINK) == 7);
    check(generic_symlinkat("/target", AT_PWD, "/link") == 0 && type_of("/link") == S_IFLNK, "a link is made");
    check(guest_regular_read("/link", big, sizeof(big)) == _EINVAL, "a link is not read through");
    check(put("/link", "x", GUEST_FILE_NO_LINK) == _EINVAL && content_is("/target", "target\n") &&
            type_of("/link") == S_IFLNK, "a link is not written through, and stays");
    check(put("/link", "followed\n", GUEST_FILE_FOLLOW) == 9 && content_is("/target", "followed\n"),
            "a link is written through when links are followed");
    check(put("/link", "record\n", GUEST_FILE_REPLACE) == 7 && type_of("/link") == S_IFREG &&
            content_is("/link", "record\n") && content_is("/target", "followed\n"),
            "a record is made new in place of a link, its target untouched");
    check(generic_symlinkat("/fifo2", AT_PWD, "/link2") == 0 &&
            generic_mknodat_excl(AT_PWD, "/fifo2", S_IFIFO | 0644, 0) == 0 &&
            put("/link2", "x", GUEST_FILE_FOLLOW) == _EINVAL, "a link to a FIFO is not written through");
    check(generic_symlinkat("/nowhere", AT_PWD, "/dangling") == 0 &&
            put("/dangling", "x", GUEST_FILE_NO_LINK) == _EINVAL && type_of("/nowhere") == -1,
            "a link that leads nowhere is not created through");

    // A directory is left as it is.
    check(generic_mkdirat(AT_PWD, "/dir", 0755) == 0, "a directory is made");
    check(guest_regular_read("/dir", big, sizeof(big)) == _EISDIR, "a directory is not read");
    check(put("/dir", "x", GUEST_FILE_NO_LINK) == _EISDIR && type_of("/dir") == S_IFDIR, "a directory is not written");
    check(put("/dir", "x", GUEST_FILE_REPLACE) == _EISDIR && type_of("/dir") == S_IFDIR,
            "a directory is not removed for a record");

    // Devices (fakefs records them; realfs cannot make one): the null
    // device takes a command's output, known by its number, whatever its
    // name; any other device is refused, and the overlay's own rules refuse
    // the null device too.
    if (fake) {
        check(generic_mknodat_excl(AT_PWD, "/sink", S_IFCHR | 0666, dev_make(MEM_MAJOR, DEV_NULL_MINOR)) == 0 &&
                type_of("/sink") == S_IFCHR, "a null device is made");
        check(put("/sink", "thrown away\n", GUEST_FILE_FOLLOW) == 12 && type_of("/sink") == S_IFCHR,
                "output goes to the null device, which stays");
        check(generic_symlinkat("/sink", AT_PWD, "/sink-link") == 0 &&
                put("/sink-link", "x", GUEST_FILE_FOLLOW) == 1, "a link to the null device is followed for output");
        check(put("/sink", "x", GUEST_FILE_NO_LINK) == _EINVAL && type_of("/sink") == S_IFCHR,
                "the null device is not an overlay record");
        check(guest_regular_read("/sink", big, sizeof(big)) == _EINVAL, "the null device is not read as a file");
        check(generic_mknodat_excl(AT_PWD, "/zero", S_IFCHR | 0666, dev_make(MEM_MAJOR, DEV_ZERO_MINOR)) == 0 &&
                put("/zero", "x", GUEST_FILE_FOLLOW) == _EINVAL, "another device is refused as output");
        check(generic_mknodat_excl(AT_PWD, "/null-named", S_IFIFO | 0644, 0) == 0 &&
                put("/null-named", "x", GUEST_FILE_FOLLOW) == _EINVAL, "a FIFO is refused whatever its name");
        check(generic_mknodat_excl(AT_PWD, "/blk", S_IFBLK | 0666, dev_make(MEM_MAJOR, DEV_NULL_MINOR)) == 0 &&
                put("/blk", "x", GUEST_FILE_FOLLOW) == _EINVAL, "a block device with the same number is refused");
    } else {
        check(put("/fifo2", "x", GUEST_FILE_FOLLOW) == _EINVAL, "a FIFO is still refused as output");
    }

    char cmd[sizeof(dir) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", dir);
    if (failures > 0) {
        printf("regular-file: %d failure(s)\n", failures);
        return 1;
    }
    puts("regular-file-ok");
    return 0;
}
