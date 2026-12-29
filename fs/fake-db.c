#ifndef _GNU_SOURCE
#define _GNU_SOURCE // fallocate
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "debug.h"
#include "misc.h"
#include "fs/fake-db.h"

// A guest can fill the disk, so an error for want of space is an answer to it:
// the section is marked and ends as a rollback. What is left for the end of the
// app are a damaged database and mistakes of our own.
static void db_check_error(struct fakefs_db *fs) {
    int errcode = sqlite3_errcode(fs->db);
    int host = sqlite3_system_errno(fs->db);
    if (errcode == SQLITE_FULL || ((errcode & 0xff) == SQLITE_IOERR && (host == ENOSPC || host == EDQUOT))) {
        if (fs->failed == 0)
            printk("fakefs: no space for a change of the database\n");
        fs->failed = _ENOSPC;
        return;
    }
    switch (errcode) {
        case SQLITE_OK:
        case SQLITE_ROW:
        case SQLITE_DONE:
            break;

        default:
            die("sqlite error: %d %#x %s", errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    }
}

// Retry-aware variants that handle SQLITE_BUSY/SQLITE_LOCKED instead of aborting.
#define DB_RETRY_MAX 50
#define DB_RETRY_DELAY_US 20000  /* 20ms between retries = up to 1s total */

// Returns SQLITE_ROW or SQLITE_DONE, or SQLITE_BUSY once the retries are
// used up. A result the cache may keep needs ROW or DONE.
static int db_step_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    // SQLite may have rolled the transaction back with the change that failed.
    // Another one would be committed by itself: half of what the section does.
    if (fs->failed != 0 && !sqlite3_stmt_readonly(stmt))
        return SQLITE_FULL;
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int err = sqlite3_step(stmt);
        if (err == SQLITE_ROW || err == SQLITE_DONE || err == SQLITE_OK)
            return err == SQLITE_ROW ? SQLITE_ROW : SQLITE_DONE;
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return errcode;
    }
    printk("WARNING: db_exec_retry exhausted %d attempts, proceeding\n", DB_RETRY_MAX);
    return SQLITE_BUSY;
}

static bool db_exec_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    return db_step_retry(fs, stmt) == SQLITE_ROW;
}

static void db_reset_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_reset(stmt);
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_OK || errcode == SQLITE_ROW || errcode == SQLITE_DONE)
            return;
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return;
    }
    printk("WARNING: db_reset_retry exhausted %d attempts\n", DB_RETRY_MAX);
}

// [T-fakefs-db-init-no-die] Init-phase variants that DO NOT abort the whole app
// on a SQLite error. fake_db_init() runs every time a fakefs mount is opened
// (incl. dynamic bind-mounts while the app is running); on iOS 27 betas these
// prepare/step calls were hitting SQLITE_BUSY/LOCKED/IOERR and the old
// db_check_error() → die() path killed the entire process (Abort trap 6 on a
// node-* thread, symbolicated to fake_db_init.cold.1). Instead: retry transient
// lock contention, log the full error, and return the SQLite error code so
// fake_db_init() can fail the mount gracefully (the caller already handles a
// negative return). Returns SQLITE_OK on success.
static int db_log_error(struct fakefs_db *fs, const char *what, const char *sql) {
    int errcode = sqlite3_errcode(fs->db);
    printk("fakefs db init error: %s%s%s — code=%d ext=%#x msg=%s\n",
           what, sql ? " sql=" : "", sql ? sql : "",
           errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    return errcode;
}

int fake_db_error(struct fakefs_db *fs, const char *what) {
    int code = db_log_error(fs, what, NULL);
    // The host's own error tells of a full disk where SQLite only says that
    // the write failed.
    if (code == SQLITE_FULL || sqlite3_system_errno(fs->db) == ENOSPC)
        return _ENOSPC;
    return code == SQLITE_NOMEM ? _ENOMEM : _EIO;
}

void fake_db_undo(struct fakefs_db *fs) {
    // Some errors have ended the transaction already.
    if (!sqlite3_get_autocommit(fs->db))
        sqlite3_exec(fs->db, "rollback", NULL, NULL, NULL);
}

// Prepare a statement, retrying transient BUSY/LOCKED. On terminal failure logs
// and returns the SQLite error code (caller must check); *out is set to the
// statement (NULL on failure).
static int db_prepare_checked(struct fakefs_db *fs, const char *sql, sqlite3_stmt **out) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v2(fs->db, sql, strlen(sql) + 1, &stmt, NULL);
        if (rc == SQLITE_OK) {
            *out = stmt;
            return SQLITE_OK;
        }
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            if (stmt) sqlite3_finalize(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        if (stmt) sqlite3_finalize(stmt);
        *out = NULL;
        return db_log_error(fs, "prepare", sql);
    }
    *out = NULL;
    printk("fakefs db init: prepare exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Step a statement to completion, retrying transient BUSY/LOCKED. Returns
// SQLITE_DONE/SQLITE_ROW on success, or the error code on terminal failure.
static int db_step_checked(struct fakefs_db *fs, sqlite3_stmt *stmt, const char *sql) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK)
            return rc;
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        return db_log_error(fs, "step", sql);
    }
    printk("fakefs db init: step exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Convenience: prepare + step + finalize a one-shot statement (pragmas, etc.),
// retrying transient lock contention. Returns SQLITE_OK or the error code.
static int db_exec_oneshot(struct fakefs_db *fs, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    int rc = db_prepare_checked(fs, sql, &stmt);
    if (rc != SQLITE_OK)
        return rc;
    rc = db_step_checked(fs, stmt, sql);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK) ? SQLITE_OK : rc;
}

bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    return db_exec_retry(fs, stmt);
}
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_reset_retry(fs, stmt);
}
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_exec(fs, stmt);
    db_reset(fs, stmt);
}

