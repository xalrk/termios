// Host-linked, with fd_close wrapped: chdir, fchdir and chroot release the
// old working or root directory after fs->lock, not under it. The release
// can be the directory's last close, which runs file-system code that takes
// other locks; under fs->lock that ordering could deadlock with a path that
// takes those locks first and then fs->lock.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/real.h"

int __real_fd_close(struct fd *fd);

static int closes, closes_under_lock;

// Whether this thread holds fs->lock: a default mutex refuses trylock to
// its owner (and to everyone else, but nothing else runs here).
int __wrap_fd_close(struct fd *fd) {
    if (current != NULL && current->fs != NULL) {
        closes++;
        if (pthread_mutex_trylock(&current->fs->lock.m) == 0)
            pthread_mutex_unlock(&current->fs->lock.m);
        else
            closes_under_lock++;
    }
    return __real_fd_close(fd);
}

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static addr_t mem;
static addr_t put_string(addr_t at, const char *s) {
    assert(!user_write(at, s, strlen(s) + 1));
    return at;
}

static void after(const char *call, int before) {
    char what[120];
    snprintf(what, sizeof(what), "%s: the old directory was released (%d close(s)), none under fs->lock (%d)",
        call, closes - before, closes_under_lock);
    check(closes > before && closes_under_lock == 0, what);
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-chdir-release-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    addr_t s_a = put_string(mem, "/a"), s_b = put_string(mem + 64, "/b"), s_dot = put_string(mem + 128, ".");
    assert(sys_mkdirat(AT_FDCWD_, s_a, 0755) == 0);
    assert(sys_mkdirat(AT_FDCWD_, s_b, 0755) == 0);
    fd_t b = sys_openat(AT_FDCWD_, s_b, O_RDONLY_ | O_DIRECTORY_, 0);
    assert(b >= 0);

    int before = closes;
    check(sys_chdir(s_a) == 0, "chdir");
    after("chdir", before);
    before = closes;
    check(sys_fchdir(b) == 0, "fchdir");
    after("fchdir", before);
    before = closes;
    check(sys_chroot(s_dot) == 0, "chroot");
    after("chroot", before);
    sys_close(b);

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("chdir-release: %d failure(s)\n", failures);
        return 1;
    }
    puts("chdir-release-ok");
    return 0;
}
