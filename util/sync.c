#include <errno.h>
#include <limits.h>
#include "kernel/task.h"
#include "util/sync.h"
#include "util/timer.h"
#include "debug.h"
#include "kernel/errno.h"

void cond_init(cond_t *cond) {
    cond->notified = 0;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#if __linux__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&cond->cond, &attr);
}
void cond_destroy(cond_t *cond) {
    pthread_cond_destroy(&cond->cond);
}

static bool is_signal_pending(lock_t *lock) {
    if (!current)
        return false;
    // No sighand: a group exit or an execve took the thread out of its
    // process (detach_stuck_thread), and it is being ended. (Its sighand
    // was dereferenced, at every slice of a wait.) The one read here stays
    // allocated even if the slot is emptied meanwhile: the reference of a
    // thread taken out is dropped by that thread's own cleanup, and only
    // the thread itself puts another sighand in its slot.
    struct sighand *sighand = __atomic_load_n(&current->sighand, __ATOMIC_ACQUIRE);
    if (sighand == NULL)
        return true;
    if (lock == &sighand->lock)
        return task_signal_pending(current);
    lock(&sighand->lock);
    bool pending = task_signal_pending(current);
    unlock(&sighand->lock);
    return pending;
}

// Says which condition the current task sleeps on, for signal_wake_locked
// to broadcast; NULL when it wakes.
static void set_waiting(cond_t *cond, lock_t *lock) {
    if (!current)
        return;
    lock(&current->waiting_cond_lock);
    current->waiting_cond = cond;
    current->waiting_lock = lock;
    unlock(&current->waiting_cond_lock);
}

// One pthread wait, for at most timeout (NULL: no end). 0 or _ETIMEDOUT.
static int cond_wait_once(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    int rc = 0;
#if LOCK_DEBUG
    struct lock_debug lock_tmp = lock->debug;
    lock->debug = (struct lock_debug) { .initialized = lock->debug.initialized };
#endif
    if (timeout != NULL && timespec_is_forever(*timeout))
        timeout = NULL;
    if (!timeout) {
        pthread_cond_wait(&cond->cond, &lock->m);
    } else {
#if __linux__
        struct timespec abs_timeout;
        clock_gettime(CLOCK_MONOTONIC, &abs_timeout);
        abs_timeout.tv_sec += timeout->tv_sec;
        abs_timeout.tv_nsec += timeout->tv_nsec;
        if (abs_timeout.tv_nsec >= 1000000000) {
            abs_timeout.tv_sec++;
            abs_timeout.tv_nsec -= 1000000000;
        }
        rc = pthread_cond_timedwait(&cond->cond, &lock->m, &abs_timeout);
#elif __APPLE__
        rc = pthread_cond_timedwait_relative_np(&cond->cond, &lock->m, timeout);
#else
#error Unimplemented pthread_cond_wait relative timeout.
#endif
    }
#if LOCK_DEBUG
    lock->debug = lock_tmp;
#endif
    return rc == ETIMEDOUT ? _ETIMEDOUT : 0;
}

// The longest single sleep of wait_for before it looks for a signal again.
// A sender broadcasts the condition without holding lock (it may not take
// it: the sleeper takes the sighand lock while holding lock), so a broadcast
// that comes after the sleeper's last look for signals but before
// pthread_cond_wait has started is lost; this bounds how long that leaves
// a signal waiting.
#define WAIT_FOR_SIGNAL_CHECK_SEC 1

int wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    // So long that the deadline would overflow: no end (sleep infinity).
    if (timeout != NULL && timespec_is_forever(*timeout))
        timeout = NULL;
    // Say what we sleep on before looking for a signal: a signal sent after
    // the look then finds the condition to broadcast. (Looking first left a
    // gap in which a signal found neither: the thread slept with it
    // pending.)
    set_waiting(cond, lock);
    unsigned long notified = __atomic_load_n(&cond->notified, __ATOMIC_ACQUIRE);
    int err = 0;
    struct timespec deadline = {0, 0};
    if (timeout) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline = timespec_add(deadline, *timeout);
    }
    while (true) {
        if (is_signal_pending(lock)) {
            err = _EINTR;
            break;
        }
        struct timespec chunk = {WAIT_FOR_SIGNAL_CHECK_SEC, 0};
        bool last = false;
        if (timeout) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            struct timespec remaining = timespec_subtract(deadline, now);
            if (!timespec_positive(remaining)) {
                err = _ETIMEDOUT;
                break;
            }
            if (remaining.tv_sec < WAIT_FOR_SIGNAL_CHECK_SEC) {
                chunk = remaining;
                last = true;
            }
        }
        if (cond_wait_once(cond, lock, &chunk) == 0)
            break;
        // A notify as the slice timed out: pthread may report the timeout
        // and the notify is gone, so it counts as the wakeup. (Waiting on
        // left the caller asleep for good when nothing else came.)
        if (__atomic_load_n(&cond->notified, __ATOMIC_ACQUIRE) != notified)
            break;
        if (last) {
            err = _ETIMEDOUT;
            break;
        }
    }
    set_waiting(NULL, NULL);
    // A wakeup with a signal pending is EINTR, as before.
    if (err == 0 && is_signal_pending(lock))
        err = _EINTR;
    return err;
}