/* ===== Metadata cache =====
 *
 * Every stat, open, readlink and directory entry of a fakefs reads its
 * metadata here, and path resolution reads it once or twice per component.
 * The cache keeps the answers in memory so that repeated lookups skip SQLite.
 *
 * What is cached: exactly the two tables the answers come from.
 *   - paths: path -> inode, keyed by the path bytes as the database keys them
 *     (the same string the primitives get). inode 0 is a negative entry: the
 *     database has no row for the path. Paths longer than CACHE_KEY_MAX bytes
 *     are not cached.
 *   - inodes: inode -> struct ish_stat (mode, uid, gid, rdev: all the
 *     database stores). Size, times and link counts come from the host file
 *     on every call and are not cached, so truncate and utimes change nothing
 *     here.
 * Hard links are two path entries naming one inode entry, so a chmod or chown
 * through one name is seen through every other.
 *
 * Bounds: 8192 sets of two path entries (the less recently used of the two is
 * replaced) and 16384 direct-mapped inode entries, about 1 MiB plus the path
 * strings. One cache per struct fakefs_db, that is per mounted fakefs
 * instance (each fakefs mount opens its own database connection), so two
 * roots never share entries.
 *
 * Lock: the database lock (fs->lock). Every primitive runs inside a locked
 * section (db_begin_read/db_begin_write ... db_commit/db_rollback), and the
 * cache is read and changed only there, so a change and its invalidation are
 * in one critical section: once the section that changed a row ends, no
 * thread can see the old value.
 *
 * What the cache holds: only what this connection read from the database or
 * wrote to it. Every primitive that writes enters what its rows hold now, or
 * drops the entries of the rows it touches, before its section ends:
 *   path_create     enters the path and the new stats row
 *   inode_write_stat enters the inode when the row was there, else drops it
 *                   (chmod, chown, mknod over an entry, and the type
 *                   corrections of bind mounts)
 *   path_link       enters the new name
 *   path_unlink     enters that there is no such name (unlink, rmdir,
 *                   rename-over in bind mounts)
 *   path_rename     drops both names when one row moved; else every path: a
 *                   directory rename moves every row beneath it
 *   inode_try_cleanup the inode (the stats row of an orphan is deleted)
 *   fake_db_cache_forget_paths every path, for SQL outside the primitives
 *                   (the bind unmount in fs/fake.c deletes a subtree)
 *
 * What a change to the file systems has to keep to, so that no answer is
 * older than a change that has returned:
 * 1. A row of paths or stats changes through the primitives above only, or
 *    the same section calls fake_db_cache_forget_paths before it ends. For
 *    rows of stats changed by other SQL there is no such call: do not.
 * 2. A host file under data/ is made, replaced, moved, or removed inside the
 *    write section that changes its row. fakefs_open_locked and fakefs_step
 *    hold a read section and take host file and row for a pair. The one
 *    exception is a new file (fakefs_open_once): it is made first, and has
 *    no row until the section after.
 * 3. A cached path is dropped or replaced by path_create, path_link,
 *    path_unlink, and path_rename; a cached inode by path_create,
 *    inode_write_stat, and inode_try_cleanup; everything by a rollback after
 *    a write, a commit that fails, and a commit of another connection.
 * 4. The place of an open directory (fakefs_getpath) holds while
 *    fake_db_places is the same. It changes whenever every path is dropped,
 *    when path_rename moves a directory, and when fake_db_places_changed is
 *    called, which is to be done in the section that removes a directory
 *    (fakefs_rmdir, bind_mount_set_top_mode). Paths in shared folders are
 *    not kept, as other apps move those.
 * 5. Who takes an inode with inode_get and needs its row to stay counts
 *    fs->opened up after that, in a section that also looks whether the row
 *    is still there (fakefs_opened). A removal deletes the row at once when
 *    nobody had the inode and opened is as it was (struct removal).
 * 6. fakefs_step, path_stat_entry, and fd_stat_entry set mode, uid, gid,
 *    rdev, and inode only. Who needs the size or a time calls stat or fstat.
 *
 * The rebuild and migration (fs/fake-rebuild.c, fs/fake-migrate.c) and the
 * orphan sweep run in fake_db_init before the cache exists. The bind_meta
 * table (host identities) and the xattrs table (extended attributes) are not
 * cached here.
 *
 * Sections that wrote and then roll back, and commits that do not finish,
 * forget everything: values read inside such a section may describe rows that
 * were never committed.
 *
 * Other connections (the iOS file provider extension, a second runtime or a
 * second mount of the same database) change the database without this
 * process seeing the statements. PRAGMA data_version changes when another
 * connection has committed, and a change forgets everything. It starts a read
 * transaction, though, which locks and unlocks the database file: several
 * host calls. So every locked section first looks at the header of the
 * write-ahead log's index, which SQLite maps in shared memory. Every commit
 * of any connection counts up in it (iChange) before it ends, and SQLite
 * itself tells by comparing it whether its page cache is still good. Only
 * when the header is not the one of the last look is the pragma read. A
 * commit by another connection that ends before a section starts is
 * therefore always seen.
 *
 * ISH_FAKEFS_CACHE=0 turns the cache off for the process: sections then run
 * exactly the SQL they ran before the cache existed. */

#define CACHE_PATH_SETS 8192
#define CACHE_INODES 16384
#define CACHE_KEY_MAX 255

struct cache_path {
    uint64_t hash;
    uint32_t gen; // valid while equal to the cache's path_gen
    uint16_t len, cap;
    inode_t inode; // 0: the database has no row for the path
    char *key;
};

struct cache_inode {
    inode_t inode;
    uint32_t gen; // valid while equal to the cache's inode_gen
    struct ish_stat stat;
};

// The header of the log's index (sqlite.org/walformat.html): 48 bytes, twice.
// A commit writes the second copy, then the first.
#define WAL_HEADER_WORDS 24
#define WAL_HEADER_CHANGE 2 // iChange, in each copy
struct wal_header {
    uint32_t words[WAL_HEADER_WORDS];
};

struct fakefs_cache {
    uint32_t path_gen, inode_gen;
    int64_t data_version;
    const volatile uint32_t *wal; // where SQLite maps the header, or NULL
    bool wal_sought;
    bool wal_seen_ok; // no other connection has changed what wal_seen describes
    struct wal_header wal_seen;
    bool locked; // this section holds the database's write lock
    int changes; // sqlite3_total_changes at its start
    // Changes whenever a directory may have been moved or removed
    // (fake_db_places). Never 0.
    uint64_t places;
    struct fakefs_cache_stats stats;
    uint8_t mru[CACHE_PATH_SETS];
    struct cache_path paths[CACHE_PATH_SETS][2];
    struct cache_inode inodes[CACHE_INODES];
};

static pthread_once_t cache_env_once = PTHREAD_ONCE_INIT;
static bool cache_env_on = true;

static void cache_read_env(void) {
    const char *value = getenv("ISH_FAKEFS_CACHE");
    if (value != NULL && (strcmp(value, "0") == 0 || strcasecmp(value, "off") == 0 || strcasecmp(value, "no") == 0))
        cache_env_on = false;
}

bool fake_db_cache_enabled(void) {
    pthread_once(&cache_env_once, cache_read_env);
    return cache_env_on;
}

