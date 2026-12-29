// /proc/PID cmdline, auxv, maps, stat and statm read the process's memory
// (or walk its address space) with pids_lock free. Every fork, exit and kill
// takes pids_lock, and a read may wait for the process's memory lock: while
// it held pids_lock, readers under fork load starved one another and the
// forkers.
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/init.h"
#include "kernel/fs.h"
#include "kernel/calls.h"
#include "fs/proc.h"
#include "fs/fd.h"
#include "fs/real.h"

static struct mem *target;
static unsigned checked, held;

static void check_pids_lock(pthread_rwlock_t *lock) {
    if (target == NULL || lock != &target->lock.l)
        return;
    // No competing threads: EBUSY says this very read holds pids_lock.
    if (pthread_mutex_trylock(&pids_lock.m) == 0)
        pthread_mutex_unlock(&pids_lock.m);
    else
        held++;
    checked++;
}
int __real_pthread_rwlock_tryrdlock(pthread_rwlock_t *);
int __wrap_pthread_rwlock_tryrdlock(pthread_rwlock_t *lock) {
    check_pids_lock(lock);
    return __real_pthread_rwlock_tryrdlock(lock);
}
int __real_pthread_rwlock_rdlock(pthread_rwlock_t *);
int __wrap_pthread_rwlock_rdlock(pthread_rwlock_t *lock) {
    check_pids_lock(lock);
    return __real_pthread_rwlock_rdlock(lock);
}

static void read_file(const char *path) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    assert(!IS_ERR(fd));
    char text[8192];
    unsigned before = checked, before_held = held;
    target = current->mem;
    int n = fd->ops->pread(fd, text, sizeof(text) - 1, 0);
    target = NULL;
    assert(n >= 0);
    fd_close(fd);
    printf("%s: %u read lock(s) of the memory, %u with pids_lock held\n", path, checked - before, held - before_held);
}

int main(void) {
    assert(mount_root(&realfs, "/") == 0);
    assert(become_first_process() == 0);
    assert(do_mount(&procfs, "", "/proc", "", 0) == 0);
    assert(pt_map_nothing(current->mem, 0x10, 4, P_READ | P_WRITE) == 0);
    current->mm->argv_start = 0x10000;
    current->mm->argv_end = 0x10010;
    current->mm->auxv_start = 0x11000;
    current->mm->auxv_end = 0x11010;
    read_file("/proc/1/cmdline");
    read_file("/proc/1/auxv");
    read_file("/proc/1/maps");
    read_file("/proc/1/stat");
    read_file("/proc/1/statm");
    assert(checked >= 5);
    if (held != 0) {
        printf("proc-mem-locks: %u of %u read(s) of a process's memory held pids_lock\n", held, checked);
        return 1;
    }
    puts("proc-mem-locks-ok: cmdline, auxv, maps, stat and statm read memory with pids_lock free");
    return 0;
}