int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    set_waiting(cond, lock);
    int rc = cond_wait_once(cond, lock, timeout);
    set_waiting(NULL, NULL);
    return rc;
}

void notify(cond_t *cond) {
    __atomic_fetch_add(&cond->notified, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&cond->cond);
}
void notify_once(cond_t *cond) {
    __atomic_fetch_add(&cond->notified, 1, __ATOMIC_RELEASE);
    pthread_cond_signal(&cond->cond);
}

__thread sigjmp_buf unwind_buf;
__thread bool should_unwind = false;

void sigusr1_handler() {
    if (should_unwind) {
        should_unwind = false;
        siglongjmp(unwind_buf, 1);
    }
}

// This is how you would mitigate the unlock/wait race if the wait
// is async signal safe. wait_for *should* be safe from this race
// because of synchronization involving the waiting_cond_lock.
#if 0
    sigset_t sigusr1;
    sigemptyset(&sigusr1);
    sigaddset(&sigusr1, SIGUSR1);

    if (current) {
        if (sigsetjmp(unwind_buf, 1)) {
            return _EINTR;
        }
        should_unwind = true;
        sigprocmask(SIG_BLOCK, &sigusr1, NULL);
        if (lock != &current->sighand->lock)
            lock(&current->sighand->lock);
        bool pending = task_signal_pending(current);
        if (lock != &current->sighand->lock)
            unlock(&current->sighand->lock);
        sigprocmask(SIG_UNBLOCK, &sigusr1, NULL);
        if (pending) {
            should_unwind = false;
            return _EINTR;
        }
    }
#endif


#ifdef ISH_PROFILE_COUNTERS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

_Atomic uint64_t prof_counters[PROF_COUNT];

