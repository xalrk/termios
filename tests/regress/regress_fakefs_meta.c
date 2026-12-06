// Guest fixture for the fakefs metadata cache (fs/fake-db.c).
//
//   regress_fakefs_meta diff DIR SEED STEPS
//     Runs a random sequence of creat, mkdir, rmdir, unlink, rename (files
//     and directories), link, symlink, mkfifo, chmod, chown and lchown in
//     DIR, and after each one stats, lstats, reads links, lists directories
//     and checks access and opens as an unprivileged user on random paths.
//     Every result goes to stdout without DIR or inode numbers (inodes are
//     numbered in the order they are first seen), so two runs with the same
//     seed, one with ISH_FAKEFS_CACHE=0 and one without, must print the same
//     transcript (tests/regress/run_fakefs_meta.sh compares them).
//
//   regress_fakefs_meta race DIR ROUNDS
//     One thread changes the mode of a file through one name, another stats
//     it through a hard link and checks access through a third name; the
//     reader must never see a mode older than the last chmod that returned.
//     Prints "fakefs-meta-race: 0 failure(s)".
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t) (rng % n);
}

static const char *base;

// Relative names from a small alphabet: a, a/b, a/b/c with components a..d,
// shallow ones more often so that most operations find their parents.
static void random_name(char *out) {
    uint32_t r = rnd(10);
    int depth = r < 5 ? 1 : r < 8 ? 2 : 3;
    out[0] = '\0';
    for (int i = 0; i < depth; i++) {
        size_t len = strlen(out);
        if (i > 0)
            out[len++] = '/';
        out[len++] = (char) ('a' + rnd(4));
        out[len] = '\0';
    }
}

static void full(char *out, size_t size, const char *name) {
    snprintf(out, size, "%s/%s", base, name);
}

// Inode numbers differ between runs; the order of first sight does not.
static ino_t seen[4096];
static int nseen;
static int inode_id(ino_t ino) {
    for (int i = 0; i < nseen; i++)
        if (seen[i] == ino)
            return i;
    if (nseen < 4096)
        seen[nseen++] = ino;
    return nseen - 1;
}

static const char *err_name(int ret) {
    static char buf[32];
    if (ret >= 0)
        return "0";
    snprintf(buf, sizeof(buf), "-%d", errno);
    return buf;
}

static void print_stat(const char *what, const char *name, int ret, const struct stat *st) {
    if (ret < 0) {
        printf("  %s %s = %s\n", what, name, err_name(ret));
        return;
    }
    printf("  %s %s = type %o mode %04o uid %u gid %u nlink %lu ino #%d rdev %lu%s\n", what, name,
            (unsigned) (st->st_mode & S_IFMT) >> 12, (unsigned) (st->st_mode & 07777), (unsigned) st->st_uid,
            (unsigned) st->st_gid, (unsigned long) st->st_nlink, inode_id(st->st_ino),
            (unsigned long) st->st_rdev, S_ISREG(st->st_mode) && st->st_size != 0 ? " nonempty" : "");
}

static int as_user(void) {
    return setresgid(1000, 1000, 0) == 0 && setresuid(1000, 1000, 0) == 0 ? 0 : -1;
}
static void as_root(void) {
    if (setresuid(0, 0, 0) != 0 || setresgid(0, 0, 0) != 0) {
        printf("cannot return to root: %d\n", errno);
        exit(2);
    }
}

