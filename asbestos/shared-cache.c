// Translation cache shared across guest processes.
//
// All guest processes of one emulator are threads of one host process, and
// each address space has its own block cache (struct asbestos). A process
// that runs code another process already ran translates it again, for
// example a shell or a coreutil started for each command. This table keeps
// the gadget stream of each
// block translated from a file mapping and gives a private copy to the next
// address space that needs a block at the same guest address with the same
// guest instruction words.
//
// Key and validity. A translation is a function of the block's start address,
// the guest words the generator fetched and settings fixed at start-up
// (gadget addresses, ISH_ARM64_INTERNAL_CONTINUE*): guest addresses (return
// addresses, branch targets, the PC of a faulting instruction) are baked into
// operands, and nothing else of the process is read. gen.c records every
// word fetched (struct gen_record). An entry is found by its start address
// and used only when each recorded word is equal in guest memory now: an
// exact comparison, not a hash. No file identity is needed: a file replaced
// on disk, another file mapped at the same address, a page written by the
// guest or remapped all change the words or fail the fetch, and the block is
// translated afresh. A translation that saw a failed fetch is not kept (its
// stream depends on the mapping, not on bytes).
//
// Position. With the start address in the key nothing in a stream is
// relocated. The guest kernel places mappings without randomisation
// (find_hole_for_elf, pt_find_hole), so the same program with the same
// libraries lands at the same addresses in every process. A different layout
// is a miss, never a wrong block. The words that point into the block itself
// (the BL/BLR self pointer, internal-continue targets) are rebuilt from the
// recorded layout; chain slots start unchained, holding their fake IPs,
// exactly as gen_end leaves a fresh block.
//
// Ownership. A copy is an ordinary private block: fiber_insert links it into
// the address space's hash, page lists and page filter, and chaining,
// invalidation (stores, IC IVAU, mprotect, munmap), retirement and freeing
// treat it like any other. The table holds no pointer into an address space
// and is never invalidated: entries are checked when used.
//
// Bound. ISH_ARM64_SHARED_CACHE_MIB (default 32) MiB of entries, oldest
// evicted first, and at most XC_VARIANTS entries per start address. Only file
// mappings are kept, so a guest JIT's code does not churn the table.
//
// Locking. xc_lock guards the hash and the age list only. It is a leaf: no
// lock is taken and no guest memory read while it is held. A lookup takes a
// reference on its candidates under it, then compares guest memory and copies
// without it; an evicted entry is freed by its last reference. Lookups and
// inserts run in the caller's compile window (asbestos->lock held, compiling
// raised for the page), so the guest words they compare or record are
// covered by the same handshake with asbestos_invalidate_page as a compile's
// own fetches.
//
// Modes (ISH_ARM64_SHARED_CACHE, read once): unset or 0 off; 1 reuse; verify
// reuse after comparing each copy with a fresh translation, aborting on a
// difference; census translate always, compare and count. Counters with
// ISH_ARM64_SHARED_CACHE_STATS=1 (printk's descriptor) or =PATH.
//
// Status: a measurement tool, off by default, not a speed-up. Measured on
// GitHub's ubuntu-24.04-arm runners (Neoverse-N2) with the profile guest of
// tests/profile, runs 47679674607 (census, timing) and 47680112197 (perf):
//  - Translation is 22-33 % of the wall time of shell and coreutils loops and
//    of `bun -e`, but 2-5 % of git, rg and `node -e`, which spend their time
//    in system calls and compute. A process translates 1.9 k (sh) to 73 k
//    (node) blocks of about 6 guest instructions and 14 stream words each.
//  - 52-99 % of those blocks had been translated before by another process
//    at the same address from the same words; 1.5 M cached translations
//    compared with fresh ones were all identical.
//  - The generator is fast: 370-550 ns per block. A hit costs 220-640 ns:
//    the entry, its guest words and its stream are cold in the host's caches,
//    and the copy still needs its own allocation, header and links. With the
//    cache on, the same binary was 3-7 % slower on shell, coreutils, git and
//    rg loops and 23-38 % slower on `bun -e` and `node -e`.
// Copies are needed because chain slots and the self pointers live inside
// the stream; sharing streams read-only between address spaces would need
// them moved out of the stream, a change to every branch gadget.