static const char *const prof_counter_names[PROF_COUNT] = {
    [PROF_RUN_TO_INTERRUPT] = "run_to_interrupt",
    [PROF_INT_SYSCALL] = "int_syscall",
    [PROF_INT_TIMER] = "int_timer",
    [PROF_INT_GPF] = "int_gpf",
    [PROF_INT_JIT_CRASH] = "int_jit_crash",
    [PROF_INT_OTHER] = "int_other",
    [PROF_HANDLE_INTERRUPT_NS] = "handle_interrupt_ns",
    [PROF_SYSCALL_NS] = "syscall_ns",
    [PROF_TLB_MISS_READ] = "tlb_miss_read",
    [PROF_TLB_MISS_WRITE] = "tlb_miss_write",
    [PROF_TLB_MISS_SEGV] = "tlb_miss_segv",
    [PROF_TLB_FLUSH] = "tlb_flush",
    [PROF_TLB_CROSS_PAGE] = "tlb_cross_page",
    [PROF_DIRTY_PAGE_CHECKS] = "dirty_page_checks",
    [PROF_DIRTY_PAGE_SLOW] = "dirty_page_slow",
    [PROF_DIRTY_PAGE_SLOW_COMPILING] = "dirty_page_slow_compiling",
    [PROF_DIRTY_PAGE_MEMO] = "dirty_page_memo",
    [PROF_INVALIDATE_RANGE_CALLS] = "invalidate_range_calls",
    [PROF_INVALIDATE_BLOCKS] = "invalidate_blocks",
    [PROF_INVALIDATE_OTHER_PAGE_BLOCKS] = "invalidate_other_page_blocks",
    [PROF_INVALIDATE_GEN_BUMPS] = "invalidate_gen_bumps",
    [PROF_CACHE_RESET_GEN] = "cache_reset_gen",
    [PROF_CACHE_RESET_MEM_CHANGES] = "cache_reset_mem_changes",
    [PROF_CACHE_RESET_CRASH] = "cache_reset_crash",
    [PROF_CACHE_MISS] = "cache_miss",
    [PROF_CACHE_MISS_UNLOCKED] = "cache_miss_unlocked",
    [PROF_CACHE_MISS_FOUND] = "cache_miss_found",
    [PROF_CACHE_MISS_LOOKUP_NS] = "cache_miss_lookup_ns",
    [PROF_DISPATCH_THREADS] = "dispatch_threads",
    [PROF_JETSAM_PEAK_BYTES] = "jetsam_peak_bytes",
    [PROF_JETSAM_PEAK_CODE_BYTES] = "jetsam_peak_code_bytes",
    [PROF_JETSAM_BATCHES] = "jetsam_batches",
    [PROF_JETSAM_TRYLOCK_FAILED] = "jetsam_trylock_failed",
    [PROF_JETSAM_PEAK_BACKLOG_BYTES] = "jetsam_peak_backlog_bytes",
    [PROF_JIT_SLOT_HELD_RETIRED] = "jit_slot_taken_from_retired",
    [PROF_JIT_SLOT_HELD_LIVE] = "jit_slot_held",
    [PROF_COMPILE_UPGRADE_RETRY] = "compile_upgrade_retry",
    [PROF_MMAP_HOLD_NS] = "mmap_hold_ns",
    [PROF_MUNMAP_HOLD_NS] = "munmap_hold_ns",
    [PROF_INV_DIRTY_CALLS] = "inv_dirty_calls",
    [PROF_INV_DIRTY_ZERO] = "inv_dirty_zero_drop",
    [PROF_INV_DIRTY_BLOCKS] = "inv_dirty_blocks",
    [PROF_INV_ICACHE_FLUSHES] = "inv_icache_flushes",
    [PROF_INV_ICACHE_CALLS] = "inv_icache_calls",
    [PROF_INV_ICACHE_ZERO] = "inv_icache_zero_drop",
    [PROF_INV_ICACHE_BLOCKS] = "inv_icache_blocks",
    [PROF_INV_ICACHE_OVERLAP] = "inv_icache_overlap_blocks",
    [PROF_INV_OTHER_CALLS] = "inv_other_calls",
    [PROF_INV_OTHER_BLOCKS] = "inv_other_blocks",
    [PROF_BLOCK_COMPILE] = "block_compile",
    [PROF_BLOCK_COMPILE_NS] = "block_compile_ns",
    [PROF_JETSAM_FREED] = "jetsam_freed",
    [PROF_MUTEX_CONTENDED] = "mutex_contended",
    [PROF_MUTEX_WAIT_NS] = "mutex_wait_ns",
    [PROF_RDLOCK_CONTENDED] = "rdlock_contended",
    [PROF_RDLOCK_WAIT_NS] = "rdlock_wait_ns",
    [PROF_WRLOCK_WAITS] = "wrlock_waits",
    [PROF_WRLOCK_SPINS] = "wrlock_spins",
    [PROF_WRLOCK_WAIT_NS] = "wrlock_wait_ns",
    [PROF_RDLOCK_DEFERS] = "rdlock_defers",
    [PROF_RDLOCK_DEFER_NS] = "rdlock_defer_ns",
    [PROF_EXIT_RET] = "dispatch_after_ret",
    [PROF_EXIT_BR] = "dispatch_after_br",
    [PROF_EXIT_BLR] = "dispatch_after_blr",
    [PROF_EXIT_DIRECT] = "dispatch_after_direct",
    [PROF_EXIT_OTHER] = "dispatch_after_other",
};

#define PROF_SYSCALLS 512
static _Atomic uint64_t prof_syscall_count[PROF_SYSCALLS];
static _Atomic uint64_t prof_syscall_ns[PROF_SYSCALLS];

void prof_syscall(unsigned num, uint64_t ns) {
    if (num >= PROF_SYSCALLS)
        num = PROF_SYSCALLS - 1;
    atomic_fetch_add_explicit(&prof_syscall_count[num], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&prof_syscall_ns[num], ns, memory_order_relaxed);
    prof_add(PROF_SYSCALL_NS, ns);
}

// Lock sites keyed by the string-literal file pointer (below 2^48), a
// 14-bit line and the lock kind (0 mutex, 2 write lock).
#define PROF_LOCK_SITES 1024
static struct {
    _Atomic uint64_t key;
    const char *file;
    int line;
    int kind;
    _Atomic uint64_t count;
    _Atomic uint64_t ns;
} prof_lock_sites[PROF_LOCK_SITES];
static _Atomic uint64_t prof_lock_sites_dropped;