static void probe(const char *name) {
    char path[512];
    full(path, sizeof(path), name);
    struct stat st;
    int ret = stat(path, &st);
    print_stat("stat", name, ret, &st);
    ret = lstat(path, &st);
    print_stat("lstat", name, ret, &st);
    if (ret == 0 && S_ISLNK(st.st_mode)) {
        char target[256];
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n >= 0)
            target[n] = '\0';
        size_t base_len = strlen(base);
        const char *shown = n < 0 ? err_name(-1) :
                strncmp(target, base, base_len) == 0 && target[base_len] == '/' ? target + base_len : target;
        printf("  readlink %s = %s%s\n", name, shown == target + base_len ? "BASE" : "", shown);
    }
    if (ret == 0 && S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        char names[64][64];
        int count = 0;
        if (dir != NULL) {
            struct dirent *e;
            while ((e = readdir(dir)) != NULL && count < 64) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                    continue;
                snprintf(names[count++], sizeof(names[0]), "%.40s:%u", e->d_name, (unsigned) e->d_type);
            }
            closedir(dir);
        }
        qsort(names, count, sizeof(names[0]), (int (*)(const void *, const void *)) strcmp);
        printf("  readdir %s =", name);
        for (int i = 0; i < count; i++)
            printf(" %s", names[i]);
        printf("%s\n", dir == NULL ? " (cannot open)" : "");
    }
    // Permission checks as an unprivileged user: path search and the mode
    // and owner of the file itself.
    if (as_user() == 0) {
        int r = access(path, R_OK), w = access(path, W_OK), x = access(path, X_OK);
        printf("  access %s = %s", name, err_name(r));
        printf(" %s", err_name(w));
        printf(" %s", err_name(x));
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
        printf(" open %s\n", err_name(fd));
        if (fd >= 0)
            close(fd);
        as_root();
    }
}

static int run_diff(long steps) {
    char a[64], b[64], pa[512], pb[512];
    for (long step = 0; step < steps; step++) {
        random_name(a);
        random_name(b);
        full(pa, sizeof(pa), a);
        full(pb, sizeof(pb), b);
        mode_t mode = rnd(07777);
        int ret;
        switch (rnd(14)) {
            case 0:
                ret = open(pa, O_CREAT | O_EXCL | O_WRONLY, mode);
                printf("%ld creat %s %04o = %s\n", step, a, (unsigned) mode, err_name(ret));
                if (ret >= 0) {
                    if (rnd(2) && write(ret, "x", 1) != 1)
                        printf("  write failed\n");
                    close(ret);
                }
                break;
            case 1:
                ret = mkdir(pa, mode | 0700);
                printf("%ld mkdir %s = %s\n", step, a, err_name(ret));
                break;
            case 2:
            case 3:
                ret = rmdir(pa);
                printf("%ld rmdir %s = %s\n", step, a, err_name(ret));
                break;
            case 4:
            case 5:
                ret = unlink(pa);
                printf("%ld unlink %s = %s\n", step, a, err_name(ret));
                break;
            case 6:
            case 7:
                ret = rename(pa, pb);
                printf("%ld rename %s %s = %s\n", step, a, b, err_name(ret));
                break;
            case 8:
                ret = link(pa, pb);
                printf("%ld link %s %s = %s\n", step, a, b, err_name(ret));
                break;
            case 9: {
                // Relative and absolute targets, some leading to directories.
                char target[600];
                if (rnd(2))
                    snprintf(target, sizeof(target), "%s", b);
                else
                    snprintf(target, sizeof(target), "%s", pb);
                ret = symlink(target, pa);
                printf("%ld symlink %s -> %s = %s\n", step, a, target[0] == '/' ? b : target, err_name(ret));
                break;
            }
            case 10:
            case 11:
                ret = chmod(pa, mode);
                printf("%ld chmod %s %04o = %s\n", step, a, (unsigned) mode, err_name(ret));
                break;
            case 12: {
                uid_t uid = rnd(2) ? 0 : 1000 + rnd(2);
                gid_t gid = rnd(2) ? 0 : 1000 + rnd(2);
                bool follow = rnd(2);
                ret = follow ? chown(pa, uid, gid) : lchown(pa, uid, gid);
                printf("%ld %s %s %u %u = %s\n", step, follow ? "chown" : "lchown", a, uid, gid, err_name(ret));
                break;
            }
            default: {
                // fakefs_mknod rewrites the metadata of an entry that is
                // already there (device nodes are re-created at start-up), so
                // a FIFO goes only where nothing is.
                struct stat there;
                if (lstat(pa, &there) == 0) {
                    printf("%ld mkfifo %s skipped: exists\n", step, a);
                    break;
                }
                ret = mkfifo(pa, mode & 0777);
                printf("%ld mkfifo %s = %s\n", step, a, err_name(ret));
                break;
            }
        }
        // The names just used, and two others.
        probe(a);
        probe(b);
        char c[64];
        random_name(c);
        probe(c);
    }
    printf("fakefs-meta-diff-done\n");
    return 0;
}

