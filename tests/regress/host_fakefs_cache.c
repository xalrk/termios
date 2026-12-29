// Host-linked: the fakefs metadata cache (fs/fake-db.c) answers exactly what
// the database answers.
//   1. differential: one random sequence of creates, links, unlinks, renames
//      of files and directories, stat writes and orphan cleanups, some in
//      sections that roll back, runs on two databases, one connection with
//      the cache and one without; every read must match.
//   2. connections: three connections share one database (two with the
//      cache, one without as the oracle); changes made through either cached
//      connection must be seen by the other at its next section.
//   3. threads: a writer sets the mode of one inode to 1, 2, 3, ... through
//      one hard link while a reader reads it through the other; the reader
//      must never see a value older than the last change whose section had
//      ended. Run on one connection, across two, and with the writer in
//      another process.
//   4. snapshot: once a section of one connection misses the cache, it reads
//      what another connection committed after the section began, also
//      where its cache held an older answer.
// With "bench" as the first argument it also times cached and uncached reads.
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sqlite3.h>
#include "fs/fake-db.h"

static int failures;
#define FAIL(...) do { failures++; if (failures < 20) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t) (rng_state % n);
}

// A fresh fakefs directory (data/ and meta.db with the fakefsify schema).
static void make_fs(const char *dir) {
    char path[512];
    mkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/data", dir);
    mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/meta.db", dir);
    unlink(path);
    sqlite3 *db;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
        printf("cannot create %s\n", path);
        exit(1);
    }
    const char *schema =
        "pragma journal_mode=wal;"
        "create table meta (id integer unique default 0, db_inode integer);"
        "insert into meta (db_inode) values (0);"
        "create table stats (inode integer primary key, stat blob);"
        "create table paths (path blob primary key, inode integer references stats(inode));"
        "create index inode_to_path on paths (inode, path);"
        "pragma user_version=3;";
    if (sqlite3_exec(db, schema, NULL, NULL, NULL) != SQLITE_OK) {
        printf("schema: %s\n", sqlite3_errmsg(db));
        exit(1);
    }
    sqlite3_close(db);
}

struct conn {
    struct fakefs_db db;
    struct fakefs_cache *saved; // the cache of a connection run without it
    int root_fd;
};

static void conn_open(struct conn *c, const char *dir, bool cached) {
    char path[512];
    snprintf(path, sizeof(path), "%s/data", dir);
    c->root_fd = open(path, O_RDONLY | O_DIRECTORY);
    snprintf(path, sizeof(path), "%s/meta.db", dir);
    memset(&c->db, 0, sizeof(c->db));
    if (fake_db_init(&c->db, path, c->root_fd) != 0) {
        printf("fake_db_init failed for %s\n", path);
        exit(1);
    }
    c->saved = NULL;
    if (!cached) {
        c->saved = c->db.cache;
        c->db.cache = NULL;
    }
    if (cached && c->db.cache == NULL) {
        printf("the cache is off (ISH_FAKEFS_CACHE?)\n");
        exit(1);
    }
}

static void conn_close(struct conn *c) {
    if (c->saved != NULL)
        c->db.cache = c->saved;
    fake_db_deinit(&c->db);
    close(c->root_fd);
}

// Paths from a small alphabet, so that operations keep meeting each other:
// "", /a, /a/b, /a/b/c with components a..d.
static void random_path(char *out) {
    int depth = 1 + rnd(3);
    out[0] = '\0';
    for (int i = 0; i < depth; i++) {
        size_t len = strlen(out);
        out[len] = '/';
        out[len + 1] = (char) ('a' + rnd(4));
        out[len + 2] = '\0';
    }
}

static struct ish_stat random_stat(void) {
    static const uint32_t types[] = {S_IFREG, S_IFDIR, S_IFLNK, S_IFCHR};
    struct ish_stat s = {
        .mode = types[rnd(4)] | rnd(07777),
        .uid = rnd(4) == 0 ? 0 : 1000 + rnd(3),
        .gid = rnd(5),
        .rdev = rnd(3),
    };
    return s;
}

