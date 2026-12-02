#include <string.h>
#include "emu/cpu.h"
#include "emu/tlb.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "kernel/fs.h"
#include "util/sync.h"
#include "asbestos/frame.h"
#if defined(__aarch64__)
#include <ucontext.h>
#include "platform/host_context_aarch64.h"
#endif
#include <setjmp.h>
#include "platform/native_fault.h"

// A host fault on the guest memory a helper touches (a page of a file
// mapped past the file's end, or of a file truncated meanwhile) returns the
// helper's fault result, with segfault_addr at the access, instead of ending
// the process: the per-thread recovery point of kernel copies
// (ish_user_copy_fault_recover, platform/native_fault.c) is armed for the
// helper's run. The guest then gets SIGBUS from the GPF probe
// (kernel/calls.c). cleanup undoes what the helper holds at the access.
// span is how far from addr the helper may touch: the fault is reported at
// the first page in it that has no host memory, so that the GPF handler
// probes that page (and does not retry the access for ever).
#define HELPER_GUARD(span, cleanup, fault_result) \
    sigjmp_buf helper_env_; \
    sigjmp_buf *volatile helper_saved_ = ish_user_copy_recovery; \
    if (sigsetjmp(helper_env_, 0) != 0) { \
        ish_user_copy_recovery = helper_saved_; \
        cleanup; \
        tlb->segfault_addr = helper_fault_addr(tlb, addr, (span)); \
        return fault_result; \
    } \
    ish_user_copy_recovery = &helper_env_
#define HELPER_UNGUARD() (ish_user_copy_recovery = helper_saved_)

static addr_t helper_fault_addr(struct tlb *tlb, addr_t addr, unsigned span) {
    for (addr_t page = PAGE(addr) << PAGE_BITS; page < addr + span; page += PAGE_SIZE) {
        addr_t at = page < addr ? addr : page;
        char *ptr = __tlb_read_ptr(tlb, at);
        uint32_t word;
        if (ptr == NULL || !ish_fetch_u32((const void *) ((uintptr_t) ptr & ~(uintptr_t) 3), &word))
            return at;
    }
    return addr;
}

// ish_fetch_u32 (emu/tlb.h): one load whose fault is turned into a false
// return by ish_fetch_fault_fixup, which moves the faulting PC to the
// second entry. No cost on the fast path: a plain load and a return.
#if defined(__aarch64__)
#if defined(__APPLE__)
#define FETCH_SYM(name) "_" #name
#define FETCH_TYPE(name)
#else
#define FETCH_SYM(name) #name
#define FETCH_TYPE(name) ".type " #name ", %function\n"
#endif
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl " FETCH_SYM(ish_fetch_u32) "\n"
    FETCH_TYPE(ish_fetch_u32)
    FETCH_SYM(ish_fetch_u32) ":\n"
    "    ldr w2, [x0]\n"
    "    str w2, [x1]\n"
    "    mov w0, #1\n"
    "    ret\n"
    ".globl " FETCH_SYM(ish_fetch_u32_fault) "\n"
    FETCH_TYPE(ish_fetch_u32_fault)
    FETCH_SYM(ish_fetch_u32_fault) ":\n"
    "    mov w0, #0\n"
    "    ret\n");
void ish_fetch_u32_fault(void);

bool ish_fetch_fault_fixup(void *context) {
    ucontext_t *uc = context;
    if (uc == NULL || host_ctx_aarch64_pc(uc) != (uint64_t) (uintptr_t) ish_fetch_u32)
        return false;
    host_ctx_aarch64_set_pc(uc, (uint64_t) (uintptr_t) ish_fetch_u32_fault);
    return true;
}
#else
bool ish_fetch_u32(const void *ptr, uint32_t *out) {
    memcpy(out, ptr, sizeof(*out));
    return true;
}

bool ish_fetch_fault_fixup(void *context) {
    (void) context;
    return false;
}
#endif

void tlb_refresh(struct tlb *tlb, struct mmu *mmu) {
    uint64_t gen = __atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST);
    if (tlb->mmu == mmu && tlb->mem_changes == gen)
        return;

    bool mmu_changed = (tlb->mmu != mmu);
    bool mappings_changed = (tlb->mmu == mmu && tlb->mem_changes != gen);

    if (mmu_changed || mappings_changed) {
        // The persistent threaded-code caches contain host pointers into guest-code
        // fiber blocks. They must be dropped whenever mappings change, not just
        // when the mmu pointer itself changes, because execve/remap paths can keep
        // the same mmu object while replacing the underlying mappings.
        memset(tlb->block_cache, 0, sizeof(tlb->block_cache));
        tlb->block_cache_gen = 0;

        if (tlb->frame != NULL) {
            if (mmu_changed) {
                free(tlb->frame);
                tlb->frame = NULL;
            } else {
                memset(tlb->frame->ret_cache, 0, sizeof(tlb->frame->ret_cache));
                tlb->frame->last_block = NULL;
            }
        }
    }

    tlb->mmu = mmu;
    tlb->dirty_page = TLB_PAGE_EMPTY;
    tlb->mem_changes = gen;
    tlb_flush(tlb);
}