static uint64_t cache_hash(const char *path, size_t len) {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) {
        hash ^= (unsigned char) path[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

static void cache_forget_paths(struct fakefs_cache *c) {
    c->stats.flushes++;
    c->places++;
    if (++c->path_gen == 0) {
        for (size_t s = 0; s < CACHE_PATH_SETS; s++)
            c->paths[s][0].gen = c->paths[s][1].gen = 0;
        c->path_gen = 1;
    }
}

static void cache_forget_all(struct fakefs_cache *c) {
    cache_forget_paths(c);
    if (++c->inode_gen == 0) {
        for (size_t i = 0; i < CACHE_INODES; i++)
            c->inodes[i].gen = 0;
        c->inode_gen = 1;
    }
}

static struct cache_path *cache_path_find(struct fakefs_cache *c, const char *path, size_t len, uint64_t hash) {
    size_t set = hash & (CACHE_PATH_SETS - 1);
    for (int way = 0; way < 2; way++) {
        struct cache_path *e = &c->paths[set][way];
        if (e->gen == c->path_gen && e->hash == hash && e->len == len && memcmp(e->key, path, len) == 0) {
            c->mru[set] = way;
            return e;
        }
    }
    return NULL;
}

static void cache_path_put(struct fakefs_cache *c, const char *path, inode_t inode) {
    size_t len = strlen(path);
    if (len > CACHE_KEY_MAX)
        return;
    uint64_t hash = cache_hash(path, len);
    struct cache_path *e = cache_path_find(c, path, len, hash);
    size_t set = hash & (CACHE_PATH_SETS - 1);
    if (e == NULL) {
        int way = c->paths[set][0].gen != c->path_gen ? 0 :
                c->paths[set][1].gen != c->path_gen ? 1 : !c->mru[set];
        e = &c->paths[set][way];
        e->gen = 0;
        if (e->cap < len || e->key == NULL) {
            size_t cap = len < 32 ? 32 : len;
            char *key = realloc(e->key, cap);
            if (key == NULL)
                return;
            e->key = key;
            e->cap = (uint16_t) cap;
        }
        memcpy(e->key, path, len);
        e->len = (uint16_t) len;
        e->hash = hash;
        c->mru[set] = way;
    }
    e->inode = inode;
    e->gen = c->path_gen;
}

static void cache_path_drop(struct fakefs_cache *c, const char *path) {
    size_t len = strlen(path);
    if (len > CACHE_KEY_MAX)
        return;
    struct cache_path *e = cache_path_find(c, path, len, cache_hash(path, len));
    if (e != NULL) {
        e->gen = 0;
        c->stats.invalidations++;
    }
}

static struct cache_inode *cache_inode_find(struct fakefs_cache *c, inode_t inode) {
    struct cache_inode *e = &c->inodes[inode & (CACHE_INODES - 1)];
    return e->inode == inode && e->gen == c->inode_gen ? e : NULL;
}

static void cache_inode_put(struct fakefs_cache *c, inode_t inode, const struct ish_stat *stat) {
    struct cache_inode *e = &c->inodes[inode & (CACHE_INODES - 1)];
    e->inode = inode;
    e->stat = *stat;
    e->gen = c->inode_gen;
}

static void cache_inode_drop(struct fakefs_cache *c, inode_t inode) {
    struct cache_inode *e = cache_inode_find(c, inode);
    if (e != NULL) {
        e->gen = 0;
        c->stats.invalidations++;
    }
}

static struct fakefs_cache *cache_new(void) {
    struct fakefs_cache *c = calloc(1, sizeof(*c));
    if (c == NULL)
        return NULL;
    c->path_gen = c->inode_gen = 1;
    c->places = 1;
    c->data_version = -1;
    return c;
}

static void cache_free(struct fakefs_cache *c) {
    if (c == NULL)
        return;
    for (size_t s = 0; s < CACHE_PATH_SETS; s++) {
        free(c->paths[s][0].key);
        free(c->paths[s][1].key);
    }
    free(c);
}

// Asks SQLite for the memory it maps the log's index in, by the method of its
// file that it uses itself. The mapping stays until the connection closes.
// Call once a statement has read the database: the index is open then.
static void wal_find(struct fakefs_db *fs) {
    struct fakefs_cache *c = fs->cache;
    c->wal_sought = true;
    sqlite3_file *file = NULL;
    if (sqlite3_file_control(fs->db, "main", SQLITE_FCNTL_FILE_POINTER, &file) != SQLITE_OK || file == NULL ||
            file->pMethods == NULL || file->pMethods->iVersion < 2 || file->pMethods->xShmMap == NULL)
        return;
    volatile void *index = NULL;
    if (file->pMethods->xShmMap(file, 0, 32768, 0, &index) == SQLITE_OK)
        c->wal = index;
}

// Reads the header; false while a commit is changing it, or when it is not
// one this code knows (version 3007000, initialised).
static bool wal_read(struct fakefs_cache *c, struct wal_header *header) {
    if (c->wal == NULL)
        return false;
    // The first copy first: a commit writes them in the other order.
    atomic_thread_fence(memory_order_seq_cst);
    for (int i = 0; i < WAL_HEADER_WORDS; i++) {
        if (i == WAL_HEADER_WORDS / 2)
            atomic_thread_fence(memory_order_seq_cst);
        header->words[i] = c->wal[i];
    }
    atomic_thread_fence(memory_order_seq_cst);
    return header->words[0] == 3007000 && ((const unsigned char *) &header->words[3])[0] == 1 &&
        memcmp(header->words, header->words + WAL_HEADER_WORDS / 2, sizeof(*header) / 2) == 0;
}

// Whether nothing has been committed since the last look.
static bool wal_unchanged(struct fakefs_cache *c) {
    struct wal_header now;
    return c->wal_seen_ok && wal_read(c, &now) && memcmp(&now, &c->wal_seen, sizeof(now)) == 0;
}

// After this connection's commit: when the header has counted one commit since
// the section began, that was this one. For that the section must have held
// the database's write lock, so that no other came before it, and have
// changed something, or its own commit did not count. Else the next section
// asks SQLite.
static void wal_note_commit(struct fakefs_db *fs) {
    struct fakefs_cache *c = fs->cache;
    struct wal_header now;
    if (!c->wal_seen_ok || !c->locked || sqlite3_total_changes(fs->db) == c->changes)
        return;
    if (!wal_read(c, &now) || now.words[WAL_HEADER_CHANGE] != c->wal_seen.words[WAL_HEADER_CHANGE] + 1)
        c->wal_seen_ok = false;
    else
        c->wal_seen = now;
}

// Forgets everything when another connection has committed since the last
// section. Runs first in every section, with the lock held.
static void cache_check_version(struct fakefs_db *fs) {
    struct fakefs_cache *c = fs->cache;
    // The header is read before the pragma: a commit between the two is one
    // the pragma sees, and looks new to the next section, which asks again.
    struct wal_header before;
    if (!c->wal_sought && c->data_version >= 0)
        wal_find(fs);
    bool readable = wal_read(c, &before);
    sqlite3_stmt *stmt = fs->stmt.data_version;
    int64_t version = -1;
    if (db_step_retry(fs, stmt) == SQLITE_ROW)
        version = sqlite3_column_int64(stmt, 0);
    db_reset(fs, stmt);
    if (version < 0 || version != c->data_version)
        cache_forget_all(c);
    c->data_version = version;
    c->wal_seen_ok = readable && version >= 0;
    if (c->wal_seen_ok)
        c->wal_seen = before;
}

// Marks the section as one that changed the database.
static struct fakefs_cache *cache_for_write(struct fakefs_db *fs) {
    fs->txn_dirty = true;
    return fs->cache;
}

void fake_db_cache_forget_paths(struct fakefs_db *fs) {
    struct fakefs_cache *c = cache_for_write(fs);
    if (c != NULL)
        cache_forget_paths(c);
}

uint64_t fake_db_places(struct fakefs_db *fs) {
    return fs->cache != NULL ? fs->cache->places : 0;
}

void fake_db_places_changed(struct fakefs_db *fs) {
    if (fs->cache != NULL)
        fs->cache->places++;
}

void fake_db_cache_stats(struct fakefs_db *fs, struct fakefs_cache_stats *out) {
    memset(out, 0, sizeof(*out));
    if (fs->cache == NULL)
        return;
    sqlite3_mutex_enter(fs->lock);
    *out = fs->cache->stats;
    sqlite3_mutex_leave(fs->lock);
}

void db_ensure_txn(struct fakefs_db *fs) {
    if (!fs->txn_open) {
        db_exec_reset(fs, fs->stmt.begin_deferred);
        fs->txn_open = true;
        // The section's version check ran before this transaction began.
        // Another connection (a second process on the same database) may
        // have committed in between: checked again inside the transaction,
        // so the rest of the section reads one snapshot, which the pragma
        // begins. Entries the section took from the cache before its first
        // miss may still be older.
        if (fs->cache != NULL)
            cache_check_version(fs);
    }
}

/* ===== Room for the write-ahead log =====
 *
 * A commit appends the pages it changed to the log (meta.db-wal). On a full
 * disk that fails, and SQLite rolls the transaction back as part of the failed
 * COMMIT (only after SQLITE_BUSY can a COMMIT be tried again), while the host's
 * file has its new name already. So the log has blocks past its end that are
 * its own: allocated without changing the file's size, they are seen by no one,
 * neither in the guest nor in a copy, and no other program can take them. SQLite
 * writes over them, and keeps the file, with its blocks, when it starts the log
 * anew after a checkpoint. It deletes the file when the last connection closes.
 *
 * Each write section starts by looking whether WAL_ROOM_LOW is left, and
 * allocates up to WAL_ROOM more when it is not. On a disk without space for
 * that new names are refused (fake_db_has_room), which leaves the rest to
 * removals, renames, and changes of mode. On a full disk the log cannot be
 * copied into a database that has to grow, so it is not started anew, and these
 * can use up the rest too: then a section fails as a whole (fs->failed).
 *
 * Where the host's file system cannot allocate, nothing is refused. */
#define WAL_ROOM (4 << 20)
#define WAL_ROOM_LOW (2 << 20)
#define WAL_ROOM_LEAVE (4 << 20) // stays free on the disk
#define WAL_CHECKPOINT_PAGES 1000 // as SQLite's own hook, which this replaces

static int wal_committed(void *data, sqlite3 *db, const char *name, int pages) {
    struct fakefs_db *fs = data;
    // sqlite.org/walformat.html: a header of 32 bytes, and 24 for each page.
    fs->wal_used = 32 + (uint64_t) pages * (fs->wal_page_size + 24);
    if (pages >= WAL_CHECKPOINT_PAGES)
        sqlite3_wal_checkpoint(db, name);
    return SQLITE_OK;
}

// 0, _ENOSPC, or another error where it cannot be done.
static int wal_allocate(int fd, uint64_t end) {
#ifdef __APPLE__
    struct stat stat;
    if (fstat(fd, &stat) < 0)
        return errno_map();
    uint64_t have = (uint64_t) stat.st_blocks * 512;
    if (have >= end)
        return 0;
    fstore_t store = {.fst_flags = F_ALLOCATEALL, .fst_posmode = F_PEOFPOSMODE, .fst_length = (off_t) (end - have)};
    return fcntl(fd, F_PREALLOCATE, &store) < 0 ? errno_map() : 0;
#else
    // FALLOC_FL_KEEP_SIZE
    return fallocate(fd, 1, 0, (off_t) end) < 0 ? errno_map() : 0;
#endif
}

static void wal_make_room(struct fakefs_db *fs) {
    if (fs->wal_fd < 0)
        return;
    if (fs->wal_reserved >= fs->wal_used + WAL_ROOM_LOW) {
        fs->no_room = false;
        return;
    }
    uint64_t end = fs->wal_used + WAL_ROOM;
    uint64_t more = end - (fs->wal_reserved < fs->wal_used ? fs->wal_used : fs->wal_reserved);
    struct statvfs disk;
    int err = _ENOSPC;
    if (fstatvfs(fs->wal_fd, &disk) < 0 || (uint64_t) disk.f_bavail * disk.f_frsize >= more + WAL_ROOM_LEAVE)
        err = wal_allocate(fs->wal_fd, end);
    if (err == 0)
        fs->wal_reserved = end;
    else if (err != _ENOSPC && err != _EDQUOT) {
        close(fs->wal_fd);
        fs->wal_fd = -1;
    }
    fs->no_room = err == _ENOSPC || err == _EDQUOT;
}

static void wal_room_init(struct fakefs_db *fs, const char *db_path) {
    char path[PATH_MAX];
    struct stat stat;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(fs->db, "pragma page_size", -1, &stmt, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        fs->wal_page_size = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (fs->wal_page_size == 0 || snprintf(path, sizeof(path), "%s-wal", db_path) >= (int) sizeof(path))
        return;
    // SQLite has its locks on the other two files, so that closing this one
    // takes none away.
    fs->wal_fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fs->wal_fd < 0)
        return;
    if (fstat(fs->wal_fd, &stat) == 0)
        fs->wal_used = (uint64_t) stat.st_size;
    sqlite3_wal_hook(fs->db, wal_committed, fs);
    wal_make_room(fs);
}

bool fake_db_has_room(struct fakefs_db *fs) {
    return !fs->no_room && fs->failed == 0;
}

void db_begin_read(struct fakefs_db *fs) {
    sqlite3_mutex_enter(fs->lock);
    fs->failed = 0;
    fs->txn_dirty = false;
    fs->txn_open = false;
    if (fs->cache == NULL)
        db_ensure_txn(fs);
    else if (!wal_unchanged(fs->cache))
        cache_check_version(fs);
    if (fs->cache != NULL)
        fs->cache->locked = false;
}
void db_begin_write(struct fakefs_db *fs) {
    sqlite3_mutex_enter(fs->lock);
    fs->failed = 0;
    fs->txn_dirty = false;
    wal_make_room(fs);
    db_exec_reset(fs, fs->stmt.begin_immediate);
    fs->txn_open = true;
    // The transaction has the write lock: what the header says now holds
    // until the section ends.
    if (fs->cache != NULL && !wal_unchanged(fs->cache))
        cache_check_version(fs);
    if (fs->cache != NULL) {
        fs->cache->locked = !sqlite3_get_autocommit(fs->db);
        fs->cache->changes = sqlite3_total_changes(fs->db);
    }
}
int db_commit(struct fakefs_db *fs) {
    // Not after a change that failed: the others alone are not the section's.
    if (fs->txn_open && fs->failed == 0)
        db_exec_reset(fs, fs->stmt.commit);
    int err = fs->failed;
    if (err != 0)
        fake_db_undo(fs);
    // A commit that did not finish leaves the transaction open; what it
    // read and wrote may never reach the database.
    if (fs->cache != NULL && (err != 0 || !sqlite3_get_autocommit(fs->db)))
        cache_forget_all(fs->cache);
    else if (fs->cache != NULL && fs->txn_dirty)
        wal_note_commit(fs);
    fs->txn_open = false;
    sqlite3_mutex_leave(fs->lock);
    return err;
}
void db_rollback(struct fakefs_db *fs) {
    if (fs->failed != 0)
        fake_db_undo(fs);
    else if (fs->txn_open)
        db_exec_reset(fs, fs->stmt.rollback);
    if (fs->cache != NULL && (fs->txn_dirty || fs->failed != 0 || !sqlite3_get_autocommit(fs->db)))
        cache_forget_all(fs->cache);
    fs->txn_open = false;
    sqlite3_mutex_leave(fs->lock);
}

static void bind_path(sqlite3_stmt *stmt, int i, const char *path) {
    sqlite3_bind_blob(stmt, i, path, strlen(path), SQLITE_TRANSIENT);
}

// Runs a statement that changes rows. Whether it did all of it, so that the
// cache may keep what it wrote.
static bool sql_change(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    int rc = db_step_retry(fs, stmt);
    db_reset(fs, stmt);
    return rc == SQLITE_DONE;
}

// The SQL lookups. *rc is SQLITE_ROW, SQLITE_DONE or an error; only ROW and
// DONE are answers the cache may keep.
static inode_t sql_path_get_inode(struct fakefs_db *fs, const char *path, int *rc) {
    // select inode from paths where path = ?
    bind_path(fs->stmt.path_get_inode, 1, path);
    inode_t inode = 0;
    *rc = db_step_retry(fs, fs->stmt.path_get_inode);
    if (*rc == SQLITE_ROW)
        inode = sqlite3_column_int64(fs->stmt.path_get_inode, 0);
    db_reset(fs, fs->stmt.path_get_inode);
    return inode;
}
static bool sql_inode_read_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat, int *rc) {
    // select stat from stats where inode = ?
    sqlite3_bind_int64(fs->stmt.inode_read_stat, 1, inode);
    *rc = db_step_retry(fs, fs->stmt.inode_read_stat);
    bool exist = *rc == SQLITE_ROW;
    if (exist)
        *stat = *(struct ish_stat *) sqlite3_column_blob(fs->stmt.inode_read_stat, 0);
    db_reset(fs, fs->stmt.inode_read_stat);
    return exist;
}

inode_t path_get_inode(struct fakefs_db *fs, const char *path) {
    struct fakefs_cache *c = fs->cache;
    if (c != NULL) {
        size_t len = strlen(path);
        struct cache_path *e = len <= CACHE_KEY_MAX ? cache_path_find(c, path, len, cache_hash(path, len)) : NULL;
        if (e != NULL) {
            c->stats.hits++;
            return e->inode;
        }
        c->stats.misses++;
        db_ensure_txn(fs);
    }
    int rc;
    inode_t inode = sql_path_get_inode(fs, path, &rc);
    if (c != NULL && (rc == SQLITE_ROW || rc == SQLITE_DONE))
        cache_path_put(c, path, inode);
    return inode;
}

bool path_read_stat(struct fakefs_db *fs, const char *path, struct ish_stat *stat, inode_t *inode) {
    struct fakefs_cache *c = fs->cache;
    if (c != NULL) {
        // The two tables separately: a missing path row and a path row
        // without a stats row both answer false, as the join does.
        inode_t found = path_get_inode(fs, path);
        if (found == 0)
            return false;
        struct ish_stat found_stat;
        if (!inode_read_stat_if_exist(fs, found, &found_stat))
            return false;
        if (inode)
            *inode = found;
        if (stat)
            *stat = found_stat;
        return true;
    }
    // select inode, stat from stats natural join paths where path = ?
    bind_path(fs->stmt.path_read_stat, 1, path);
    bool exists = db_exec(fs, fs->stmt.path_read_stat);
    if (exists) {
        if (inode)
            *inode = sqlite3_column_int64(fs->stmt.path_read_stat, 0);
        if (stat)
            *stat = *(struct ish_stat *) sqlite3_column_blob(fs->stmt.path_read_stat, 1);
    }
    db_reset(fs, fs->stmt.path_read_stat);
    return exists;
}
inode_t path_create(struct fakefs_db *fs, const char *path, struct ish_stat *stat) {
    struct fakefs_cache *c = cache_for_write(fs);
    // A number past every one there is and every one given out since the
    // mount. SQLite's own choice would give the number of a file just deleted
    // to the next one, while an open that has found the old file still means
    // that one by it.
    sqlite3_bind_int64(fs->stmt.path_create_stat, 1, (sqlite3_int64) fs->last_inode);
    sqlite3_bind_blob(fs->stmt.path_create_stat, 2, stat, sizeof(*stat), SQLITE_TRANSIENT);
    bool done = sql_change(fs, fs->stmt.path_create_stat);
    // The last number is another file's.
    if (fs->failed != 0)
        return 0;
    inode_t inode = sqlite3_last_insert_rowid(fs->db);
    fs->last_inode = inode;
    // insert or replace into paths values (?, last_insert_rowid())
    bind_path(fs->stmt.path_create_path, 1, path);
    done &= sql_change(fs, fs->stmt.path_create_path);
    if (c != NULL && done) {
        cache_path_put(c, path, inode);
        cache_inode_put(c, inode, stat);
    } else if (c != NULL) {
        cache_path_drop(c, path);
        cache_inode_drop(c, inode);
    }
    return inode;
}

void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    if (!inode_read_stat_if_exist(fs, inode, stat))
        die("inode_read_stat(%llu): missing inode", (unsigned long long) inode);
}
bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    struct fakefs_cache *c = fs->cache;
    if (c != NULL) {
        struct cache_inode *e = cache_inode_find(c, inode);
        if (e != NULL) {
            c->stats.hits++;
            *stat = e->stat;
            return true;
        }
        c->stats.misses++;
        db_ensure_txn(fs);
    }
    int rc;
    bool exist = sql_inode_read_stat(fs, inode, stat, &rc);
    if (c != NULL && exist)
        cache_inode_put(c, inode, stat);
    return exist;
}
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    struct fakefs_cache *c = cache_for_write(fs);
    // update stats set stat = ? where inode = ?
    sqlite3_bind_blob(fs->stmt.inode_write_stat, 1, stat, sizeof(*stat), SQLITE_TRANSIENT);
    sqlite3_bind_int64(fs->stmt.inode_write_stat, 2, inode);
    bool written = sql_change(fs, fs->stmt.inode_write_stat) && sqlite3_changes(fs->db) == 1;
    if (c != NULL && written)
        cache_inode_put(c, inode, stat);
    else if (c != NULL)
        cache_inode_drop(c, inode);
}