#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "asbestos/shared-cache.h"
#include "emu/tlb.h"
#include "kernel/memory.h"
#include "util/list.h"
#include "util/sync.h"

#define XC_HASH_BITS 15
#define XC_VARIANTS 4
#define XC_DEFAULT_MIB 32

struct xc_entry {
    struct xc_entry *hash_next;
    struct list age; // on xc_age, oldest first
    _Atomic unsigned refs; // one for the table while linked, one per lookup in progress
    addr_t addr;
    addr_t end_addr;
    uint64_t serial; // address space that translated it
    struct xcache_layout layout;
    unsigned guest_words; // gen_record.end
    size_t bytes;
    uint64_t *mask;
    uint32_t *words;
    unsigned long *code; // gen_end's stream, self pointers zero
    unsigned long storage[];
};

static pthread_once_t xc_once = PTHREAD_ONCE_INIT;
static enum xcache_mode xc_mode_value;
static bool xc_stats;
static const char *xc_stats_path; // NULL: printk's descriptor or stderr
static size_t xc_cap;
static lock_t xc_lock;
static struct xc_entry **xc_hash;
static struct list xc_age;
static size_t xc_bytes;
static size_t xc_entries;
static _Atomic uint64_t xc_counters[XS_COUNT];

static void xc_init(void) {
    const char *env = getenv("ISH_ARM64_SHARED_CACHE");
    xc_mode_value = XCACHE_OFF;
    if (env != NULL) {
        if (strcmp(env, "1") == 0 || strcmp(env, "on") == 0)
            xc_mode_value = XCACHE_ON;
        else if (strcmp(env, "verify") == 0)
            xc_mode_value = XCACHE_VERIFY;
        else if (strcmp(env, "census") == 0)
            xc_mode_value = XCACHE_CENSUS;
    }
    const char *stats = getenv("ISH_ARM64_SHARED_CACHE_STATS");
    xc_stats = stats != NULL && stats[0] != '\0' && strcmp(stats, "0") != 0;
    if (xc_stats && strcmp(stats, "1") != 0)
        xc_stats_path = stats;
    // Also from exit(), in case init's exit hook did not print them.
    if (xc_stats)
        atexit(xcache_stats_dump);
    size_t mib = XC_DEFAULT_MIB;
    const char *cap = getenv("ISH_ARM64_SHARED_CACHE_MIB");
    if (cap != NULL && cap[0] != '\0')
        mib = strtoul(cap, NULL, 10);
    xc_cap = mib << 20;
    if (xc_cap == 0)
        xc_mode_value = XCACHE_OFF;
    lock_init(&xc_lock);
    list_init(&xc_age);
    if (xc_mode_value != XCACHE_OFF) {
        xc_hash = calloc((size_t) 1 << XC_HASH_BITS, sizeof(*xc_hash));
        if (xc_hash == NULL)
            xc_mode_value = XCACHE_OFF;
    }
}

enum xcache_mode xcache_mode(void) {
#ifdef ISH_JIT
    // Native blocks carry machine code and links the copy does not rebuild.
    return XCACHE_OFF;
#else
    pthread_once(&xc_once, xc_init);
    // Trace gadgets are emitted from settings that can change at run time.
    if (g_trace_guest_pc || g_trace_highbits)
        return XCACHE_OFF;
    return xc_mode_value;
#endif
}

bool xcache_stats_enabled(void) {
    pthread_once(&xc_once, xc_init);
    return xc_stats;
}

void xcache_stat_add(enum xcache_stat stat, uint64_t value) {
    if (xc_stats)
        atomic_fetch_add_explicit(&xc_counters[stat], value, memory_order_relaxed);
}

uint64_t xcache_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000u + (uint64_t) ts.tv_nsec;
}

