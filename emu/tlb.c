#include <string.h>
#include "emu/cpu.h"
#include "emu/tlb.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "kernel/fs.h"
#include "util/sync.h"
#include "asbestos/frame.h"
#if defined(__aarch64__)
#include <stdlib.h>
#include <ucontext.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1 << 8)
#endif
#endif
#include "platform/host_context_aarch64.h"
#endif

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

// The guest accesses of the C memory helpers (emu/tlb_access.S): the PC of
// each instruction that may fault, and where such a fault resumes.
extern const uintptr_t ish_access_fixups[], ish_access_fixups_end[];
void ish_access_fault(void);

// Reads no thread-local and allocates nothing: the handlers call it first.
bool ish_fetch_fault_fixup(void *context) {
    ucontext_t *uc = context;
    if (uc == NULL)
        return false;
    uint64_t pc = host_ctx_aarch64_pc(uc);
    if (pc == (uint64_t) (uintptr_t) ish_fetch_u32) {
        host_ctx_aarch64_set_pc(uc, (uint64_t) (uintptr_t) ish_fetch_u32_fault);
        return true;
    }
    for (const uintptr_t *fixup = ish_access_fixups; fixup < ish_access_fixups_end; fixup++) {
        if (*fixup == pc) {
            host_ctx_aarch64_set_pc(uc, (uint64_t) (uintptr_t) ish_access_fault);
            return true;
        }
    }
    return false;
}

size_t ish_access_fixup_count(void) {
    return (size_t) (ish_access_fixups_end - ish_access_fixups);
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

size_t ish_access_fixup_count(void) {
    return 0;
}
#endif

void tlb_refresh(struct tlb *tlb, struct mmu *mmu) {
    if (tlb->mmu == mmu && tlb->mmu_serial == mmu->serial) {
        // The block cache and the return cache stay when mappings change:
        // unmapping a page retires its blocks, and a retired block is never
        // entered from a cache (rules 1 to 5 in asbestos.h).
        if (tlb->mem_changes != __atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST)) {
            tlb->dirty_page = TLB_PAGE_EMPTY;
            tlb_catch_up(tlb);
        }
        return;
    }

    // Another address space: its blocks are not ours.
    memset(tlb->block_cache, 0, sizeof(tlb->block_cache));
    tlb->block_cache_gen = 0;
    free(tlb->frame);
    tlb->frame = NULL;

    tlb->mmu = mmu;
    tlb->mmu_serial = mmu->serial;
    tlb->dirty_page = TLB_PAGE_EMPTY;
    memset(tlb->used, 0xff, sizeof(tlb->used)); // also for a new TLB, all zeros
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
    for (unsigned i = 0; i < sizeof(tlb->used) / sizeof(tlb->used[0]); i++) {
        for (uint64_t groups = tlb->used[i]; groups != 0; groups &= groups - 1) {
            struct tlb_entry *entry = &tlb->entries[(i * 64 + __builtin_ctzll(groups)) * TLB_GROUP];
            for (unsigned n = 0; n < TLB_GROUP; n++)
                entry[n] = (struct tlb_entry) {.page = TLB_PAGE_EMPTY, .page_if_writable = TLB_PAGE_EMPTY};
        }
        tlb->used[i] = 0;
    }
}

void tlb_catch_up(struct tlb *tlb) {
    struct mmu *mmu = tlb->mmu;
    uint64_t from = tlb->mem_changes, to = __atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST);
    if (from == to)
        return;
    // Past this many pages, dropping everything costs less.
    pages_t room = TLB_SIZE / 8;
    for (uint64_t change = from + 1; change != to + 1; change++) {
        const struct mmu_change *c = &mmu->changed[change % MMU_CHANGES_KEPT];
        if (c->change != change || c->pages > room) {
            tlb_flush(tlb);
            return;
        }
        room -= c->pages;
        // Whatever the entry of the slot is for: at worst another page is
        // looked up again.
        for (page_t page = c->start; page < c->start + c->pages; page++) {
            addr_t addr = page << PAGE_BITS;
            tlb->entries[TLB_INDEX(addr)] = (struct tlb_entry) {.page = TLB_PAGE_EMPTY, .page_if_writable = TLB_PAGE_EMPTY};
        }
    }
    tlb->mem_changes = to;
}

