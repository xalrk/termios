#ifndef TLB_H
#define TLB_H

#include <string.h>
#include "emu/mmu.h"
#include "debug.h"

struct tlb_entry {
    page_t page;
    page_t page_if_writable;
    uintptr_t data_minus_addr;
#ifdef GUEST_ARM64
    // mmu->changes when this entry was made, for debugging: what decides
    // whether entries may be used is tlb->mem_changes.
    // Occupies the former 32-byte padding slot (JIT indexes entries by lsl #5).
    uintptr_t gen;
#endif
};
#define TLB_BITS 13  // 8192 entries
#define TLB_SIZE (1 << TLB_BITS)
#define TLB_GROUP 16 // entries that tlb_flush wipes together
struct fiber_block;
struct fiber_frame;

struct tlb {
    struct mmu *mmu;
    page_t dirty_page;
    // Every entry is right as of this value of mmu->changes.
    uint64_t mem_changes;
#ifdef GUEST_ARM64
    // ORed into inline lookup pages: bit 48 cannot match a guest page.
    uint64_t stale;
#endif
    // this is basically one of the return values of tlb_handle_miss, tlb_{read,write}, and __tlb_{read,write}_cross_page
    // yes, this sucks
    addr_t segfault_addr;

    struct tlb_entry entries[TLB_SIZE];

    // Persistent block cache across syscalls (avoids re-lookup after every interrupt)
    // Size defined by FIBER_CACHE_SIZE in asbestos.h
    struct fiber_block *block_cache[1 << 14];  // must match FIBER_CACHE_SIZE
    unsigned block_cache_gen; // tracks asbestos->invalidate_gen for invalidation

    // Persistent fiber_frame (avoids malloc/free + ret_cache zeroing per syscall)
    struct fiber_frame *frame;
#ifdef GUEST_ARM64
    struct mmu *attached;
    struct list tlbs_link;
#endif
    uint64_t mmu_serial; // mmu->serial
    // A bit for each group of entries that has had one since it was last
    // wiped. A thread that has touched little then loses little time to a
    // flush, which happens again and again in a program with many threads.
    uint64_t used[TLB_SIZE / TLB_GROUP / 64];
};

#define TLB_INDEX(addr) ((((addr >> PAGE_BITS) ^ (addr >> (PAGE_BITS + TLB_BITS))) & (TLB_SIZE - 1)))
#ifdef GUEST_ARM64
#define TLB_PAGE(addr) ((addr) & 0xfffffffffffff000ULL)
#else
#define TLB_PAGE(addr) ((addr) & 0xfffff000)
#endif
#define TLB_PAGE_EMPTY 1
void tlb_refresh(struct tlb *tlb, struct mmu *mmu);
#ifdef GUEST_ARM64
#define TLB_STALE (1ull << 48)
// Caller owns the mm and holds its read lock throughout the guest quantum.
void tlb_attach(struct tlb *tlb, struct mmu *mmu);
void tlb_detach(struct tlb *tlb);
void mmu_tlbs_stale(struct mmu *mmu);
#endif
void tlb_free(struct tlb *tlb);
void tlb_flush(struct tlb *tlb);
// Drops the entries of the pages whose mappings have changed since
// tlb->mem_changes. Call with the address space locked for reading.
void tlb_catch_up(struct tlb *tlb);
void *tlb_handle_miss(struct tlb *tlb, addr_t addr, int type);

forceinline __no_instrument void *__tlb_read_ptr(struct tlb *tlb, addr_t addr) {
    struct tlb_entry entry = tlb->entries[TLB_INDEX(addr)];
    if (entry.page == TLB_PAGE(addr)
#ifdef GUEST_ARM64
        // Coherence: reject a hit when another thread changed a mapping
        // since the entries were known to be right (CoW/munmap advanced
        // mmu->changes). tlb_handle_miss drops those that are not.
        && tlb->mem_changes == __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE)
#endif
    ) {
        void *address = (void *) (entry.data_minus_addr + addr);
        return address;
    }
    return tlb_handle_miss(tlb, addr, MEM_READ);
}
bool __tlb_read_cross_page(struct tlb *tlb, addr_t addr, char *out, unsigned size);
// Reads the 4 bytes at a host pointer into guest memory; false when the
// host faults there (a file mapping past its file's end, a file truncated
// while mapped): the fault adapters call ish_fetch_fault_fixup, which makes
// the load return false instead of ending the process. For the translator's
// instruction fetch and the kernel's probes, outside guest code.
bool ish_fetch_u32(const void *ptr, uint32_t *out);
// From a SIGBUS/SIGSEGV handler: true when the fault was ish_fetch_u32's
// load or a guest access of a C memory helper (emu/tlb_access.S), which then
// returns false. Reads no thread-local and allocates nothing.
bool ish_fetch_fault_fixup(void *context);
// The number of helper instructions ish_fetch_fault_fixup recovers.
size_t ish_access_fixup_count(void);

forceinline __no_instrument bool tlb_read(struct tlb *tlb, addr_t addr, void *out, unsigned size) {
    if (PGOFFSET(addr) > PAGE_SIZE - size)
        return __tlb_read_cross_page(tlb, addr, out, size);
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL)
        return false;
    memcpy(out, ptr, size);
    return true;
}

// An instruction fetch for the translator: a fault on the host reads as
// an unreadable page, as for an unmapped one.
forceinline __no_instrument bool tlb_read_insn(struct tlb *tlb, addr_t addr, uint32_t *out) {
    if (PGOFFSET(addr) > PAGE_SIZE - 4)
        return tlb_read(tlb, addr, out, 4);
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL)
        return false;
    return ish_fetch_u32(ptr, out);
}

// C-level write watchpoint: detect stores that bypass assembly write_prep
#define ENABLE_C_WRITE_WATCHPOINT 1
extern volatile addr_t g_watch_page_val;
void c_watch_write_hit(addr_t addr, const char *caller);

forceinline __no_instrument void *__tlb_write_ptr(struct tlb *tlb, addr_t addr) {
#ifdef ENABLE_C_WRITE_WATCHPOINT
    if (g_watch_page_val && (addr & ~0xfffULL) == g_watch_page_val) {
        c_watch_write_hit(addr, __func__);
    }
#endif
    struct tlb_entry entry = tlb->entries[TLB_INDEX(addr)];
    if (entry.page_if_writable == TLB_PAGE(addr)
#ifdef GUEST_ARM64
        && tlb->mem_changes == __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE)
#endif
    ) {
        tlb->dirty_page = TLB_PAGE(addr);
        void *address = (void *) (entry.data_minus_addr + addr);
        return address;
    }
    return tlb_handle_miss(tlb, addr, MEM_WRITE);
}
bool __tlb_write_cross_page(struct tlb *tlb, addr_t addr, const char *value, unsigned size);
bool __tlb_zero(struct tlb *tlb, addr_t addr, unsigned size);
forceinline __no_instrument bool tlb_write(struct tlb *tlb, addr_t addr, const void *value, unsigned size) {
    if (PGOFFSET(addr) > PAGE_SIZE - size)
        return __tlb_write_cross_page(tlb, addr, value, size);
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return false;
    memcpy(ptr, value, size);
    return true;
}

#endif