bool xcache_file_backed(struct tlb *tlb, addr_t addr) {
    if (tlb == NULL || tlb->mmu == NULL)
        return false;
    struct mem *mem = container_of(tlb->mmu, struct mem, mmu);
    struct pt_entry *pt = mem_pt(mem, PAGE(addr));
    return pt != NULL && pt->data != NULL && pt->data->fd != NULL;
}

static inline size_t xc_bucket(addr_t addr) {
    return (size_t) (((uint64_t) addr * 0x9e3779b97f4a7c15ull) >> (64 - XC_HASH_BITS));
}

static void xc_put(struct xc_entry *e) {
    if (atomic_fetch_sub_explicit(&e->refs, 1, memory_order_acq_rel) == 1)
        free(e);
}

// Under xc_lock: unlink e from the hash and the age list, and drop the
// table's reference.
static void xc_unlink(struct xc_entry *e) {
    struct xc_entry **link = &xc_hash[xc_bucket(e->addr)];
    while (*link != NULL && *link != e)
        link = &(*link)->hash_next;
    if (*link == e)
        *link = e->hash_next;
    list_remove(&e->age);
    xc_bytes -= e->bytes;
    xc_entries--;
    xcache_stat_add(XS_EVICTIONS, 1);
    xc_put(e);
}

static bool xc_guest_matches(const struct xc_entry *e, struct tlb *tlb) {
    for (unsigned i = 0; i < e->guest_words; i++) {
        if (!(e->mask[i / 64] & (UINT64_C(1) << (i % 64))))
            continue;
        uint32_t word;
        if (!tlb_read_insn(tlb, e->addr + 4 * (addr_t) i, &word) || word != e->words[i])
            return false;
    }
    return true;
}

static struct fiber_block *xc_build(const struct xc_entry *e) {
    const struct xcache_layout *l = &e->layout;
    struct fiber_block *block = malloc(sizeof(*block) + l->size * sizeof(block->code[0]));
    if (block == NULL)
        return NULL;
    memset(block, 0, sizeof(*block));
    memcpy(block->code, e->code, l->size * sizeof(block->code[0]));
    block->addr = e->addr;
    block->end_addr = e->end_addr;
    block->used = l->size;
    // As gen_end does for a fresh block.
    for (int i = 0; i <= 1; i++) {
        if (l->jump_ip[i] != 0) {
            block->jump_ip[i] = &block->code[l->jump_ip[i]];
            block->old_jump_ip[i] = *block->jump_ip[i];
            block->jump_ip_is_fake[i] = true;
        } else {
            block->jump_ip[i] = NULL;
            block->jump_ip_is_fake[i] = false;
        }
        list_init(&block->jumps_from[i]);
        list_init(&block->jumps_from_links[i]);
        list_init(&block->page[i]);
    }
    if (l->block_patch_ip != 0)
        block->code[l->block_patch_ip] = (unsigned long) block;
    for (unsigned i = 0; i < l->ic_count; i++)
        block->code[l->ic_patch[i]] = (unsigned long) &block->code[l->ic_target[i]];
    block->hash_next = NULL;
    block->is_jetsam = false;
    return block;
}

struct fiber_block *xcache_lookup(addr_t ip, struct tlb *tlb, uint64_t serial, bool *other_space) {
    struct xc_entry *cand[XC_VARIANTS * 2];
    unsigned n = 0;
    lock(&xc_lock);
    for (struct xc_entry *e = xc_hash[xc_bucket(ip)]; e != NULL && n < XC_VARIANTS * 2; e = e->hash_next) {
        if (e->addr != ip)
            continue;
        atomic_fetch_add_explicit(&e->refs, 1, memory_order_relaxed);
        cand[n++] = e;
    }
    unlock(&xc_lock);
    struct fiber_block *block = NULL;
    for (unsigned i = 0; i < n; i++) {
        if (block == NULL && xc_guest_matches(cand[i], tlb)) {
            block = xc_build(cand[i]);
            *other_space = cand[i]->serial != serial;
        }
        xc_put(cand[i]);
    }
    return block;
}