struct race {
    const char *name_a, *name_b, *name_c;
    long rounds;
    _Atomic long done;
    _Atomic long reader_at;
    _Atomic int stop;
    long reads, stale;
};

// Modes 0..07777 encode the round; the writer stays at most WINDOW rounds
// ahead of the value the reader last loaded, so the reader can tell a newer
// mode from an older one.
#define WINDOW 1000

static void *race_writer(void *arg) {
    struct race *r = arg;
    for (long i = 1; i <= r->rounds; i++) {
        while (i - atomic_load(&r->reader_at) > WINDOW && !atomic_load(&r->stop))
            sched_yield();
        if (chmod(r->name_a, (mode_t) (i & 07777)) != 0) {
            printf("chmod: %d\n", errno);
            break;
        }
        atomic_store(&r->done, i);
    }
    atomic_store(&r->stop, 1);
    return NULL;
}

static void *race_reader(void *arg) {
    struct race *r = arg;
    while (!atomic_load(&r->stop)) {
        long done = atomic_load(&r->done);
        atomic_store(&r->reader_at, done);
        struct stat st;
        const char *name = r->reads % 3 == 2 ? r->name_c : r->name_b;
        if (stat(name, &st) != 0) {
            printf("stat %s: %d\n", name, errno);
            r->stale++;
            break;
        }
        long seen = st.st_mode & 07777;
        long ahead = (seen - (done & 07777)) & 07777;
        if (ahead > WINDOW) {
            if (r->stale < 5)
                printf("stale: %s mode %04lo after chmod %04lo returned\n", name, seen, done & 07777);
            r->stale++;
        }
        r->reads++;
    }
    return NULL;
}

static int run_race(long rounds) {
    char a[512], b[512], cdir[512], c[512];
    snprintf(a, sizeof(a), "%s/race-a", base);
    snprintf(b, sizeof(b), "%s/race-b", base);
    snprintf(cdir, sizeof(cdir), "%s/race-dir", base);
    snprintf(c, sizeof(c), "%s/race-dir/race-c", base);
    int fd = open(a, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0 || mkdir(cdir, 0755) != 0 || link(a, b) != 0 || link(a, c) != 0) {
        printf("setup failed: %d\n", errno);
        return 1;
    }
    close(fd);
    struct race r = {.name_a = a, .name_b = b, .name_c = c, .rounds = rounds};
    pthread_t tw, tr;
    pthread_create(&tr, NULL, race_reader, &r);
    pthread_create(&tw, NULL, race_writer, &r);
    pthread_join(tw, NULL);
    pthread_join(tr, NULL);
    printf("race: %ld changes, %ld reads, %ld stale\n", (long) atomic_load(&r.done), r.reads, r.stale);
    int failures = r.stale != 0 || atomic_load(&r.done) != rounds;
    printf("fakefs-meta-race: %d failure(s)\n", failures);
    return failures;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    if (argc == 5 && strcmp(argv[1], "diff") == 0) {
        base = argv[2];
        rng ^= strtoull(argv[3], NULL, 0) * 0x9e3779b97f4a7c15ull;
        if (rng == 0)
            rng = 1;
        if (mkdir(base, 0755) != 0) {
            printf("mkdir %s: %d\n", base, errno);
            return 1;
        }
        return run_diff(atol(argv[4]));
    }
    if (argc == 4 && strcmp(argv[1], "race") == 0) {
        base = argv[2];
        if (mkdir(base, 0755) != 0) {
            printf("mkdir %s: %d\n", base, errno);
            return 1;
        }
        return run_race(atol(argv[3]));
    }
    fprintf(stderr, "usage: %s diff DIR SEED STEPS | race DIR ROUNDS\n", argv[0]);
    return 2;
}
