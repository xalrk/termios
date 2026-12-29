#ifndef UTIL_SYNC_H
#define UTIL_SYNC_H

#include <stdatomic.h>
#include <pthread.h>
#include <stdbool.h>
#include <assert.h>
#include <setjmp.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include "misc.h"
#include "debug.h"
#include "util/prof_counters.h"

// locks, implemented using pthread

#define LOCK_DEBUG 0

typedef struct {
    pthread_mutex_t m;
    pthread_t owner;
#if LOCK_DEBUG
    struct lock_debug {
        const char *file; // doubles as locked
        int line;
        int pid;
        bool initialized;
    } debug;
#endif
} lock_t;

static inline void lock_init(lock_t *lock) {
    pthread_mutex_init(&lock->m, NULL);
#if LOCK_DEBUG
    lock->debug = (struct lock_debug) {
        .initialized = true,
    };
#endif
}

#if LOCK_DEBUG
#define LOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, 0, { .initialized = true }}
#else
#define LOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, 0}
#endif
static inline void __lock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
#ifdef ISH_PROFILE_COUNTERS
    if (pthread_mutex_trylock(&lock->m) != 0) {
        uint64_t start = prof_now_ns();
        pthread_mutex_lock(&lock->m);
        prof_lock_wait(file, line, 0, prof_now_ns() - start);
    }
#else
    pthread_mutex_lock(&lock->m);
#endif
    lock->owner = pthread_self();
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(!lock->debug.file && "Attempting to recursively lock");
    lock->debug.file = file;
    lock->debug.line = line;
    extern int current_pid(void);
    lock->debug.pid = current_pid();
#endif
}
#define lock(lock) __lock(lock, __FILE__, __LINE__)
static inline void unlock(lock_t *lock) {
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(lock->debug.file && "Attempting to unlock an unlocked lock");
    lock->debug = (struct lock_debug) { .initialized = true };
#endif
    lock->owner = zero_init(pthread_t);
    pthread_mutex_unlock(&lock->m);
}

static inline int trylock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
    int status = pthread_mutex_trylock(&lock->m);
#if LOCK_DEBUG
    if (!status) {
        lock->debug.file = file;
        lock->debug.line = line;
        extern int current_pid(void);
        lock->debug.pid = current_pid();
    }
#endif
    return status;
}
#define trylock(lock) trylock(lock, __FILE__, __LINE__)

// conditions, implemented using pthread conditions but hacked so you can also
// be woken by a signal

typedef struct {
    pthread_cond_t cond;
    // Counts notifies, so that wait_for sees one that came as a slice of
    // its wait timed out (pthread may then report the timeout and drop it).
    unsigned long notified;
} cond_t;
#define COND_INITIALIZER ((cond_t) {PTHREAD_COND_INITIALIZER})

// Must call before using the condition
void cond_init(cond_t *cond);
// Must call when finished with the condition (currently doesn't do much but might do something important eventually I guess)
void cond_destroy(cond_t *cond);
// Releases the lock, waits for the condition, and reacquires the lock.
// Returns _EINTR if waiting stopped because the thread received a signal,
// _ETIMEDOUT if waiting stopped because the timout expired, 0 otherwise.
// Will never return _ETIMEDOUT if timeout is NULL.
int must_check wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Same as wait_for, except it will never return _EINTR
int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Wake up all waiters.
void notify(cond_t *cond);
// Wake up one waiter.
void notify_once(cond_t *cond);

