#ifndef FS_FAKEFS_API_H
#define FS_FAKEFS_API_H

#include <sqlite3.h>
#include "fs/fix_path.h"
#include "misc.h"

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
    } stmt;
    sqlite3_mutex *lock;
    uint64_t last_inode; // the last number given to a new file; with lock held
    // Metadata cache (fs/fake-db.c); NULL when it is turned off. The fields
    // below it describe the current locked section and are used with lock
    // held.
    struct fakefs_cache *cache;
    bool txn_open;  // BEGIN has run in this section
    bool txn_dirty; // the section changed the database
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

#endif