void path_link(struct fakefs_db *fs, const char *src, const char *dst) {
    inode_t inode = path_get_inode(fs, src);
    if (inode == 0)
        die("fakefs link(%s, %s): nonexistent src path", src, dst);
    struct fakefs_cache *c = cache_for_write(fs);
    // insert or replace into paths (path, inode) values (?, ?)
    bind_path(fs->stmt.path_link, 1, dst);
    sqlite3_bind_int64(fs->stmt.path_link, 2, inode);
    bool done = sql_change(fs, fs->stmt.path_link);
    if (c != NULL && done)
        cache_path_put(c, dst, inode);
    else if (c != NULL)
        cache_path_drop(c, dst);
}
inode_t path_unlink(struct fakefs_db *fs, const char *path) {
    inode_t inode = path_get_inode(fs, path);
    if (inode == 0)
        return 0;  // Path not in meta.db — already gone or never tracked
    struct fakefs_cache *c = cache_for_write(fs);
    // delete from paths where path = ?
    bind_path(fs->stmt.path_unlink, 1, path);
    bool done = sql_change(fs, fs->stmt.path_unlink);
    if (c != NULL && done)
        cache_path_put(c, path, 0);
    else if (c != NULL)
        cache_path_drop(c, path);
    return inode;
}
void path_rename(struct fakefs_db *fs, const char *src, const char *dst) {
    // Whether it is a directory, which other descriptors may be open on.
    struct ish_stat moved;
    bool known = path_read_stat(fs, src, &moved, NULL);
    struct fakefs_cache *c = cache_for_write(fs);
    // update or replace paths set path = change_prefix(path, ? [len(src)], ? [dst])
    //  where (path >= ? [src plus /] and path < [src plus 0]) or path = ? [src]
    // arguments:
    // 1. length of src
    // 2. dst
    // 3. src plus /
    // 4. src plus 0
    // 5. src
    size_t src_len = strlen(src);
    sqlite3_bind_int64(fs->stmt.path_rename, 1, src_len);
    bind_path(fs->stmt.path_rename, 2, dst);
    char src_extra[src_len + 1];
    memcpy(src_extra, src, src_len);
    src_extra[src_len] = '/';
    sqlite3_bind_blob(fs->stmt.path_rename, 3, src_extra, src_len + 1, SQLITE_TRANSIENT);
    src_extra[src_len] = '0';
    sqlite3_bind_blob(fs->stmt.path_rename, 4, src_extra, src_len + 1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(fs->stmt.path_rename, 5, src_extra, src_len, SQLITE_TRANSIENT);
    bool alone = sql_change(fs, fs->stmt.path_rename) && known && sqlite3_changes(fs->db) == 1;
    if (c == NULL)
        return;
    if (alone) {
        // Only the row of one name moved, and may have replaced another's:
        // nothing was beneath src, and nothing changed beneath dst.
        cache_path_drop(c, src);
        cache_path_drop(c, dst);
        if (S_ISDIR(moved.mode))
            c->places++;
    } else {
        // Every row beneath src moved, and rows at dst may have been replaced.
        cache_forget_paths(c);
    }
}
void inode_try_cleanup(struct fakefs_db *fs, inode_t inode) {
    struct fakefs_cache *c = cache_for_write(fs);
    // delete from stats where inode = ? and not exists (select 1 from paths where inode = stats.inode)
    sqlite3_bind_int64(fs->stmt.try_cleanup_inode, 1, inode);
    db_exec_reset(fs, fs->stmt.try_cleanup_inode);
    if (c != NULL)
        cache_inode_drop(c, inode);
}

// ===== Extended attributes =====

// The step of a statement whose failure is an answer to the guest. Returns
// SQLITE_ROW or SQLITE_DONE, or a negative errno.
static int xattr_step(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    int rc = SQLITE_BUSY;
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW || rc == SQLITE_DONE)
            return rc;
        if (rc != SQLITE_BUSY && rc != SQLITE_LOCKED)
            break;
        sqlite3_reset(stmt);
        usleep(DB_RETRY_DELAY_US);
    }
    if (rc == SQLITE_FULL)
        return _ENOSPC;
    if (rc == SQLITE_NOMEM)
        return _ENOMEM;
    printk("fakefs: extended attributes: %d %#x %s\n", rc, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    return _EIO;
}