// The host's read-write lock under wrlock_t. Darwin's own cannot be used: once
// a signal has interrupted a thread that waits for one (SIGUSR1 does, for each
// signal of the guest), a lock made later at the same address may let a reader
// in beside a writer, or leave it asleep for good. The lock of a guest's
// memory is made anew at an old address by every other fork and execve. In
// this one a reader that finds a writer sleeps on a condition; a writer only
// ever tries (__write_wrlock).
#ifdef __APPLE__
typedef struct {
    atomic_int state; // readers inside, or -1 for a writer
    atomic_int waiting;
    pthread_mutex_t mutex;
    pthread_cond_t free;
} host_rwlock_t;
#define HOST_RWLOCK_INITIALIZER {0, 0, PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER}
static inline int host_rwlock_init(host_rwlock_t *lock, const pthread_rwlockattr_t *attr) {
    (void) attr;
    atomic_init(&lock->state, 0);
    atomic_init(&lock->waiting, 0);
    int err = pthread_mutex_init(&lock->mutex, NULL);
    return err != 0 ? err : pthread_cond_init(&lock->free, NULL);
}
static inline int host_rwlock_destroy(host_rwlock_t *lock) {
    if (atomic_load(&lock->state) != 0)
        return EBUSY;
    pthread_cond_destroy(&lock->free);
    return pthread_mutex_destroy(&lock->mutex);
}
static inline int host_rwlock_tryrdlock(host_rwlock_t *lock) {
    int state = atomic_load(&lock->state);
    while (state >= 0) {
        if (atomic_compare_exchange_weak(&lock->state, &state, state + 1))
            return 0;
    }
    return EBUSY;
}
static inline int host_rwlock_rdlock(host_rwlock_t *lock) {
    if (host_rwlock_tryrdlock(lock) == 0)
        return 0;
    pthread_mutex_lock(&lock->mutex);
    // Counted before the look at state: a writer that leaves sets state before
    // it looks here, so one of the two sees the other.
    atomic_fetch_add(&lock->waiting, 1);
    while (host_rwlock_tryrdlock(lock) != 0)
        pthread_cond_wait(&lock->free, &lock->mutex);
    atomic_fetch_sub(&lock->waiting, 1);
    pthread_mutex_unlock(&lock->mutex);
    return 0;
}
static inline int host_rwlock_trywrlock(host_rwlock_t *lock) {
    int state = 0;
    return atomic_compare_exchange_strong(&lock->state, &state, -1) ? 0 : EBUSY;
}
static inline int host_rwlock_unlock(host_rwlock_t *lock) {
    if (atomic_load(&lock->state) > 0) {
        atomic_fetch_sub(&lock->state, 1);
        return 0;
    }
    atomic_store(&lock->state, 0);
    if (atomic_load(&lock->waiting) != 0) {
        pthread_mutex_lock(&lock->mutex);
        pthread_cond_broadcast(&lock->free);
        pthread_mutex_unlock(&lock->mutex);
    }
    return 0;
}
#else
typedef pthread_rwlock_t host_rwlock_t;
#define HOST_RWLOCK_INITIALIZER PTHREAD_RWLOCK_INITIALIZER
#define host_rwlock_init pthread_rwlock_init
#define host_rwlock_destroy pthread_rwlock_destroy
#define host_rwlock_tryrdlock pthread_rwlock_tryrdlock
#define host_rwlock_rdlock pthread_rwlock_rdlock
#define host_rwlock_trywrlock pthread_rwlock_trywrlock
#define host_rwlock_unlock pthread_rwlock_unlock
#endif