// One read, written to out so that two connections can be compared.
static void random_read(struct fakefs_db *db, char *out, size_t size, uint32_t kind, const char *path, inode_t inode) {
    struct ish_stat s = {0};
    inode_t found = 0;
    switch (kind) {
        case 0:
            snprintf(out, size, "get_inode(%s)=%llu", path, (unsigned long long) path_get_inode(db, path));
            break;
        case 1: {
            bool ok = path_read_stat(db, path, &s, &found);
            snprintf(out, size, "read_stat(%s)=%d ino=%llu mode=%o uid=%u gid=%u rdev=%u", path, ok,
                    (unsigned long long) (ok ? found : 0), ok ? s.mode : 0, ok ? s.uid : 0, ok ? s.gid : 0,
                    ok ? s.rdev : 0);
            break;
        }
        default: {
            bool ok = inode_read_stat_if_exist(db, inode, &s);
            snprintf(out, size, "inode_stat(%llu)=%d mode=%o uid=%u gid=%u rdev=%u", (unsigned long long) inode, ok,
                    ok ? s.mode : 0, ok ? s.uid : 0, ok ? s.gid : 0, ok ? s.rdev : 0);
            break;
        }
    }
}

// One write with arguments drawn by the caller, applied to db.
struct op {
    int kind;
    bool set_uid;
    char a[32], b[32];
    inode_t inode;
    struct ish_stat stat;
};

static struct op random_op(void) {
    struct op op = {.kind = (int) rnd(7), .set_uid = rnd(2) != 0};
    random_path(op.a);
    random_path(op.b);
    op.inode = 1 + rnd(40);
    op.stat = random_stat();
    return op;
}

static void apply_op(struct fakefs_db *db, const struct op *op) {
    switch (op->kind) {
        case 0:
        case 1:
            path_create(db, op->a, (struct ish_stat *) &op->stat);
            break;
        case 2:
            if (path_get_inode(db, op->a) != 0 && strcmp(op->a, op->b) != 0)
                path_link(db, op->a, op->b);
            break;
        case 3:
            path_unlink(db, op->a);
            break;
        case 4:
            // A directory rename moves everything beneath it. Renaming a
            // path into itself is refused by the VFS above. Moving to a
            // shallower or equal depth keeps every path within three
            // components, so the tree stays small.
            if (strncmp(op->b, op->a, strlen(op->a)) != 0 && strlen(op->b) <= strlen(op->a))
                path_rename(db, op->a, op->b);
            break;
        case 5: {
            inode_t inode = path_get_inode(db, op->a);
            struct ish_stat s;
            if (inode != 0 && inode_read_stat_if_exist(db, inode, &s)) {
                // chmod, chown or mknod's overwrite
                s.mode = (s.mode & S_IFMT) | (op->stat.mode & 07777);
                if (op->set_uid)
                    s.uid = op->stat.uid;
                inode_write_stat(db, inode, &s);
            } else {
                inode_write_stat(db, op->inode, (struct ish_stat *) &op->stat);
            }
            break;
        }
        default:
            inode_try_cleanup(db, op->inode);
            break;
    }
}

static void read_both(struct fakefs_db *x, struct fakefs_db *y, const char *what, long step) {
    char path[32], rx[256], ry[256];
    random_path(path);
    uint32_t kind = rnd(3);
    inode_t inode = 1 + rnd(40);
    random_read(x, rx, sizeof(rx), kind, path, inode);
    random_read(y, ry, sizeof(ry), kind, path, inode);
    if (strcmp(rx, ry) != 0)
        FAIL("%s step %ld: cached %s, database %s", what, step, rx, ry);
}

