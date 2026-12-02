#ifndef KERNEL_MM_H
#define KERNEL_MM_H

#include <stdatomic.h>
#include "kernel/memory.h"
#include "misc.h"

// Ceiling on written anonymous guest pages across all processes.
// Not host RSS, a physical-memory guarantee, or iOS jetsam protection.
// 0 = no logical limit; pressure admission is independently opt-in.
// A private anonymous page is charged on its first write, a shared anonymous
// one when it is mapped, whatever its protection (docs/MEMORY_ADMISSION.md). Default: 1048576 * 4KiB = 4GiB.
#ifndef ANON_MMAP_LIMIT_PAGES
#define ANON_MMAP_LIMIT_PAGES 1048576
#endif

#if ANON_MMAP_LIMIT_PAGES > 0
extern _Atomic long anon_page_count;
// Charged anonymous guest pages (P_CHARGED entries), not host RSS.
bool anon_pages_reserve(long pages);
void anon_pages_unreserve(long pages);
#endif
// tmpfs file pages: charged to the same cap as anonymous pages (when there
// is one) and counted apart for /proc/meminfo's Shmem.
extern _Atomic long shmem_page_count;
bool shmem_pages_charge(long pages);
void shmem_pages_uncharge(long pages);
static inline bool anon_page_is_charged(unsigned flags) {
    return (flags & P_CHARGED) != 0;
}
// An anonymous page that has not been charged yet: a private one that has not
// been written (shared ones are charged when they get backing).
static inline bool anon_page_needs_charge(unsigned flags) {
    return (flags & (P_ANONYMOUS | P_CHARGED)) == P_ANONYMOUS;
}
// Linux's heuristic overcommit refuses a single private writable mapping
// larger than all memory; here the cap stands for all memory.
static inline bool anon_range_can_fit(pages_t pages) {
#if ANON_MMAP_LIMIT_PAGES > 0
    return pages <= ANON_MMAP_LIMIT_PAGES;
#else
    (void)pages;
    return true;
#endif
}

// uses mem.lock instead of having a lock of its own
struct mm {
    atomic_uint refcount;
    struct mem mem;

    addr_t vdso; // immutable
    addr_t start_brk; // immutable
    addr_t brk;

    // crap for procfs
    addr_t argv_start;
    addr_t argv_end;
    addr_t env_start;
    addr_t env_end;
    addr_t auxv_start;
    addr_t auxv_end;
    addr_t stack_start;
    struct fd *exefile;
};

// Create a new address space
struct mm *mm_new(void);
// Clone (COW) the address space
struct mm *mm_copy(struct mm *mm);
// Increment the refcount
void mm_retain(struct mm *mem);
// Decrement the refcount, destroy everything in the space if 0
void mm_release(struct mm *mem);

#endif
