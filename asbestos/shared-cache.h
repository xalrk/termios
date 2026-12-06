#ifndef ASBESTOS_SHARED_CACHE_H
#define ASBESTOS_SHARED_CACHE_H
#include <stdbool.h>
#include <stdint.h>
#include "asbestos/asbestos.h"
#include "asbestos/gen.h"

// Translation cache shared by every address space of one emulator; see the
// comment at the top of shared-cache.c.

enum xcache_mode {
    XCACHE_OFF,
    XCACHE_ON,     // reuse translations
    XCACHE_VERIFY, // translate anyway, compare with the cached translation, abort on a difference
    XCACHE_CENSUS, // translate anyway, compare and count, never abort (measurement)
};

// How to rebuild a translated block from its code words: the words of the
// stream that point into the block itself (gen_end) and its chain slots.
struct xcache_layout {
    unsigned size;           // code words
    unsigned jump_ip[2];     // word index of each chain slot, 0: none
    unsigned block_patch_ip; // word holding the block's own address, 0: none
    unsigned ic_count;       // internal-continue words, each &code[target]
    unsigned ic_patch[GEN_INTERNAL_CONTINUE_MAX];
    unsigned ic_target[GEN_INTERNAL_CONTINUE_MAX];
};

// Read once, from ISH_ARM64_SHARED_CACHE. Always XCACHE_OFF with the native
// backend (ISH_JIT) and while a guest-PC or high-bit trace is on.
enum xcache_mode xcache_mode(void);

// True when the guest page of addr is part of a file mapping; only those
// blocks are looked up and kept. Caller holds the address space's mem->lock
// for reading.
bool xcache_file_backed(struct tlb *tlb, addr_t addr);

// A fresh private block equal to the translation a compile of ip would
// produce now, or NULL. Compares every guest word the cached translation
// read with the words in guest memory now. Caller holds asbestos->lock,
// with compiling raised for ip's page (the same window as a compile).
// *other_space: the translation came from another address space.
struct fiber_block *xcache_lookup(addr_t ip, struct tlb *tlb, uint64_t serial, bool *other_space);

// Keep a fresh translation (before fiber_insert changes any chain slot).
void xcache_insert(const struct fiber_block *block, const struct xcache_layout *layout,
                   const struct gen_record *rec, uint64_t serial);

// True when copy (from xcache_lookup) is word for word the block that fresh
// is, apart from the words that point into each block itself.
bool xcache_same(const struct fiber_block *fresh, const struct xcache_layout *layout,
                 const struct fiber_block *copy);

// Statistics (ISH_ARM64_SHARED_CACHE_STATS=1), kept by the caller too.
bool xcache_stats_enabled(void);
enum xcache_stat {
    XS_LOOKUPS, XS_HITS, XS_HITS_OTHER_SPACE, XS_MISSES, XS_NOT_FILE, XS_UNUSABLE,
    XS_INSERTS, XS_EVICTIONS, XS_COMPILED, XS_COMPILE_NS, XS_HIT_COMPILE_NS,
    XS_LOOKUP_HIT_NS, XS_LOOKUP_MISS_NS, XS_INSERT_NS, XS_CODE_WORDS, XS_HIT_CODE_WORDS,
    XS_GUEST_WORDS, XS_SAME, XS_DIFFERENT,
    XS_COUNT
};
void xcache_stat_add(enum xcache_stat stat, uint64_t value);
uint64_t xcache_now_ns(void);
void xcache_stats_dump(void);

#endif