static void test_differential(const char *base, long steps) {
    char dir_cached[512], dir_plain[512];
    snprintf(dir_cached, sizeof(dir_cached), "%s/diff-cached", base);
    snprintf(dir_plain, sizeof(dir_plain), "%s/diff-plain", base);
    make_fs(dir_cached);
    make_fs(dir_plain);
    struct conn cached, plain;
    conn_open(&cached, dir_cached, true);
    conn_open(&plain, dir_plain, false);
    for (long step = 0; step < steps; step++) {
        // A section of writes (and reads between them), then a commit or,
        // now and then, a rollback.
        db_begin_write(&cached.db);
        db_begin_write(&plain.db);
        int writes = 1 + rnd(3);
        for (int w = 0; w < writes; w++) {
            struct op op = random_op();
            apply_op(&cached.db, &op);
            apply_op(&plain.db, &op);
            if (rnd(2))
                read_both(&cached.db, &plain.db, "in-write", step);
        }
        if (rnd(7) == 0) {
            db_rollback(&cached.db);
            db_rollback(&plain.db);
        } else {
            db_commit(&cached.db);
            db_commit(&plain.db);
        }
        int reads = 1 + rnd(8);
        for (int r = 0; r < reads; r++) {
            db_begin_read(&cached.db);
            db_begin_read(&plain.db);
            read_both(&cached.db, &plain.db, "read", step);
            db_commit(&cached.db);
            db_commit(&plain.db);
        }
    }
    struct fakefs_cache_stats st;
    fake_db_cache_stats(&cached.db, &st);
    printf("differential: %ld steps, hits %llu misses %llu invalidations %llu flushes %llu\n", steps,
            (unsigned long long) st.hits, (unsigned long long) st.misses,
            (unsigned long long) st.invalidations, (unsigned long long) st.flushes);
    if (st.hits == 0)
        FAIL("differential: the cache was never hit");
    conn_close(&cached);
    conn_close(&plain);
}

static void test_connections(const char *base, long steps) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/shared", base);
    make_fs(dir);
    struct conn a, b, oracle;
    conn_open(&a, dir, true);
    conn_open(&b, dir, true);
    conn_open(&oracle, dir, false);
    struct conn *writers[2] = {&a, &b};
    for (long step = 0; step < steps; step++) {
        struct conn *w = writers[rnd(2)];
        struct op op = random_op();
        db_begin_write(&w->db);
        apply_op(&w->db, &op);
        if (rnd(8) == 0)
            db_rollback(&w->db);
        else
            db_commit(&w->db);
        int reads = 1 + rnd(4);
        for (int r = 0; r < reads; r++) {
            struct conn *reader = writers[rnd(2)];
            db_begin_read(&reader->db);
            db_begin_read(&oracle.db);
            read_both(&reader->db, &oracle.db, reader == &a ? "conn-a" : "conn-b", step);
            db_commit(&reader->db);
            db_commit(&oracle.db);
        }
    }
    struct fakefs_cache_stats sa, sb;
    fake_db_cache_stats(&a.db, &sa);
    fake_db_cache_stats(&b.db, &sb);
    printf("connections: %ld steps, hits %llu/%llu flushes %llu/%llu\n", steps,
            (unsigned long long) sa.hits, (unsigned long long) sb.hits,
            (unsigned long long) sa.flushes, (unsigned long long) sb.flushes);
    conn_close(&a);
    conn_close(&b);
    conn_close(&oracle);
}

// A section of connection a reads from the cache, connection b commits, and
// a's next read misses: from that miss on, the section reads b's commit
// everywhere, also where the cache held the older answer.
static void test_snapshot(const char *base) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/snapshot", base);
    make_fs(dir);
    struct conn a, b;
    conn_open(&a, dir, true);
    conn_open(&b, dir, true);
    struct ish_stat s = {.mode = S_IFREG | 01, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(&b.db);
    inode_t p = path_create(&b.db, "/p", &s);
    inode_t q = path_create(&b.db, "/q", &s);
    db_commit(&b.db);
    struct ish_stat out;
    for (int i = 0; i < 2; i++) { // a caches /p only
        db_begin_read(&a.db);
        path_read_stat(&a.db, "/p", &out, NULL);
        db_commit(&a.db);
    }

    db_begin_read(&a.db);
    s.mode = S_IFREG | 02;
    db_begin_write(&b.db);
    inode_write_stat(&b.db, p, &s);
    inode_write_stat(&b.db, q, &s);
    db_commit(&b.db);
    bool p_first = path_read_stat(&a.db, "/p", &out, NULL);
    unsigned p_mode_first = out.mode & 07777;
    bool q_ok = path_read_stat(&a.db, "/q", &out, NULL); // a miss
    unsigned q_mode = out.mode & 07777;
    bool p_again = path_read_stat(&a.db, "/p", &out, NULL);
    unsigned p_mode_again = out.mode & 07777;
    db_commit(&a.db);
    printf("snapshot: /p %o, then /q %o, then /p %o\n", p_first ? p_mode_first : 0, q_ok ? q_mode : 0,
            p_again ? p_mode_again : 0);
    if (!p_first || !q_ok || !p_again)
        FAIL("snapshot: a read failed");
    else if (q_mode != 02 || p_mode_again != q_mode)
        FAIL("snapshot: one section read /q at mode %o and then /p at mode %o", q_mode, p_mode_again);
    conn_close(&a);
    conn_close(&b);
}

