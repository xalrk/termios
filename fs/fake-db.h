#ifndef FS_FAKEFS_API_H
#define FS_FAKEFS_API_H

#include <sqlite3.h>
#include "fs/fix_path.h"
#include "misc.h"
#include "kernel/xattr.h"

struct fakefs_db {
    sqlite3 *db;
    struct {
        sqlite3_stmt *begin_deferred;
        sqlite3_stmt *begin_immediate;
        sqlite3_stmt *commit;
        sqlite3_stmt *rollback;
        sqlite3_stmt *path_get_inode;
        sqlite3_stmt *path_read_stat;
        sqlite3_stmt *path_create_stat;
        sqlite3_stmt *path_create_path;
        sqlite3_stmt *inode_read_stat;
        sqlite3_stmt *inode_write_stat;
        sqlite3_stmt *path_link;
        sqlite3_stmt *path_unlink;
        sqlite3_stmt *path_rename;
        sqlite3_stmt *path_from_inode;
        sqlite3_stmt *try_cleanup_inode;
        sqlite3_stmt *data_version;
        sqlite3_stmt *xattr_get;
        sqlite3_stmt *xattr_length;
        sqlite3_stmt *xattr_list;
        sqlite3_stmt *xattr_total;
        sqlite3_stmt *xattr_set;
        sqlite3_stmt *xattr_remove;
    } stmt;
    sqlite3_mutex *lock;
    // Metadata cache (fs/fake-db.c); NULL when it is turned off. The fields
    // below it describe the current locked section and are used with lock
    // held.
    struct fakefs_cache *cache;
    bool txn_open;  // BEGIN has run in this section
    bool txn_dirty; // the section changed the database
    struct inode_pin *pins; // see db_pin_inode; used with lock held
};

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd);
int fake_db_deinit(struct fakefs_db *fs);

// A locked section: db_begin_read or db_begin_write, then db_commit or
// db_rollback. Every function below that takes a struct fakefs_db must be
// called inside one.
void db_begin_read(struct fakefs_db *fs);
void db_begin_write(struct fakefs_db *fs);
void db_commit(struct fakefs_db *fs);
void db_rollback(struct fakefs_db *fs);
// Starts the SQL transaction of a read section now. Read sections start it
// only when a statement runs, as a cache hit needs none; code that steps its
// own statements calls this first.
void db_ensure_txn(struct fakefs_db *fs);

// Cache controls. ISH_FAKEFS_CACHE=0 (or "off") in the environment turns the
// cache off for the whole process; it is read once, at the first mount.
bool fake_db_cache_enabled(void);
struct fakefs_cache_stats {
    uint64_t hits, misses, invalidations, flushes;
};
// Zeros when the cache is off. Takes the lock itself.
void fake_db_cache_stats(struct fakefs_db *fs, struct fakefs_cache_stats *out);
// For code that changes the paths table with its own SQL: forget every
// cached path. Call inside the write section that makes the change.
void fake_db_cache_forget_paths(struct fakefs_db *fs);

bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);

struct ish_stat {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};

typedef uint64_t inode_t;

inode_t path_get_inode(struct fakefs_db *fs, const char *path);
bool path_read_stat(struct fakefs_db *fs, const char *path, struct ish_stat *stat, uint64_t *inode);
inode_t path_create(struct fakefs_db *fs, const char *path, struct ish_stat *stat);

bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);

void path_link(struct fakefs_db *fs, const char *src, const char *dst);
inode_t path_unlink(struct fakefs_db *fs, const char *path);
void path_rename(struct fakefs_db *fs, const char *src, const char *dst);
// Deletes the stats row of inode when no path names it any more.
void inode_try_cleanup(struct fakefs_db *fs, inode_t inode);

// Keeps the stats row of an inode while an open is between the section that
// found it and the inode_get that makes the inode one in use. An unlink in
// that moment would delete the row, and the next new file would get its
// number: the open file would then have the owner and mode of another. (The
// inode_get cannot be done in the section: an orphan's cleanup takes
// inodes_lock first and the database's lock after it.) Pin in the section.
// The unpin takes the lock itself, and returns true when a cleanup was
// skipped: the caller then calls inode_check_orphaned.
struct inode_pin {
    inode_t inode;
    bool orphaned;
    struct inode_pin *next;
};
void db_pin_inode(struct fakefs_db *fs, struct inode_pin *pin, inode_t inode);
bool db_unpin_inode(struct fakefs_db *fs, struct inode_pin *pin);

// Extended attributes, kept by inode, so that every hard link has them and a
// rename changes nothing. The trigger deletes them with the inode's stats
// row, before the number can be used again. "if not exists": an import
// (tools/fakefs.c) makes the table itself when the archive has attributes.
#define FAKEFS_XATTRS_SQL \
    "create table if not exists xattrs (inode integer not null, name blob not null, value blob not null, " \
        "primary key (inode, name)) without rowid;" \
    "create trigger if not exists xattrs_cleanup after delete on stats " \
    "begin delete from xattrs where inode = old.inode; end;"
// What one inode's values may add up to.
#define FAKEFS_XATTRS_MAX (1 << 20)

// The results are those of the operations in struct fs_ops (kernel/fs.h).
// They never end the app: a guest can fill the disk with values, and is told
// ENOSPC. After an error the section must end with db_finish, whose result
// is the operation's.
ssize_t inode_xattr_get(struct fakefs_db *fs, inode_t inode, const char *name, void *value, size_t size);
int inode_xattr_set(struct fakefs_db *fs, inode_t inode, const char *name, const void *value, size_t size, int flags);
int inode_xattr_remove(struct fakefs_db *fs, inode_t inode, const char *name);
// listed picks the names to tell; NULL for all.
ssize_t inode_xattr_list(struct fakefs_db *fs, inode_t inode, char *list, size_t size, bool (*listed)(const char *name));
// Ends a section: commits when res is not negative, else rolls back. Returns
// res, or the error of a commit that failed (nothing was changed then).
ssize_t db_finish(struct fakefs_db *fs, ssize_t res);

#endif