// Resets the statement and lets go of the bound name and value, which are the
// caller's.
static void xattr_reset(sqlite3_stmt *stmt) {
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
}

static void xattr_bind(sqlite3_stmt *stmt, inode_t inode, const char *name) {
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64) inode);
    if (name != NULL)
        sqlite3_bind_blob(stmt, 2, name, (int) strlen(name), SQLITE_STATIC);
}

// Whether the database has the table of attributes.
static bool xattrs_kept(struct fakefs_db *fs) {
    return fs->stmt.xattr_get != NULL;
}

ssize_t inode_xattr_get(struct fakefs_db *fs, inode_t inode, const char *name, void *value, size_t size) {
    if (!xattrs_kept(fs))
        return _ENODATA;
    db_ensure_txn(fs);
    sqlite3_stmt *stmt = size == 0 ? fs->stmt.xattr_length : fs->stmt.xattr_get;
    xattr_bind(stmt, inode, name);
    ssize_t res = xattr_step(fs, stmt);
    if (res == SQLITE_DONE) {
        res = _ENODATA;
    } else if (res == SQLITE_ROW && size == 0) {
        res = sqlite3_column_int(stmt, 0);
    } else if (res == SQLITE_ROW) {
        const void *found = sqlite3_column_blob(stmt, 0);
        res = sqlite3_column_bytes(stmt, 0);
        if ((size_t) res > size)
            res = _ERANGE;
        else if (res > 0 && found == NULL)
            res = _ENOMEM;
        else if (res > 0)
            memcpy(value, found, res);
    }
    xattr_reset(stmt);
    return res;
}