void prof_lock_wait(const char *file, int line, int kind, uint64_t ns) {
    if (kind == 0) {
        prof_add(PROF_MUTEX_CONTENDED, 1);
        prof_add(PROF_MUTEX_WAIT_NS, ns);
    }
    uint64_t key = ((uint64_t) (uintptr_t) file & ((1ull << 48) - 1)) |
        ((uint64_t) (line & 0x3fff) << 48) | ((uint64_t) (kind & 3) << 62);
    if (key == 0)
        key = 1;
    unsigned h = (unsigned) ((key * 0x9e3779b97f4a7c15ull) >> 54);
    for (unsigned probe = 0; probe < 32; probe++) {
        unsigned i = (h + probe) & (PROF_LOCK_SITES - 1);
        uint64_t seen = atomic_load_explicit(&prof_lock_sites[i].key, memory_order_acquire);
        if (seen == 0) {
            uint64_t expected = 0;
            if (atomic_compare_exchange_strong(&prof_lock_sites[i].key, &expected, key)) {
                prof_lock_sites[i].file = file;
                prof_lock_sites[i].line = line;
                prof_lock_sites[i].kind = kind;
                seen = key;
            } else {
                seen = expected;
            }
        }
        if (seen == key) {
            atomic_fetch_add_explicit(&prof_lock_sites[i].count, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&prof_lock_sites[i].ns, ns, memory_order_relaxed);
            return;
        }
    }
    atomic_fetch_add_explicit(&prof_lock_sites_dropped, 1, memory_order_relaxed);
}

#define PROF_CENSUS 512
static pthread_mutex_t prof_census_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    const char *kind;
    uint64_t code;
    char comm[16];
    uint64_t count;
} prof_census_table[PROF_CENSUS];
static uint64_t prof_census_dropped;

void prof_census(const char *kind, uint64_t code, const char *comm) {
    char name[16] = {0};
    if (comm != NULL)
        strncpy(name, comm, sizeof(name) - 1);
    pthread_mutex_lock(&prof_census_lock);
    for (unsigned i = 0; i < PROF_CENSUS; i++) {
        if (prof_census_table[i].kind == NULL) {
            prof_census_table[i].kind = kind;
            prof_census_table[i].code = code;
            memcpy(prof_census_table[i].comm, name, sizeof(name));
        }
        if (prof_census_table[i].kind == kind && prof_census_table[i].code == code &&
                strcmp(prof_census_table[i].comm, name) == 0) {
            prof_census_table[i].count++;
            pthread_mutex_unlock(&prof_census_lock);
            return;
        }
    }
    prof_census_dropped++;
    pthread_mutex_unlock(&prof_census_lock);
}

static void prof_dump(void) {
    FILE *out = stderr;
    const char *base = getenv("ISH_PROFILE_COUNTERS_FILE");
    char path[4096];
    if (base != NULL && base[0] != '\0') {
        snprintf(path, sizeof(path), "%s.%d", base, (int) getpid());
        FILE *f = fopen(path, "w");
        if (f != NULL)
            out = f;
    }
    fprintf(out, "# ish profile counters v1\n");
    for (int i = 0; i < PROF_COUNT; i++)
        fprintf(out, "counter %s %llu\n", prof_counter_names[i],
                (unsigned long long) atomic_load(&prof_counters[i]));
    for (unsigned i = 0; i < PROF_SYSCALLS; i++) {
        uint64_t count = atomic_load(&prof_syscall_count[i]);
        if (count != 0)
            fprintf(out, "syscall %u %llu %llu\n", i, (unsigned long long) count,
                    (unsigned long long) atomic_load(&prof_syscall_ns[i]));
    }
    for (unsigned i = 0; i < PROF_LOCK_SITES; i++) {
        if (atomic_load(&prof_lock_sites[i].key) == 0 || prof_lock_sites[i].file == NULL)
            continue;
        fprintf(out, "lock %s %s:%d %llu %llu\n", prof_lock_sites[i].kind == 0 ? "mutex" : "write",
                prof_lock_sites[i].file, prof_lock_sites[i].line,
                (unsigned long long) atomic_load(&prof_lock_sites[i].count),
                (unsigned long long) atomic_load(&prof_lock_sites[i].ns));
    }
    pthread_mutex_lock(&prof_census_lock);
    for (unsigned i = 0; i < PROF_CENSUS && prof_census_table[i].kind != NULL; i++) {
        const char *comm = prof_census_table[i].comm[0] ? prof_census_table[i].comm : "?";
        for (char *c = prof_census_table[i].comm; *c; c++)
            if (*c == ' ') *c = '_';
        fprintf(out, "census %s %#llx %s %llu\n", prof_census_table[i].kind,
                (unsigned long long) prof_census_table[i].code, comm,
                (unsigned long long) prof_census_table[i].count);
    }
    fprintf(out, "counter census_dropped %llu\n", (unsigned long long) prof_census_dropped);
    pthread_mutex_unlock(&prof_census_lock);
    fprintf(out, "counter lock_sites_dropped %llu\n",
            (unsigned long long) atomic_load(&prof_lock_sites_dropped));
    if (out != stderr)
        fclose(out);
    else
        fflush(out);
}

__attribute__((constructor)) static void prof_counters_init(void) {
    atexit(prof_dump);
}
#endif