#ifdef GUEST_ARM64
void tlb_attach(struct tlb *tlb, struct mmu *mmu) {
    assert(tlb->attached == NULL);
    lock(&mmu->tlbs_lock);
    list_add(&mmu->tlbs, &tlb->tlbs_link);
    tlb->attached = mmu;
    unlock(&mmu->tlbs_lock);
    // Clear before tlb_refresh reads changes: any change that read misses
    // must subsequently mark this already-listed TLB stale again.
    __atomic_store_n(&tlb->stale, 0, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void tlb_detach(struct tlb *tlb) {
    struct mmu *mmu = tlb->attached;
    if (mmu == NULL)
        return;
    lock(&mmu->tlbs_lock);
    list_remove(&tlb->tlbs_link);
    tlb->attached = NULL;
    unlock(&mmu->tlbs_lock);
}

void mmu_tlbs_stale(struct mmu *mmu) {
    lock(&mmu->tlbs_lock);
    struct tlb *tlb;
    list_for_each_entry(&mmu->tlbs, tlb, tlbs_link)
        __atomic_store_n(&tlb->stale, TLB_STALE, __ATOMIC_SEQ_CST);
    unlock(&mmu->tlbs_lock);
}
#endif

void tlb_flush(struct tlb *tlb) {
    PROF_ADD(PROF_TLB_FLUSH, 1);
    tlb->mem_changes = __atomic_load_n(&tlb->mmu->changes, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < TLB_SIZE; i++)
        tlb->entries[i] = (struct tlb_entry) {.page = 1, .page_if_writable = 1};
}

void tlb_free(struct tlb *tlb) {
#ifdef GUEST_ARM64
    tlb_detach(tlb);
#endif
    if (tlb->frame != NULL)
        free(tlb->frame);
    free(tlb);
}

static __attribute__((noinline)) bool __tlb_read_cross_page_body(struct tlb *tlb, addr_t addr, char *value, unsigned size) {
    PROF_ADD(PROF_TLB_CROSS_PAGE, 1);
    char *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL)
        return false;
    char *ptr2 = __tlb_read_ptr(tlb, (PAGE(addr) + 1) << PAGE_BITS);
    if (ptr2 == NULL)
        return false;
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    memcpy(value, ptr1, part1);
    memcpy(value + part1, ptr2, size - part1);
    return true;
}

// The miss for the second page may drop the memory lock (a lazy commit or a
// CoW copy), and another thread may replace or discard the first page in that
// gap. Translate both again until neither miss saw the mappings change.
static bool tlb_write_pair(struct tlb *tlb, addr_t addr, char **ptr1, char **ptr2) {
    for (int attempt = 0; ; attempt++) {
        *ptr1 = __tlb_write_ptr(tlb, addr);
        if (*ptr1 == NULL)
            return false;
        uint64_t changes = tlb->mem_changes;
        *ptr2 = __tlb_write_ptr(tlb, (PAGE(addr) + 1) << PAGE_BITS);
        if (*ptr2 == NULL)
            return false;
        if (tlb->mem_changes == changes || attempt >= 8)
            return true;
    }
}

static __attribute__((noinline)) bool __tlb_write_cross_page_body(struct tlb *tlb, addr_t addr, const char *value, unsigned size) {
    PROF_ADD(PROF_TLB_CROSS_PAGE, 1);
    char *ptr1, *ptr2;
    if (!tlb_write_pair(tlb, addr, &ptr1, &ptr2))
        return false;
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    memcpy(ptr1, value, part1);
    memcpy(ptr2, value + part1, size - part1);
    return true;
}

static __attribute__((noinline)) bool __tlb_zero_body(struct tlb *tlb, addr_t addr, unsigned size) {
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    if (part1 >= size) {
        char *ptr1 = __tlb_write_ptr(tlb, addr);
        if (ptr1 == NULL)
            return false;
        memset(ptr1, 0, size);
        return true;
    }

    char *ptr1, *ptr2;
    if (!tlb_write_pair(tlb, addr, &ptr1, &ptr2))
        return false;
    memset(ptr1, 0, part1);
    memset(ptr2, 0, size - part1);
    return true;
}

bool __tlb_read_cross_page(struct tlb *tlb, addr_t addr, char *value, unsigned size) {
    HELPER_GUARD(size, (void) 0, false);
    bool result = __tlb_read_cross_page_body(tlb, addr, value, size);
    HELPER_UNGUARD();
    return result;
}

bool __tlb_write_cross_page(struct tlb *tlb, addr_t addr, const char *value, unsigned size) {
    HELPER_GUARD(size, (void) 0, false);
    bool result = __tlb_write_cross_page_body(tlb, addr, value, size);
    HELPER_UNGUARD();
    return result;
}

bool __tlb_zero(struct tlb *tlb, addr_t addr, unsigned size) {
    HELPER_GUARD(size, (void) 0, false);
    bool result = __tlb_zero_body(tlb, addr, size);
    HELPER_UNGUARD();
    return result;
}

__no_instrument void *tlb_handle_miss(struct tlb *tlb, addr_t addr, int type) {
    PROF_ADD(type == MEM_READ ? PROF_TLB_MISS_READ : PROF_TLB_MISS_WRITE, 1);
    // Seqlock-style translate: snapshot mmu->changes BEFORE translating, then
    // verify it did not advance across the translation. If it did, another
    // thread remapped a page concurrently and `ptr` may reference the stale
    // host backing (a partial munmap / CoW leaves the old page readable via
    // its lingering refcount, so the stale ptr silently reads wrong data).
    // Loop until we get a ptr and a generation that are mutually consistent,
    // so the gen we stamp on the entry truly matches the backing it points at.
    uint64_t gen;
    char *ptr;
    // A write miss on a CoW page performs the copy inside mmu_translate, which
    // itself bumps mmu->changes; the retry then sees a stable generation once
    // the page is resolved. Bound the loop so a thread continuously remapping
    // can't livelock us — after the cap return the last translation without
    // caching it or relabelling older entries with a newer generation.
    bool cacheable = true;
    for (int attempt = 0; ; attempt++) {
#ifdef GUEST_ARM64
        // A change missed by the following generation read must mark us again.
        __atomic_store_n(&tlb->stale, 0, __ATOMIC_SEQ_CST);
#endif
        gen = __atomic_load_n(&tlb->mmu->changes, __ATOMIC_SEQ_CST);
        if (gen != tlb->mem_changes)
            tlb_flush(tlb);
        tlb->mem_changes = gen;
        ptr = mmu_translate(tlb->mmu, TLB_PAGE(addr), type);
        // Re-read after translate; if unchanged, ptr is consistent with `gen`.
        if (__atomic_load_n(&tlb->mmu->changes, __ATOMIC_SEQ_CST) == gen)
            break;
        if (attempt >= 8) {
            tlb_flush(tlb);
#ifdef GUEST_ARM64
            __atomic_store_n(&tlb->stale, TLB_STALE, __ATOMIC_SEQ_CST);
#endif
            cacheable = false;
            break;
        }
        // Raced with a concurrent remap — retry with the fresh generation.
    }
    if (ptr == NULL) {
        PROF_ADD(PROF_TLB_MISS_SEGV, 1);
        tlb->segfault_addr = addr;
        return NULL;
    }

    // Only a write makes the page dirty (its translations are dropped after
    // the block). A read miss leaves it alone: marking it retired the page's
    // blocks after every code fetch or literal load that missed. A write
    // through an entry a read miss made (page_if_writable set speculatively
    // below) still marks the page: the gadgets' write_prep stores dirty_page
    // before the TLB check, and __tlb_write_ptr stores it on a hit.
    if (type != MEM_READ)
        tlb->dirty_page = TLB_PAGE(addr);
    if (!cacheable)
        return ptr + PGOFFSET(addr);

    struct tlb_entry *tlb_ent = &tlb->entries[TLB_INDEX(addr)];
    tlb_ent->page = TLB_PAGE(addr);
    tlb_ent->data_minus_addr = (uintptr_t) ptr - TLB_PAGE(addr);
#ifdef GUEST_ARM64
    // Record the coherence generation this host pointer is valid for. A hit on
    // this entry is only trustworthy while mmu->changes still equals this; if
    // another thread remapped the page (CoW/mmap/munmap) mmu->changes advances
    // and the cached data_minus_addr points at the stale host backing.
    tlb_ent->gen = (uintptr_t) gen;
#endif

    if (type == MEM_WRITE) {
        tlb_ent->page_if_writable = TLB_PAGE(addr);
    } else {
        // On read miss, speculatively check if the page is also writable.
        if (tlb->mmu->ops->translate_write_nofault) {
            char *wptr = tlb->mmu->ops->translate_write_nofault(tlb->mmu, TLB_PAGE(addr));
            tlb_ent->page_if_writable = wptr ? TLB_PAGE(addr) : TLB_PAGE_EMPTY;
        } else {
            tlb_ent->page_if_writable = TLB_PAGE_EMPTY;
        }
    }

    return (void *) (tlb_ent->data_minus_addr + addr);
}

#if defined(GUEST_ARM64)
/*
 * C-based memory access functions for ARM64 guest gadgets.
 * These provide reliable memory access by using the proven C-based TLB code.
 *
 * Return value convention for loads:
 * - Returns the loaded value through the 'out' pointer
 * - Returns 0 on success, -1 on segfault (tlb->segfault_addr is set)
 *
 * Return value convention for stores:
 * - Returns 0 on success, -1 on segfault (tlb->segfault_addr is set)
 */



// Load functions - return 0 on success, -1 on segfault
static __attribute__((noinline)) __no_instrument int c_load64_body(struct tlb *tlb, addr_t addr, uint64_t *out) {
    // Handle unaligned access by reading byte-by-byte
    if ((addr & 7) != 0) {
        // Unaligned - read each byte separately (little-endian)
        uint64_t result = 0;
        for (int i = 0; i < 8; i++) {
            void *ptr = __tlb_read_ptr(tlb, addr + i);
            if (ptr == NULL) {
                return -1;
            }
            result |= ((uint64_t)*(uint8_t *)ptr) << (i * 8);
        }
        *out = result;
        return 0;
    }

    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;  // segfault_addr already set by tlb_handle_miss
    }
    *out = *(uint64_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load32_body(struct tlb *tlb, addr_t addr, uint32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint32_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load16_body(struct tlb *tlb, addr_t addr, uint16_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint16_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load8_body(struct tlb *tlb, addr_t addr, uint8_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint8_t *)ptr;
    return 0;
}

// Sign-extending load functions
static __attribute__((noinline)) __no_instrument int c_load32_sx_body(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int32_t)*(uint32_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load16_sx64_body(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int16_t)*(uint16_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load16_sx32_body(struct tlb *tlb, addr_t addr, int32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int32_t)(int16_t)*(uint16_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load8_sx64_body(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int8_t)*(uint8_t *)ptr;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_load8_sx32_body(struct tlb *tlb, addr_t addr, int32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int32_t)(int8_t)*(uint8_t *)ptr;
    return 0;
}

// Store functions - return 0 on success, -1 on segfault
static __attribute__((noinline)) __no_instrument int c_store64_body(struct tlb *tlb, addr_t addr, uint64_t value) {
    // Handle unaligned access by writing byte-by-byte
    if ((addr & 7) != 0) {
        // Unaligned - write each byte separately (little-endian)
        for (int i = 0; i < 8; i++) {
            void *ptr = __tlb_write_ptr(tlb, addr + i);
            if (ptr == NULL) {
                return -1;
            }
            *(uint8_t *)ptr = (value >> (i * 8)) & 0xFF;
        }
        return 0;
    }

    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;  // segfault_addr already set
    }
    *(uint64_t *)ptr = value;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_store32_body(struct tlb *tlb, addr_t addr, uint32_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint32_t *)ptr = value;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_store16_body(struct tlb *tlb, addr_t addr, uint16_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint16_t *)ptr = value;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_store8_body(struct tlb *tlb, addr_t addr, uint8_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint8_t *)ptr = value;
    return 0;
}

// IC IVAU: the guest modified code at `addr` and is invalidating its icache.
// Drop any translated blocks for that page so the new code gets retranslated.
// Without this, a store through an already-writable TLB entry (which never
// takes the mem_ptr write-miss path that calls asbestos_invalidate_page)
// leaves stale translations running — JSC's in-place JIT repatching breaks.
__no_instrument void c_ic_ivau(struct tlb *tlb, addr_t addr) {
    extern void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
    asbestos_invalidate_page(tlb->mmu->asbestos, PAGE(addr));
}

// Atomic memory operations (LSE): LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP
// Return: 0 on success, -1 on segfault or unsupported op
// Helper macros for atomic RMW with CAS loop (for min/max that lack atomic builtins)
#define ATOMIC_RMW_CAS_LOOP(type, ptr, val, op_expr) do { \
    type old = __atomic_load_n((type *)(ptr), __ATOMIC_SEQ_CST); \
    type newv; \
    do { \
        newv = (op_expr); \
    } while (!__atomic_compare_exchange_n((type *)(ptr), &old, newv, \
             true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); \
    *old_out = old; \
} while(0)

static __attribute__((noinline)) __no_instrument int c_atomic_rmw_body(struct tlb *tlb, addr_t addr, uint64_t value,
                                 uint32_t size, uint32_t op, uint64_t *old_out) {
    if (old_out == NULL)
        return -1;

    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;

    switch (size) {
        case 0: { // 8-bit
            uint8_t val = (uint8_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint8_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, ((int8_t)old > (int8_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, ((int8_t)old < (int8_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 1: { // 16-bit
            uint16_t val = (uint16_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint16_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, ((int16_t)old > (int16_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, ((int16_t)old < (int16_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 2: { // 32-bit
            uint32_t val = (uint32_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint32_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, ((int32_t)old > (int32_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, ((int32_t)old < (int32_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 3: { // 64-bit
            uint64_t val = value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint64_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, ((int64_t)old > (int64_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, ((int64_t)old < (int64_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        default:
            return -1;
    }
}

#undef ATOMIC_RMW_CAS_LOOP

// Atomic compare-and-swap (CAS/CASA/CASL/CASAL)
// Uses host atomic CAS for thread safety.
// Return: 0 on success, -1 on segfault or unsupported size
static __attribute__((noinline)) __no_instrument int c_atomic_cas_body(struct tlb *tlb, addr_t addr, uint64_t expected,
                                 uint64_t desired, uint32_t size, uint64_t *old_out) {
    if (old_out == NULL)
        return -1;

    // Get writable host pointer (CAS needs both read and write)
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;

    switch (size) {
        case 0: { // 8-bit
            uint8_t exp = (uint8_t)expected;
            __atomic_compare_exchange_n((uint8_t *)ptr, &exp, (uint8_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;  // exp is updated to actual value on failure
            return 0;
        }
        case 1: { // 16-bit
            uint16_t exp = (uint16_t)expected;
            __atomic_compare_exchange_n((uint16_t *)ptr, &exp, (uint16_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        case 2: { // 32-bit
            uint32_t exp = (uint32_t)expected;
            __atomic_compare_exchange_n((uint32_t *)ptr, &exp, (uint32_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        case 3: { // 64-bit
            uint64_t exp = expected;
            __atomic_compare_exchange_n((uint64_t *)ptr, &exp, desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        default:
            return -1;
    }
}

// STXR atomic compare-and-swap helper for LDXR/STXR emulation.
// Compares memory at addr with expected_val, if equal stores new_val.
// Returns 0 on success (CAS succeeded), 1 on failure (CAS lost race),
// or -1 on segfault.
//
// To prevent CoW from invalidating the host pointer between getting it
// and the CAS, we snapshot mmu->changes before and after. If it changed,
// another thread did CoW/mmap, so we retry with a fresh TLB lookup.
static __attribute__((noinline)) __no_instrument int c_stxr_cas_body(struct tlb *tlb, addr_t addr,
                               uint64_t expected_val, uint64_t new_val,
                               uint32_t size) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;

    switch (size) {
        case 0: { // 8-bit
            uint8_t exp = (uint8_t)expected_val;
            uint8_t des = (uint8_t)new_val;
            return __atomic_compare_exchange_n((uint8_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 1: { // 16-bit
            uint16_t exp = (uint16_t)expected_val;
            uint16_t des = (uint16_t)new_val;
            return __atomic_compare_exchange_n((uint16_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 2: { // 32-bit
            uint32_t exp = (uint32_t)expected_val;
            uint32_t des = (uint32_t)new_val;
            return __atomic_compare_exchange_n((uint32_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 3: { // 64-bit
            uint64_t exp = expected_val;
            uint64_t des = new_val;
            return __atomic_compare_exchange_n((uint64_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        default:
            return -1;
    }
}

// LDP/STP helper functions for pair loads/stores
// Return: 0 on success, -1 on segfault
static lock_t pair_atomic_lock = LOCK_INITIALIZER;

static __attribute__((noinline)) __no_instrument int c_ldp64_body(struct tlb *tlb, addr_t addr, uint64_t *val1, uint64_t *val2) {
    void *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_read_ptr(tlb, addr + 8);
    if (ptr2 == NULL) {
        return -1;
    }
    *val1 = *(uint64_t *)ptr1;
    *val2 = *(uint64_t *)ptr2;
    (void)0;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_ldp32_body(struct tlb *tlb, addr_t addr, uint32_t *val1, uint32_t *val2) {
    void *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_read_ptr(tlb, addr + 4);
    if (ptr2 == NULL) {
        return -1;
    }
    *val1 = *(uint32_t *)ptr1;
    *val2 = *(uint32_t *)ptr2;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_stp64_body(struct tlb *tlb, addr_t addr, uint64_t val1, uint64_t val2) {
    void *ptr1 = __tlb_write_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_write_ptr(tlb, addr + 8);
    if (ptr2 == NULL) {
        return -1;
    }
    *(uint64_t *)ptr1 = val1;
    *(uint64_t *)ptr2 = val2;
    return 0;
}

static __attribute__((noinline)) __no_instrument int c_stp32_body(struct tlb *tlb, addr_t addr, uint32_t val1, uint32_t val2) {
    void *ptr1 = __tlb_write_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_write_ptr(tlb, addr + 4);
    if (ptr2 == NULL) {
        return -1;
    }
    *(uint32_t *)ptr1 = val1;
    *(uint32_t *)ptr2 = val2;
    return 0;
}

// STXP/STLXP pair compare-and-store helper.
// Returns 0 on success, 1 on exclusive-store failure, -1 on fault.
static __attribute__((noinline)) __no_instrument int c_stxp_pair_body(struct tlb *tlb, addr_t addr,
                                uint64_t expected_lo, uint64_t expected_hi,
                                uint64_t new_lo, uint64_t new_hi,
                                uint32_t size) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;

    if (size == 2) {
        if (addr & 7)
            return -1;
        uint64_t expected = (uint32_t)expected_lo |
                ((uint64_t)(uint32_t)expected_hi << 32);
        uint64_t desired = (uint32_t)new_lo |
                ((uint64_t)(uint32_t)new_hi << 32);
        return __atomic_compare_exchange_n((uint64_t *)ptr, &expected, desired,
                                           false, __ATOMIC_SEQ_CST,
                                           __ATOMIC_SEQ_CST) ? 0 : 1;
    }

    if (size == 3) {
        if ((addr & 0xf) || PGOFFSET(addr) + 16 > PAGE_SIZE)
            return -1;
        __uint128_t expected = ((__uint128_t)expected_hi << 64) | expected_lo;
        __uint128_t desired = ((__uint128_t)new_hi << 64) | new_lo;
        return __atomic_compare_exchange_n((__uint128_t *)ptr, &expected, desired,
                                           false, __ATOMIC_SEQ_CST,
                                           __ATOMIC_SEQ_CST) ? 0 : 1;
    }

    return -1;
}

// CASP/CASPA/CASPL/CASPAL helper. *old_lo/*old_hi enter with the expected
// pair and are replaced with the actual memory pair, matching AArch64 CASP
// writeback semantics. Returns 0 on a valid access, -1 on segfault.
static __attribute__((noinline)) __no_instrument int c_casp_pair_body(struct tlb *tlb, addr_t addr,
                                uint64_t *old_lo, uint64_t *old_hi,
                                uint64_t new_lo, uint64_t new_hi,
                                uint32_t size) {
    if (size == 3 && (addr & 0xf))
        return -1;

    int result = -1;

    lock(&pair_atomic_lock);
    if (size == 2) {
        void *ptr1 = __tlb_write_ptr(tlb, addr);
        void *ptr2 = __tlb_write_ptr(tlb, addr + 4);
        if (ptr1 != NULL && ptr2 != NULL) {
            uint32_t expected_lo = (uint32_t)*old_lo;
            uint32_t expected_hi = (uint32_t)*old_hi;
            uint32_t cur_lo = *(uint32_t *)ptr1;
            uint32_t cur_hi = *(uint32_t *)ptr2;
            if (cur_lo == expected_lo && cur_hi == expected_hi) {
                *(uint32_t *)ptr1 = (uint32_t)new_lo;
                *(uint32_t *)ptr2 = (uint32_t)new_hi;
            }
            *old_lo = cur_lo;
            *old_hi = cur_hi;
            result = 0;
        }
    } else if (size == 3) {
        void *ptr1 = __tlb_write_ptr(tlb, addr);
        void *ptr2 = __tlb_write_ptr(tlb, addr + 8);
        if (ptr1 != NULL && ptr2 != NULL) {
            uint64_t expected_lo = *old_lo;
            uint64_t expected_hi = *old_hi;
            uint64_t cur_lo = *(uint64_t *)ptr1;
            uint64_t cur_hi = *(uint64_t *)ptr2;
            if (cur_lo == expected_lo && cur_hi == expected_hi) {
                *(uint64_t *)ptr1 = new_lo;
                *(uint64_t *)ptr2 = new_hi;
            }
            *old_lo = cur_lo;
            *old_hi = cur_hi;
            result = 0;
        }
    }
    unlock(&pair_atomic_lock);

    return result;
}

// Interleaved SIMD load (LD2/LD3/LD4)
// Reads interleaved elements from memory and deinterleaves into consecutive Vt registers.
// num_regs: 2 (LD2), 3 (LD3), or 4 (LD4)
// elem_size: 0=byte, 1=halfword, 2=word, 3=doubleword
// Q: 0=64-bit (lower half), 1=128-bit (full register)
// rt: first destination register (Vt, Vt+1, ..., Vt+num_regs-1 mod 32)
static __attribute__((noinline)) __no_instrument int c_simd_load_interleaved_body(struct cpu_state *cpu, struct tlb *tlb,
                                             addr_t addr, uint32_t rt, uint32_t num_regs,
                                             uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size;
    unsigned elems_per_reg = (Q ? 16 : 8) / elem_bytes;
    unsigned total_bytes = num_regs * elems_per_reg * elem_bytes;
    if (total_bytes > 64 || num_regs > 4 || elem_size > 3) return -1;

    // Read all raw bytes from guest memory (bulk read via host pointer)
    uint8_t buf[64];
    if (PGOFFSET(addr) + total_bytes <= PAGE_SIZE) {
        // Fast path: entire access fits within one page
        char *ptr = __tlb_read_ptr(tlb, addr);
        if (ptr == NULL) return -1;
        memcpy(buf, ptr, total_bytes);
    } else {
        // Slow path: crosses page boundary
        if (!__tlb_read_cross_page(tlb, addr, (char *)buf, total_bytes))
            return -1;
    }

    // Deinterleave: memory has [elem0_reg0, elem0_reg1, ..., elem0_regN-1, elem1_reg0, ...]
    for (unsigned r = 0; r < num_regs; r++) {
        uint32_t vt = (rt + r) & 0x1f;
        cpu->fp[vt].q = 0;
        for (unsigned e = 0; e < elems_per_reg; e++) {
            unsigned src_offset = (e * num_regs + r) * elem_bytes;
            unsigned dst_offset = e * elem_bytes;
            memcpy(&cpu->fp[vt].b[dst_offset], &buf[src_offset], elem_bytes);
        }
    }
    return 0;
}

// Interleaved SIMD store (ST2/ST3/ST4)
// Reads consecutive Vt registers and writes interleaved elements to memory.
static __attribute__((noinline)) __no_instrument int c_simd_store_interleaved_body(struct cpu_state *cpu, struct tlb *tlb,
                                              addr_t addr, uint32_t rt, uint32_t num_regs,
                                              uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size;
    unsigned elems_per_reg = (Q ? 16 : 8) / elem_bytes;
    unsigned total_bytes = num_regs * elems_per_reg * elem_bytes;
    if (total_bytes > 64 || num_regs > 4 || elem_size > 3) return -1;

    // Interleave register data into buffer
    uint8_t buf[64];
    for (unsigned r = 0; r < num_regs; r++) {
        uint32_t vt = (rt + r) & 0x1f;
        for (unsigned e = 0; e < elems_per_reg; e++) {
            unsigned dst_offset = (e * num_regs + r) * elem_bytes;
            unsigned src_offset = e * elem_bytes;
            memcpy(&buf[dst_offset], &cpu->fp[vt].b[src_offset], elem_bytes);
        }
    }

    // Write all bytes to guest memory (bulk write via host pointer)
    if (PGOFFSET(addr) + total_bytes <= PAGE_SIZE) {
        char *ptr = __tlb_write_ptr(tlb, addr);
        if (ptr == NULL) return -1;
        memcpy(ptr, buf, total_bytes);
    } else {
        if (!__tlb_write_cross_page(tlb, addr, (char *)buf, total_bytes))
            return -1;
    }
    return 0;
}
// The helpers gadgets call, each with its recovery point (HELPER_GUARD).
__no_instrument int c_load64(struct tlb *tlb, addr_t addr, uint64_t *out) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_load64_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load32(struct tlb *tlb, addr_t addr, uint32_t *out) {
    HELPER_GUARD(4, (void) 0, -1);
    int result = c_load32_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load16(struct tlb *tlb, addr_t addr, uint16_t *out) {
    HELPER_GUARD(2, (void) 0, -1);
    int result = c_load16_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load8(struct tlb *tlb, addr_t addr, uint8_t *out) {
    HELPER_GUARD(1, (void) 0, -1);
    int result = c_load8_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load32_sx(struct tlb *tlb, addr_t addr, int64_t *out) {
    HELPER_GUARD(4, (void) 0, -1);
    int result = c_load32_sx_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load16_sx64(struct tlb *tlb, addr_t addr, int64_t *out) {
    HELPER_GUARD(2, (void) 0, -1);
    int result = c_load16_sx64_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load16_sx32(struct tlb *tlb, addr_t addr, int32_t *out) {
    HELPER_GUARD(2, (void) 0, -1);
    int result = c_load16_sx32_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load8_sx64(struct tlb *tlb, addr_t addr, int64_t *out) {
    HELPER_GUARD(1, (void) 0, -1);
    int result = c_load8_sx64_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_load8_sx32(struct tlb *tlb, addr_t addr, int32_t *out) {
    HELPER_GUARD(1, (void) 0, -1);
    int result = c_load8_sx32_body(tlb, addr, out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_store64(struct tlb *tlb, addr_t addr, uint64_t value) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_store64_body(tlb, addr, value);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_store32(struct tlb *tlb, addr_t addr, uint32_t value) {
    HELPER_GUARD(4, (void) 0, -1);
    int result = c_store32_body(tlb, addr, value);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_store16(struct tlb *tlb, addr_t addr, uint16_t value) {
    HELPER_GUARD(2, (void) 0, -1);
    int result = c_store16_body(tlb, addr, value);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_store8(struct tlb *tlb, addr_t addr, uint8_t value) {
    HELPER_GUARD(1, (void) 0, -1);
    int result = c_store8_body(tlb, addr, value);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_atomic_rmw(struct tlb *tlb, addr_t addr, uint64_t value, uint32_t size, uint32_t op, uint64_t *old_out) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_atomic_rmw_body(tlb, addr, value, size, op, old_out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_atomic_cas(struct tlb *tlb, addr_t addr, uint64_t expected, uint64_t desired, uint32_t size, uint64_t *old_out) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_atomic_cas_body(tlb, addr, expected, desired, size, old_out);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_stxr_cas(struct tlb *tlb, addr_t addr, uint64_t expected_val, uint64_t new_val, uint32_t size) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_stxr_cas_body(tlb, addr, expected_val, new_val, size);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_ldp64(struct tlb *tlb, addr_t addr, uint64_t *val1, uint64_t *val2) {
    HELPER_GUARD(16, (void) 0, -1);
    int result = c_ldp64_body(tlb, addr, val1, val2);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_ldp32(struct tlb *tlb, addr_t addr, uint32_t *val1, uint32_t *val2) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_ldp32_body(tlb, addr, val1, val2);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_stp64(struct tlb *tlb, addr_t addr, uint64_t val1, uint64_t val2) {
    HELPER_GUARD(16, (void) 0, -1);
    int result = c_stp64_body(tlb, addr, val1, val2);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_stp32(struct tlb *tlb, addr_t addr, uint32_t val1, uint32_t val2) {
    HELPER_GUARD(8, (void) 0, -1);
    int result = c_stp32_body(tlb, addr, val1, val2);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_stxp_pair(struct tlb *tlb, addr_t addr, uint64_t expected_lo, uint64_t expected_hi, uint64_t new_lo, uint64_t new_hi, uint32_t size) {
    HELPER_GUARD(16, (void) 0, -1);
    int result = c_stxp_pair_body(tlb, addr, expected_lo, expected_hi, new_lo, new_hi, size);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_casp_pair(struct tlb *tlb, addr_t addr, uint64_t *old_lo, uint64_t *old_hi, uint64_t new_lo, uint64_t new_hi, uint32_t size) {
    HELPER_GUARD(16, unlock(&pair_atomic_lock), -1);
    int result = c_casp_pair_body(tlb, addr, old_lo, old_hi, new_lo, new_hi, size);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_simd_load_interleaved(struct cpu_state *cpu, struct tlb *tlb, addr_t addr, uint32_t rt, uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    HELPER_GUARD(64, (void) 0, -1);
    int result = c_simd_load_interleaved_body(cpu, tlb, addr, rt, num_regs, elem_size, Q);
    HELPER_UNGUARD();
    return result;
}

__no_instrument int c_simd_store_interleaved(struct cpu_state *cpu, struct tlb *tlb, addr_t addr, uint32_t rt, uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    HELPER_GUARD(64, (void) 0, -1);
    int result = c_simd_store_interleaved_body(cpu, tlb, addr, rt, num_regs, elem_size, Q);
    HELPER_UNGUARD();
    return result;
}
#endif
