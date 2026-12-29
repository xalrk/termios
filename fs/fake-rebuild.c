#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs/sqlutil.h"
#include "fs/fake-db.h"
#include "kernel/errno.h"
#include "util/list.h"
#include "debug.h"

// rebuild process in pseudocode:
//
// table = {}
// for each path, inode:
//     real_inode = stat(path).st_ino
//     if inode in table:
//         unlink(path)
//         link(table[inode], path)
//     else:
//         table[inode] = path
//     stat = db['stat ' + inode]
//     new_db['inode ' + path] = real_inode
//     new_db['stat ' + real_inode] = stat

// ad hoc hashtable
struct entry {
    ino_t inode;
    ino_t real_inode;
    char *path;
    struct list chain;
};

// Makes path another name of the file at target, and leaves it as it is when
// that fails.
static int relink(int root_fd, const char *target, const char *path) {
    char name[64];
    snprintf(name, sizeof(name), ".fakefs-rebuild-%d", (int) getpid());
    unlinkat(root_fd, name, 0); // of a run that was ended
    if (linkat(root_fd, fix_path(target), root_fd, name, 0) < 0)
        return errno_map();
    if (renameat(root_fd, name, root_fd, fix_path(path)) < 0) {
        int err = errno_map();
        unlinkat(root_fd, name, 0);
        return err;
    }
    return 0;
}

int fakefs_rebuild(struct fakefs_db *fs, int root_fd) {
    sqlite3 *db = fs->db;
    int err, res = 0;
    bool has_xattrs;
    sqlite3_stmt *get_paths = NULL, *read_stat = NULL, *write_path = NULL, *write_stat = NULL, *write_xattrs = NULL;
    struct list hashtable[2000];
#define HASH_SIZE (sizeof(hashtable)/sizeof(hashtable[0]))
    for (unsigned i = 0; i < HASH_SIZE; i++)
        list_init(&hashtable[i]);

    EXEC("begin");
    EXEC("create table paths_old (path blob primary key, inode integer)");
    EXEC("create table stats_old (inode integer primary key, stat blob)");
    EXEC("insert into paths_old select * from paths");
    EXEC("insert into stats_old select * from stats");
    // Deleting the stats rows deletes their extended attributes too (the
    // trigger of fs/fake-migrate.c). Without space for it there is no table.
    get_paths = PREPARE(FAKEFS_HAS_XATTRS_SQL);
    has_xattrs = STEP(get_paths);
    FINALIZE(get_paths);
    get_paths = NULL;
    if (has_xattrs) {
        EXEC("create table xattrs_old (inode integer, name blob, value blob, primary key (inode, name)) without rowid");
        EXEC("insert into xattrs_old select inode, name, value from xattrs");
        write_xattrs = PREPARE("insert or replace into xattrs (inode, name, value) "
                "select ?, name, value from xattrs_old where inode = ?");
    }
    EXEC("delete from paths");
    EXEC("delete from stats");
    get_paths = PREPARE("select path, inode from paths_old");
    read_stat = PREPARE("select stat from stats_old where inode = ?");
    write_path = PREPARE("insert into paths (path, inode) values (?, ?)");
    write_stat = PREPARE("replace into stats (inode, stat) values (?, ?)");

    while (STEP(get_paths)) {
        const char *path = (const char *) sqlite3_column_text(get_paths, 0);
        ino_t inode = sqlite3_column_int64(get_paths, 1);
        if (path == NULL) {
            res = _ENOMEM;
            goto done;
        }

        // grab real inode
        struct stat stat;
        if (fstatat(root_fd, fix_path(path), &stat, 0) < 0)
            continue;
        ino_t real_inode = stat.st_ino;

        // restore hardlinks
        struct list *bucket = &hashtable[inode % HASH_SIZE];
        struct entry *entry;
        bool found = false;
        list_for_each_entry(bucket, entry, chain) {
            if (entry->inode == inode) {
                // One that cannot be linked stays a file of its own.
                int linked = entry->real_inode == real_inode ? 0 : relink(root_fd, entry->path, path);
                if (linked == _ENOSPC) {
                    res = linked;
                    goto done;
                }
                if (linked == 0)
                    real_inode = entry->real_inode;
                found = true;
                break;
            }
        }
        if (!found) {
            entry = malloc(sizeof(struct entry));
            char *copy = strdup(path);
            if (entry == NULL || copy == NULL) {
                free(entry);
                free(copy);
                res = _ENOMEM;
                goto done;
            }
            entry->inode = inode;
            entry->real_inode = real_inode;
            entry->path = copy;
            list_add(bucket, &entry->chain);
        }

        // extract the stat so we can copy it
        err = sqlite3_bind_int64(read_stat, 1, inode); CHECK_ERR();
        if (STEP(read_stat) == false) {
            RESET(read_stat);
            continue;
        }
        const void *stat_data = sqlite3_column_blob(read_stat, 0);
        size_t stat_data_size = sqlite3_column_bytes(read_stat, 0);

        // store all the information in the new database
        err = sqlite3_bind_int64(write_stat, 1, real_inode); CHECK_ERR();
        err = sqlite3_bind_blob(write_stat, 2, stat_data, stat_data_size, SQLITE_TRANSIENT); CHECK_ERR();
        STEP(write_stat);
        RESET(write_stat);
        if (has_xattrs) {
            err = sqlite3_bind_int64(write_xattrs, 1, real_inode); CHECK_ERR();
            err = sqlite3_bind_int64(write_xattrs, 2, inode); CHECK_ERR();
            STEP(write_xattrs);
            RESET(write_xattrs);
        }
        err = sqlite3_bind_blob(write_path, 1, path, strlen(path), SQLITE_TRANSIENT); CHECK_ERR();
        err = sqlite3_bind_int64(write_path, 2, real_inode); CHECK_ERR();
        STEP(write_path);
        RESET(write_path);

        RESET(read_stat);
    }

    RESET(get_paths);
    EXEC("drop table paths_old");
    EXEC("drop table stats_old");
    if (has_xattrs) {
        EXEC("drop table xattrs_old");
    }
    EXEC("commit");
    goto done;

sql_error:
    res = fake_db_error(fs, "rebuild");
done:
    for (unsigned i = 0; i < HASH_SIZE; i++) {
        struct entry *entry, *tmp;
        list_for_each_entry_safe(&hashtable[i], entry, tmp, chain) {
            list_remove(&entry->chain);
            free(entry->path);
            free(entry);
        }
    }
    sqlite3_finalize(get_paths);
    sqlite3_finalize(read_stat);
    sqlite3_finalize(write_path);
    sqlite3_finalize(write_stat);
    sqlite3_finalize(write_xattrs);
    fake_db_undo(fs);
    return res;
}