ssize_t inode_xattr_list(struct fakefs_db *fs, inode_t inode, char *list, size_t size, bool (*listed)(const char *name)) {
    if (!xattrs_kept(fs))
        return 0;
    db_ensure_txn(fs);
    sqlite3_stmt *stmt = fs->stmt.xattr_list;
    xattr_bind(stmt, inode, NULL);
    ssize_t res;
    size_t total = 0;
    while ((res = xattr_step(fs, stmt)) == SQLITE_ROW) {
        char name[XATTR_NAME_MAX_ + 1];
        const void *found = sqlite3_column_blob(stmt, 0);
        size_t length = sqlite3_column_bytes(stmt, 0);
        // Only a damaged database has such a name.
        if (found == NULL || length > XATTR_NAME_MAX_)
            continue;
        memcpy(name, found, length);
        name[length] = '\0';
        if (listed != NULL && !listed(name))
            continue;
        if (size != 0) {
            if (total + length + 1 > size) {
                res = _ERANGE;
                break;
            }
            memcpy(list + total, name, length + 1);
        }
        total += length + 1;
    }
    xattr_reset(stmt);
    return res == SQLITE_DONE ? (ssize_t) total : res;
}

int inode_xattr_set(struct fakefs_db *fs, inode_t inode, const char *name, const void *value, size_t size, int flags) {
    ssize_t old = inode_xattr_get(fs, inode, name, NULL, 0);
    if (old < 0 && old != _ENODATA)
        return (int) old;
    if (old >= 0 && (flags & XATTR_CREATE_))
        return _EEXIST;
    if (old < 0 && (flags & XATTR_REPLACE_))
        return _ENODATA;
    if (!xattrs_kept(fs))
        return _ENOSPC;

    sqlite3_stmt *stmt = fs->stmt.xattr_total;
    xattr_bind(stmt, inode, NULL);
    int rc = xattr_step(fs, stmt);
    sqlite3_int64 names = 0, values = 0;
    if (rc == SQLITE_ROW) {
        names = sqlite3_column_int64(stmt, 0);
        values = sqlite3_column_int64(stmt, 1);
    }
    xattr_reset(stmt);
    if (rc < 0)
        return rc;
    if (old < 0)
        names += (sqlite3_int64) strlen(name) + 1;
    else
        values -= old;
    if (names > XATTR_LIST_MAX_ || values + (sqlite3_int64) size > FAKEFS_XATTRS_MAX)
        return _ENOSPC;

    cache_for_write(fs);
    stmt = fs->stmt.xattr_set;
    xattr_bind(stmt, inode, name);
    // A NULL pointer would be stored as SQL's null.
    sqlite3_bind_blob(stmt, 3, size == 0 ? "" : value, (int) size, SQLITE_STATIC);
    rc = xattr_step(fs, stmt);
    xattr_reset(stmt);
    return rc < 0 ? rc : 0;
}

