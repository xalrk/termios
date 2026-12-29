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
    uint64_t opened; // how many opens there were (fs/fake.c); with lock held
    uint64_t last_inode; // the last number given to a new file; with lock held
    // Metadata cache (fs/fake-db.c); NULL when it is turned off. The fields
    // below it describe the current locked section and are used with lock
    // held.
    struct fakefs_cache *cache;
    bool txn_open;  // BEGIN has run in this section
    bool txn_dirty; // the section changed the database
    // The errno of a change this section could not make for want of space, or
    // 0. The rest of its changes are skipped, and it ends as a rollback.
    int failed;
    // Room for the write-ahead log (fs/fake-db.c); with lock held.
    int wal_fd;            // -1 without
    int wal_page_size;
    uint64_t wal_used;     // bytes, after the last commit
    uint64_t wal_reserved; // bytes of the file that have their blocks
    bool no_room;          // new names are refused
};

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd);
int fake_db_deinit(struct fakefs_db *fs);
// For the steps of fake_db_init. The first logs the database's last error and
// returns the errno for it, ENOSPC for a full disk; the second ends a
// transaction that is open, if one is.
int fake_db_error(struct fakefs_db *fs, const char *what);
void fake_db_undo(struct fakefs_db *fs);

// A locked section: db_begin_read or db_begin_write, then db_commit or
// db_rollback. Every function below that takes a struct fakefs_db must be
// called inside one.
void db_begin_read(struct fakefs_db *fs);
void db_begin_write(struct fakefs_db *fs);
// Returns 0, or an errno when the database took none of the section's changes
// for want of space. Who changed the host's files then changes them back.
int db_commit(struct fakefs_db *fs);
void db_rollback(struct fakefs_db *fs);
// Whether there is room for the entry of a new name. Call in a write section,
// before the host's file is made; ENOSPC is the answer to the guest if not.
bool fake_db_has_room(struct fakefs_db *fs);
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

// A number that is another one after any change that may have moved or removed
// a directory, by this process or another: what was found out about where a
// directory is holds while it is the same. 0 without the cache, which tells
// nothing. Call inside a section. The second is for code that removes one.
uint64_t fake_db_places(struct fakefs_db *fs);
void fake_db_places_changed(struct fakefs_db *fs);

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
// 0 when there was no space for it: db_commit then tells the error.
inode_t path_create(struct fakefs_db *fs, const char *path, struct ish_stat *stat);

bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);

void path_link(struct fakefs_db *fs, const char *src, const char *dst);
inode_t path_unlink(struct fakefs_db *fs, const char *path);
void path_rename(struct fakefs_db *fs, const char *src, const char *dst);
// Deletes the stats row of inode when no path names it any more.
void inode_try_cleanup(struct fakefs_db *fs, inode_t inode);

// Extended attributes, kept by inode, so that every hard link has them and a
// rename changes nothing. The trigger deletes them with the inode's stats
// row, before the number can be used again. "if not exists": an import
// (tools/fakefs.c) makes the table itself when the archive has attributes.
#define FAKEFS_XATTRS_SQL \
    "create table if not exists xattrs (inode integer not null, name blob not null, value blob not null, " \
        "primary key (inode, name)) without rowid;" \
    "create trigger if not exists xattrs_cleanup after delete on stats " \
    "begin delete from xattrs where inode = old.inode; end;"
#define FAKEFS_HAS_XATTRS_SQL "select 1 from sqlite_master where type = 'table' and name = 'xattrs'"
// What one inode's values may add up to.
#define FAKEFS_XATTRS_MAX (1 << 20)

// The results are those of the operations in struct fs_ops (kernel/fs.h).
// Without space for the table (fs/fake-migrate.c) no file has any, and a new
// one is ENOSPC. They never end the app: a guest can fill the disk with values, and is told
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