void xcache_insert(const struct fiber_block *block, const struct xcache_layout *layout,
                   const struct gen_record *rec, uint64_t serial) {
    if (rec->unusable || rec->end == 0 || rec->base != block->addr)
        return;
    unsigned mask_words = (rec->end + 63) / 64;
    size_t mask_bytes = mask_words * sizeof(uint64_t);
    size_t words_bytes = ((rec->end * sizeof(uint32_t)) + 7) & ~(size_t) 7;
    size_t code_bytes = layout->size * sizeof(unsigned long);
    size_t bytes = sizeof(struct xc_entry) + mask_bytes + words_bytes + code_bytes;
    if (bytes > xc_cap)
        return;
    struct xc_entry *e = malloc(bytes);
    if (e == NULL)
        return;
    char *p = (char *) e->storage;
    e->mask = (uint64_t *) p;
    e->words = (uint32_t *) (p + mask_bytes);
    e->code = (unsigned long *) (p + mask_bytes + words_bytes);
    memcpy(e->mask, rec->mask, mask_bytes);
    if (rec->end % 64 != 0)
        e->mask[mask_words - 1] &= (UINT64_C(1) << (rec->end % 64)) - 1;
    memcpy(e->words, rec->words, rec->end * sizeof(uint32_t));
    memcpy(e->code, block->code, code_bytes);
    if (layout->block_patch_ip != 0)
        e->code[layout->block_patch_ip] = 0;
    for (unsigned i = 0; i < layout->ic_count; i++)
        e->code[layout->ic_patch[i]] = 0;
    e->addr = block->addr;
    e->end_addr = block->end_addr;
    e->serial = serial;
    e->layout = *layout;
    e->guest_words = rec->end;
    e->bytes = bytes;
    atomic_init(&e->refs, 1);

    lock(&xc_lock);
    // Same start address: drop an entry for the same words (two address
    // spaces translated it at once), and the oldest beyond XC_VARIANTS.
    struct xc_entry *same_addr[XC_VARIANTS * 2];
    unsigned n = 0;
    struct xc_entry *dup = NULL;
    for (struct xc_entry *o = xc_hash[xc_bucket(e->addr)]; o != NULL; o = o->hash_next) {
        if (o->addr != e->addr)
            continue;
        if (o->guest_words == e->guest_words &&
                memcmp(o->mask, e->mask, mask_bytes) == 0 &&
                memcmp(o->words, e->words, e->guest_words * sizeof(uint32_t)) == 0)
            dup = o;
        if (n < XC_VARIANTS * 2)
            same_addr[n++] = o;
    }
    if (dup != NULL) {
        unlock(&xc_lock);
        free(e);
        return;
    }
    // The hash chain holds newest first, so the last ones are the oldest.
    while (n >= XC_VARIANTS)
        xc_unlink(same_addr[--n]);
    while (xc_bytes + bytes > xc_cap && !list_empty(&xc_age))
        xc_unlink(list_first_entry(&xc_age, struct xc_entry, age));
    struct xc_entry **bucket = &xc_hash[xc_bucket(e->addr)];
    e->hash_next = *bucket;
    *bucket = e;
    list_add_tail(&xc_age, &e->age);
    xc_bytes += bytes;
    xc_entries++;
    unlock(&xc_lock);
    xcache_stat_add(XS_INSERTS, 1);
}

// The first differences are written to stderr, for the verify and census
// modes' logs.
static bool xc_differs(const struct fiber_block *fresh, const char *what, long index,
                       unsigned long want, unsigned long got) {
    static _Atomic unsigned reported;
    if (atomic_fetch_add_explicit(&reported, 1, memory_order_relaxed) < 20)
        fprintf(stderr, "ARM64_SHARED_CACHE difference at %#llx-%#llx: %s %ld fresh %#lx cached %#lx\n",
                (unsigned long long) fresh->addr, (unsigned long long) fresh->end_addr, what, index, want, got);
    return false;
}

