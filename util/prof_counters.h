#ifndef UTIL_PROF_COUNTERS_H
#define UTIL_PROF_COUNTERS_H

// Coarse runtime counters for profiling builds. Compiled in only with
// -DISH_PROFILE_COUNTERS=1; ordinary builds see empty macros. The report is
// written at host exit to $ISH_PROFILE_COUNTERS_FILE.<host pid>, or to stderr.

#ifdef ISH_PROFILE_COUNTERS
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

enum prof_counter {
    PROF_RUN_TO_INTERRUPT,
    PROF_INT_SYSCALL,
    PROF_INT_TIMER,
    PROF_INT_GPF,
    PROF_INT_JIT_CRASH,
    PROF_INT_OTHER,
    PROF_HANDLE_INTERRUPT_NS,
    PROF_SYSCALL_NS,
    PROF_TLB_MISS_READ,
    PROF_TLB_MISS_WRITE,
    PROF_TLB_MISS_SEGV,
    PROF_TLB_FLUSH,
    PROF_TLB_CROSS_PAGE,
    PROF_DIRTY_PAGE_CHECKS,
    PROF_DIRTY_PAGE_SLOW,
    PROF_DIRTY_PAGE_SLOW_COMPILING,
    // Locked invalidations skipped because the page was known empty (rule 6).
    PROF_DIRTY_PAGE_MEMO,
    PROF_INVALIDATE_RANGE_CALLS,
    PROF_INVALIDATE_BLOCKS,
    PROF_INVALIDATE_OTHER_PAGE_BLOCKS,
    PROF_INVALIDATE_GEN_BUMPS,
    PROF_CACHE_RESET_GEN,
    PROF_CACHE_RESET_MEM_CHANGES,
    PROF_CACHE_RESET_CRASH,
    // C-dispatcher block-cache misses; those that found the block without
    // the lock, and those that found it under asbestos->lock (both refills
    // after a wipe, a retirement or a collision); and the time from the miss
    // to having a block, compilation excluded only when none was needed.
    PROF_CACHE_MISS,
    PROF_CACHE_MISS_UNLOCKED,
    PROF_CACHE_MISS_FOUND,
    PROF_CACHE_MISS_LOOKUP_NS,
    // Threads that ran guest code (first dispatcher frame per TLB).
    PROF_DISPATCH_THREADS,
    // Retired blocks waiting to be freed: the largest amount in any one
    // address space (all bytes, and the gadget code part), batch frees, and
    // quantum ends past the trigger whose free did not get jetsam_lock.
    PROF_JETSAM_PEAK_BYTES,
    PROF_JETSAM_PEAK_CODE_BYTES,
    PROF_JETSAM_BATCHES,
    PROF_JETSAM_TRYLOCK_FAILED,
    // The most bytes still waiting when such a free did not get the lock.
    PROF_JETSAM_PEAK_BACKLOG_BYTES,
    // Native backend: context slots taken over from a retired block, and
    // translations that could not take their slot (held by another block).
    PROF_JIT_SLOT_HELD_RETIRED,
    PROF_JIT_SLOT_HELD_LIVE,
    // Translations redone because a code fetch would have waited for
    // mem->lock writing while holding asbestos->lock.
    PROF_COMPILE_UPGRADE_RETRY,
    // Time mem->lock is held for writing by mmap and munmap (arm64 calls).
    PROF_MMAP_HOLD_NS,
    PROF_MUNMAP_HOLD_NS,
    // Locked invalidations by cause: the dispatcher's written page, an
    // instruction-cache flush (ic ivau; flushes counts every call, the others
    // only those that took the lock), and the rest (kernel writes, munmap,
    // mprotect). zero_drop = calls that found no block of the page; overlap =
    // dropped blocks that overlap the flushed 64-byte line.
    PROF_INV_DIRTY_CALLS,
    PROF_INV_DIRTY_ZERO,
    PROF_INV_DIRTY_BLOCKS,
    PROF_INV_ICACHE_FLUSHES,
    PROF_INV_ICACHE_CALLS,
    PROF_INV_ICACHE_ZERO,
    PROF_INV_ICACHE_BLOCKS,
    PROF_INV_ICACHE_OVERLAP,
    PROF_INV_OTHER_CALLS,
    PROF_INV_OTHER_BLOCKS,
    PROF_BLOCK_COMPILE,
    PROF_BLOCK_COMPILE_NS,
    PROF_JETSAM_FREED,
    PROF_MUTEX_CONTENDED,
    PROF_MUTEX_WAIT_NS,
    PROF_RDLOCK_CONTENDED,
    PROF_RDLOCK_WAIT_NS,
    PROF_WRLOCK_WAITS,
    PROF_WRLOCK_SPINS,
    PROF_WRLOCK_WAIT_NS,
    // Quantum-boundary read locks that held back for a retrying writer.
    PROF_RDLOCK_DEFERS,
    PROF_RDLOCK_DEFER_NS,
    // C-dispatcher entries by the terminator of the block that just ran.
    PROF_EXIT_RET,
    PROF_EXIT_BR,
    PROF_EXIT_BLR,
    PROF_EXIT_DIRECT,
    PROF_EXIT_OTHER,
    PROF_COUNT,
};

extern _Atomic uint64_t prof_counters[PROF_COUNT];

static inline void prof_add(enum prof_counter counter, uint64_t value) {
    atomic_fetch_add_explicit(&prof_counters[counter], value, memory_order_relaxed);
}

static inline void prof_max(enum prof_counter counter, uint64_t value) {
    uint64_t old = atomic_load_explicit(&prof_counters[counter], memory_order_relaxed);
    while (value > old && !atomic_compare_exchange_weak_explicit(&prof_counters[counter], &old, value,
                                                                 memory_order_relaxed, memory_order_relaxed))
        ;
}

static inline uint64_t prof_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000u + (uint64_t) ts.tv_nsec;
}

void prof_syscall(unsigned num, uint64_t ns);
void prof_lock_wait(const char *file, int line, int kind, uint64_t ns);
// Census of what the guest asked for and did not get: kind is "syscall"
// (returned ENOSYS), "ioctl" (ENOTTY or EINVAL; code is the request) or
// "insn" (undefined-instruction trap; code is the instruction word).
void prof_census(const char *kind, uint64_t code, const char *comm);

#define PROF_ADD(counter, value) prof_add(counter, value)
#define PROF_NOW() prof_now_ns()
#else
#define PROF_ADD(counter, value) ((void) 0)
#define PROF_NOW() ((uint64_t) 0)
#endif

#endif
