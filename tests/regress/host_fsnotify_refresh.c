// Host-linked, with fstatat and qsort wrapped: guest events on a folder with
// a host watch. Reads, opens and closes without writing change nothing the
// host snapshot records, so they must not cost a host stat each (they did:
// every read in a watched Files folder allocated, locked and stat'ed). A
// change still updates the snapshot. A file the guest creates goes into its
// sorted place in the snapshot, without sorting it again per name.
#include <assert.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"

#define ROUNDS 50

int __real_fstatat(int dirfd, const char *path, struct stat *st, int flags);
int __real_fstatat64(int dirfd, const char *path, struct stat *st, int flags);
void __real_qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));

static atomic_int stats, sorts;

int __wrap_fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    atomic_fetch_add(&stats, 1);
    return __real_fstatat(dirfd, path, st, flags);
}
int __wrap_fstatat64(int dirfd, const char *path, struct stat *st, int flags) {
    atomic_fetch_add(&stats, 1);
    return __real_fstatat64(dirfd, path, st, flags);
}
void __wrap_qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    atomic_fetch_add(&sorts, 1);
    __real_qsort(base, n, size, cmp);
}

static void *fake_watch(int fd, bool is_dir, struct fsnotify_host_target *t) {
    (void) fd;
    (void) is_dir;
    fsnotify_host_target_retain(t);
    return t;
}
static void fake_unwatch(void *handle) {
    fsnotify_host_target_release(handle);
}
static const struct fsnotify_host_backend fake = {
    .name = "fake", .watch = fake_watch, .unwatch = fake_unwatch,
};

static struct mount mnt = {.refcount = 1000};

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-fsnotify-refresh-XXXXXX";
    assert(mkdtemp(root) != NULL);
    char file[sizeof(root) + 8];
    snprintf(file, sizeof(file), "%s/f", root);
    int fd = open(file, O_WRONLY | O_CREAT, 0644);
    assert(fd >= 0);
    close(fd);
    struct stat st;
    assert(stat(root, &st) == 0);
    ino_t dir = st.st_ino;
    assert(stat(file, &st) == 0);
    ino_t ino = st.st_ino;

    fsnotify_set_host_backend(&fake);
    struct fsnotify_group *g = fsnotify_group_new();
    assert(!IS_ERR(g));
    mount_retain(&mnt);
    assert(fsnotify_group_add_watch(g, &mnt, dir, true, IN_ALL_EVENTS_, root) > 0);

    int before = atomic_load(&stats);
    for (int i = 0; i < ROUNDS; i++) {
        fsnotify_deliver(&mnt, true, dir, "f", true, ino, IN_OPEN_, 0);
        fsnotify_deliver(&mnt, true, dir, "f", true, ino, IN_ACCESS_, 0);
        fsnotify_deliver(&mnt, true, dir, "f", true, ino, IN_CLOSE_NOWRITE_, 0);
    }
    int reads = atomic_load(&stats) - before;
    char what[160];
    snprintf(what, sizeof(what), "%d opens, reads and closes in the watched folder: %d host stat(s)", ROUNDS, reads);
    check(reads == 0, what);

    before = atomic_load(&stats);
    fsnotify_deliver(&mnt, true, dir, "f", true, ino, IN_MODIFY_, 0);
    int writes = atomic_load(&stats) - before;
    snprintf(what, sizeof(what), "a write still updates the host snapshot (%d host stat(s))", writes);
    check(writes > 0, what);

    // Names created in an order that is not sorted.
    int sorts_before = atomic_load(&sorts);
    for (int i = 0; i < ROUNDS; i++) {
        char name[16], path[sizeof(root) + 16];
        snprintf(name, sizeof(name), "n%02d", (i * 7) % ROUNDS);
        snprintf(path, sizeof(path), "%s/%s", root, name);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        assert(fd >= 0);
        close(fd);
        fsnotify_deliver(&mnt, true, dir, name, false, 0, IN_CREATE_, 0);
    }
    int created_sorts = atomic_load(&sorts) - sorts_before;
    snprintf(what, sizeof(what), "%d created files: %d sort(s) of the snapshot", ROUNDS, created_sorts);
    check(created_sorts == 0, what);

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("fsnotify-refresh: %d failure(s)\n", failures);
        return 1;
    }
    puts("fsnotify-refresh-ok");
    return 0;
}