int inode_xattr_remove(struct fakefs_db *fs, inode_t inode, const char *name) {
    if (!xattrs_kept(fs))
        return _ENODATA;
    sqlite3_stmt *stmt = fs->stmt.xattr_remove;
    xattr_bind(stmt, inode, name);
    int rc = xattr_step(fs, stmt);
    xattr_reset(stmt);
    if (rc >= 0 && sqlite3_changes(fs->db) == 0)
        return _ENODATA;
    cache_for_write(fs);
    return rc < 0 ? rc : 0;
}

ssize_t db_finish(struct fakefs_db *fs, ssize_t res) {
    if (res >= 0 && fs->failed != 0)
        res = fs->failed;
    bool forget = res < 0 && fs->txn_dirty;
    if (res >= 0 && fs->txn_open) {
        int rc = xattr_step(fs, fs->stmt.commit);
        sqlite3_reset(fs->stmt.commit);
        if (rc < 0) {
            res = rc;
            forget = true;
        }
    }
    // A failure can have ended the transaction already (a full disk), and
    // a commit that failed can have left it open.
    if (!sqlite3_get_autocommit(fs->db)) {
        sqlite3_step(fs->stmt.rollback);
        sqlite3_reset(fs->stmt.rollback);
    }
    if (fs->cache != NULL && forget)
        cache_forget_all(fs->cache);
    fs->txn_open = false;
    sqlite3_mutex_leave(fs->lock);
    return res;
}

#if DEBUG_sql
static int trace_callback(unsigned UNUSED(why), void *UNUSED(fuck), void *stmt, void *_sql) {
    char *sql = _sql;
    printk("%d sql trace: %s %s\n", current ? current->pid : -1, sqlite3_expanded_sql(stmt), sql[0] == '-' ? sql : "");
    return 0;
}
#endif

static void sqlite_func_change_prefix(sqlite3_context *context, int argc, sqlite3_value **args) {
    assert(argc == 3);
    const void *in_blob = sqlite3_value_blob(args[0]);
    size_t in_size = sqlite3_value_bytes(args[0]);
    size_t start = sqlite3_value_int64(args[1]);
    const void *replacement = sqlite3_value_blob(args[2]);
    size_t replacement_size = sqlite3_value_bytes(args[2]);
    size_t out_size = in_size - start + replacement_size;
    char *out_blob = sqlite3_malloc(out_size);
    memcpy(out_blob, replacement, replacement_size);
    memcpy(out_blob + replacement_size, in_blob + start, in_size - start);
    sqlite3_result_blob(context, out_blob, out_size, sqlite3_free);
}

extern int fakefs_rebuild(struct fakefs_db *fs, int root_fd);
extern int fakefs_migrate(struct fakefs_db *fs, int root_fd);

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd) {
    fs->cache = NULL;
    fs->last_inode = 0;
    fs->opened = 0;
    fs->txn_open = false;
    fs->txn_dirty = false;
    fs->failed = 0;
    fs->wal_fd = -1;
    fs->wal_page_size = 0;
    fs->wal_used = fs->wal_reserved = 0;
    fs->no_room = false;
    memset(&fs->stmt, 0, sizeof(fs->stmt));
    int err = sqlite3_open_v2(db_path, &fs->db, SQLITE_OPEN_READWRITE, NULL);
    if (err != SQLITE_OK) {
        printk("error opening database: %s\n", sqlite3_errmsg(fs->db));
        sqlite3_close(fs->db);
        fs->db = NULL;
        return _EINVAL;
    }
    sqlite3_busy_timeout(fs->db, 5000);
    sqlite3_create_function(fs->db, "change_prefix", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sqlite_func_change_prefix, NULL, NULL);

    // [T-fakefs-db-init-no-die] Every prepare/step below now fails the mount
    // (return an error) instead of die()-ing the whole app on a SQLite error. The
    // caller (fakefs mount) already handles a negative return gracefully.
    if (db_exec_oneshot(fs, "pragma journal_mode=wal") != SQLITE_OK) goto init_fail;
    if (db_exec_oneshot(fs, "pragma foreign_keys=true") != SQLITE_OK) goto init_fail;

    // N18: Apple-friendly sqlite tuning. The fakefs db is read-mostly
    // during normal use (writes happen for chmod / chown / mknod / new
    // files). N17 signpost data showed 78K db_exec calls totaling
    // 122ms = 8% of npm --version user CPU. Three knobs help on macOS:
    //
    //  - PRAGMA mmap_size: lets sqlite read pages directly through
    //    mmap instead of read() syscalls. The OS's unified buffer
    //    cache then serves repeated reads at memcpy speed.
    //  - PRAGMA cache_size (negative => KB of in-process page cache):
    //    sqlite default is 2 MB; bump to 64 MB so the working set fits.
    //  - PRAGMA synchronous=NORMAL: WAL with NORMAL is durable across
    //    process crashes (like FULL) but skips an fsync per commit,
    //    cheap when fakefs writes are infrequent.
    //  - PRAGMA temp_store=MEMORY: keeps sort/temp tables off disk.
    static const char *tuning[] = {
        "pragma mmap_size=268435456",   // 256 MB
        "pragma cache_size=-65536",     // 64 MB in-process page cache
        "pragma synchronous=NORMAL",
        "pragma temp_store=MEMORY",
    };
    for (size_t ti = 0; ti < sizeof(tuning)/sizeof(tuning[0]); ti++) {
        // Tuning pragmas are best-effort: a failure here only loses a perf knob,
        // not correctness, so log and continue rather than fail the mount.
        if (db_exec_oneshot(fs, tuning[ti]) != SQLITE_OK)
            printk("fakefs db init: tuning pragma failed (continuing): %s\n", tuning[ti]);
    }

#if DEBUG_sql
    sqlite3_trace_v2(mount->db, SQLITE_TRACE_STMT, trace_callback, NULL);
#endif

    err = fakefs_migrate(fs, root_fd);
    if (err < 0)
        goto fail;

    // after the filesystem is compressed, transmitted, and uncompressed, the
    // inode numbers will be different. to detect this, the inode of the
    // database file is stored inside the database and compared with the actual
    // database file inode, and if they're different we rebuild the database.
    struct stat statbuf;
    if (stat(db_path, &statbuf) < 0) {
        err = errno_map();
        goto fail;
    }
    ino_t db_inode = statbuf.st_ino;
    sqlite3_stmt *statement = NULL;
    if (db_prepare_checked(fs, "select db_inode from meta", &statement) != SQLITE_OK) goto init_fail;
    bool same_inode = db_step_checked(fs, statement, "select db_inode from meta") != SQLITE_ROW ||
        (uint64_t) sqlite3_column_int64(statement, 0) == db_inode;
    sqlite3_finalize(statement);
    if (!same_inode) {
        err = fakefs_rebuild(fs, root_fd);
        if (err < 0)
            goto fail;
    }

    // save current inode, when it is another: without space a mount that
    // changes nothing must still work
    statement = NULL;
    if (!same_inode && db_prepare_checked(fs, "update meta set db_inode = ?", &statement) != SQLITE_OK) goto init_fail;
    if (statement != NULL) {
        sqlite3_bind_int64(statement, 1, (int64_t) db_inode);
        int meta_rc = db_step_checked(fs, statement, "update meta set db_inode = ?");
        if (meta_rc != SQLITE_DONE && meta_rc != SQLITE_ROW && meta_rc != SQLITE_OK) {
            sqlite3_finalize(statement);
            goto init_fail;
        }
    }
    sqlite3_finalize(statement);

    // delete orphaned stats
    if (db_exec_oneshot(fs, "delete from stats where not exists (select 1 from paths where inode = stats.inode)") != SQLITE_OK)
        goto init_fail;

    fs->lock = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST);
    // [T-fakefs-db-init-no-die] Each cached statement must prepare successfully;
    // a NULL would crash later at runtime. On any failure, fail the mount.
