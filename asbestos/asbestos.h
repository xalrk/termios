#ifndef ASBESTOS_H
#define ASBESTOS_H
#include "misc.h"
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"

#define FIBER_INITIAL_HASH_SIZE (1 << 10)
#define FIBER_CACHE_SIZE (1 << 12)  // 4096 entries
// Lock-free filter in front of the page hash: counts of blocks starting or
// ending on pages that hash to the same slot, in two tables with independent
// hashes. A zero count in either table means that no inserted block starts
// or ends on the page and that every invalidation which lowered the count is
// complete (fiber_finish_invalidate); a block still being compiled is not
// counted yet, which asbestos_invalidate_page handles through `compiling`. A
// data page is mistaken for a code page only when both of its slots are
// shared with code pages. Hashing rather than masking keeps regularly spaced
// heap and code regions from sharing slots.
#define FIBER_PAGE_FILTER_BITS 15
// Page numbers as the page tables see them: 36 bits, without the address
// bits 48-63 that a tagged pointer may carry (kernel/memory.h).
#define FIBER_PAGE(page) ((uint64_t) (page) & ((1ull << 36) - 1))
#define FIBER_PAGE_FILTER(page) \
    ((uint32_t) ((FIBER_PAGE(page) * 0x9e3779b97f4a7c15ull) >> (64 - FIBER_PAGE_FILTER_BITS)))
#define FIBER_PAGE_FILTER2(page) \
    ((1u << FIBER_PAGE_FILTER_BITS) + \
     (uint32_t) ((FIBER_PAGE(page) * 0xc2b2ae3d27d4eb4full) >> (64 - FIBER_PAGE_FILTER_BITS)))
// The page hash starts small and grows with the number of blocks, up to the
// first filter's size; its bucket is the top bits of the same hash, so at full
// size invalidating a page walks only the blocks counted in its filter slot.
#define FIBER_PAGE_HASH_MIN_BITS 10
#define FIBER_PAGE_BUCKET(page, bits) \
    ((uint32_t) ((FIBER_PAGE(page) * 0x9e3779b97f4a7c15ull) >> (64 - (bits))))

// Keep insertion, resize and lookup on the same bucket mapping. ARM64 PCs
// are four-byte aligned; raw address modulo a power-of-two table leaves
// three quarters of its buckets unused. Fold page bits too, so mappings at
// the same in-page offset do not all share a chain. Other guests keep their
// byte-address hash. This changes neither table capacity nor block lifetime.
static inline size_t fiber_block_hash(addr_t addr, size_t size) {
#ifdef GUEST_ARM64
    addr = (addr >> 2) ^ (addr >> PAGE_BITS);
#endif
    return addr % size;
}

struct asbestos {
    // there is one asbestos per address space
    struct mmu *mmu;
    size_t mem_used;
    size_t num_blocks;

    struct list *hash;
    size_t hash_size;

    // list of fiber_blocks that should be freed soon (at the next RCU grace
    // period, if we had such a thing)
    struct list jetsam;

    // A way to look up blocks in a page
    struct {
        struct list blocks[2];
    } *page_hash;
    // Incremented on every block invalidation; used to invalidate persistent
    // per-thread block caches (which may hold pointers to jetsam'd blocks).
    // Atomic because readers check it without asbestos->lock in the hot JIT path.
    _Atomic unsigned invalidate_gen;

    // Number of threads currently inside cpu_run_to_interrupt.
    // When 1, we can skip jetsam_lock (no other thread to synchronize with).
    unsigned active_threads;

    // === RCU-like Optimization ===
    // Atomic counter: number of threads currently executing JIT code.
    // Jetsam cleanup waits until this reaches 0 before freeing blocks.
    // This avoids read lock overhead on every JIT enter/exit.
    _Atomic unsigned jit_active_threads;

    // Generation number for jetsam cleanup. Incremented when jetsam list
    // becomes non-empty. Threads check this to know when cleanup is needed.
    _Atomic unsigned jetsam_gen;

    lock_t lock;
    wrlock_t jetsam_lock;
#ifdef ISH_JIT
    void *jit_ctxs;
#endif

    // Fields below are last so that the offsets the native backend's ABI
    // check covers (invalidate_gen) stay where they were.
    unsigned page_hash_bits; // 1 << page_hash_bits buckets; changed under lock
    // Updated under lock, read without it by asbestos_invalidate_page. Two
    // tables of 1 << FIBER_PAGE_FILTER_BITS counts (FIBER_PAGE_FILTER and
    // FIBER_PAGE_FILTER2 index the whole array).
    _Atomic uint32_t *page_filter;
    // Threads between reading guest code bytes and inserting the block.
    // asbestos_invalidate_page takes the locked path while it is non-zero
    // and compiling_page could be the page it was given.
    _Atomic unsigned compiling;
    // While compiling is non-zero: FIBER_PAGE() of the first page of the
    // block being compiled, plus one (0: unknown). Compiles run under lock,
    // so there is at most one; the block covers this page and the next.
    _Atomic uint64_t compiling_page;
};

// this is roughly the average number of instructions in a basic block according to anonymous sources
// times 4, roughly the average number of gadgets/parameters in an instruction, according to anonymous sources
#define FIBER_BLOCK_INITIAL_CAPACITY 16

struct fiber_block {
    addr_t addr;
    addr_t end_addr;
    size_t used;

    // pointers to the ip values in the last gadget
    unsigned long *jump_ip[2];
    // original values of *jump_ip[]
    unsigned long old_jump_ip[2];
#ifdef GUEST_ARM64
    // True while jump_ip[i] still contains an ARM64 fake IP. Once patched to a
    // whole-block code pointer, the C dispatcher can skip lock-heavy chaining
    // attempts for that slot.
    bool jump_ip_is_fake[2];
#endif
    // blocks that jump to this block
    struct list jumps_from[2];

    // hashtable bucket links
    struct list chain;
    // list of blocks in a page
    struct list page[2];
    // links for jumps_from
    struct list jumps_from_links[2];
    // links for free list
    struct list jetsam;
    bool is_jetsam;

#ifdef ISH_PROFILE_COUNTERS
    unsigned char exit_kind; // how the block leaves; see prof_block_exit_kind
#endif
#ifdef ISH_JIT
    uint32_t *native_link[2];
    uint32_t native_link_orig[2];
    uint32_t *native_loop;
    uintptr_t native_entry;
    void *jit_ctx;
    unsigned jit_idx;
#endif
    unsigned long code[];
};

// High-bit tracing: detect emulation bugs that leave bits 32+ dirty in guest regs
extern volatile bool g_trace_highbits;

// Optional per-guest-PC trace hooks (used for targeted replay debugging).
extern volatile bool g_trace_guest_pc;
void asbestos_set_trace_pcs(const char *spec);
void asbestos_set_trace_gate(const char *pc_spec, const char *x4_spec, const char *budget_spec);
bool asbestos_should_trace_guest_pc(addr_t pc);

// Create a new asbestos
struct asbestos *asbestos_new(struct mmu *mmu);
void asbestos_free(struct asbestos *asbestos);

// Invalidate all fiber blocks in pages start (inclusive) to end (exclusive).
// Locks the asbestos. Should only be called by memory.c in conjunction with
// mem_changed.
void asbestos_invalidate_range(struct asbestos *asbestos, page_t start, page_t end);
void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
void asbestos_invalidate_all(struct asbestos *asbestos);

#endif
