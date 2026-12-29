// Host-linked, with fd_close wrapped: when munmap removes the last mapping
// of a file whose descriptor is already closed, the file's last close runs
// after mem->lock is released. That close generates IN_CLOSE (path lookups,
// stats, the fsnotify locks) and runs the file system's close; under the
// address-space write lock every other thread of the process waited for it.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/memory.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/real.h"

int __real_fd_close(struct fd *fd);

static int closes, closes_under_lock;

int __wrap_fd_close(struct fd *fd) {
    if (current != NULL && current->mem != NULL) {
        closes++;
        if (atomic_load(&current->mem->lock.val) != 0)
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

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-unmap-close-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    addr_t mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    assert(!user_write(mem, "/mapped", 8));

    for (int shared = 0; shared < 2; shared++) {
        fd_t f = sys_openat(AT_FDCWD_, mem, O_RDWR_ | O_CREAT_, 0644);
        assert(f >= 0);
        assert(sys_ftruncate64(f, 1 << 14) == 0);
        // PROT_READ, MAP_SHARED or MAP_PRIVATE
        addr_t map = sys_mmap64(0, 1 << 14, 1, shared ? 0x01 : 0x02, f, 0);
        assert(map < (addr_t) -4096);
        sys_close(f); // the mapping holds the last reference now
        int before = closes, before_locked = closes_under_lock;
        check(sys_munmap(map, 1 << 14) == 0, shared ? "munmap of a shared file mapping" : "munmap of a private file mapping");
        char what[160];
        snprintf(what, sizeof(what), "the file was closed (%d close(s)), not under mem->lock (%d)",
            closes - before, closes_under_lock - before_locked);
        check(closes > before && closes_under_lock == before_locked, what);
    }

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("unmap-close: %d failure(s)\n", failures);
        return 1;
    }
    puts("unmap-close-ok");
    return 0;
}