bool xcache_same(const struct fiber_block *fresh, const struct xcache_layout *l,
                 const struct fiber_block *copy) {
    if (fresh->end_addr != copy->end_addr)
        return xc_differs(fresh, "end", 0, fresh->end_addr, copy->end_addr);
    if (fresh->addr != copy->addr || l->size != copy->used)
        return xc_differs(fresh, "size", 0, l->size, copy->used);
    for (int i = 0; i <= 1; i++) {
        if ((fresh->jump_ip[i] == NULL) != (copy->jump_ip[i] == NULL))
            return xc_differs(fresh, "slot", i, (unsigned long) fresh->jump_ip[i], (unsigned long) copy->jump_ip[i]);
        if (fresh->jump_ip[i] != NULL &&
                (fresh->jump_ip[i] - fresh->code != copy->jump_ip[i] - copy->code ||
                 fresh->old_jump_ip[i] != copy->old_jump_ip[i] ||
                 fresh->jump_ip_is_fake[i] != copy->jump_ip_is_fake[i]))
            return xc_differs(fresh, "slot", i, fresh->old_jump_ip[i], copy->old_jump_ip[i]);
    }
    for (unsigned i = 0; i < l->size; i++) {
        unsigned long want = fresh->code[i];
        if (i == l->block_patch_ip && i != 0) {
            if (want != (unsigned long) fresh)
                return xc_differs(fresh, "self word", i, want, copy->code[i]);
            want = (unsigned long) copy;
        }
        for (unsigned k = 0; k < l->ic_count; k++) {
            if (i == l->ic_patch[k])
                want = (unsigned long) &copy->code[l->ic_target[k]];
        }
        if (copy->code[i] != want)
            return xc_differs(fresh, "word", i, fresh->code[i], copy->code[i]);
    }
    return true;
}

void xcache_stats_dump(void) {
    static atomic_bool dumped;
    if (!xcache_stats_enabled() || atomic_exchange(&dumped, true))
        return;
    static const char *names[XS_COUNT] = {
        [XS_LOOKUPS] = "lookups", [XS_HITS] = "hits", [XS_HITS_OTHER_SPACE] = "hits_other_space",
        [XS_MISSES] = "misses", [XS_NOT_FILE] = "not_file", [XS_UNUSABLE] = "unusable",
        [XS_INSERTS] = "inserts", [XS_EVICTIONS] = "evictions", [XS_COMPILED] = "compiled",
        [XS_COMPILE_NS] = "compile_ns", [XS_HIT_COMPILE_NS] = "hit_compile_ns",
        [XS_LOOKUP_HIT_NS] = "lookup_hit_ns", [XS_LOOKUP_MISS_NS] = "lookup_miss_ns",
        [XS_INSERT_NS] = "insert_ns", [XS_CODE_WORDS] = "code_words", [XS_HIT_CODE_WORDS] = "hit_code_words",
        [XS_GUEST_WORDS] = "guest_words", [XS_SAME] = "same", [XS_DIFFERENT] = "different",
    };
    static const char *modes[] = {"off", "on", "verify", "census"};
    lock(&xc_lock);
    size_t entries = xc_entries, bytes = xc_bytes;
    unlock(&xc_lock);
    char line[1024];
    int len = snprintf(line, sizeof(line), "ARM64_SHARED_CACHE mode=%s entries=%zu bytes=%zu",
                       modes[xc_mode_value], entries, bytes);
    for (int i = 0; i < XS_COUNT && len > 0 && (size_t) len < sizeof(line); i++)
        len += snprintf(line + len, sizeof(line) - len, " %s=%llu", names[i],
                        (unsigned long long) atomic_load_explicit(&xc_counters[i], memory_order_relaxed));
    if (len <= 0 || (size_t) len >= sizeof(line) - 1)
        return;
    line[len++] = '\n';
    // When init exits, its descriptors (and with them the host's stderr)
    // may already be closed; printk keeps a copy at 666 in the command-line
    // build (main.c).
    int fd = -1;
    if (xc_stats_path != NULL)
        fd = open(xc_stats_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    else if (fcntl(666, F_GETFD) != -1)
        fd = dup(666);
    if (fd < 0)
        fd = dup(STDERR_FILENO);
    if (fd < 0)
        return;
    ssize_t written = write(fd, line, (size_t) len);
    (void) written;
    close(fd);
}