void tlb_free(struct tlb *tlb) {
#ifdef GUEST_ARM64
    tlb_detach(tlb);
#endif
    if (tlb->frame != NULL)
        free(tlb->frame);
    free(tlb);
}

// Guest memory accesses of the C helpers below (emu/tlb_access.S). Each
// takes a host pointer from the TLB and returns false, instead of ending the
// process, when the host faults there: a page of a file mapping past the
// file's end, or of a file truncated meanwhile (by another guest thread or
// process, or another app). The fault handlers resume such a fault through
// a fix-up table (ish_fetch_fault_fixup), so nothing is armed per call and
// there is no window between a check and the access.
bool ish_load32(const void *guest, uint32_t *out);
bool ish_load64(const void *guest, uint64_t *out);
bool ish_store32(void *guest, uint32_t value);
bool ish_store64(void *guest, uint64_t value);
bool ish_copy_in(void *dst, const void *guest, size_t n);
bool ish_copy_out(void *guest, const void *src, size_t n);
bool ish_zero(void *guest, size_t n);
typedef bool ish_rmw_fn(void *guest, uint64_t value, unsigned op, uint64_t *old);
typedef bool ish_cas_fn(void *guest, uint64_t expected, uint64_t desired, uint64_t *old);
bool ish_cas128_lse(void *guest, uint64_t expected_lo, uint64_t expected_hi,
        uint64_t desired_lo, uint64_t desired_hi, uint64_t old[2]);
bool ish_cas128_llsc(void *guest, uint64_t expected_lo, uint64_t expected_hi,
        uint64_t desired_lo, uint64_t desired_hi, uint64_t old[2]);
#if defined(__aarch64__)
ish_rmw_fn ish_rmw8_lse, ish_rmw16_lse, ish_rmw32_lse, ish_rmw64_lse;
ish_rmw_fn ish_rmw8_llsc, ish_rmw16_llsc, ish_rmw32_llsc, ish_rmw64_llsc;
ish_cas_fn ish_cas8_lse, ish_cas16_lse, ish_cas32_lse, ish_cas64_lse;
ish_cas_fn ish_cas8_llsc, ish_cas16_llsc, ish_cas32_llsc, ish_cas64_llsc;
#endif

// The low `bytes` bytes of a value, and their sign-extension.
static inline uint64_t width_mask(unsigned bytes) {
    return bytes >= 8 ? ~(uint64_t) 0 : ((uint64_t) 1 << (bytes * 8)) - 1;
}
static inline int64_t width_signed(uint64_t value, unsigned bytes) {
    unsigned shift = 64 - bytes * 8;
    return (int64_t) (value << shift) >> shift;
}

// LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN, SWP (op 0-8)
// at a width: the new value from the old one.
static uint64_t rmw_apply(unsigned op, uint64_t old, uint64_t value, unsigned bytes) {
    uint64_t mask = width_mask(bytes);
    old &= mask;
    value &= mask;
    switch (op) {
        case 0: return (old + value) & mask;
        case 1: return old & ~value;
        case 2: return old ^ value;
        case 3: return old | value;
        case 4: return width_signed(old, bytes) > width_signed(value, bytes) ? old : value;
        case 5: return width_signed(old, bytes) < width_signed(value, bytes) ? old : value;
        case 6: return old > value ? old : value;
        case 7: return old < value ? old : value;
        default: return value;
    }
}