// A read-write lock. Its writers try again and again instead of queueing
// (__write_wrlock), so that they do not hold back new readers.
typedef struct {
    host_rwlock_t l;
    // 0: unlocked
    // -1: write-locked
    // >0: read-locked with this many readers
    atomic_int val;
    // writers waiting in __write_wrlock; see read_wrlock_behind_writer
    atomic_int writers;
    // how many times a waiting writer has got the lock
    atomic_uint turns;
    // held by the one waiting writer that tries for the lock, and until it
    // unlocks it (then queued is set): the others wait for this
    pthread_mutex_t queue;
    bool queued;
    const char *file;
    int line;
    int pid;
} wrlock_t;
static inline void wrlock_init(wrlock_t *lock) {
    pthread_rwlockattr_t *pattr = NULL;
#if defined(__GLIBC__)
    pthread_rwlockattr_t attr;
    pattr = &attr;
    pthread_rwlockattr_init(pattr);
    pthread_rwlockattr_setkind_np(pattr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
#endif
    if (host_rwlock_init(&lock->l, pattr)) __builtin_trap();
    lock->val = lock->line = lock->pid = 0;
    lock->writers = 0;
    lock->turns = 0;
    lock->queued = false;
    if (pthread_mutex_init(&lock->queue, NULL)) __builtin_trap();
    lock->file = NULL;
}

extern int current_pid(void);
static inline void wrlock_destroy(wrlock_t *lock) {
    if (host_rwlock_destroy(&lock->l) != 0) __builtin_trap();
    pthread_mutex_destroy(&lock->queue);
}
static inline void read_wrlock(wrlock_t *lock) {
#ifdef ISH_PROFILE_COUNTERS
    if (host_rwlock_tryrdlock(&lock->l) != 0) {
        uint64_t start = prof_now_ns();
        if (host_rwlock_rdlock(&lock->l) != 0) __builtin_trap();
        prof_add(PROF_RDLOCK_CONTENDED, 1);
        prof_add(PROF_RDLOCK_WAIT_NS, prof_now_ns() - start);
    }
#else
    if (host_rwlock_rdlock(&lock->l) != 0) __builtin_trap();
#endif
    assert(lock->val >= 0);
    lock->val++;
}
static inline bool read_wrtrylock(wrlock_t *lock) {
    int err = host_rwlock_tryrdlock(&lock->l);
    if (err == EBUSY || err == EAGAIN) return false;
    if (err != 0) __builtin_trap();
    assert(lock->val >= 0);
    lock->val++;
    return true;
}
// Take the read lock again between guest quanta, first giving the writers that
// are waiting for the lock the chance to get it: wait until as many have had
// it as were waiting (with many threads that map memory there is always
// another one, and this thread would lose its whole millisecond at every
// quantum), but at most about a millisecond, so a writer that cannot win (one
// waiting for this very thread to reach a GC safepoint, say) never holds this
// thread up for long; a writer-preferring lock that blocked here deadlocked Bun and other
// JIT-heavy runtimes. The bound is on elapsed time, not on the number of
// pauses: a host that coalesces timers stretches each 20 us pause to a
// millisecond or more, and fifty of them held every quantum up for tens of
// milliseconds.
#define WRLOCK_READER_PAUSE_NS 1000000
static inline void read_wrlock_behind_writer(wrlock_t *lock) {
    int writers = atomic_load_explicit(&lock->writers, memory_order_relaxed);
    if (writers > 0) {
        unsigned first_turn = atomic_load_explicit(&lock->turns, memory_order_relaxed);
        const struct timespec pause = {0, 20000};
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        long long waited;
        do {
            nanosleep(&pause, NULL);
            clock_gettime(CLOCK_MONOTONIC, &now);
            waited = (long long) (now.tv_sec - start.tv_sec) * 1000000000 + (now.tv_nsec - start.tv_nsec);
        } while (waited < WRLOCK_READER_PAUSE_NS && atomic_load_explicit(&lock->writers, memory_order_relaxed) &&
                atomic_load_explicit(&lock->turns, memory_order_relaxed) - first_turn < (unsigned) writers);
#ifdef ISH_PROFILE_COUNTERS
        prof_add(PROF_RDLOCK_DEFERS, 1);
        prof_add(PROF_RDLOCK_DEFER_NS, (uint64_t) waited);
#endif
    }
    read_wrlock(lock);
}
static inline void read_wrunlock(wrlock_t *lock) {
    assert(lock->val > 0);
    lock->val--;
    if (host_rwlock_unlock(&lock->l) != 0) __builtin_trap();
}
static inline void __write_wrlock(wrlock_t *lock, const char *file, int line) {
    // Acquire the write lock without letting a *waiting* writer freeze out
    // readers (which macOS's writer-preferring pthread_rwlock does). We spin
    // on trywrlock instead of a blocking wrlock: while we're merely retrying
    // (not queued as a waiter), concurrent readers can still take the lock.
    //
    // This is load-bearing for the JIT: task_run_current holds mem->lock as a
    // READER for the duration of each JIT quantum and re-acquires it every
    // ~1024 blocks. Under a blocking writer-preferring wrlock, one thread
    // requesting the write lock (mmap/munmap/CoW, e.g. JSC's GC sweep) freezes
    // EVERY other JIT thread at its next read_wrlock — and if the writer is
    // itself waiting on those threads to reach a GC safepoint, the whole VM
    // deadlocks (observed intermittently in claude-cli startup). Spinning
    // keeps readers live so they can progress and release, letting the writer
    // eventually win a trylock. Back off from 1us to a steady 100us sleep;
    // never fall back to blocking pthread_rwlock_wrlock().
    //
    // Not queueing has a cost of its own: readers that never stop running
    // never leave the lock free at the same moment, so the writer could wait
    // seconds. So a writer that has to retry announces itself in `writers`,
    // and a thread about to take the lock again between guest quanta holds
    // back for a moment (read_wrlock_behind_writer).
    //
    // Only one waiting writer retries at a time. The others wait for `queue`,
    // which no reader ever takes, and one of them goes on as soon as the
    // writer before it unlocks: sixty writers that all slept and retried
    // left the lock free most of the time.
    if (host_rwlock_trywrlock(&lock->l) != 0) {
        atomic_fetch_add(&lock->writers, 1);
        long pause_ns = 1000;
#ifdef ISH_PROFILE_COUNTERS
        uint64_t spins = 0, start = prof_now_ns();
#endif
        if (pthread_mutex_lock(&lock->queue) != 0) __builtin_trap();
        while (host_rwlock_trywrlock(&lock->l) != 0) {
#ifdef ISH_PROFILE_COUNTERS
            spins++;
#endif
            const struct timespec pause = { .tv_sec = 0, .tv_nsec = pause_ns };
            nanosleep(&pause, NULL);
            if (pause_ns < 100000)
                pause_ns *= 2;
        }
        lock->queued = true;
        atomic_fetch_add(&lock->turns, 1);
        atomic_fetch_sub(&lock->writers, 1);
#ifdef ISH_PROFILE_COUNTERS
        uint64_t waited = prof_now_ns() - start;
        prof_add(PROF_WRLOCK_WAITS, 1);
        prof_add(PROF_WRLOCK_SPINS, spins);
        prof_add(PROF_WRLOCK_WAIT_NS, waited);
        prof_lock_wait(file, line, 2, waited);
#endif
    }
    assert(lock->val == 0);
    lock->val = -1;
    lock->file = file;
    lock->line = line;
    lock->pid = current_pid();
}
#define write_wrlock(lock) __write_wrlock(lock, __FILE__, __LINE__)
static inline bool write_wrtrylock(wrlock_t *lock) {
    int err = host_rwlock_trywrlock(&lock->l);
    if (err == EBUSY) return false;
    if (err != 0) __builtin_trap();
    assert(lock->val == 0);
    lock->val = -1;
    return true;
}
static inline void write_wrunlock(wrlock_t *lock) {
    assert(lock->val == -1);
    lock->val = lock->line = lock->pid = 0;
    lock->file = NULL;
    bool queued = lock->queued;
    lock->queued = false;
    if (host_rwlock_unlock(&lock->l) != 0) __builtin_trap();
    if (queued && pthread_mutex_unlock(&lock->queue) != 0) __builtin_trap();
}

extern __thread sigjmp_buf unwind_buf;
extern __thread bool should_unwind;
static inline int sigunwind_start(void) {
    if (sigsetjmp(unwind_buf, 1)) {
        should_unwind = false;
        return 1;
    } else {
        should_unwind = true;
        return 0;
    }
}
static inline void sigunwind_end(void) {
    should_unwind = false;
}

// result = call, for a host call that may wait for long; or -1 with EINTR when
// pending, looked at first, says that a signal is there, or when SIGUSR1 comes.
// One that comes after the look but before the call waits would interrupt
// nothing, and a program told to end stayed in the call; so SIGUSR1 is kept
// back over the look and leaves the call from its handler. A call that has just
// succeeded may be left as well: only for calls that can be made again.
#define HOST_WAIT(result, pending, call) do { \
    sigset_t usr1_; \
    sigemptyset(&usr1_); \
    sigaddset(&usr1_, SIGUSR1); \
    if (sigsetjmp(unwind_buf, 1)) { \
        (result) = -1; \
        errno = EINTR; \
    } else { \
        pthread_sigmask(SIG_BLOCK, &usr1_, NULL); \
        bool pending_ = (pending); \
        should_unwind = !pending_; \
        pthread_sigmask(SIG_UNBLOCK, &usr1_, NULL); \
        if (pending_) { \
            (result) = -1; \
            errno = EINTR; \
        } else { \
            (result) = (call); \
            should_unwind = false; \
        } \
    } \
} while (0)

#endif
