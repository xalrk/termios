// Host-linked: kill() of a process group that does not exist must leave
// pids_lock exactly as it found it. kill_group unlocked it on ESRCH and
// do_kill unlocked it again, releasing a lock another thread may hold.
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/signal.h"
#include "fs/real.h"
#include "kernel/task.h"

static atomic_int depth;
static atomic_bool underflow;
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __real_pthread_mutex_unlock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
    int r = __real_pthread_mutex_lock(mutex);
    if (mutex == &pids_lock.m)
        atomic_fetch_add(&depth, 1);
    return r;
}
int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex) {
    if (mutex == &pids_lock.m && atomic_fetch_sub(&depth, 1) <= 0)
        atomic_store(&underflow, true);
    return __real_pthread_mutex_unlock(mutex);
}

int main(void) {
    alarm(10);
    assert(!mount_root(&realfs, "/") && !become_first_process());
    atomic_store(&depth, 0);
    atomic_store(&underflow, false);
    assert((int_t) sys_kill(-99999, 0) == _ESRCH);
    assert((int_t) sys_kill(-99999, SIGUSR1_) == _ESRCH);
    assert((int_t) sys_kill(99999, SIGUSR1_) == _ESRCH);
    if (atomic_load(&underflow) || atomic_load(&depth) != 0) {
        printf("pids_lock unlocked more often than locked (depth %d)\n", atomic_load(&depth));
        return 1;
    }
    puts("kill-group-unlock-ok");
    return 0;
}