#if !defined(__aarch64__)
// Hosts other than AArch64 run no guest code; plain accesses for the code
// that links these helpers there.
bool ish_load32(const void *guest, uint32_t *out) { memcpy(out, guest, 4); return true; }
bool ish_load64(const void *guest, uint64_t *out) { memcpy(out, guest, 8); return true; }
bool ish_store32(void *guest, uint32_t value) { memcpy(guest, &value, 4); return true; }
bool ish_store64(void *guest, uint64_t value) { memcpy(guest, &value, 8); return true; }
bool ish_copy_in(void *dst, const void *guest, size_t n) { memcpy(dst, guest, n); return true; }
bool ish_copy_out(void *guest, const void *src, size_t n) { memcpy(guest, src, n); return true; }
bool ish_zero(void *guest, size_t n) { memset(guest, 0, n); return true; }
#define GENERIC_RMW(bits) \
    static bool ish_rmw##bits(void *guest, uint64_t value, unsigned op, uint64_t *old) { \
        uint##bits##_t *p = guest, cur = __atomic_load_n(p, __ATOMIC_SEQ_CST); \
        while (!__atomic_compare_exchange_n(p, &cur, (uint##bits##_t) rmw_apply(op, cur, value, bits / 8), \
                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {} \
        *old = cur; \
        return true; \
    } \
    static bool ish_cas##bits(void *guest, uint64_t expected, uint64_t desired, uint64_t *old) { \
        uint##bits##_t cur = (uint##bits##_t) expected; \
        __atomic_compare_exchange_n((uint##bits##_t *) guest, &cur, (uint##bits##_t) desired, \
                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
        *old = cur; \
        return true; \
    }
GENERIC_RMW(8) GENERIC_RMW(16) GENERIC_RMW(32) GENERIC_RMW(64)
#undef GENERIC_RMW
bool ish_cas128_llsc(void *guest, uint64_t expected_lo, uint64_t expected_hi,
        uint64_t desired_lo, uint64_t desired_hi, uint64_t old[2]) {
    __uint128_t cur = ((__uint128_t) expected_hi << 64) | expected_lo;
    __atomic_compare_exchange_n((__uint128_t *) guest, &cur, ((__uint128_t) desired_hi << 64) | desired_lo,
            false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    old[0] = (uint64_t) cur;
    old[1] = (uint64_t) (cur >> 64);
    return true;
}
#define ish_cas128_lse ish_cas128_llsc
static ish_rmw_fn *const rmw_lse[4] = {ish_rmw8, ish_rmw16, ish_rmw32, ish_rmw64};
static ish_cas_fn *const cas_lse[4] = {ish_cas8, ish_cas16, ish_cas32, ish_cas64};
#define rmw_llsc rmw_lse
#define cas_llsc cas_lse
static const bool host_lse = false;
#else
static ish_rmw_fn *const rmw_lse[4] = {ish_rmw8_lse, ish_rmw16_lse, ish_rmw32_lse, ish_rmw64_lse};
static ish_rmw_fn *const rmw_llsc[4] = {ish_rmw8_llsc, ish_rmw16_llsc, ish_rmw32_llsc, ish_rmw64_llsc};
static ish_cas_fn *const cas_lse[4] = {ish_cas8_lse, ish_cas16_lse, ish_cas32_lse, ish_cas64_lse};
static ish_cas_fn *const cas_llsc[4] = {ish_cas8_llsc, ish_cas16_llsc, ish_cas32_llsc, ish_cas64_llsc};

// Whether the host has the ARMv8.1 atomic instructions (LSE). iOS 15 still
// runs on ARMv8.0 devices (A9 to A11), which have only exclusive pairs.
// ISH_HOST_ATOMICS=llsc selects the exclusive-pair accessors on any host,
// so that a test run covers them too.
static bool host_lse;
__attribute__((constructor)) static void host_lse_init(void) {
    const char *force = getenv("ISH_HOST_ATOMICS");
    if (force != NULL && strcmp(force, "llsc") == 0)
        return;
#if defined(__APPLE__)
    int value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname("hw.optional.arm.FEAT_LSE", &value, &size, NULL, 0) != 0) {
        value = 0;
        size = sizeof(value);
        if (sysctlbyname("hw.optional.armv8_1_atomics", &value, &size, NULL, 0) != 0)
            value = 0;
    }
    host_lse = value != 0;
#elif defined(__linux__)
    host_lse = (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
#endif
}
#endif

// A helper's fault at addr: the guest gets SIGBUS or SIGSEGV there.
static inline bool fault_at(struct tlb *tlb, addr_t addr) {
    tlb->segfault_addr = addr;
    return false;
}
static inline int helper_fault(struct tlb *tlb, addr_t addr) {
    tlb->segfault_addr = addr;
    return -1;
}

bool __tlb_read_cross_page(struct tlb *tlb, addr_t addr, char *value, unsigned size) {
    PROF_ADD(PROF_TLB_CROSS_PAGE, 1);
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    addr_t page2 = (PAGE(addr) + 1) << PAGE_BITS;
    char *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL)
        return false;
    if (!ish_copy_in(value, ptr1, part1))
        return fault_at(tlb, addr);
    char *ptr2 = __tlb_read_ptr(tlb, page2);
    if (ptr2 == NULL)
        return false;
    if (!ish_copy_in(value + part1, ptr2, size - part1))
        return fault_at(tlb, page2);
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
        if (*ptr2 == NULL) {
            // A first page past the end of its file is translated, and
            // faults on the host: then it is the one to report.
            uint32_t probe;
            if (!ish_fetch_u32((const void *) ((uintptr_t) *ptr1 & ~(uintptr_t) 3), &probe))
                return fault_at(tlb, addr);
            return false;
        }
        if (tlb->mem_changes == changes || attempt >= 8)
            return true;
    }
}

// A store that faults on its second page has written its first part. The
// Arm architecture does not make such a store all-or-nothing: a store made
// of several accesses (unaligned across pages, a pair, a vector structure)
// that takes a synchronous data abort may have written some of its bytes,
// and Linux on hardware leaves them written too.
bool __tlb_write_cross_page(struct tlb *tlb, addr_t addr, const char *value, unsigned size) {
    PROF_ADD(PROF_TLB_CROSS_PAGE, 1);
    char *ptr1, *ptr2;
    if (!tlb_write_pair(tlb, addr, &ptr1, &ptr2))
        return false;
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    if (!ish_copy_out(ptr1, value, part1))
        return fault_at(tlb, addr);
    if (!ish_copy_out(ptr2, value + part1, size - part1))
        return fault_at(tlb, (PAGE(addr) + 1) << PAGE_BITS);
    return true;
}

bool __tlb_zero(struct tlb *tlb, addr_t addr, unsigned size) {
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    if (part1 >= size) {
        char *ptr1 = __tlb_write_ptr(tlb, addr);
        if (ptr1 == NULL)
            return false;
        if (!ish_zero(ptr1, size))
            return fault_at(tlb, addr);
        return true;
    }

    char *ptr1, *ptr2;
    if (!tlb_write_pair(tlb, addr, &ptr1, &ptr2))
        return false;
    if (!ish_zero(ptr1, part1))
        return fault_at(tlb, addr);
    if (!ish_zero(ptr2, size - part1))
        return fault_at(tlb, (PAGE(addr) + 1) << PAGE_BITS);
    return true;
}

// n bytes (n <= PAGE_SIZE) of guest memory at addr, in or across pages.
// False with segfault_addr set when a page is unmapped or faults.
static bool guest_read(struct tlb *tlb, addr_t addr, void *buf, unsigned n) {
    if (PGOFFSET(addr) + n > PAGE_SIZE)
        return __tlb_read_cross_page(tlb, addr, buf, n);
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL)
        return false;
    if (!ish_copy_in(buf, ptr, n))
        return fault_at(tlb, addr);
    return true;
}

static bool guest_write(struct tlb *tlb, addr_t addr, const void *buf, unsigned n) {
    if (PGOFFSET(addr) + n > PAGE_SIZE)
        return __tlb_write_cross_page(tlb, addr, buf, n);
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return false;
    if (!ish_copy_out(ptr, buf, n))
        return fault_at(tlb, addr);
    return true;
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
        tlb_catch_up(tlb);
        gen = tlb->mem_changes;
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

    unsigned group = TLB_INDEX(addr) / TLB_GROUP;
    tlb->used[group / 64] |= (uint64_t) 1 << (group % 64);
    struct tlb_entry *tlb_ent = &tlb->entries[TLB_INDEX(addr)];
    tlb_ent->page = TLB_PAGE(addr);
    tlb_ent->data_minus_addr = (uintptr_t) ptr - TLB_PAGE(addr);
#ifdef GUEST_ARM64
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
 * C memory helpers for ARM64 guest gadgets. Every guest access goes through
 * an accessor (emu/tlb_access.S), so a host fault there becomes the helper's
 * fault result.
 *
 * Loads return the value through 'out'. Loads and stores return 0 on
 * success, -1 on a fault (tlb->segfault_addr is the guest address to report).
 */

// One lock for the operations emulated in C: the CASP pair and atomics the
// host refuses (misaligned, or across a page).
static lock_t pair_atomic_lock = LOCK_INITIALIZER;

// Aligned accesses that fit in their page take one accessor; others go
// through guest_read/guest_write (unaligned, or across a page).
#define C_LOAD(name, type, bits, convert) \
    __no_instrument int name(struct tlb *tlb, addr_t addr, type *out) { \
        uint##bits##_t value; \
        if (!guest_read(tlb, addr, &value, sizeof(value))) \
            return -1; \
        *out = convert; \
        return 0; \
    }
C_LOAD(c_load8, uint8_t, 8, value)
C_LOAD(c_load16, uint16_t, 16, value)
C_LOAD(c_load32_sx, int64_t, 32, (int64_t) (int32_t) value)
C_LOAD(c_load16_sx64, int64_t, 16, (int64_t) (int16_t) value)
C_LOAD(c_load16_sx32, int32_t, 16, (int32_t) (int16_t) value)
C_LOAD(c_load8_sx64, int64_t, 8, (int64_t) (int8_t) value)
C_LOAD(c_load8_sx32, int32_t, 8, (int32_t) (int8_t) value)
#undef C_LOAD

__no_instrument int c_load64(struct tlb *tlb, addr_t addr, uint64_t *out) {
    if ((addr & 7) == 0) {
        void *ptr = __tlb_read_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        return ish_load64(ptr, out) ? 0 : helper_fault(tlb, addr);
    }
    return guest_read(tlb, addr, out, 8) ? 0 : -1;
}

__no_instrument int c_load32(struct tlb *tlb, addr_t addr, uint32_t *out) {
    if ((addr & 3) == 0) {
        void *ptr = __tlb_read_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        return ish_load32(ptr, out) ? 0 : helper_fault(tlb, addr);
    }
    return guest_read(tlb, addr, out, 4) ? 0 : -1;
}

#define C_STORE(name, type) \
    __no_instrument int name(struct tlb *tlb, addr_t addr, type value) { \
        return guest_write(tlb, addr, &value, sizeof(value)) ? 0 : -1; \
    }
C_STORE(c_store16, uint16_t)
C_STORE(c_store8, uint8_t)
#undef C_STORE

__no_instrument int c_store64(struct tlb *tlb, addr_t addr, uint64_t value) {
    if ((addr & 7) == 0) {
        void *ptr = __tlb_write_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        return ish_store64(ptr, value) ? 0 : helper_fault(tlb, addr);
    }
    return guest_write(tlb, addr, &value, 8) ? 0 : -1;
}

__no_instrument int c_store32(struct tlb *tlb, addr_t addr, uint32_t value) {
    if ((addr & 3) == 0) {
        void *ptr = __tlb_write_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        return ish_store32(ptr, value) ? 0 : helper_fault(tlb, addr);
    }
    return guest_write(tlb, addr, &value, 4) ? 0 : -1;
}

// IC IVAU: the guest modified code at `addr` and is invalidating its icache.
// Drop any translated blocks for that page so the new code gets retranslated.
// Without this, a store through an already-writable TLB entry (which never
// takes the mem_ptr write-miss path that calls asbestos_invalidate_page)
// leaves stale translations running — JSC's in-place JIT repatching breaks.
__no_instrument void c_ic_ivau(struct tlb *tlb, addr_t addr) {
    extern void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
#ifdef ISH_PROFILE_COUNTERS
    extern __thread int asbestos_invalidate_cause;
    extern __thread addr_t asbestos_invalidate_line;
    PROF_ADD(PROF_INV_ICACHE_FLUSHES, 1);
    asbestos_invalidate_cause = 2;
    asbestos_invalidate_line = addr & ~(addr_t) 63;
#endif
    asbestos_invalidate_page(tlb->mmu->asbestos, PAGE(addr));
#ifdef ISH_PROFILE_COUNTERS
    asbestos_invalidate_cause = 0;
#endif
}

// An atomic the host instruction cannot do (misaligned, so refused by the
// host or across a page), emulated under pair_atomic_lock: atomic against
// the other emulated ones only, as for CASP below. A host with the ARMv8.4
// LSE2 extension does misaligned atomics within 16 bytes itself, so only
// what it refuses comes here.
static int locked_rmw(struct tlb *tlb, addr_t addr, uint64_t value, unsigned bytes,
                      unsigned op, uint64_t *old_out) {
    uint64_t old = 0;
    int result = -1;
    lock(&pair_atomic_lock);
    if (guest_read(tlb, addr, &old, bytes)) {
        uint64_t updated = rmw_apply(op, old, value, bytes);
        if (guest_write(tlb, addr, &updated, bytes)) {
            *old_out = old;
            result = 0;
        }
    }
    unlock(&pair_atomic_lock);
    return result;
}

static int locked_cas(struct tlb *tlb, addr_t addr, uint64_t expected, uint64_t desired,
                      unsigned bytes, uint64_t *old_out) {
    uint64_t old = 0;
    int result = -1;
    lock(&pair_atomic_lock);
    if (guest_read(tlb, addr, &old, bytes)) {
        result = 0;
        if (old == (expected & width_mask(bytes)) && !guest_write(tlb, addr, &desired, bytes))
            result = -1;
        if (result == 0)
            *old_out = old;
    }
    unlock(&pair_atomic_lock);
    return result;
}

// Atomic memory operations (LSE): LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP
// (op 0-8) at size 0-3 (8 to 64 bits). Return: 0 on success, -1 on a fault.
__no_instrument int c_atomic_rmw(struct tlb *tlb, addr_t addr, uint64_t value,
                                 uint32_t size, uint32_t op, uint64_t *old_out) {
    if (old_out == NULL || size > 3 || op > 8)
        return helper_fault(tlb, addr);
    unsigned bytes = 1u << size;
    if (PGOFFSET(addr) + bytes > PAGE_SIZE)
        return locked_rmw(tlb, addr, value, bytes, op, old_out);
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    if ((host_lse ? rmw_lse : rmw_llsc)[size](ptr, value, op, old_out))
        return 0;
    if (addr & (bytes - 1))
        return locked_rmw(tlb, addr, value, bytes, op, old_out);
    return helper_fault(tlb, addr);
}

// Compare-and-swap at size 0-3: 0 with *old_out the value found (the swap
// happened when it equals expected at the width), -1 on a fault.
static int atomic_cas(struct tlb *tlb, addr_t addr, uint64_t expected, uint64_t desired,
                      uint32_t size, uint64_t *old_out) {
    unsigned bytes = 1u << size;
    if (PGOFFSET(addr) + bytes > PAGE_SIZE)
        return locked_cas(tlb, addr, expected, desired, bytes, old_out);
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    if ((host_lse ? cas_lse : cas_llsc)[size](ptr, expected, desired, old_out))
        return 0;
    if (addr & (bytes - 1))
        return locked_cas(tlb, addr, expected, desired, bytes, old_out);
    return helper_fault(tlb, addr);
}

// Atomic compare-and-swap (CAS/CASA/CASL/CASAL)
// Return: 0 on success, -1 on a fault or an unsupported size
__no_instrument int c_atomic_cas(struct tlb *tlb, addr_t addr, uint64_t expected,
                                 uint64_t desired, uint32_t size, uint64_t *old_out) {
    if (old_out == NULL || size > 3)
        return helper_fault(tlb, addr);
    return atomic_cas(tlb, addr, expected, desired, size, old_out);
}

// STXR atomic compare-and-swap helper for LDXR/STXR emulation.
// Compares memory at addr with expected_val, if equal stores new_val.
// Returns 0 on success (CAS succeeded), 1 on failure (CAS lost race),
// or -1 on a fault.
__no_instrument int c_stxr_cas(struct tlb *tlb, addr_t addr,
                               uint64_t expected_val, uint64_t new_val,
                               uint32_t size) {
    if (size > 3)
        return helper_fault(tlb, addr);
    uint64_t old;
    if (atomic_cas(tlb, addr, expected_val, new_val, size, &old) < 0)
        return -1;
    return old == (expected_val & width_mask(1u << size)) ? 0 : 1;
}

// LDP/LDXP helpers: two loads. Return: 0 on success, -1 on a fault.
__no_instrument int c_ldp64(struct tlb *tlb, addr_t addr, uint64_t *val1, uint64_t *val2) {
    if (c_load64(tlb, addr, val1) < 0)
        return -1;
    return c_load64(tlb, addr + 8, val2);
}

__no_instrument int c_ldp32(struct tlb *tlb, addr_t addr, uint32_t *val1, uint32_t *val2) {
    if (c_load32(tlb, addr, val1) < 0)
        return -1;
    return c_load32(tlb, addr + 4, val2);
}

// STP: both words translated for writing first, then two stores. The
// second can fault after the first was written: an STP is two single-copy
// atomic accesses, and the architecture leaves the first written when the
// second takes a data abort (see __tlb_write_cross_page).
__no_instrument int c_stp64(struct tlb *tlb, addr_t addr, uint64_t val1, uint64_t val2) {
    if (__tlb_write_ptr(tlb, addr) == NULL || __tlb_write_ptr(tlb, addr + 8) == NULL)
        return -1;
    if (c_store64(tlb, addr, val1) < 0)
        return -1;
    return c_store64(tlb, addr + 8, val2);
}

__no_instrument int c_stp32(struct tlb *tlb, addr_t addr, uint32_t val1, uint32_t val2) {
    if (__tlb_write_ptr(tlb, addr) == NULL || __tlb_write_ptr(tlb, addr + 4) == NULL)
        return -1;
    if (c_store32(tlb, addr, val1) < 0)
        return -1;
    return c_store32(tlb, addr + 4, val2);
}

// STXP/STLXP pair compare-and-store helper: one compare-and-swap of the
// whole pair, so it is all-or-nothing.
// Returns 0 on success, 1 on exclusive-store failure, -1 on fault.
__no_instrument int c_stxp_pair(struct tlb *tlb, addr_t addr,
                                uint64_t expected_lo, uint64_t expected_hi,
                                uint64_t new_lo, uint64_t new_hi,
                                uint32_t size) {
    if (size == 2) {
        if (addr & 7)
            return helper_fault(tlb, addr);
        uint64_t expected = (uint32_t)expected_lo |
                ((uint64_t)(uint32_t)expected_hi << 32);
        uint64_t desired = (uint32_t)new_lo |
                ((uint64_t)(uint32_t)new_hi << 32);
        uint64_t old;
        if (atomic_cas(tlb, addr, expected, desired, 3, &old) < 0)
            return -1;
        return old == expected ? 0 : 1;
    }

    if (size == 3) {
        if (addr & 0xf)
            return helper_fault(tlb, addr);
        void *ptr = __tlb_write_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        uint64_t old[2];
        if (!(host_lse ? ish_cas128_lse : ish_cas128_llsc)(ptr, expected_lo, expected_hi, new_lo, new_hi, old))
            return helper_fault(tlb, addr);
        return old[0] == expected_lo && old[1] == expected_hi ? 0 : 1;
    }

    return helper_fault(tlb, addr);
}

// CASP/CASPA/CASPL/CASPAL helper. *old_lo/*old_hi enter with the expected
// pair and are replaced with the actual memory pair, matching AArch64 CASP
// writeback semantics. Returns 0 on a valid access, -1 on a fault.
//
// Emulated under pair_atomic_lock with one read and, on a match, one write
// of the whole pair. An aligned pair lies in one page, so the write can
// fail only if that page lost its host memory after the read (the file was
// truncated): its contents are gone then, and a fault before any byte
// reached the guest. The lock is released on every path.
__no_instrument int c_casp_pair(struct tlb *tlb, addr_t addr,
                                uint64_t *old_lo, uint64_t *old_hi,
                                uint64_t new_lo, uint64_t new_hi,
                                uint32_t size) {
    if ((size != 2 && size != 3) || (size == 3 && (addr & 0xf)))
        return helper_fault(tlb, addr);
    unsigned bytes = 2u << size;  // the whole pair
    union { uint32_t w[2]; uint64_t d[2]; } cur, want;
    int result = -1;

    lock(&pair_atomic_lock);
    // In a page (always, when aligned), translated for writing: the
    // instruction needs write permission whether or not the pair matches.
    bool in_page = PGOFFSET(addr) + bytes <= PAGE_SIZE;
    void *ptr = NULL;
    bool read;
    if (in_page) {
        ptr = __tlb_write_ptr(tlb, addr);
        read = ptr != NULL && (ish_copy_in(&cur, ptr, bytes) || fault_at(tlb, addr));
    } else {
        read = guest_read(tlb, addr, &cur, bytes);
    }
    if (read) {
        uint64_t lo = size == 2 ? cur.w[0] : cur.d[0];
        uint64_t hi = size == 2 ? cur.w[1] : cur.d[1];
        bool match = size == 2 ? lo == (uint32_t) *old_lo && hi == (uint32_t) *old_hi
                : lo == *old_lo && hi == *old_hi;
        bool written = true;
        if (match) {
            if (size == 2) {
                want.w[0] = (uint32_t) new_lo;
                want.w[1] = (uint32_t) new_hi;
            } else {
                want.d[0] = new_lo;
                want.d[1] = new_hi;
            }
            written = in_page ? (ish_copy_out(ptr, &want, bytes) || fault_at(tlb, addr))
                    : guest_write(tlb, addr, &want, bytes);
        }
        if (written) {
            *old_lo = lo;
            *old_hi = hi;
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
// The registers change only after the whole load succeeded.
__no_instrument int c_simd_load_interleaved(struct cpu_state *cpu, struct tlb *tlb,
                                             addr_t addr, uint32_t rt, uint32_t num_regs,
                                             uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size;
    unsigned elems_per_reg = (Q ? 16 : 8) / elem_bytes;
    unsigned total_bytes = num_regs * elems_per_reg * elem_bytes;
    if (total_bytes > 64 || num_regs > 4 || elem_size > 3)
        return helper_fault(tlb, addr);

    uint8_t buf[64];
    if (!guest_read(tlb, addr, buf, total_bytes))
        return -1;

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
// Across a page, a fault on the second page leaves the first part written
// (see __tlb_write_cross_page).
__no_instrument int c_simd_store_interleaved(struct cpu_state *cpu, struct tlb *tlb,
                                              addr_t addr, uint32_t rt, uint32_t num_regs,
                                              uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size;
    unsigned elems_per_reg = (Q ? 16 : 8) / elem_bytes;
    unsigned total_bytes = num_regs * elems_per_reg * elem_bytes;
    if (total_bytes > 64 || num_regs > 4 || elem_size > 3)
        return helper_fault(tlb, addr);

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

    return guest_write(tlb, addr, buf, total_bytes) ? 0 : -1;
}
#endif
