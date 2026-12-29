#include <stdio.h>
#include <fcntl.h>
#include <limits.h>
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

// Folders of the host are mounted as a symbolic link at the mount point (the
// guest's own links are regular files). What is at or below one belongs to the
// user and other apps, and is left alone here.
struct places {
    char **paths;
    int count;
};

static int places_add(struct places *places, const char *path) {
    char **grown = realloc(places->paths, (places->count + 1) * sizeof(char *));
    if (grown == NULL)
        return _ENOMEM;
    places->paths = grown;
    if ((grown[places->count] = strdup(path)) == NULL)
        return _ENOMEM;
    places->count++;
    return 0;
}

static bool places_hold(const struct places *places, const char *path) {
    for (int i = 0; i < places->count; i++) {
        size_t len = strlen(places->paths[i]);
        if (strncmp(path, places->paths[i], len) == 0 && (path[len] == '/' || path[len] == '\0'))
            return true;
    }
    return false;
}

// Whether a link of the host is on the way to path or at it, or may be.
static bool leads_out(int root_fd, const char *path) {
    char part[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(part))
        return true;
    for (size_t i = 1; i <= len; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(part, path, i);
        part[i] = '\0';
        struct stat stat;
        if (fstatat(root_fd, fix_path(part), &stat, AT_SYMLINK_NOFOLLOW) < 0 || S_ISLNK(stat.st_mode))
            return true;
    }
    return false;
}

// Makes path another name of the file at target, and leaves it as it is when
// that fails.
static int relink(int root_fd, const char *target, const char *path) {
    char name[64];
    if (leads_out(root_fd, target) || leads_out(root_fd, path))
        return _EXDEV;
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
    bool has_xattrs, has_records, has_points;
    struct places places = {0};
    sqlite3_stmt *is_recorded = NULL, *new_stat = NULL, *write_record = NULL, *write_bound = NULL;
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
    // The same goes for the records of files in mounted folders.
    get_paths = PREPARE("select 1 from sqlite_master where type = 'table' and name = 'bind_meta'");
    has_records = STEP(get_paths);
    FINALIZE(get_paths);
    get_paths = PREPARE("select 1 from sqlite_master where type = 'table' and name = 'bind_points'");
    has_points = STEP(get_paths);
    FINALIZE(get_paths);
    get_paths = NULL;
    if (has_points) {
        get_paths = PREPARE("select path from bind_points");
        while (STEP(get_paths)) {
            const char *point = (const char *) sqlite3_column_text(get_paths, 0);
            if (point == NULL || (res = places_add(&places, point)) < 0) {
                res = _ENOMEM;
                goto done;
            }
        }
        FINALIZE(get_paths);
        get_paths = NULL;
    }
    if (has_records) {
        EXEC("create table bind_meta_old (inode integer primary key, host_dev integer, host_ino integer, "
                "size integer, mtime_ns integer, birth_ns integer)");
        EXEC("insert into bind_meta_old select inode, host_dev, host_ino, size, mtime_ns, birth_ns from bind_meta");
        is_recorded = PREPARE("select 1 from bind_meta_old where inode = ?");
        write_record = PREPARE("insert or replace into bind_meta (inode, host_dev, host_ino, size, mtime_ns, birth_ns) "
                "select ?, host_dev, host_ino, size, mtime_ns, birth_ns from bind_meta_old where inode = ?");
    }
    EXEC("create table paths_bound (path blob primary key, inode integer)");
    EXEC("delete from paths");
    EXEC("delete from stats");
    // In this order a mount point comes before what is in it.
    get_paths = PREPARE("select path, inode from paths_old order by path");
    write_bound = PREPARE("insert into paths_bound (path, inode) values (?, ?)");
    new_stat = PREPARE("insert into stats (stat) select stat from stats_old where inode = ?");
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

        bool bound = places_hold(&places, path);
        if (!bound && has_records) {
            err = sqlite3_bind_int64(is_recorded, 1, inode); CHECK_ERR();
            bound = STEP(is_recorded);
            RESET(is_recorded);
        }

        // grab real inode
        struct stat stat;
        if (!bound && fstatat(root_fd, fix_path(path), &stat, AT_SYMLINK_NOFOLLOW) < 0)
            continue;
        if (!bound && S_ISLNK(stat.st_mode)) {
            res = places_add(&places, path);
            if (res < 0)
                goto done;
            bound = true;
        }
        if (bound) {
            err = sqlite3_bind_blob(write_bound, 1, path, strlen(path), SQLITE_TRANSIENT); CHECK_ERR();
            err = sqlite3_bind_int64(write_bound, 2, inode); CHECK_ERR();
            STEP(write_bound);
            RESET(write_bound);
            continue;
        }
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

    // Entries of mounted folders stay as they are, records included, under
    // numbers no file above has. fs/fake.c looks whether they still fit.
    FINALIZE(get_paths);
    get_paths = PREPARE("select path, inode from paths_bound order by inode");
    ino_t last_inode = 0, last_new = 0;
    while (STEP(get_paths)) {
        ino_t inode = sqlite3_column_int64(get_paths, 1);
        if (inode != last_inode || last_new == 0) {
            last_inode = inode;
            err = sqlite3_bind_int64(new_stat, 1, inode); CHECK_ERR();
            STEP(new_stat);
            RESET(new_stat);
            last_new = sqlite3_changes(db) == 1 ? (ino_t) sqlite3_last_insert_rowid(db) : 0;
            if (last_new == 0)
                continue;
            if (has_xattrs) {
                err = sqlite3_bind_int64(write_xattrs, 1, last_new); CHECK_ERR();
                err = sqlite3_bind_int64(write_xattrs, 2, inode); CHECK_ERR();
                STEP(write_xattrs);
                RESET(write_xattrs);
            }
            if (has_records) {
                err = sqlite3_bind_int64(write_record, 1, last_new); CHECK_ERR();
                err = sqlite3_bind_int64(write_record, 2, inode); CHECK_ERR();
                STEP(write_record);
                RESET(write_record);
            }
        }
        err = sqlite3_bind_blob(write_path, 1, sqlite3_column_blob(get_paths, 0), sqlite3_column_bytes(get_paths, 0),
                SQLITE_TRANSIENT); CHECK_ERR();
        err = sqlite3_bind_int64(write_path, 2, last_new); CHECK_ERR();
        STEP(write_path);
        RESET(write_path);
    }

    RESET(get_paths);
    EXEC("drop table paths_bound");
    if (has_records) {
        EXEC("drop table bind_meta_old");
    }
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
    for (int i = 0; i < places.count; i++)
        free(places.paths[i]);
    free(places.paths);
    sqlite3_finalize(get_paths);
    sqlite3_finalize(is_recorded);
    sqlite3_finalize(new_stat);
    sqlite3_finalize(write_record);
    sqlite3_finalize(write_bound);
    sqlite3_finalize(read_stat);
    sqlite3_finalize(write_path);
    sqlite3_finalize(write_stat);
    sqlite3_finalize(write_xattrs);
    fake_db_undo(fs);
    return res;
}