struct race {
    struct fakefs_db *writer, *reader;
    inode_t inode;
    long rounds;
    _Atomic long done;    // last mode whose section has ended
    _Atomic bool stop;
    long reads, stale;
};

static void *race_writer(void *arg) {
    struct race *r = arg;
    for (long i = 1; i <= r->rounds; i++) {
        struct ish_stat s = {.mode = (uint32_t) i, .uid = 0, .gid = 0, .rdev = 0};
        db_begin_write(r->writer);
        inode_write_stat(r->writer, r->inode, &s);
        db_commit(r->writer);
        atomic_store(&r->done, i);
        // Let the reader in: the lock does not queue its waiters.
        sched_yield();
    }
    atomic_store(&r->stop, true);
    return NULL;
}

static void *race_reader(void *arg) {
    struct race *r = arg;
    const char *names[2] = {"/x", "/y"};
    while (!atomic_load(&r->stop)) {
        long done = atomic_load(&r->done);
        struct ish_stat s;
        inode_t inode;
        db_begin_read(r->reader);
        bool ok = path_read_stat(r->reader, names[r->reads & 1], &s, &inode);
        db_commit(r->reader);
        r->reads++;
        if (!ok || inode != r->inode || (long) s.mode < done) {
            r->stale++;
            if (r->stale < 5)
                printf("stale read: %s mode %u, last change %ld\n", names[r->reads & 1], ok ? s.mode : 0, done);
        }
    }
    return NULL;
}

static void test_threads(const char *base, bool two_connections, long rounds) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/race-%d", base, two_connections);
    make_fs(dir);
    struct conn a, b;
    conn_open(&a, dir, true);
    if (two_connections)
        conn_open(&b, dir, true);
    struct race r = {.writer = two_connections ? &b.db : &a.db, .reader = &a.db, .rounds = rounds};
    struct ish_stat s = {.mode = 0, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(&a.db);
    r.inode = path_create(&a.db, "/x", &s);
    path_link(&a.db, "/x", "/y");
    db_commit(&a.db);
    pthread_t tw, tr;
    pthread_create(&tr, NULL, race_reader, &r);
    pthread_create(&tw, NULL, race_writer, &r);
    pthread_join(tw, NULL);
    pthread_join(tr, NULL);
    printf("threads (%s): %ld changes, %ld reads, %ld stale\n", two_connections ? "two connections" : "one connection",
            rounds, r.reads, r.stale);
    if (r.stale != 0)
        FAIL("threads: %ld stale reads", r.stale);
    if (r.reads == 0)
        FAIL("threads: no reads");
    if (two_connections)
        conn_close(&b);
    conn_close(&a);
}

// The writer is another process with its own connection, as the app's file
// provider is.
static void test_processes(const char *base, long rounds) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/race-process", base);
    make_fs(dir);
    struct { struct race race; _Atomic bool go; } *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) {
        FAIL("processes: mmap");
        return;
    }
    struct race *r = &shared->race;
    r->rounds = rounds;
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        while (!atomic_load(&shared->go))
            usleep(1000);
        struct conn b;
        conn_open(&b, dir, true);
        r->writer = &b.db;
        race_writer(r);
        conn_close(&b);
        _exit(0);
    }
    struct conn a;
    conn_open(&a, dir, true);
    r->reader = &a.db;
    struct ish_stat s = {.mode = 0, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(&a.db);
    r->inode = path_create(&a.db, "/x", &s);
    path_link(&a.db, "/x", "/y");
    db_commit(&a.db);
    atomic_store(&shared->go, true);
    race_reader(r);
    int status = -1;
    waitpid(child, &status, 0);
    printf("processes: %ld changes, %ld reads, %ld stale\n", rounds, r->reads, r->stale);
    if (status != 0 || r->stale != 0 || r->reads == 0)
        FAIL("processes: %ld stale of %ld reads, writer ended with %d", r->stale, r->reads, status);
    conn_close(&a);
    munmap(shared, sizeof(*shared));
}

