#ifndef ASBESTOS_H
#define ASBESTOS_H
#include "misc.h"
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"

#define FIBER_INITIAL_HASH_SIZE (1 << 10)
#define FIBER_CACHE_BITS 14 // also in control.S, and in guest-arm64/jit.c
#define FIBER_CACHE_SIZE (1 << FIBER_CACHE_BITS)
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
#define FIBER_PAGE_INSERT_BITS 10
#define FIBER_PAGE_INSERT_GROUP(page) (FIBER_PAGE_FILTER(page) >> (FIBER_PAGE_FILTER_BITS - FIBER_PAGE_INSERT_BITS))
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

// Lifetime of translated blocks (asbestos.c relies on these rules):
//  1. Retiring: an invalidation (asbestos_invalidate_*), under lock, unlinks
//     the block from the hash and the page lists, resets every chained slot
//     into or out of it, sets is_jetsam, puts it on the jetsam list and only
//     then lowers the page filter counts with release ordering. It does not
//     wipe any per-thread cache.
//  2. Validating: every cached pointer is checked before its code runs. The
//     block cache (C dispatcher, indirect_lookup in control.S, the native
//     backend's emit_block_cache_lookup) compares block->addr and requires
//     !is_jetsam; a return-cache hit reads the caller's return slot, which
//     retiring reset; last_block is chained only if neither end is retired.
//  3. Freeing: while threads can run, only fiber_free_jetsam frees blocks,
//     with jetsam_lock held for writing (no thread is inside
//     cpu_step_to_interrupt, so none is running a block or walking the hash)
//     and asbestos->lock held. It bumps invalidate_gen first, so every thread
//     wipes its block cache, return cache and last_block on its next entry,
//     before using any of them. asbestos_free (mem_destroy, mem->lock held
//     for writing, no thread left in the address space) frees live and
//     retired blocks without these locks.
//  4. A thread may keep block pointers in its caches across a syscall or a
//     quantum (they are re-validated by rules 2 and 3), but it may follow
//     one only while it holds jetsam_lock for reading.
//  5. Lookup: the hash is read without lock by threads holding jetsam_lock
//     for reading (fiber_lookup_unlocked). Writers change it under lock with
//     release stores; a removed block keeps its hash_next, and replaced
//     tables wait on hash_retired for rule 3. A reader that finds nothing
//     takes the lock and looks again.
//  6. A thread that found no block of page P under the lock remembers P and
//     the insert count of P's group (page_inserts, raised by every insert
//     into the group and never lowered). While it is unchanged no block of P
//     has been inserted since, so asbestos_invalidate_page skips the lock for
//     P even when other pages keep both of P's filter counts non-zero. The
//     compiling check still comes first. The insert counts are raised with
//     the filter counts, before compiling is lowered; that release is what a
//     writer acquires.
struct fiber_hash {
    size_t size;
    struct fiber_hash *retired_next; // on asbestos->hash_retired
    struct fiber_block *buckets[];
};

// A batch free of retired blocks is attempted at quantum ends once this many
// bytes are waiting: each batch costs every thread one wipe of its caches.
// This is a trigger, not a bound: the free needs a moment when no thread of
// the address space runs guest code (jetsam_lock taken by trylock).
#define FIBER_JETSAM_BATCH_BYTES (2u << 20)

struct asbestos {
    // there is one asbestos per address space
    struct mmu *mmu;
    size_t mem_used;
    size_t num_blocks;

    // Block lookup by guest address. Replaced (never changed in size) under
    // lock; read without it (rule 5 above).
    struct fiber_hash *hash;
    // Replaced tables, freed by fiber_free_jetsam.
    struct fiber_hash *hash_retired;

    // Retired blocks waiting for fiber_free_jetsam (rule 3 above).
    struct list jetsam;

    // A way to look up blocks in a page
    struct {
        struct list blocks[2];
    } *page_hash;
    // Incremented when retired blocks are freed (fiber_free_jetsam); a thread
    // whose tlb->block_cache_gen differs wipes its block cache, return cache
    // and last_block before using them. Retiring a block does not change it.
    // Atomic because readers check it without asbestos->lock in the hot JIT path.
    _Atomic unsigned invalidate_gen;

    // Number of threads currently inside cpu_run_to_interrupt (prechain
    // patches older blocks only while it is 1).
    unsigned active_threads;

    lock_t lock;
    // Held for reading by every thread inside cpu_step_to_interrupt; held for
    // writing only to free retired blocks (rule 3 above).
    // Write it with trylock only, never a blocking write lock: it is taken for
    // writing with mem->lock held for reading (quantum end), and its readers
    // take mem->lock for writing (copy-on-write, lazy commit). A queued
    // writer on a writer-preferring rwlock (Darwin's) would wait for those
    // readers while they wait for the mem->lock reader that queued it.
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
    // Inserts counted per group of FIBER_PAGE_INSERT_GROUP() (1024 groups of
    // first-table filter slots), never lowered (rule 6 above). Allocated under
    // lock by the first memo of this address space (most short processes
    // never take one); until then inserts are not counted, which is right
    // because no memo of this address space exists yet. Written under lock,
    // read without it only by a thread holding a memo, which it took after
    // the allocation.
    _Atomic uint32_t *page_inserts;
    // Distinguishes address spaces for the per-thread memo of rule 6 (an
    // asbestos may be freed and another allocated at the same address).
    uint64_t serial;
    // Threads between reading guest code bytes and inserting the block.
    // asbestos_invalidate_page takes the locked path while it is non-zero
    // and compiling_page could be the page it was given.
    _Atomic unsigned compiling;
    // While compiling is non-zero: FIBER_PAGE() of the first page of the
    // block being compiled, plus one (0: unknown). Compiles run under lock,
    // so there is at most one; the block covers this page and the next.
    _Atomic uint64_t compiling_page;
    // Bytes of blocks on the jetsam list; read without lock at quantum ends.
    _Atomic size_t jetsam_bytes;
#ifdef ISH_PROFILE_COUNTERS
    size_t prof_jetsam_code_bytes; // gadget code part of jetsam_bytes; under lock
#endif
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

    // Next block in the same hash bucket. Written under lock; read without
    // it by fiber_lookup_unlocked. Kept when the block is unlinked, so a
    // reader standing on it still reaches the rest of the bucket.
    struct fiber_block *hash_next;
    // list of blocks in a page
    struct list page[2];
    // links for jumps_from
    struct list jumps_from_links[2];
    // links for free list
    struct list jetsam;
    // Set once, under lock, when the block is retired; read without lock
    // (fiber_block_retired, and with ldrb by the gadgets and native code).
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