#define PREPARE_OR_FAIL(field, sql) \
    if (db_prepare_checked(fs, (sql), &fs->stmt.field) != SQLITE_OK) goto init_fail
    PREPARE_OR_FAIL(begin_deferred, "begin deferred");
    PREPARE_OR_FAIL(begin_immediate, "begin immediate");
    PREPARE_OR_FAIL(commit, "commit");
    PREPARE_OR_FAIL(rollback, "rollback");
    PREPARE_OR_FAIL(path_get_inode, "select inode from paths where path = ?");
    PREPARE_OR_FAIL(path_read_stat, "select inode, stat from stats natural join paths where path = ?");
    PREPARE_OR_FAIL(path_create_stat, "insert into stats (inode, stat) values (max(?, ifnull((select max(inode) from stats), 0)) + 1, ?)");
    PREPARE_OR_FAIL(path_create_path, "insert or replace into paths values (?, last_insert_rowid())");
    PREPARE_OR_FAIL(inode_read_stat, "select stat from stats where inode = ?");
    PREPARE_OR_FAIL(inode_write_stat, "update stats set stat = ? where inode = ?");
    PREPARE_OR_FAIL(path_link, "insert or replace into paths (path, inode) values (?, ?)");
    PREPARE_OR_FAIL(path_unlink, "delete from paths where path = ?");
    PREPARE_OR_FAIL(path_rename, "update or replace paths set path = change_prefix(path, ?, ?) "
            "where (path >= ? and path < ?) or path = ?");
    PREPARE_OR_FAIL(path_from_inode, "select path from paths where inode = ?");
    PREPARE_OR_FAIL(try_cleanup_inode, "delete from stats where inode = ? and not exists (select 1 from paths where inode = stats.inode)");
    PREPARE_OR_FAIL(data_version, "pragma data_version");
    bool has_xattrs;
    if (db_prepare_checked(fs, FAKEFS_HAS_XATTRS_SQL, &statement) != SQLITE_OK) goto init_fail;
    has_xattrs = db_step_checked(fs, statement, FAKEFS_HAS_XATTRS_SQL) == SQLITE_ROW;
    sqlite3_finalize(statement);
    if (!has_xattrs)
        goto prepared;
    PREPARE_OR_FAIL(xattr_get, "select value from xattrs where inode = ? and name = ?");
    PREPARE_OR_FAIL(xattr_length, "select length(value) from xattrs where inode = ? and name = ?");
    PREPARE_OR_FAIL(xattr_list, "select name from xattrs where inode = ?");
    PREPARE_OR_FAIL(xattr_total, "select sum(length(name) + 1), sum(length(value)) from xattrs where inode = ?");
    PREPARE_OR_FAIL(xattr_set, "insert or replace into xattrs (inode, name, value) values (?, ?, ?)");
    PREPARE_OR_FAIL(xattr_remove, "delete from xattrs where inode = ? and name = ?");
#undef PREPARE_OR_FAIL
prepared:
    // Without memory for the cache the mount works as it did without one.
    if (fake_db_cache_enabled())
        fs->cache = cache_new();
    wal_room_init(fs, db_path);
    return 0;

init_fail:
    // [T-fakefs-db-init-no-die] A SQLite error during init no longer aborts the
    // whole app. Close the half-open db and return an error so the fakefs mount
    // fails gracefully (the caller handles a negative return).
    err = fake_db_error(fs, "mount");
fail:
    printk("fakefs db init: FAILED for %s — mount aborted (app kept alive)\n", db_path);
    fake_db_deinit(fs);
    fs->db = NULL;
    return err;
}

int fake_db_deinit(struct fakefs_db *fs) {
    if (fs->db) {
        sqlite3_finalize(fs->stmt.begin_deferred);
        sqlite3_finalize(fs->stmt.begin_immediate);
        sqlite3_finalize(fs->stmt.commit);
        sqlite3_finalize(fs->stmt.rollback);
        sqlite3_finalize(fs->stmt.path_get_inode);
        sqlite3_finalize(fs->stmt.path_read_stat);
        sqlite3_finalize(fs->stmt.path_create_stat);
        sqlite3_finalize(fs->stmt.path_create_path);
        sqlite3_finalize(fs->stmt.inode_read_stat);
        sqlite3_finalize(fs->stmt.inode_write_stat);
        sqlite3_finalize(fs->stmt.path_link);
        sqlite3_finalize(fs->stmt.path_unlink);
        sqlite3_finalize(fs->stmt.path_rename);
        sqlite3_finalize(fs->stmt.path_from_inode);
        sqlite3_finalize(fs->stmt.try_cleanup_inode);
        sqlite3_finalize(fs->stmt.data_version);
        sqlite3_finalize(fs->stmt.xattr_get);
        sqlite3_finalize(fs->stmt.xattr_length);
        sqlite3_finalize(fs->stmt.xattr_list);
        sqlite3_finalize(fs->stmt.xattr_total);
        sqlite3_finalize(fs->stmt.xattr_set);
        sqlite3_finalize(fs->stmt.xattr_remove);
        cache_free(fs->cache);
        fs->cache = NULL;
        if (fs->wal_fd >= 0)
            close(fs->wal_fd);
        fs->wal_fd = -1;
        return sqlite3_close(fs->db);
    }
    return SQLITE_OK;
}