// Commits of two connections in turn, each then read through the other: a
// commit of the other just after this one's own is never taken for its own.
static void test_own_commits(const char *base, long steps) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/own", base);
    make_fs(dir);
    struct conn a, b;
    conn_open(&a, dir, true);
    conn_open(&b, dir, true);
    struct ish_stat s = {.mode = S_IFREG, .uid = 0, .gid = 0, .rdev = 0}, out = {0};
    db_begin_write(&a.db);
    inode_t x = path_create(&a.db, "/x", &s);
    db_commit(&a.db);
    for (long step = 1; step <= steps; step++) {
        db_begin_read(&a.db);
        inode_read_stat_if_exist(&a.db, x, &out);
        db_commit(&a.db);
        // A section of a that commits a change, one that changes nothing
        // though it wrote, or one that b commits in the middle of.
        struct ish_stat other = {.mode = S_IFREG | 07, .uid = 0, .gid = 0, .rdev = 0};
        uint32_t kind = rnd(3);
        if (kind == 2)
            db_begin_read(&a.db);
        else
            db_begin_write(&a.db);
        s.uid = (uint32_t) step;
        for (int i = 0; i < 2; i++) {
            if (i == (kind == 2)) {
                inode_write_stat(&a.db, kind == 0 ? x : 999, kind == 0 ? &out : &other);
                db_commit(&a.db);
            } else {
                db_begin_write(&b.db);
                inode_write_stat(&b.db, x, &s);
                db_commit(&b.db);
            }
        }
        db_begin_read(&a.db);
        bool ok = inode_read_stat_if_exist(&a.db, x, &out);
        db_commit(&a.db);
        if (!ok || out.uid != step)
            FAIL("own commits: step %ld reads %u", step, ok ? out.uid : 0);
    }
    conn_close(&a);
    conn_close(&b);
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void bench(const char *base) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/bench", base);
    make_fs(dir);
    struct conn cached, plain;
    conn_open(&cached, dir, true);
    conn_open(&plain, dir, false);
    char path[64];
    struct ish_stat s = {.mode = S_IFREG | 0644, .uid = 0, .gid = 0, .rdev = 0};
    db_begin_write(&plain.db);
    for (int i = 0; i < 2000; i++) {
        snprintf(path, sizeof(path), "/usr/lib/file-%d", i);
        path_create(&plain.db, path, &s);
    }
    db_commit(&plain.db);
    struct conn *conns[2] = {&plain, &cached};
    for (int c = 0; c < 2; c++) {
        long n = 200000;
        double start = now();
        for (long i = 0; i < n; i++) {
            snprintf(path, sizeof(path), "/usr/lib/file-%ld", i % 2000);
            db_begin_read(&conns[c]->db);
            struct ish_stat out;
            path_read_stat(&conns[c]->db, path, &out, NULL);
            db_commit(&conns[c]->db);
        }
        printf("bench: %s %.2f us per locked path_read_stat\n", c ? "cache" : "no cache", (now() - start) / n * 1e6);
    }
    long n = 200000;
    double start = now();
    for (long i = 0; i < n; i++) {
        sqlite3_mutex_enter(plain.db.lock);
        sqlite3_step(plain.db.stmt.data_version);
        sqlite3_reset(plain.db.stmt.data_version);
        sqlite3_mutex_leave(plain.db.lock);
    }
    printf("bench: %.2f us per data_version check\n", (now() - start) / n * 1e6);
    conn_close(&cached);
    conn_close(&plain);
}

int main(int argc, char **argv) {
    char base[] = "/tmp/fakefs-cache-XXXXXX";
    if (mkdtemp(base) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    long scale = getenv("FAKEFS_CACHE_STEPS") ? atol(getenv("FAKEFS_CACHE_STEPS")) : 20000;
    if (argc > 1 && strcmp(argv[1], "bench") == 0)
        bench(base);
    test_differential(base, scale);
    test_connections(base, scale / 2);
    test_snapshot(base);
    test_threads(base, false, scale);
    test_threads(base, true, scale / 4);
    test_processes(base, scale / 4);
    test_own_commits(base, scale / 8);
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (system(cmd) != 0)
        printf("could not remove %s\n", base);
    printf("fakefs-cache: %d failure(s)\n", failures);
    if (failures == 0)
        printf("fakefs-cache-ok\n");
    return failures != 0;
}
