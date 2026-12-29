#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <stdatomic.h>
#include <sched.h>

#define DEFAULT_CHANNEL memory
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/signal.h"
#include "kernel/memory.h"
#include "asbestos/asbestos.h"
#include "kernel/vdso.h"
#include "kernel/task.h"
#include "kernel/resource.h"
#include "fs/fd.h"

// increment the change count
static void mem_changed(struct mem *mem);
static void mem_range_changed(struct mem *mem, page_t start, pages_t pages);
static void mem_counts_changed(struct mem *mem);
static struct mmu_ops mem_mmu_ops;

_Atomic int max_map_count = 65530; // fs/proc/sys.c

#include "kernel/mm.h"
#include "kernel/memory_policy.h"
#include "platform/platform.h"
#include "emu/tlb.h"

// Fault diagnostics, printed only with ISH_TRACE_FAULTS=1.
extern volatile bool g_trace_faults;
long lazydiag_anon_pages(void);

static void reacquire_read_after_failed_jit_upgrade(wrlock_t *lock) {
    // glibc rwlocks are writer-preferred in util/sync.h. If a JIT thread
    // releases its read lock, fails trywrlock, then blocks in rdlock while a
    // non-JIT fault handler is queued for write, both sides can deadlock. Spin
    // with tryrdlock instead so the queued writer can acquire and release.
    while (!read_wrtrylock(lock))
        sched_yield();
}



// ============================================================
// ARM64: 4-level page table for 48-bit address space
// ============================================================

void mem_init(struct mem *mem) {
    mem->pgdir = calloc(1, sizeof(struct pt_node));
    mem->pgdir_used = 0;
    mem->reservations = NULL;
    mem->grows_down = false;
    mem->extents = mem->first_extents;
    mem->extent_count = 0;
    mem->extent_capacity = sizeof(mem->first_extents) / sizeof(mem->first_extents[0]);
    mem->deferred = NULL;
    mem->deferred_capacity = 0;
    atomic_init(&mem->deferred_count, 0);
    mem->mmu.ops = &mem_mmu_ops;
    mem->mmu.asbestos = asbestos_new(&mem->mmu);
    mem->mmu.changes = 0;
    memset(mem->mmu.changed, 0, sizeof(mem->mmu.changed));
    static _Atomic uint64_t next_serial;
    mem->mmu.serial = atomic_fetch_add_explicit(&next_serial, 1, memory_order_relaxed) + 1;
#ifdef GUEST_ARM64
    lock_init(&mem->mmu.tlbs_lock);
    list_init(&mem->mmu.tlbs);
#endif
    wrlock_init(&mem->lock);
    lock_init(&mem->map_lock);
    lock_init(&mem->vm_counts_lock);
    mem->vm_counts_changes = 0;
    mem->vm_counts_first_writes = 0;
    mem->first_writes = 0;
}

static page_t page_range_end(page_t start, pages_t pages) {
    if (pages == 0)
        return start;
    if (start >= MEM_PAGES || pages > MEM_PAGES - start)
        return MEM_PAGES;
    return start + pages;
}

// --- Taken places ---
//
// Called with map_lock held, or mem->lock held for writing.

// The first run that ends after page.
static size_t extent_find(struct mem *mem, page_t page) {
    size_t lo = 0, hi = mem->extent_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (mem->extents[mid].end > page)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

// Makes room for one run at i. False when there is no memory for it.
static bool extent_open(struct mem *mem, size_t i) {
    if (mem->extent_count == mem->extent_capacity) {
        size_t capacity = mem->extent_capacity * 2;
        struct mem_extent *more = malloc(capacity * sizeof(*more));
        if (more == NULL)
            return false;
        memcpy(more, mem->extents, mem->extent_count * sizeof(*more));
        if (mem->extents != mem->first_extents)
            free(mem->extents);
        mem->extents = more;
        mem->extent_capacity = capacity;
    }
    memmove(&mem->extents[i + 1], &mem->extents[i], (mem->extent_count - i) * sizeof(*mem->extents));
    mem->extent_count++;
    return true;
}

static void extents_add(struct mem *mem, page_t start, page_t end) {
    if (start >= end)
        return;
    // The first run that the new one overlaps or touches.
    size_t i = start == 0 ? 0 : extent_find(mem, start - 1), j = i;
    while (j < mem->extent_count && mem->extents[j].start <= end)
        j++;
    if (i == j) {
        if (extent_open(mem, i)) {
            mem->extents[i] = (struct mem_extent) {start, end};
        } else if (i > 0) {
            // No memory: the run before takes the pages between too.
            mem->extents[i - 1].end = end;
        } else {
            mem->extents[0].start = start;
        }
        return;
    }
    if (start < mem->extents[i].start)
        mem->extents[i].start = start;
    if (end < mem->extents[j - 1].end)
        end = mem->extents[j - 1].end;
    if (end > mem->extents[i].end)
        mem->extents[i].end = end;
    memmove(&mem->extents[i + 1], &mem->extents[j], (mem->extent_count - j) * sizeof(*mem->extents));
    mem->extent_count -= j - i - 1;
}

static void extents_remove(struct mem *mem, page_t start, page_t end) {
    size_t i = extent_find(mem, start);
    if (i < mem->extent_count && mem->extents[i].start < start) {
        struct mem_extent whole = mem->extents[i];
        if (whole.end > end) {
            // Without memory for the second part, all of it stays taken.
            if (extent_open(mem, i + 1)) {
                mem->extents[i].end = start;
                mem->extents[i + 1] = (struct mem_extent) {end, whole.end};
            }
            return;
        }
        mem->extents[i].end = start;
        i++;
    }
    size_t j = i;
    while (j < mem->extent_count && mem->extents[j].end <= end)
        j++;
    if (j < mem->extent_count && mem->extents[j].start < end)
        mem->extents[j].start = end;
    memmove(&mem->extents[i], &mem->extents[j], (mem->extent_count - j) * sizeof(*mem->extents));
    mem->extent_count -= j - i;
}

struct mem_reservation *mem_find_reservation(struct mem *mem, page_t page) {
    for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
        if (r->pages != 0 && page >= r->start && page < page_range_end(r->start, r->pages))
            return r;
    }
    return NULL;
}

static void insert_reservation(struct mem *mem, struct mem_reservation *res,
        page_t start, pages_t pages, unsigned flags) {
    res->start = start;
    res->pages = pages;
    res->flags = flags | P_ANONYMOUS;
    res->next = mem->reservations;
    mem->reservations = res;
    extents_add(mem, start, page_range_end(start, pages));
    mem_counts_changed(mem);
}

int pt_replace_lazy(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    // Allocate first: nothing can fail once the old contents are gone.
    struct mem_reservation *res = malloc(sizeof(struct mem_reservation));
    if (res == NULL)
        return _ENOMEM;
    pt_unmap_always(mem, start, pages);
    insert_reservation(mem, res, start, pages, flags);
    return 0;
}

int pt_map_lazy(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    struct mem_reservation *res = malloc(sizeof(struct mem_reservation));
    if (res == NULL)
        return _ENOMEM;
    insert_reservation(mem, res, start, pages, flags);
    return 0;
}

// Leaves the pages marked taken. True when there were any.
static bool remove_reservations(struct mem *mem, page_t start, pages_t pages) {
    if (pages == 0)
        return false;
    struct mem_reservation **pp = &mem->reservations;
    page_t u_end = page_range_end(start, pages);
    bool changed = false;
    while (*pp) {
        struct mem_reservation *r = *pp;
        page_t r_end = page_range_end(r->start, r->pages);
        if (r->start >= u_end || r_end <= start) {
            pp = &r->next;
            continue;
        }
        changed = true;
        if (r->start >= start && r_end <= u_end) {
            *pp = r->next;
            free(r);
            continue;
        }
        if (r->start < start && r_end > u_end) {
            struct mem_reservation *tail = malloc(sizeof(struct mem_reservation));
            if (tail) {
                tail->start = u_end;
                tail->pages = r_end - u_end;
                tail->flags = r->flags;
                tail->next = r->next;
                r->pages = start - r->start;
                r->next = tail;
            }
            pp = &(tail ? tail : r)->next;
            continue;
        }
        if (r->start < start) {
            r->pages = start - r->start;
        } else {
            r->start = u_end;
            r->pages = r_end - u_end;
        }
        pp = &r->next;
    }
    return changed;
}

static int set_reservation_flags(struct mem *mem, page_t start, pages_t pages,
        unsigned flags, bool *changed) {
    if (pages == 0)
        return 0;

    page_t end = page_range_end(start, pages);
    for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
        page_t r_end = page_range_end(r->start, r->pages);
        if (r->start >= end || r_end <= start)
            continue;

        page_t overlap_start = r->start > start ? r->start : start;
        page_t overlap_end = r_end < end ? r_end : end;
        pages_t before = overlap_start - r->start;
        pages_t overlap = overlap_end - overlap_start;
        pages_t after = r_end - overlap_end;
        unsigned old_flags = r->flags;
        unsigned new_flags = flags | (old_flags & (P_ANONYMOUS | P_FORKED));

        if (new_flags == old_flags) continue;
        if (before && after) {
            struct mem_reservation *middle = malloc(sizeof(struct mem_reservation));
            struct mem_reservation *tail = malloc(sizeof(struct mem_reservation));
            if (middle == NULL || tail == NULL) {
                free(middle);
                free(tail);
                return _ENOMEM;
            }
            tail->start = overlap_end;
            tail->pages = after;
            tail->flags = old_flags;
            tail->next = r->next;

            middle->start = overlap_start;
            middle->pages = overlap;
            middle->flags = new_flags;
            middle->next = tail;

            r->pages = before;
            r->next = middle;
            r = tail;
        } else if (before) {
            struct mem_reservation *middle = malloc(sizeof(struct mem_reservation));
            if (middle == NULL)
                return _ENOMEM;
            middle->start = overlap_start;
            middle->pages = overlap;
            middle->flags = new_flags;
            middle->next = r->next;

            r->pages = before;
            r->next = middle;
            r = middle;
        } else if (after) {
            struct mem_reservation *tail = malloc(sizeof(struct mem_reservation));
            if (tail == NULL)
                return _ENOMEM;
            tail->start = overlap_end;
            tail->pages = after;
            tail->flags = old_flags;
            tail->next = r->next;

            r->start = overlap_start;
            r->pages = overlap;
            r->flags = new_flags;
            r->next = tail;
        } else {
            r->flags = new_flags;
        }
        *changed = true;
    }
    return 0;
}

// Direct callers also publish any prefix completed before a split failure.
int mem_set_reservation_flags(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    bool changed = false;
    int err = set_reservation_flags(mem, start, pages, flags, &changed);
    if (changed) mem_range_changed(mem, start, pages);
    return err;
}

// Recursively free page table nodes at given level
static void pt_node_free(void *node, int level) {
    if (node == NULL)
        return;
    if (level == 3) {
        // L3: array of pt_entry — just free the array
        free(node);
        return;
    }
    struct pt_node *n = node;
    for (int i = 0; i < PT_ENTRIES; i++) {
        pt_node_free(n->children[i], level + 1);
    }
    free(n);
}

void mem_destroy(struct mem *mem) {
    write_wrlock(&mem->lock);
    pt_unmap_always(mem, 0, MEM_PAGES);
    while (mem->reservations) {
        struct mem_reservation *r = mem->reservations;
        mem->reservations = r->next;
        free(r);
    }
    asbestos_free(mem->mmu.asbestos);
    mem->mmu.asbestos = NULL;
    pt_node_free(mem->pgdir, 0);
    mem->pgdir = NULL;
    free(mem->deferred);
    mem->deferred = NULL;
    mem->deferred_capacity = 0;
    if (mem->extents != mem->first_extents)
        free(mem->extents);
    mem->extents = mem->first_extents;
    mem->extent_count = 0;
    write_wrunlock(&mem->lock);
    wrlock_destroy(&mem->lock);
    mem_close_unmapped_files();
#ifdef GUEST_ARM64
    // All guest quanta/cleanup detach before their final mm_release.
    assert(list_empty(&mem->mmu.tlbs));
    pthread_mutex_destroy(&mem->mmu.tlbs_lock.m);
#endif
}

// The table of 512 entries (L3) page is in, or NULL. Tables and entries may
// be added while this runs (struct mem.lock), so each step reads the pointer
// with acquire ordering, and make_table and fill_entry store it with release
// ordering once what it points to is complete.
static struct pt_entry *table_of(struct mem *mem, page_t page) {
    struct pt_node *node = mem->pgdir;
    for (int level = 0; level < 3; level++) {
        if (node == NULL)
            return NULL;
        node = __atomic_load_n(&node->children[PT_INDEX(page, level)], __ATOMIC_ACQUIRE);
    }
    return (struct pt_entry *) node;
}

#define TABLE_BASE(page) ((page) & ~(page_t) (PT_ENTRIES - 1))

// The same, made if there is none. NULL when there is no memory for it.
static struct pt_entry *make_table(struct mem *mem, page_t page) {
    struct pt_node *node = mem->pgdir;
    for (int level = 0; level < 3; level++) {
        void **slot = &node->children[PT_INDEX(page, level)];
        void *next = __atomic_load_n(slot, __ATOMIC_RELAXED);
        if (next == NULL) {
            next = level < 2 ? calloc(1, sizeof(struct pt_node)) : calloc(PT_ENTRIES, sizeof(struct pt_entry));
            if (next == NULL)
                return NULL;
            if (level == 0)
                mem->pgdir_used++;
            __atomic_store_n(slot, next, __ATOMIC_RELEASE);
        }
        node = next;
    }
    return (struct pt_entry *) node;
}

static bool make_tables(struct mem *mem, page_t start, page_t end) {
    for (page_t page = start; page < end; page = TABLE_BASE(page) + PT_ENTRIES)
        if (make_table(mem, page) == NULL)
            return false;
    return true;
}

// Frees the table of a page, which holds no entry any more. Call with
// mem->lock held for writing: no other thread is looking at it.
static void free_table(struct mem *mem, page_t page) {
    struct pt_node *node = mem->pgdir;
    for (int level = 0; level < 2; level++)
        node = node->children[PT_INDEX(page, level)];
    void **slot = &node->children[PT_INDEX(page, 2)];
    free(*slot);
    *slot = NULL;
}

// Enters pages [start, end), whose tables exist and which have no entry.
static void fill_entries(struct mem *mem, page_t start, page_t end, struct data *data, size_t offset, unsigned flags) {
    for (page_t page = start; page < end; ) {
        struct pt_entry *table = table_of(mem, page);
        page_t stop = TABLE_BASE(page) + PT_ENTRIES;
        if (stop > end)
            stop = end;
        for (; page < stop; page++, offset += PAGE_SIZE) {
            struct pt_entry *entry = &table[PT_INDEX(page, 3)];
            entry->offset = offset;
            __atomic_store_n(&entry->flags, flags, __ATOMIC_RELAXED);
            __atomic_store_n(&entry->data, data, __ATOMIC_RELEASE);
        }
    }
}

struct pt_entry *mem_pt_present(struct mem *mem, page_t page) {
    struct pt_entry *table = table_of(mem, page);
    if (table == NULL)
        return NULL;
    struct pt_entry *entry = &table[PT_INDEX(page, 3)];
    if (__atomic_load_n(&entry->data, __ATOMIC_ACQUIRE) == NULL)
        return NULL;
    return entry;
}

// The first page from page on that has a table.
static page_t skip_empty(struct mem *mem, page_t page) {
    while (page < MEM_PAGES) {
        struct pt_node *node = mem->pgdir;
        int level = 0;
        while (level < 3 && node != NULL)
            node = __atomic_load_n(&node->children[PT_INDEX(page, level++)], __ATOMIC_ACQUIRE);
        if (node != NULL)
            break;
        // Nothing under the last node looked at: step over all it covers
        // (2^27 pages at L0, 2^18 at L1, 2^9 at L2).
        int bits = level == 0 ? PT_BITS * 4 : PT_BITS * (4 - level);
        page = ((page >> bits) + 1) << bits;
    }
    return page;
}

void mem_next_present(struct mem *mem, page_t *page) {
    *page = skip_empty(mem, *page + 1);
}

// --- Deferred pages (struct mem_deferred) ---
//
// Called with map_lock held, or mem->lock held for writing.

static page_t deferred_end(const struct mem_deferred *d) {
    return d->start + d->pages;
}

// The first run of deferred pages that ends after page.
static size_t deferred_find(struct mem *mem, page_t page) {
    size_t lo = 0, hi = atomic_load_explicit(&mem->deferred_count, memory_order_relaxed);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (deferred_end(&mem->deferred[mid]) > page)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

// The run page is in, or NULL.
static struct mem_deferred *deferred_at(struct mem *mem, page_t page) {
    size_t i = deferred_find(mem, page);
    if (i == mem->deferred_count || mem->deferred[i].start > page)
        return NULL;
    return &mem->deferred[i];
}

// Makes room for more runs.
static bool deferred_reserve(struct mem *mem, size_t more_runs) {
    if (mem->deferred_count + more_runs <= mem->deferred_capacity)
        return true;
    size_t capacity = mem->deferred_capacity ? mem->deferred_capacity * 2 : 16;
    struct mem_deferred *more = realloc(mem->deferred, capacity * sizeof(*more));
    if (more == NULL)
        return false;
    mem->deferred = more;
    mem->deferred_capacity = capacity;
    return true;
}

// Puts a run at i; deferred_reserve made room.
static void deferred_insert(struct mem *mem, size_t i, struct mem_deferred d) {
    size_t count = mem->deferred_count;
    memmove(&mem->deferred[i + 1], &mem->deferred[i], (count - i) * sizeof(d));
    mem->deferred[i] = d;
    atomic_store_explicit(&mem->deferred_count, count + 1, memory_order_release);
}

static void deferred_remove(struct mem *mem, size_t i, size_t n) {
    size_t count = mem->deferred_count;
    memmove(&mem->deferred[i], &mem->deferred[i + n], (count - i - n) * sizeof(*mem->deferred));
    // Release: a thread that reads the new count also sees the entries
    // that the run was turned into (mem_pt).
    atomic_store_explicit(&mem->deferred_count, count - n, memory_order_release);
}

// The part of a run from page on.
static struct mem_deferred deferred_tail(const struct mem_deferred *d, page_t page) {
    struct mem_deferred tail = *d;
    tail.start = page;
    tail.pages = deferred_end(d) - page;
    tail.offset += (size_t) (page - d->start) << PAGE_BITS;
    return tail;
}

// Turns pages [start, end) of the run at i into entries. With both ends
// inside the run, deferred_reserve made room. False when there is no memory
// for the tables: nothing changed.
static bool deferred_fill(struct mem *mem, size_t i, page_t start, page_t end) {
    struct mem_deferred d = mem->deferred[i];
    if (!make_tables(mem, start, end))
        return false;
    fill_entries(mem, start, end, d.data, d.offset + ((size_t) (start - d.start) << PAGE_BITS), d.flags);
    page_t d_end = deferred_end(&d);
    if (start == d.start && end == d_end) {
        deferred_remove(mem, i, 1);
    } else if (start == d.start) {
        mem->deferred[i] = deferred_tail(&d, end);
    } else {
        mem->deferred[i].pages = start - d.start;
        if (end < d_end)
            deferred_insert(mem, i + 1, deferred_tail(&d, end));
    }
    return true;
}

// Makes the entry of a deferred page, and with it those of the rest of its
// table and of the host pages they are on: a host page then never holds
// both entries and deferred pages because of this. NULL when page is not
// deferred, or there is no memory for a table.
static struct pt_entry *fill_deferred(struct mem *mem, page_t page) {
    size_t i = deferred_find(mem, page);
    if (i == mem->deferred_count || mem->deferred[i].start > page)
        return NULL;
    struct mem_deferred *d = &mem->deferred[i];
    page_t end = deferred_end(d), from = TABLE_BASE(page), to = from + PT_ENTRIES;
    pages_t per_host_page = real_page_size > PAGE_SIZE ? real_page_size / PAGE_SIZE : 1;
    pages_t first = d->offset >> PAGE_BITS;
    if (from < d->start)
        from = d->start;
    if (to > end)
        to = end;
    while (from > d->start && (first + (from - d->start)) % per_host_page != 0)
        from--;
    while (to < end && (first + (to - d->start)) % per_host_page != 0)
        to++;
    // No memory to split the run: take all of it up to here.
    if (from > d->start && to < end && !deferred_reserve(mem, 1))
        from = d->start;
    if (!deferred_fill(mem, i, from, to))
        return NULL;
    return mem_pt_present(mem, page);
}

// Every page that is not deferred has an entry, so a mapping of a huge file
// would take all the memory of the device, and more, for these alone: a 32nd
// of it is the most for one call.
pages_t mem_entries_max(void) {
    static _Atomic pages_t most;
    pages_t pages = atomic_load(&most);
    if (pages == 0) {
        struct platform_sysinfo info = platform_get_sysinfo();
        uint64_t memory = (uint64_t) info.totalram * (info.mem_unit ? info.mem_unit : 1);
        if (memory == 0)
            memory = UINT64_C(1) << 32;
        pages = memory / 32 / sizeof(struct pt_entry);
        atomic_store(&most, pages);
    }
    return pages;
}

bool mem_can_fill(struct mem *mem, page_t start, page_t end) {
    uint64_t pages = 0;
    for (size_t i = deferred_find(mem, start); i < mem->deferred_count && mem->deferred[i].start < end; i++) {
        page_t from = mem->deferred[i].start > start ? mem->deferred[i].start : start;
        page_t to = deferred_end(&mem->deferred[i]) < end ? deferred_end(&mem->deferred[i]) : end;
        pages += to - from;
    }
    return pages <= mem_entries_max();
}

// Makes the entries of all deferred pages in [start, end). False when there
// is no memory for them.
static bool fill_deferred_range(struct mem *mem, page_t start, page_t end) {
    if (!mem_can_fill(mem, start, end))
        return false;
    for (;;) {
        size_t i = deferred_find(mem, start);
        if (i == mem->deferred_count || mem->deferred[i].start >= end)
            return true;
        page_t page = mem->deferred[i].start > start ? mem->deferred[i].start : start;
        if (fill_deferred(mem, page) == NULL)
            return false;
    }
}

// Splits runs so that none reaches over start or end. Returns the first one
// inside, and their number in *n. Call with mem->lock held for writing.
static size_t deferred_carve(struct mem *mem, page_t start, page_t end, size_t *n) {
    size_t i = deferred_find(mem, start);
    for (int edge = 0; edge < 2; edge++) {
        page_t at = edge == 0 ? start : end;
        size_t cut = deferred_find(mem, at);
        if (cut == mem->deferred_count || mem->deferred[cut].start >= at)
            continue;
        struct mem_deferred whole = mem->deferred[cut];
        if (deferred_reserve(mem, 1)) {
            mem->deferred[cut].pages = at - whole.start;
            deferred_insert(mem, cut + 1, deferred_tail(&whole, at));
            continue;
        }
        // No memory for one more run: entries instead.
        if (!deferred_fill(mem, cut, whole.start, deferred_end(&whole)))
            die("no memory for a page table");
    }
    i = deferred_find(mem, start);
    size_t j = i;
    while (j < mem->deferred_count && mem->deferred[j].start < end)
        j++;
    *n = j - i;
    return i;
}

// Joins run i with the next one when the two are one run with the same flags.
static bool deferred_join(struct mem *mem, size_t i) {
    if (i + 1 >= mem->deferred_count)
        return false;
    struct mem_deferred *a = &mem->deferred[i], *b = a + 1;
    if (a->data != b->data || a->flags != b->flags || deferred_end(a) != b->start ||
            a->offset + ((size_t) a->pages << PAGE_BITS) != b->offset)
        return false;
    a->pages += b->pages;
    deferred_remove(mem, i + 1, 1);
    return true;
}

void mem_count_deferred(struct mem *mem, struct mem_vm_counts *vm) {
    lock(&mem->map_lock);
    for (size_t i = 0; i < mem->deferred_count; i++) {
        struct mem_deferred *d = &mem->deferred[i];
        vm->size += d->pages;
        if (d->flags & P_WRITE)
            vm->data += d->pages;
    }
    unlock(&mem->map_lock);
}

struct pt_entry *mem_pt(struct mem *mem, page_t page) {
    // The count first: when it says that nothing is deferred any more,
    // the entries of what was are visible to the lookup below.
    bool deferred = atomic_load_explicit(&mem->deferred_count, memory_order_acquire) != 0;
    page &= MEM_PAGES - 1; // as the tables take it: a tagged pointer's page
    struct pt_entry *entry = mem_pt_present(mem, page);
    if (entry != NULL || !deferred)
        return entry;
    lock(&mem->map_lock);
    entry = mem_pt_present(mem, page);
    if (entry == NULL)
        entry = fill_deferred(mem, page);
    unlock(&mem->map_lock);
    return entry;
}

void mem_next_page(struct mem *mem, page_t *page) {
    page_t next = *page + 1, deferred = MEM_PAGES;
    if (atomic_load_explicit(&mem->deferred_count, memory_order_acquire) != 0 &&
            next < MEM_PAGES && mem_pt_present(mem, next) == NULL) {
        lock(&mem->map_lock);
        size_t i = deferred_find(mem, next);
        if (i < mem->deferred_count)
            deferred = mem->deferred[i].start > next ? mem->deferred[i].start : next;
        unlock(&mem->map_lock);
    }
    next = skip_empty(mem, next);
    *page = next < deferred ? next : deferred;
}

// A mapped page as its entry shows it, or as it would (a deferred one).
struct page_info {
    struct data *data;
    size_t offset;
    unsigned flags;
};

// Call with mem->lock held for writing, or for reading with map_lock.
static bool page_info(struct mem *mem, page_t page, struct page_info *info) {
    struct pt_entry *entry = mem_pt_present(mem, page);
    if (entry != NULL) {
        *info = (struct page_info) {entry->data, entry->offset, pt_entry_flags(entry)};
        return true;
    }
    struct mem_deferred *d = deferred_at(mem, page);
    if (d == NULL)
        return false;
    *info = (struct page_info) {d->data, d->offset + ((size_t) (page - d->start) << PAGE_BITS), d->flags};
    return true;
}

bool mem_range_has_reservation(struct mem *mem, page_t start, pages_t size) {
    if (size == 0)
        return false;
    page_t end = page_range_end(start, size);
    if (end <= start)
        return true;
    for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
        if (r->pages == 0)
            continue;
        page_t r_end = page_range_end(r->start, r->pages);
        if (r_end <= r->start || (r->start < end && r_end > start))
            return true;
    }
    return false;
}

// Where the free pages below a taken run end: at the run, or a gap below it
// when a stack that grows down begins there.
static page_t free_below(struct mem *mem, size_t i) {
    page_t start = mem->extents[i].start;
    struct page_info info;
    if (mem->grows_down && page_info(mem, start, &info) && (info.flags & P_GROWSDOWN))
        return start > STACK_GAP_PAGES ? start - STACK_GAP_PAGES : 0;
    return start;
}

// The highest free place of that size below MMAP_HOLE_START. Call these three
// with map_lock held, or mem->lock held for writing.
static page_t find_hole_low(struct mem *mem, pages_t size) {
    const page_t bottom = MMAP_HOLE_END + 1;
    page_t top = MMAP_HOLE_START + 1; // the free pages looked at end here
    size_t i = extent_find(mem, top);
    if (i < mem->extent_count && mem->extents[i].start < top)
        top = free_below(mem, i);
    while (top > bottom) {
        page_t floor = i > 0 && mem->extents[i - 1].end > bottom ? mem->extents[i - 1].end : bottom;
        if (top > floor && top - floor >= size)
            return top - size;
        if (i == 0)
            break;
        top = free_below(mem, --i);
    }
    return BAD_PAGE;
}

// The lowest free place above 4GB, for what does not fit below: large
// arenas (heap cages, Wasm guard regions).
page_t pt_find_hole_high(struct mem *mem, pages_t size) {
    page_t page = 0x100000;
    for (size_t i = extent_find(mem, page); page < USER_ADDR_MAX_PAGE; i++) {
        page_t limit = i < mem->extent_count && mem->extents[i].start < USER_ADDR_MAX_PAGE ?
            free_below(mem, i) : USER_ADDR_MAX_PAGE;
        if (limit > page && limit - page >= size)
            return page;
        if (i >= mem->extent_count)
            break;
        page = mem->extents[i].end;
    }
    return BAD_PAGE;
}

page_t pt_find_hole(struct mem *mem, pages_t size) {
    page_t page = find_hole_low(mem, size);
    return page != BAD_PAGE ? page : pt_find_hole_high(mem, size);
}

bool pt_is_hole(struct mem *mem, page_t start, pages_t pages) {
    if (pages == 0)
        return true;
    size_t i = extent_find(mem, start);
    return i == mem->extent_count || mem->extents[i].start >= page_range_end(start, pages);
}

static bool unmap_pages(struct mem *mem, page_t start, page_t end, bool keep_tables, struct data **unused);

// Below this many pages the entries of a new mapping are made at once: that
// costs less than a microsecond, and small mappings are mostly used whole.
#define DEFER_MIN_PAGES PT_ENTRIES

static struct data *new_backing(void *memory, page_t start, pages_t pages, size_t offset) {
    // If this fails, the munmap in pt_unmap would probably fail.
    assert((uintptr_t) memory % real_page_size == 0 || memory == vdso_data);
    (void) start;

    struct data *data = malloc(sizeof(struct data));
    if (data == NULL)
        return NULL;
    *data = (struct data) {
        .data = memory,
        .size = pages * PAGE_SIZE + offset,

#if LEAK_DEBUG
        .pid = current ? current->pid : 0,
        .dest = start << PAGE_BITS,
#endif
    };
    // One reference per page, taken at once: the backing is not reachable
    // until the pages are entered, and an atomic add per page dominated the
    // cost of mapping a large range (a 128 MiB thread stack).
    atomic_init(&data->refcount, pages);
    return data;
}

// Gets the memory that entering the pages needs, for enter_pages not to fail.
// Clears *defer when they cannot be deferred.
static bool prepare_pages(struct mem *mem, page_t start, pages_t pages, bool *defer) {
    // One run, and two for the ends of runs that it may replace the middle of.
    if (*defer && !deferred_reserve(mem, 3))
        *defer = false;
    if (!*defer && pages > mem_entries_max())
        return false;
    return *defer || make_tables(mem, start, start + pages);
}

// Enters pages that are not mapped.
static void enter_pages(struct mem *mem, page_t start, pages_t pages, struct data *data, size_t offset,
        unsigned flags, bool defer) {
    if (defer)
        deferred_insert(mem, deferred_find(mem, start), (struct mem_deferred) {start, pages, data, offset, flags});
    else
        fill_entries(mem, start, start + pages, data, offset, flags);
    extents_add(mem, start, start + pages);
}

// publish=false: the caller publishes the change, or nothing can have cached
// anything of the pages because they had no entry (the lazy commit in
// mem_ptr).
static int pt_map_accounted(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset,
        unsigned flags, bool precharged, bool publish, bool defer, struct data **backing) {
    (void)precharged; // also buildable with anonymous accounting disabled
    if (memory == MAP_FAILED)
        return errno_map();
    if (start >= MEM_PAGES || pages > MEM_PAGES - start)
        return _ENOMEM;
    struct data *data = new_backing(memory, start, pages, offset);
    if (data == NULL)
        return _ENOMEM;
    if (!prepare_pages(mem, start, pages, &defer)) {
        free(data);
        return _ENOMEM;
    }

    // Nothing can fail from here on: replace what was mapped. One change is
    // published for it, and its host pages are released together.
    bool replaced = unmap_pages(mem, start, start + pages, true, NULL);
    enter_pages(mem, start, pages, data, offset, flags, defer);
#if ANON_MMAP_LIMIT_PAGES > 0
    if (!precharged && anon_page_is_charged(flags))
        atomic_fetch_add(&anon_page_count, (long)pages);
#endif
    if (publish && replaced)
        mem_range_changed(mem, start, pages);
    else if (publish)
        mem_counts_changed(mem);
    if (backing != NULL)
        *backing = data;
    return 0;
}

int pt_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags) {
    return pt_map_accounted(mem, start, pages, memory, offset, flags, false, true, false, NULL);
}

int pt_unmap(struct mem *mem, page_t start, pages_t pages) {
    struct page_info info;
    for (page_t page = start; page < start + pages; page++)
        if (!page_info(mem, page, &info))
            return -1;
    return pt_unmap_always(mem, start, pages);
}

// Host pages of an anonymous backing that no guest page uses any more are
// given back at once, so one kept page of a 64 KiB lazy window does not keep
// the other 60 KiB resident. Their offsets are never mapped again.
static void release_host_pages(uintptr_t lo, uintptr_t hi) {
    if (lo == hi)
        return;
#ifdef MADV_FREE_REUSABLE
    madvise((void *)lo, hi - lo, MADV_FREE_REUSABLE);
#else
    madvise((void *)lo, hi - lo, MADV_DONTNEED);
#endif
}

// Host pages being collected for release_host_pages, and the run of guest
// pages on one host page seen so far (pt_unmap_always).
struct unmap_state {
    struct data *run_data, *free_data;
    uintptr_t run_page, free_lo, free_hi;
    struct data **unused; // where destroyed backings go, or NULL
};

// Mapped files whose last mapping an unmap under mem->lock removed. Their
// close may be the file's last: it generates IN_CLOSE (path lookups, stats,
// the fsnotify locks) and runs the file system's close, which must not happen
// while every other thread of the process waits on the lock. They are closed
// by mem_close_unmapped_files once the lock is released.
static __thread struct fd **unmapped_files;
static __thread unsigned unmapped_count, unmapped_capacity;

static void defer_unmapped_close(struct fd *fd) {
    if (unmapped_count == unmapped_capacity) {
        unsigned grown = unmapped_capacity ? unmapped_capacity * 2 : 8;
        struct fd **more = realloc(unmapped_files, grown * sizeof(*more));
        if (more == NULL) {
            fd_close(fd); // no room: close it now, as before
            return;
        }
        unmapped_files = more;
        unmapped_capacity = grown;
    }
    unmapped_files[unmapped_count++] = fd;
}

void mem_close_unmapped_files(void) {
    if (unmapped_files == NULL)
        return;
    while (unmapped_count > 0)
        fd_close(unmapped_files[--unmapped_count]);
    free(unmapped_files);
    unmapped_files = NULL;
    unmapped_capacity = 0;
}

static void backing_destroy(struct data *data);

// Gives back count page references of a backing at once, and destroys it
// when they were the last. A destroyed backing's host pages are not released
// separately: the munmap gives them all back.
static void unmap_put_backing(struct unmap_state *st, struct data *data, uint64_t count) {
    if (data == NULL || count == 0)
        return;
    if (atomic_fetch_sub(&data->refcount, count) != count)
        return;
    if (st->free_data == data) {
        st->free_data = NULL;
        st->free_lo = st->free_hi = 0;
    }
    if (st->run_data == data)
        st->run_data = NULL;
    data->next_unused = NULL;
    if (st->unused != NULL) {
        data->next_unused = *st->unused;
        *st->unused = data;
    } else {
        mem_free_unused(data);
    }
}

void mem_free_unused(struct data *unused) {
    while (unused != NULL) {
        struct data *data = unused;
        unused = data->next_unused;
        backing_destroy(data);
    }
}

static void backing_destroy(struct data *data) {
    // vdso wasn't allocated with mmap, it's just in our data segment
    if (data->data != vdso_data) {
        if (munmap(data->data, data->size) == 0)
            ish_memory_policy_release(atomic_load(&data->policy_bytes));
    }
    if (data->fd != NULL)
        defer_unmapped_close(data->fd);
    if (data->copied_from != NULL)
        defer_unmapped_close(data->copied_from);
    free(data);
}

// Unmaps the pages, deferred ones included, and leaves them marked taken.
// True when one had an entry: something may then have been cached of it, and
// the caller publishes the change.
static bool unmap_pages(struct mem *mem, page_t start, page_t end, bool keep_tables, struct data **unused) {
    // A private anonymous entry that is neither CoW nor shared is the only
    // user of its offset in its backing. Once every guest page of a host page
    // has been removed here, nothing can reach that host page again. Emptied
    // host pages are collected into one range per backing and released after
    // the walk, unless the whole backing is unmapped anyway.
    struct unmap_state st = {.unused = unused};
    size_t run_seen = 0, per_host_page = real_page_size / PAGE_SIZE;

    // Deferred pages have used no host memory.
    size_t n = 0;
    size_t first = mem->deferred_count != 0 ? deferred_carve(mem, start, end, &n) : 0;
    for (size_t i = first; i < first + n; i++)
        unmap_put_backing(&st, mem->deferred[i].data, mem->deferred[i].pages);
    if (n != 0)
        deferred_remove(mem, first, n);

    // Consecutive pages of one backing give their references back in one
    // atomic subtraction: `dropped` pages of `held` are gone but not yet
    // subtracted. An atomic per page dominated the cost of unmapping a large
    // range (a 128 MiB thread stack).
    struct data *held = NULL;
    uint64_t dropped = 0;
    long charged = 0;
    bool any = false;

    // One table of entries at a time.
    for (page_t from = skip_empty(mem, start), to; from < end; from = skip_empty(mem, to)) {
        struct pt_entry *table = table_of(mem, from);
        to = TABLE_BASE(from) + PT_ENTRIES;
        if (to > end)
            to = end;
        // The first and the last mapped page seen here.
        page_t lo = BAD_PAGE, hi = 0;
        for (page_t page = from; page < to; page++) {
            struct pt_entry *pt = &table[PT_INDEX(page, 3)];
            struct data *data = pt->data;
            if (data == NULL)
                continue;
            if (lo == BAD_PAGE)
                lo = page;
            hi = page;
            if (data != held) {
                unmap_put_backing(&st, held, dropped);
                held = data;
                dropped = 0;
            }
            // Counted page by page, for a munmap of part of a mapping.
            unsigned flags = pt->flags;
            if (anon_page_is_charged(flags))
                charged++;
            uintptr_t host_page = ((uintptr_t)data->data + pt->offset) & ~(uintptr_t)(real_page_size - 1);
            pt->data = NULL;
            // References left on the backing, this page's included. Exact for
            // the host page bookkeeping below: a backing with a private, non-CoW
            // page here has no user in another address space (fork makes every
            // page CoW, and a CoW write moves the page to a new backing), so only
            // this walk, under the write lock, changes its count.
            uint64_t refs = atomic_load_explicit(&data->refcount, memory_order_relaxed) - dropped;
            if (refs > 1 && data->fd == NULL && data->data != vdso_data && per_host_page &&
                    (flags & (P_ANONYMOUS | P_COW | P_SHARED)) == P_ANONYMOUS) {
                if (st.run_data != data || st.run_page != host_page) {
                    st.run_data = data;
                    st.run_page = host_page;
                    run_seen = 0;
                }
                if (++run_seen == per_host_page) {
                    if (st.free_data != data || st.free_hi != host_page) {
                        release_host_pages(st.free_lo, st.free_hi);
                        st.free_data = data;
                        st.free_lo = host_page;
                    }
                    st.free_hi = host_page + real_page_size;
                    st.run_data = NULL;
                }
            } else {
                st.run_data = NULL;
            }
            if (refs == 1 && st.free_data == data) {
                // The munmap of the backing gives back all of it.
                st.free_data = NULL;
                st.free_lo = st.free_hi = 0;
            }
            dropped++;
        }
        if (lo != BAD_PAGE) {
            asbestos_invalidate_range(mem->mmu.asbestos, lo, hi + 1);
            any = true;
        }
        if (to - from == PT_ENTRIES && !keep_tables)
            free_table(mem, from);
    }
    unmap_put_backing(&st, held, dropped);
    release_host_pages(st.free_lo, st.free_hi);
#if ANON_MMAP_LIMIT_PAGES > 0
    if (charged != 0)
        atomic_fetch_sub(&anon_page_count, charged);
#else
    (void) charged;
#endif
    return any;
}

void pt_unmap_later(struct mem *mem, page_t start, pages_t pages, struct data **unused) {
    page_t end = page_range_end(start, pages);
    remove_reservations(mem, start, pages);
    bool any = unmap_pages(mem, start, end, false, unused);
    extents_remove(mem, start, end);
    if (any)
        mem_range_changed(mem, start, pages);
    else
        mem_counts_changed(mem);
}

int pt_unmap_always(struct mem *mem, page_t start, pages_t pages) {
    pt_unmap_later(mem, start, pages, NULL);
    return 0;
}

// Marks what is taken in the range again, from what is there.
static void extents_recount(struct mem *mem, page_t start, page_t end) {
    extents_remove(mem, start, end);
    struct page_info info;
    for (page_t page = start; page < end; ) {
        page_t run = page;
        while (run < end && page_info(mem, run, &info)) {
            struct mem_deferred *d = deferred_at(mem, run);
            run = d != NULL ? deferred_end(d) : run + 1;
        }
        extents_add(mem, page, run < end ? run : end);
        page = run;
        if (page < end)
            mem_next_page(mem, &page);
    }
    for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
        page_t r_end = page_range_end(r->start, r->pages);
        if (r->start < end && r_end > start)
            extents_add(mem, r->start, r_end);
    }
}

void mem_remove_reservations(struct mem *mem, page_t start, pages_t pages) {
    if (!remove_reservations(mem, start, pages))
        return;
    extents_recount(mem, start, page_range_end(start, pages));
    // A caller whose mapping then fails publishes nothing else (a MAP_FIXED
    // file mapping, kernel/mmap.c), and /proc's counts follow this.
    mem_counts_changed(mem);
}

// Metadata flags that must be preserved across mprotect — they track
// allocation type and state, not user-visible protection bits. A written page
// keeps its contents, and so its charge, whatever its protection.
#define P_META_FLAGS (P_ANONYMOUS | P_GROWSDOWN | P_COW | P_SHARED | P_CHARGED | P_PRIVATE_COPY | \
        P_FILE_TOUCH | P_FILE_TOUCHED | P_WIPEONFORK | P_DONTFORK | \
        P_NEVER_WRITE | P_LOCKED | P_LOCKED_ONFAULT | P_FORKED)

// The host memory of an anonymous mapping, before it is given its pages.
struct anon_backing {
    void *memory;
    size_t size;
    struct ish_memory_ticket ticket;
};

// The host address space that a large mapping without access leaves free.
#define RESERVATION_SPARE ((size_t) 32 << 20)

// Fills in *flags, and gets the memory and its admission.
static int anon_backing_get(struct anon_backing *back, pages_t pages, unsigned *flags) {
    // Use host PROT_NONE for guest PROT_NONE mappings. Go runtime reserves
    // ~1.1GB of PROT_NONE address space for page summaries; allocating real
    // memory for these wastes physical RAM and causes iOS jetsam kills.
    int host_prot = PROT_READ | PROT_WRITE;
    if (!(*flags & P_RWX))
        host_prot = PROT_NONE;
    *back = (struct anon_backing) {.size = (size_t)pages * PAGE_SIZE};
    *flags = (*flags | P_ANONYMOUS) & ~P_CHARGED;
    // Private pages are charged on their first write (mem_ptr), so untouched
    // address space costs nothing against the cap. Shared anonymous pages are
    // charged here, whatever their protection: Linux accounts shmem when it is
    // created, and any alias (a forked child, after an mprotect) may write
    // them without this mapping's page ever faulting.
    bool charge_now = (*flags & P_SHARED) != 0;
    if (charge_now)
        *flags |= P_CHARGED;
    // Host backing for accessible pages still goes through pressure admission.
    if (!ish_memory_reserve_ticket(charge_now ? (long)pages : 0,
            (*flags & P_RWX) ? back->size : 0, &back->ticket))
        return _ENOMEM;
    // A large reservation must not take the last of the host's address space,
    // which the pages in use and the page tables need: refused then, and
    // mapped lazily instead (kernel/mmap.c).
    size_t spare = host_prot == PROT_NONE && pages >= DEFER_MIN_PAGES ? RESERVATION_SPARE : 0;
    size_t host_size = (back->size + real_page_size - 1) & ~(real_page_size - 1);
    back->memory = mmap(NULL, spare != 0 ? host_size + spare : back->size, host_prot,
            MAP_PRIVATE | MAP_ANONYMOUS, 0, 0);
    if (back->memory != MAP_FAILED && spare != 0)
        munmap((char *) back->memory + host_size, spare);
    if (back->memory == MAP_FAILED) {
        anon_pages_finish_ticket(&back->ticket, false);
        return _ENOMEM;
    }
    return 0;
}

// Settles it with the result of the mapping: the backing keeps the admission
// debt, or everything is given back.
static int anon_backing_finish(struct anon_backing *back, struct data *data, int err) {
    // Keep pending admission through cleanup, then transfer debt to the backing.
    if (err < 0 && munmap(back->memory, back->size) < 0) {
        // The guest map failed, but the host backing may still exist. Refund
        // logical pages without granting the pressure budget fictitious credit.
        ish_memory_abandon_ticket(&back->ticket);
        return err;
    }
    uint64_t debt = anon_pages_finish_ticket(&back->ticket, err == 0);
    if (err == 0 && debt != 0)
        atomic_fetch_add(&data->policy_bytes, debt);
    return err;
}

static bool can_defer(pages_t pages, unsigned flags) {
    return pages >= DEFER_MIN_PAGES && !(flags & (P_SHARED | P_GROWSDOWN | P_META_FLAGS));
}

static int map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags, bool publish) {
    if (pages == 0) return 0;
    bool defer = can_defer(pages, flags);
    struct anon_backing back;
    int err = anon_backing_get(&back, pages, &flags);
    if (err < 0)
        return err;
    struct data *data = NULL;
    err = pt_map_accounted(mem, start, pages, back.memory, 0, flags, true, publish, defer, &data);
    return anon_backing_finish(&back, data, err);
}

int64_t mem_map_anywhere(struct mem *mem, page_t hint, pages_t pages, unsigned flags) {
    bool defer = can_defer(pages, flags);
    struct anon_backing back;
    if (pages == 0 || pages > MEM_PAGES)
        return _ENOMEM;
    int err = anon_backing_get(&back, pages, &flags);
    if (err < 0)
        return err;
    struct data *data = new_backing(back.memory, hint, pages, 0);
    page_t page = BAD_PAGE;
    if (data == NULL) {
        anon_backing_finish(&back, NULL, _ENOMEM);
        return _ENOMEM;
    }
    // The other threads run on meanwhile. None can have anything cached of a
    // free place, and none is told of the new pages before this returns, so
    // nothing is invalidated; a thread that looks there all the same finds an
    // entry that is complete, or none.
    read_wrlock(&mem->lock);
    lock(&mem->map_lock);
    if (hint != 0 && pt_is_hole(mem, hint, pages))
        page = hint;
    else
        page = pt_find_hole(mem, pages);
    if (page == BAD_PAGE || mem->extent_count >= MAP_COUNT_MAX || !prepare_pages(mem, page, pages, &defer))
        err = _ENOMEM;
    else
        enter_pages(mem, page, pages, data, 0, flags, defer);
    unlock(&mem->map_lock);
    err = anon_backing_finish(&back, data, err);
    if (err == 0)
        mem_counts_changed(mem);
    else
        free(data);
    read_wrunlock(&mem->lock);
    return err < 0 ? err : (int64_t) page;
}

int pt_map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    return map_nothing(mem, start, pages, flags, true);
}

// The high bit serializes shared-backing upgrade claims. Debt below it is
// owned by this allocation, never by individual aliases. Claim through host
// protection/cleanup; waiters cannot spend credit that may still be rolled back.
#define POLICY_CLAIM (UINT64_C(1) << 63)
static uint64_t backing_claim(struct data *data) {
    uint64_t old = atomic_load(&data->policy_bytes);
    for (;;) {
        if (old & POLICY_CLAIM) {
            sched_yield();
            old = atomic_load(&data->policy_bytes);
        } else if (atomic_compare_exchange_weak(&data->policy_bytes, &old, old | POLICY_CLAIM)) {
            return old;
        }
    }
}

// The end of the mapped pages from page on: page itself when it is not
// mapped. Deferred pages are stepped over a run at a time.
static page_t mapped_end(struct mem *mem, page_t page, page_t end) {
    while (page < end) {
        if (mem_pt_present(mem, page) != NULL) {
            page++;
            continue;
        }
        struct mem_deferred *d = deferred_at(mem, page);
        if (d == NULL)
            break;
        page = deferred_end(d);
    }
    return page < end ? page : end;
}

// A reservation is stepped over whole, so a large untouched one costs one
// lookup.
page_t mem_mapped_end(struct mem *mem, page_t start, page_t end) {
    page_t page = start;
    lock(&mem->map_lock);
    while ((page = mapped_end(mem, page, end)) < end) {
        struct mem_reservation *r = mem_find_reservation(mem, page);
        if (r == NULL)
            break;
        page = page_range_end(r->start, r->pages);
    }
    unlock(&mem->map_lock);
    return page < end ? page : end;
}

// Linux fails mprotect and madvise with ENOMEM otherwise.
bool mem_range_is_mapped(struct mem *mem, page_t start, pages_t pages) {
    page_t end = page_range_end(start, pages);
    return mem_mapped_end(mem, start, end) == end;
}

// The run of mem_next_run, with no more than most pages of it looked at when
// they have entries.
static bool next_run(struct mem *mem, page_t page, pages_t most, struct mem_run *run) {
    if (page >= MEM_PAGES)
        return false;
    page_t entry = page, deferred = MEM_PAGES, reserved = MEM_PAGES;
    struct mem_deferred d = {0};
    struct mem_reservation r = {0};
    // Under map_lock no deferred page turns into an entry between the looks.
    lock(&mem->map_lock);
    while (entry < MEM_PAGES && mem_pt_present(mem, entry) == NULL)
        mem_next_present(mem, &entry);
    size_t i = deferred_find(mem, page);
    if (i < mem->deferred_count) {
        d = mem->deferred[i];
        deferred = d.start > page ? d.start : page;
    }
    for (struct mem_reservation *at = mem->reservations; at != NULL; at = at->next) {
        if (at->pages == 0 || page_range_end(at->start, at->pages) <= page)
            continue;
        page_t start = at->start > page ? at->start : page;
        if (start < reserved) {
            reserved = start;
            r = *at;
        }
    }
    unlock(&mem->map_lock);

    // Pages inside a reservation come before what is left of it.
    page_t mapped = entry < deferred ? entry : deferred;
    if (mapped >= MEM_PAGES && reserved >= MEM_PAGES)
        return false;
    if (reserved < mapped) {
        page_t end = page_range_end(r.start, r.pages);
        *run = (struct mem_run) {reserved, end < mapped ? end : mapped, NULL, 0, r.flags};
        return true;
    }
    if (deferred < entry) {
        d = deferred_tail(&d, deferred);
        *run = (struct mem_run) {deferred, deferred_end(&d), d.data, d.offset, d.flags};
        return true;
    }
    // Entries stay while mem->lock is held; only their flags may change.
    struct pt_entry *first = mem_pt_present(mem, entry);
    *run = (struct mem_run) {entry, entry + 1, first->data, first->offset, pt_entry_flags(first)};
    for (; run->end < MEM_PAGES && run->end - entry < most; run->end++) {
        struct pt_entry *next = mem_pt_present(mem, run->end);
        if (next == NULL || next->data != run->data || pt_entry_flags(next) != run->flags ||
                next->offset != run->offset + ((size_t) (run->end - entry) << PAGE_BITS))
            break;
    }
    return true;
}

bool mem_next_run(struct mem *mem, page_t page, struct mem_run *run) {
    return next_run(mem, page, MEM_PAGES, run);
}

struct fd *mem_page_file(const struct data *data, size_t offset, size_t *file_offset) {
    if (data == NULL)
        return NULL;
    *file_offset = (data->fd != NULL ? data->file_start : data->copied_offset) + offset;
    return data->fd != NULL ? data->fd : data->copied_from;
}

void mem_set_file(struct pt_entry *first, struct fd *file, size_t offset) {
    first->data->fd = file;
    first->data->file_offset = offset;
    first->data->file_start = offset - first->offset;
}

void mem_count_range(struct mem *mem, page_t start, page_t end, struct mem_vm_counts *counts) {
    *counts = (struct mem_vm_counts) {0};
    struct mem_run run;
    for (page_t page = start; page < end && mem_next_run(mem, page, &run) && run.start < end; page = run.end) {
        pages_t pages = (run.end < end ? run.end : end) - run.start;
        counts->size += pages;
        if ((run.flags & P_WRITE) && !(run.flags & (P_SHARED | P_GROWSDOWN)))
            counts->data += pages;
        if (run.flags & P_LOCKED)
            counts->locked += pages;
    }
}

// page_info for a caller that may hold mem->lock for reading only.
static bool page_info_locked(struct mem *mem, page_t page, struct page_info *info) {
    lock(&mem->map_lock);
    bool mapped = page_info(mem, page, info);
    unlock(&mem->map_lock);
    return mapped;
}

// The host page under a guest page.
static uintptr_t host_page_at(struct data *data, size_t offset) {
    return ((uintptr_t) data->data + offset) & ~(uintptr_t) (real_page_size - 1);
}

// --- Host protection of pages without access ---
//
// mprotect(PROT_NONE) takes the host page's access away too, so that a
// translation in use at that moment faults on the host; the fault becomes
// SIGSEGV (handle_interrupt, SEGV_ACCERR). A new one is refused
// (mem_mmu_translate). Only where nothing else can see the host page: every guest
// page on it is a private anonymous page that only this address space maps
// (not shared, no file, and not copy-on-write with a live fork) and has no
// access. A host page larger than a guest page (16 KiB host pages) that also
// holds an accessible guest page keeps its access; so does one that a forked
// process still shares.

static bool host_protectable(const struct page_info *info) {
    return (info->flags & (P_ANONYMOUS | P_SHARED)) == P_ANONYMOUS &&
        info->data->fd == NULL && info->data->data != vdso_data && !info->data->moved;
}

// Whether only this address space maps the backing of the page. A
// copy-on-write page stays marked after the fork that shared it is gone;
// then every reference to the backing is a page here, at its place in order
// (a private anonymous backing is mapped at one place). Called with the
// memory lock held: no fork of this address space adds references meanwhile.
static bool backing_private(struct mem *mem, page_t page, const struct page_info *info) {
    if (!(info->flags & P_COW))
        return true;
    struct data *data = info->data;
    page_t below = info->offset >> PAGE_BITS;
    if (below > page)
        return false;
    page_t base = page - below, end = page_range_end(base, data->size >> PAGE_BITS);
    uint64_t refs = atomic_load(&data->refcount), here = 0;
    lock(&mem->map_lock);
    for (page_t p = base; p < end; p++) {
        struct pt_entry *e = mem_pt_present(mem, p);
        if (e != NULL && e->data == data)
            here++;
    }
    for (size_t i = deferred_find(mem, base); i < mem->deferred_count && mem->deferred[i].start < end; i++)
        if (mem->deferred[i].data == data)
            here += mem->deferred[i].pages;
    unlock(&mem->map_lock);
    return here == refs;
}

bool mem_host_page_private(struct mem *mem, page_t page) {
    struct page_info info;
    return page_info_locked(mem, page, &info) && host_protectable(&info) && backing_private(mem, page, &info);
}

// Whether every guest page on the host page under page is protectable and
// without access; the backing is known to be private to this address space.
// Offsets of the backing mapped at no guest page (unmapped since) are
// unreachable; one inside a reservation may be mapped later.
static bool host_page_no_access(struct mem *mem, page_t page) {
    struct page_info info;
    if (!page_info_locked(mem, page, &info) || !host_protectable(&info) || (info.flags & P_RWX) ||
            real_page_size < PAGE_SIZE)
        return false;
    size_t first = info.offset & ~(size_t) (real_page_size - 1);
    for (size_t offset = first; offset < first + real_page_size && offset < info.data->size; offset += PAGE_SIZE) {
        if (offset == info.offset)
            continue;
        page_t other = page + (offset > info.offset ? (offset - info.offset) >> PAGE_BITS :
            -(page_t) ((info.offset - offset) >> PAGE_BITS));
        if (other >= MEM_PAGES)
            return false;
        struct page_info at;
        if (!page_info_locked(mem, other, &at) || at.data != info.data || at.offset != offset) {
            if (mem_find_reservation(mem, other) != NULL)
                return false;
            continue;
        }
        if (!host_protectable(&at) || (at.flags & P_RWX))
            return false;
    }
    return true;
}

// After pages [start, end) of one run (one backing, consecutive offsets,
// the same flags) lost all access: the host pages that may lose theirs.
static void host_protect_none(struct mem *mem, page_t start, page_t end) {
    struct page_info first, last;
    if (!page_info_locked(mem, start, &first) || !page_info_locked(mem, end - 1, &last) ||
            !host_protectable(&first) || real_page_size < PAGE_SIZE || !backing_private(mem, start, &first))
        return;
    uintptr_t lo = host_page_at(first.data, first.offset);
    uintptr_t hi = host_page_at(last.data, last.offset) + real_page_size;
    // Host pages inside the run hold only its pages; the two at its ends may
    // hold others.
    if (!host_page_no_access(mem, start))
        lo += real_page_size;
    if (hi > lo && !host_page_no_access(mem, end - 1))
        hi -= real_page_size;
    if (hi > lo)
        mprotect((void *) lo, hi - lo, PROT_NONE);
}

int pt_set_flags(struct mem *mem, page_t start, pages_t pages, int flags) {
    int err = 0;
    bool changed = false, deferred_changed = false;
    if (!mem_range_is_mapped(mem, start, pages))
        return _ENOMEM;
    page_t end = page_range_end(start, pages);
    // Runs of deferred pages change as a whole, so none may reach outside.
    size_t n;
    if (mem->deferred_count != 0)
        deferred_carve(mem, start, end, &n);
    // Pages are handled in runs: neighbours on one backing, at consecutive
    // offsets, with the same flags (apart from P_CHARGED). A run needs the
    // same admission and host protection on every page, so each step below
    // does for several pages what used to be done page by page. Steps grow
    // 1, 2, 4, ... pages: a large run (a 128 MiB thread stack) takes a few
    // host calls instead of one per page, and a host failure still publishes
    // every step completed before it.
    for (page_t page = start; page < end; ) {
        struct page_info info;
        if (!page_info(mem, page, &info)) {
            mem_next_page(mem, &page);
            continue;
        }
        struct data *backing = info.data;
        unsigned old_flags = info.flags;
        struct mem_deferred *deferred = deferred_at(mem, page);
        page_t run_end = deferred != NULL ? deferred_end(deferred) : page + 1;
        while (deferred == NULL && run_end < end) {
            struct pt_entry *next = mem_pt_present(mem, run_end);
            if (next == NULL || next->data != backing ||
                    next->offset != info.offset + ((size_t) (run_end - page) << PAGE_BITS) ||
                    (next->flags & ~P_CHARGED) != (old_flags & ~P_CHARGED))
                break;
            run_end++;
        }
        unsigned new_flags = flags | (old_flags & P_META_FLAGS);
        // Protection does not change the logical charge (a page is charged
        // when first written); an anonymous page becoming accessible still
        // admits its host backing.
        bool upgrade = (old_flags & P_ANONYMOUS) && !(old_flags & P_RWX) && (new_flags & P_RWX);
        // Also a page without access becoming executable only: its host
        // page may have lost its access (host_protect_none), and the
        // translator reads the code through it.
        // Never for the vDSO: its host pages are the app's own data, shared
        // with other globals, and never lose access (host_protectable);
        // guest flags and the TLB enforce the guest's protection there.
        bool host_change = backing->data != vdso_data &&
            (((flags & ~old_flags) & (P_READ | P_WRITE)) != 0 ||
            (!(old_flags & P_RWX) && (flags & P_RWX)));
        int prot = PROT_READ;
        // A host page can back several guest pages (16 KiB host pages,
        // one host mapping per 64 KiB lazy window), and the guest flags
        // and TLB enforce guest protection. Anonymous backing therefore
        // becomes read-write whenever access is added, so that making one
        // guest page readable never takes write access from a neighbour.
        // The same for a shared file or segment that may be written: other
        // processes and other guest pages use this host page too.
        if ((flags & P_WRITE) || (old_flags & P_ANONYMOUS) ||
                ((old_flags & P_SHARED) && !(old_flags & P_NEVER_WRITE) &&
                    (backing->fd == NULL || (backing->fd->flags & O_ACCMODE_) != O_RDONLY_)))
            prot |= PROT_WRITE;

        // Deferred pages change all at once.
        pages_t step = deferred != NULL ? run_end - page : 1;
        for (page_t p = page; p < run_end; ) {
            page_t q = run_end - p > step ? p + step : run_end;
            struct ish_memory_ticket ticket = {0};
            uint64_t old_debt = 0;
            if (upgrade) {
                // Reserve the entire host-rounded allocation on its first upgrade.
                // This conservative maximum needs no residency sample or bitmap;
                // later aliases/upgrades cannot increase debt beyond that maximum.
                if (!real_page_size || backing->size > POLICY_CLAIM - real_page_size) {
                    err = _ENOMEM;
                    goto out;
                }
                uint64_t maximum = (backing->size + real_page_size - 1) / real_page_size * real_page_size;
                old_debt = backing_claim(backing);
                assert(old_debt <= maximum);
                if (!ish_memory_reserve_ticket(0, maximum - old_debt, &ticket)) {
                    atomic_store(&backing->policy_bytes, old_debt);
                    if (g_trace_faults)
                        printk("LAZYDIAG mprotect refused: page=%#llx flags=%#x->%#x anon_pages=%ld\n",
                            (unsigned long long)p, old_flags, new_flags, lazydiag_anon_pages());
                    err = _ENOMEM;
                    goto out;
                }
            }
            if (host_change) {
                uintptr_t lo = host_page_at(backing, info.offset + ((size_t) (p - page) << PAGE_BITS));
                uintptr_t hi = host_page_at(backing, info.offset + ((size_t) (q - 1 - page) << PAGE_BITS)) +
                    real_page_size;
                if (mprotect((void *) lo, hi - lo, prot) < 0) {
                    err = errno_map();
                    if (ticket.active) {
                        anon_pages_finish_ticket(&ticket, false);
                        atomic_store(&backing->policy_bytes, old_debt);
                    }
                    goto out;
                }
            }
            if (deferred != NULL) {
                // Nothing is cached of pages without entries.
                deferred->flags = new_flags;
                deferred_changed = true;
            }
            for (page_t i = p; deferred == NULL && i < q; i++) {
                struct pt_entry *e = mem_pt_present(mem, i);
                unsigned updated = flags | (e->flags & P_META_FLAGS);
                changed |= updated != e->flags;
                e->flags = updated;
            }
            if (ticket.active) {
                uint64_t debt = anon_pages_finish_ticket(&ticket, true);
                atomic_store(&backing->policy_bytes, old_debt + debt);
            }
            p = q;
            if (step < (pages_t) 1 << 30)
                step *= 2;
        }
        if (!(flags & P_RWX) && (old_flags & P_RWX))
            host_protect_none(mem, page, run_end);
        page = run_end;
    }
    err = set_reservation_flags(mem, start, pages, flags, &changed);
out:
    // The caller holds the memory write lock. One publication covers all
    // completed mutations, including every admission/protection/split failure.
    if (changed)
        mem_range_changed(mem, start, pages);
    if (deferred_changed) {
        // The parts of a heap that grows by mprotect are one run again.
        size_t i = deferred_find(mem, start);
        while (i < mem->deferred_count && mem->deferred[i].start < end)
            i += !deferred_join(mem, i);
        if (i > 0)
            deferred_join(mem, i - 1);
        i = deferred_find(mem, start);
        if (i > 0)
            deferred_join(mem, i - 1);
        mem_counts_changed(mem);
    }
    return err;
}

// Runs of pages without access in [start, end) whose host pages may have
// lost their access (host_protect_none): with open, those with a written
// page get read-write access back, one host call per run; without, every
// run is closed again where it can be.
static void host_runs_no_access(struct mem *mem, page_t start, page_t end, bool open) {
    for (page_t page = start; page < end; ) {
        // Deferred pages were never written: nothing is done to them here.
        struct page_info info;
        if (mem_pt_present(mem, page) == NULL || !page_info(mem, page, &info) ||
                !host_protectable(&info) || (info.flags & P_RWX)) {
            mem_next_present(mem, &page);
            continue;
        }
        bool written = anon_page_is_charged(info.flags);
        page_t run_end = page + 1;
        for (; run_end < end && mem_pt_present(mem, run_end) != NULL; run_end++) {
            struct page_info next;
            if (!page_info(mem, run_end, &next) || next.data != info.data ||
                    next.offset != info.offset + ((size_t) (run_end - page) << PAGE_BITS) ||
                    !host_protectable(&next) || (next.flags & P_RWX) ||
                    // One that no fork shares (MADV_DONTFORK) beside others.
                    ((next.flags ^ info.flags) & P_COW))
                break;
            written |= anon_page_is_charged(next.flags);
        }
        if (open && written && backing_private(mem, page, &info)) {
            uintptr_t lo = host_page_at(info.data, info.offset);
            uintptr_t hi = host_page_at(info.data, info.offset + ((size_t) (run_end - 1 - page) << PAGE_BITS)) +
                real_page_size;
            mprotect((void *) lo, hi - lo, PROT_READ | PROT_WRITE);
        } else if (!open) {
            host_protect_none(mem, page, run_end);
        }
        page = run_end;
    }
}

// Maps the file again under the written pages of a private file mapping from
// page on that are alike. Returns the page behind them, or an error. The
// file system's mmap may let go of mem->lock (FUSE).
static int64_t discard_file_pages(struct mem *mem, page_t page, page_t end) {
    struct pt_entry *entry = mem_pt_present(mem, page);
    unsigned flags = entry->flags;
    size_t offset, next_offset;
    struct fd *file = mem_page_file(entry->data, entry->offset, &offset);
    page_t run_end = page + 1;
    for (; run_end < end; run_end++) {
        struct pt_entry *next = mem_pt_present(mem, run_end);
        if (next == NULL || next->flags != flags ||
                mem_page_file(next->data, next->offset, &next_offset) != file ||
                next_offset != offset + ((size_t) (run_end - page) << PAGE_BITS))
            break;
    }
    if (file->ops->mmap == NULL)
        return run_end;
    fd_retain(file);
    int err = file->ops->mmap(file, mem, page, run_end - page, offset,
            flags & ~(P_CHARGED | P_COW | P_ANONYMOUS), MMAP_PRIVATE);
    struct pt_entry *mapped = err < 0 ? NULL : mem_pt(mem, page);
    if (mapped == NULL) {
        defer_unmapped_close(file);
        return err < 0 ? err : _ENOMEM;
    }
    mem_set_file(mapped, file, offset);
    return run_end;
}

int mem_discard_pages(struct mem *mem, page_t start, pages_t pages) {
    int err = 0;
    bool changed = false;
    page_t end = page_range_end(start, pages);
    // Written pages without access are zeroed below through their host
    // pages, which may have no access (host_protect_none): opened first.
    host_runs_no_access(mem, start, end, true);
    for (page_t page = start; page < end; mem_next_present(mem, &page)) {
        struct pt_entry *entry = mem_pt_present(mem, page);
        if (entry == NULL)
            continue;
        unsigned flags = entry->flags;
        if (flags & P_SHARED) {
            // Linux drops only this mapping's page-table entry; the shared
            // contents stay for every mapper, this one included.
            continue;
        } else if (!anon_page_is_charged(flags)) {
            // Never written: zero, or what the file holds.
            continue;
        } else if (!(flags & P_ANONYMOUS)) {
            size_t offset;
            if (mem_page_file(entry->data, entry->offset, &offset) == NULL)
                continue;
            // pt_map publishes this change itself.
            int64_t next = discard_file_pages(mem, page, end);
            if (next < 0)
                err = (int) next;
            else
                page = (page_t) next - 1;
            continue;
        } else if (flags & P_COW) {
            // The backing is shared with another address space: give this
            // one a fresh zero page; the copy's charge goes with the old entry.
            if (map_nothing(mem, page, 1, flags & ~(P_COW | P_CHARGED), false) < 0)
                err = _ENOMEM;
            changed = true;
            continue;
        }
        // A written page has read-write host backing here (pages without
        // access were opened by host_runs_no_access above), unless mremap has
        // moved pages of its backing since the host page lost its access.
        if (entry->data->moved && !(flags & P_RWX) &&
                mprotect((void *) host_page_at(entry->data, entry->offset), real_page_size,
                    PROT_READ | PROT_WRITE) < 0) {
            err = _ENOMEM;
            continue;
        }
        asbestos_invalidate_page(mem->mmu.asbestos, page);
        memset((char *)entry->data->data + entry->offset, 0, PAGE_SIZE);
        entry->flags = flags & ~P_CHARGED;
#if ANON_MMAP_LIMIT_PAGES > 0
        anon_pages_unreserve(1);
#endif
        changed = true;
    }
    // Close them again (zeroed pages count as unwritten now: every run).
    host_runs_no_access(mem, start, end, false);
    // Under the write lock no other thread is inside a quantum; publishing
    // before it is released drops every TLB entry that could still write a
    // page that is uncharged again.
    if (changed)
        mem_range_changed(mem, start, pages);
    return err;
}

int pt_move(struct mem *mem, page_t from, page_t to, pages_t pages) {
    // The memory it needs comes first: a failure moves nothing.
    page_t end = page_range_end(from, pages);
    if (!fill_deferred_range(mem, from, end))
        return _ENOMEM;
    for (page_t page = from; page < end; mem_next_present(mem, &page))
        if (mem_pt_present(mem, page) != NULL && make_table(mem, to + (page - from)) == NULL)
            return _ENOMEM;
    bool any = false;
    for (page_t page = from; page < end; mem_next_present(mem, &page)) {
        struct pt_entry *entry = mem_pt_present(mem, page);
        if (entry == NULL)
            continue;
        asbestos_invalidate_page(mem->mmu.asbestos, page);
        page_t moved = to + (page - from);
        entry->data->moved = true;
        fill_entries(mem, moved, moved + 1, entry->data, entry->offset, entry->flags);
        entry->data = NULL;
        extents_add(mem, moved, moved + 1);
        any = true;
    }
    extents_recount(mem, from, end);
    if (any)
        mem_range_changed(mem, from, pages);
    return 0;
}

bool pt_map_again(struct mem *mem, page_t from, page_t to, pages_t pages) {
    if (!fill_deferred_range(mem, from, from + pages) || !make_tables(mem, to, to + pages))
        return false;
    long charged = 0;
    for (page_t i = 0; i < pages; i++) {
        struct pt_entry *entry = mem_pt_present(mem, from + i);
        if (entry == NULL)
            continue;
        // Each entry holds a reference and, as after a fork, a charge.
        atomic_fetch_add(&entry->data->refcount, 1);
        charged += anon_page_is_charged(entry->flags);
        entry->data->moved = true;
        fill_entries(mem, to + i, to + i + 1, entry->data, entry->offset, entry->flags);
        extents_add(mem, to + i, to + i + 1);
    }
#if ANON_MMAP_LIMIT_PAGES > 0
    atomic_fetch_add(&anon_page_count, charged);
#else
    (void) charged;
#endif
    mem_counts_changed(mem);
    return true;
}

void pt_change_flags(struct mem *mem, page_t start, pages_t pages, unsigned set, unsigned clear) {
    // Deferred pages have none of these flags: only setting one makes them
    // entries, which mem_pt does.
    for (page_t page = start; page < start + pages; set ? mem_next_page(mem, &page) : mem_next_present(mem, &page)) {
        struct pt_entry *entry = set ? mem_pt(mem, page) : mem_pt_present(mem, page);
        if (entry != NULL)
            entry->flags = (entry->flags | set) & ~clear;
    }
}

// The flags of a page in the child of a fork. Locks are not inherited.
static unsigned forked_flags(unsigned flags) {
    return (flags & ~(P_LOCKED | P_LOCKED_ONFAULT)) | (flags & P_SHARED ? 0 : P_FORKED);
}

int pt_copy_on_write(struct mem *src, struct mem *dst, page_t start, page_t pages) {
#if ANON_MMAP_LIMIT_PAGES > 0
    long anon_copied = 0;
#endif
    page_t end = page_range_end(start, pages);
    int err = 0;
    dst->grows_down = src->grows_down;
    if (dst->extent_count != 0 && !pt_is_hole(dst, start, pages))
        pt_unmap_always(dst, start, pages);

    // The deferred pages stay that in both.
    size_t n = 0;
    size_t first = src->deferred_count != 0 ? deferred_carve(src, start, end, &n) : 0;
    for (size_t i = first; i < first + n; i++) {
        struct mem_deferred *d = &src->deferred[i];
        bool defer = true;
        if (!prepare_pages(dst, d->start, d->pages, &defer)) {
            err = -1;
            goto out;
        }
        d->flags |= P_COW;
        atomic_fetch_add(&d->data->refcount, d->pages);
        enter_pages(dst, d->start, d->pages, d->data, d->offset, d->flags | P_FORKED, defer);
    }

    // References are taken for several pages of one backing at once, as
    // pt_unmap_always gives them back.
    struct data *held = NULL;
    uint64_t taken = 0;
    // Pages that are neighbours are marked taken in dst together.
    page_t run_start = 0, run_end = 0;
    // A table of 512 entries at a time: looking each page's up from the root,
    // in both, took longer than copying it. No one else is in either address
    // space.
    for (page_t base = TABLE_BASE(skip_empty(src, start)); base < end && err == 0;
            base = TABLE_BASE(skip_empty(src, base + PT_ENTRIES))) {
        struct pt_entry *from = table_of(src, base), *to = NULL;
        page_t page = base < start ? start : base, stop = base + PT_ENTRIES < end ? base + PT_ENTRIES : end;
        for (; page < stop; page++) {
            struct pt_entry *entry = &from[PT_INDEX(page, 3)];
            if (entry->data == NULL || (entry->flags & P_DONTFORK))
                continue;
            if (entry->flags & P_WIPEONFORK) {
                unsigned flags = forked_flags(entry->flags & (P_RWX | P_WIPEONFORK));
                if (map_nothing(dst, page, 1, flags, false) < 0) {
                    err = -1;
                    break;
                }
                continue;
            }
            if (to == NULL && (to = make_table(dst, page)) == NULL) {
                err = -1;
                break;
            }
            if (!(entry->flags & P_SHARED))
                entry->flags |= P_COW;
            if (entry->data != held) {
                if (held != NULL)
                    atomic_fetch_add(&held->refcount, taken);
                held = entry->data;
                taken = 0;
            }
            taken++;
            to[PT_INDEX(page, 3)] = (struct pt_entry) {entry->data, entry->offset, forked_flags(entry->flags)};
            if (page != run_end) {
                extents_add(dst, run_start, run_end);
                run_start = page;
            }
            run_end = page + 1;
#if ANON_MMAP_LIMIT_PAGES > 0
            if (anon_page_is_charged(entry->flags))
                anon_copied++;
#endif
        }
    }
    extents_add(dst, run_start, run_end);
    if (held != NULL)
        atomic_fetch_add(&held->refcount, taken);
#if ANON_MMAP_LIMIT_PAGES > 0
    // The child process now has its own set of anonymous pages.
    // These will be decremented per-page when the child's mm is freed.
    atomic_fetch_add(&anon_page_count, anon_copied);
#endif
    for (struct mem_reservation *r = src->reservations; r && err == 0; r = r->next) {
        struct mem_reservation *copy = malloc(sizeof(struct mem_reservation));
        if (copy)
            insert_reservation(dst, copy, r->start, r->pages, r->flags | P_FORKED);
    }
out:
    mem_changed(src);
    mem_changed(dst);
    return err;
}

// Publishes a change to pages [start, start + pages): no thread uses what it
// has cached of them any more once this returns and mem->lock, held for
// writing, is released. What is cached of other pages stays (emu/tlb.c).
static void mem_range_changed(struct mem *mem, page_t start, pages_t pages) {
    struct mmu *mmu = &mem->mmu;
    uint64_t change = mmu->changes + 1;
    mmu->changed[change % MMU_CHANGES_KEPT] = (struct mmu_change) {change, start, pages};
    __atomic_store_n(&mmu->changes, change, __ATOMIC_SEQ_CST);
#ifdef GUEST_ARM64
    mmu_tlbs_stale(mmu);
#endif
}

// Something that only the counts for /proc follow has changed.
static void mem_counts_changed(struct mem *mem) {
    __atomic_fetch_add(&mem->first_writes, 1, __ATOMIC_RELEASE);
}

static void mem_changed(struct mem *mem) {
    __atomic_add_fetch(&mem->mmu.changes, 1, __ATOMIC_SEQ_CST);
#ifdef GUEST_ARM64
    mmu_tlbs_stale(&mem->mmu);
#endif
}

// Public wrapper: bump the memory-change generation so other threads' TLB
// coherence checks force a re-translate. Used by paths that mutate page
// backing without going through pt_map/pt_unmap (e.g. madvise MADV_DONTNEED
// zeroing a page in place).
void mem_changed_pub(struct mem *mem) {
    mem_changed(mem);
}

// This version will return NULL instead of making necessary pagetable changes.
// Used by the emulator to avoid deadlocks.
static void *mem_ptr_nofault(struct mem *mem, addr_t addr, int type) {
    struct pt_entry *entry = mem_pt(mem, PAGE(addr));
    if (entry == NULL)
        return NULL;
    // P_CHARGED may be set concurrently by anon_charge_first_write.
    unsigned flags = __atomic_load_n(&entry->flags, __ATOMIC_RELAXED);
    // An uncharged page is not writable here, so a read miss cannot hand out
    // a writable TLB entry and the first write still reaches mem_ptr.
    if (type == MEM_WRITE && (!P_WRITABLE(flags) || anon_page_needs_charge(flags) ||
            (flags & (P_FILE_TOUCH | P_FILE_TOUCHED)) == P_FILE_TOUCH))
        return NULL;
    return entry->data->data + entry->offset + PGOFFSET(addr);
}

// Pages committed per fault in a lazy reservation: the faulting page plus its
// unmapped neighbours in the same aligned 64 KiB window, inside the
// reservation. Linux's default fault-around window (fault_around_bytes) has
// the same size and alignment. Only the written pages are charged.
#define LAZY_COMMIT_PAGES 16

static __thread bool charge_refused;

// Set by the translator while it holds asbestos->lock: there a lazy commit or
// stack growth must not wait for mem->lock writing, because the threads it
// waits for may be waiting for asbestos->lock while holding mem->lock for
// reading. The upgrade is tried once; on failure mem_ptr returns NULL and
// sets mem_upgrade_refused, and the translator retries outside its lock.
__thread bool mem_upgrade_no_wait;
__thread bool mem_upgrade_refused;

bool mem_take_charge_refusal(void) {
    bool refused = charge_refused;
    charge_refused = false;
    return refused;
}

// Charge the first write to an uncharged anonymous page. The caller holds
// mem->lock for reading, so the entry cannot be unmapped or reprotected
// meanwhile; every other change to entry->flags happens under the write lock.
// Several threads may race here: each reserves a page, and only the one that
// sets P_CHARGED keeps it. A loser refunds at once, so the counter is exact
// after the race; during it, it can be high by one page per racing thread.
//
// A private file page (P_PRIVATE_COPY) gets its host memory only now, when
// the host copies it for the write: it also goes through memory admission,
// and the debt stays on its backing until the backing is unmapped, as for
// anonymous backing.
static bool anon_charge_first_write(struct pt_entry *entry) {
    if (__atomic_load_n(&entry->flags, __ATOMIC_RELAXED) & P_PRIVATE_COPY) {
        struct ish_memory_ticket ticket = {0};
        if (!ish_memory_reserve_ticket(1, PAGE_SIZE, &ticket)) {
            if (__atomic_load_n(&entry->flags, __ATOMIC_RELAXED) & P_CHARGED)
                return true;
            if (g_trace_faults)
                printk("LAZYDIAG first write to a private file page refused: anon_pages=%ld\n",
                    lazydiag_anon_pages());
            return false;
        }
        unsigned old = __atomic_fetch_or(&entry->flags, P_CHARGED, __ATOMIC_RELAXED);
        uint64_t debt = anon_pages_finish_ticket(&ticket, !(old & P_CHARGED));
        if (debt)
            atomic_fetch_add(&entry->data->policy_bytes, debt);
        return true;
    }
#if ANON_MMAP_LIMIT_PAGES > 0
    if (!anon_pages_reserve(1)) {
        // Another thread may be charging this very page with the last one.
        if (__atomic_load_n(&entry->flags, __ATOMIC_RELAXED) & P_CHARGED)
            return true;
        if (g_trace_faults)
            printk("LAZYDIAG first write refused: anon_pages=%ld\n", lazydiag_anon_pages());
        return false;
    }
#endif
    unsigned old = __atomic_fetch_or(&entry->flags, P_CHARGED, __ATOMIC_RELAXED);
#if ANON_MMAP_LIMIT_PAGES > 0
    if (old & P_CHARGED)
        anon_pages_unreserve(1);
#else
    (void)old;
#endif
    return true;
}

// The unmapped run around page inside res and its aligned window.
static void lazy_commit_range(struct mem *mem, const struct mem_reservation *res,
        page_t page, page_t *lo_out, pages_t *count_out) {
    page_t lo = page & ~(page_t)(LAZY_COMMIT_PAGES - 1);
    page_t hi = lo + LAZY_COMMIT_PAGES;
    page_t r_end = page_range_end(res->start, res->pages);
    if (lo < res->start) lo = res->start;
    if (hi > r_end) hi = r_end;
    page_t a = page, b = page + 1;
    while (a > lo && mem_pt(mem, a - 1) == NULL) a--;
    while (b < hi && mem_pt(mem, b) == NULL) b++;
    *lo_out = a;
    *count_out = b - a;
}

long lazydiag_anon_pages(void) {
#if ANON_MMAP_LIMIT_PAGES > 0
    return (long)atomic_load(&anon_page_count);
#else
    return -1;
#endif
}

// The mapping that grows down over an unmapped page when that is touched, or
// BAD_PAGE when none may: the next mapping above is no stack, the limits do
// not allow it, or the stack would come too near to one below. Call with
// mem->lock held.
static page_t stack_above(struct mem *mem, page_t page, int type, unsigned *flags) {
    struct mem_run above, run;
    // Programs that catch SIGSEGV come here often: one page tells.
    if (!next_run(mem, page, 1, &above) || above.data == NULL ||
            !(above.flags & P_GROWSDOWN) || !(above.flags & (type == MEM_READ ? P_RWX : P_WRITE)))
        return BAD_PAGE;
    *flags = above.flags & (P_RWX | P_GROWSDOWN | P_DONTFORK | P_WIPEONFORK | P_LOCKED | P_LOCKED_ONFAULT | P_FORKED);

    // The stack a program starts with ends at its guard page; the size of
    // another one is only added up when it could be too large.
    rlim_t_ limit = rlimit(RLIMIT_STACK_);
    if (limit != RLIM_INFINITY_) {
        page_t end = above.end;
        if (above.start > MMAP_HOLE_START && above.start < STACK_TOP_PAGE)
            end = STACK_TOP_PAGE;
        while (end - page <= limit >> PAGE_BITS && mem_next_run(mem, end, &run) && run.start == end &&
                (run.flags & P_GROWSDOWN))
            end = run.end;
        if (end - page > limit >> PAGE_BITS)
            return BAD_PAGE;
    }
    limit = rlimit(RLIMIT_AS_);
    if (limit != RLIM_INFINITY_) {
        struct mem_vm_counts counts;
        mem_count_range(mem, 0, MEM_PAGES, &counts);
        if (counts.size + (above.start - page) > limit >> PAGE_BITS)
            return BAD_PAGE;
    }

    page_t from = page > STACK_GAP_PAGES ? page - STACK_GAP_PAGES : 0;
    while (next_run(mem, from, STACK_GAP_PAGES, &run) && run.start < page) {
        if ((run.flags & P_RWX) && !(run.flags & P_GROWSDOWN))
            return BAD_PAGE;
        from = run.end;
    }
    return above.start;
}

void *mem_ptr(struct mem *mem, addr_t addr, int type) {
#ifndef NDEBUG
    void *old_ptr = mem_ptr_nofault(mem, addr, type); // just for an assert
    bool remapped = false;
#endif

    page_t page = PAGE(addr);
    struct pt_entry *entry = mem_pt(mem, page);
    extern __thread volatile sig_atomic_t in_jit;
    charge_refused = false;

    if (entry == NULL) {
        // A reservation owns this address; a nearby stack cannot override it.
        if (mem_find_reservation(mem, page) != NULL) goto check_reservation;
        // page does not exist
        // look to see if the next VM region is willing to grow down
        unsigned stack_flags;
        if (stack_above(mem, page, type, &stack_flags) == BAD_PAGE)
            goto check_reservation;

        // Lock upgrade: release read, acquire write.
        // In JIT context (inside fiber_enter), other threads hold mem->lock
        // READ from their task_run_current, so write_wrlock deadlocks.
        // Use trylock: if contended, return NULL for INT_GPF retry from
        // handle_interrupt where the lock upgrade is safe.
        if (mem_upgrade_no_wait) {
            // The translator holds asbestos->lock, which a thread that writes
            // mem->lock may take: letting go of the read lock here would let
            // that thread in, to wait for the translator, which would then
            // wait for it.
            mem_upgrade_refused = true;
            return NULL;
        }
#ifndef NDEBUG
        remapped = true;
#endif
        read_wrunlock(&mem->lock);
        if (in_jit) {
            if (!write_wrtrylock(&mem->lock)) {
                // Can't get write lock — other threads hold/read-wait on this
                // writer-preferred rwlock. Re-acquire read without blocking a
                // queued writer, then return NULL for GPF retry outside JIT.
                reacquire_read_after_failed_jit_upgrade(&mem->lock);
                return NULL;
            }
        } else {
            write_wrlock(&mem->lock);
        }
        // Re-check after acquiring write lock (another thread may have grown it)
        entry = mem_pt(mem, page);
        if (entry != NULL) {
            // Already mapped by another thread
            write_wrunlock(&mem->lock);
            read_wrlock(&mem->lock);
            entry = mem_pt(mem, page);
            goto have_entry;
        }
        // Revalidate ownership after releasing the read lock: the anchor may
        // have been removed/reprotected or a reservation installed meanwhile.
        // The mapping grows whole, as on Linux: also over the pages between
        // it and this one.
        page_t above = mem_find_reservation(mem, page) == NULL ? stack_above(mem, page, type, &stack_flags) : BAD_PAGE;
        if (above != BAD_PAGE)
            pt_map_nothing(mem, page, above - page, stack_flags);
        write_wrunlock(&mem->lock);
        read_wrlock(&mem->lock);

        entry = mem_pt(mem, page);
        goto have_entry;

check_reservation: ;
        struct mem_reservation *res = mem_find_reservation(mem, page);
        if (res == NULL) {
            // Mapped all the same: there was no memory for its page table.
            struct page_info info;
            if (page_info_locked(mem, page, &info))
                charge_refused = true;
            return NULL;
        }
        if (mem_upgrade_no_wait) {
            // The translator holds asbestos->lock, which a thread that writes
            // mem->lock may take: letting go of the read lock here would let
            // that thread in, to wait for the translator, which would then
            // wait for it.
            mem_upgrade_refused = true;
            return NULL;
        }
#ifndef NDEBUG
        remapped = true;
#endif
        read_wrunlock(&mem->lock);
        if (in_jit) {
            if (!write_wrtrylock(&mem->lock)) {
                reacquire_read_after_failed_jit_upgrade(&mem->lock);
                return NULL;
            }
        } else {
            write_wrlock(&mem->lock);
        }
        entry = mem_pt(mem, page);
        // Never retain a reservation pointer across an unlocked interval.
        res = mem_find_reservation(mem, page);
        if (entry == NULL && res != NULL && (res->flags & P_RWX)) {
            // Commit the faulting page and up to LAZY_COMMIT_PAGES - 1
            // unmapped neighbours of the same reservation (same protection,
            // never past its end) as zero-filled, uncharged pages; each one
            // is charged by its own first write below.
            //
            // Locking: the write lock excludes every guest thread's quantum
            // (they run holding the read lock) and every other mapper, so the
            // range found here is still unmapped when it is filled, and two
            // threads faulting the same or neighbouring pages commit them
            // once: the second finds the entry (or the shortened run) after
            // the first unlocks. munmap/mprotect/mremap/madvise and fork
            // (mm_copy) also take the write lock, so they see the reservation
            // either before the commit or with these entries in place, never
            // half filled. No mem_changed(): the pages had no entry, so no
            // TLB entry, translated block or cached pointer can refer to them,
            // and bumping the generation would flush every thread's TLB for
            // nothing.
            page_t lo = page;
            pages_t count = 1;
            // Shared pages are charged when they get backing, so a shared
            // reservation commits only the faulting page.
            if (!(res->flags & P_SHARED))
                lazy_commit_range(mem, res, page, &lo, &count);
            unsigned commit_flags = res->flags & ~P_GROWSDOWN;
            int map_err = map_nothing(mem, lo, count, commit_flags, false);
            if (map_err < 0 && count > 1)
                map_err = map_nothing(mem, page, 1, commit_flags, false);
            // No backing (cap, admission, host memory): the documented SIGBUS.
            if (map_err < 0)
                charge_refused = true;
            if (map_err < 0 && g_trace_faults) {
                int host_errno = errno;
                printk("LAZYDIAG commit failed: page=%#llx err=%d errno=%d res_flags=%#x anon_pages=%ld\n",
                    (unsigned long long)page, map_err, host_errno, res->flags, lazydiag_anon_pages());
            }
        } else if (entry == NULL && g_trace_faults) {
            printk("LAZYDIAG no commit: page=%#llx res=%s res_flags=%#x\n", (unsigned long long)page,
                res ? "yes" : "no", res ? res->flags : 0);
        }
        write_wrunlock(&mem->lock);
        read_wrlock(&mem->lock);
        entry = mem_pt(mem, page);
    }

have_entry:
    if (entry != NULL && (type == MEM_WRITE || type == MEM_WRITE_PTRACE)) {
        // if page is unwritable, well tough luck
        if (type != MEM_WRITE_PTRACE && !(pt_entry_flags(entry) & P_WRITE))
            return NULL;
        if ((pt_entry_flags(entry) & P_COW) || type == MEM_WRITE_PTRACE) {
#ifndef NDEBUG
            remapped = true;
#endif
            read_wrunlock(&mem->lock);
            // in_jit also covers gadgets: returning a synthetic fault here
            // can replay non-restartable pre-index/writeback state. Keep the
            // existing waiting protocol (write_wrlock itself uses try/backoff).
            write_wrlock(&mem->lock);
            // Allocate against the current entry, not flags/backing retained
            // across a lock upgrade. Failure must preserve flags and ownership.
            entry = mem_pt(mem, page);
            bool failed = false;
            if (entry != NULL && ((entry->flags & P_COW) || type == MEM_WRITE_PTRACE)) {
                unsigned flags = entry->flags & ~P_COW;
                if (type == MEM_WRITE_PTRACE) flags |= P_WRITE;
                // Host PROT_NONE backing cannot be copied safely. Refuse rather
                // than temporarily exposing shared backing or crashing the host.
                failed = !(entry->flags & P_RWX) ||
                    (type == MEM_WRITE && !(entry->flags & P_WRITE));
                // The private copy is written at once, so an anonymous one is
                // charged. A charged original hands its charge over when
                // pt_map_accounted unmaps it; an uncharged one needs a new page.
                bool precharged = false;
                if (flags & (P_ANONYMOUS | P_PRIVATE_COPY)) {
                    precharged = !(flags & P_CHARGED);
                    flags |= P_CHARGED;
                }
                struct ish_memory_ticket ticket = {0};
                if (!failed && !ish_memory_reserve_ticket(precharged ? 1 : 0, PAGE_SIZE, &ticket)) {
                    failed = true;
                    charge_refused = true;
                }
                void *copy = MAP_FAILED;
                if (!failed) {
                    copy = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, 0, 0);
                    failed = copy == MAP_FAILED;
                }
                if (!failed) {
                    // A file page past its file's end (the file was truncated
                    // since it was mapped) faults on the host: the copy fails,
                    // which the guest sees as SIGBUS, as on Linux. Nothing is
                    // held across the jump but this frame's state, so the
                    // cleanup below releases the copy, the ticket and the lock.
                    const char *src = (const char *)entry->data->data + entry->offset;
                    if (entry->data->fd != NULL ? host_copy_guarded(copy, src, PAGE_SIZE) != 0 :
                            (memcpy(copy, src, PAGE_SIZE), false)) {
                        failed = true;
                        charge_refused = true;
                    }
                    // The copy keeps the mapping's name in /proc/PID/maps
                    // ([vdso], [vvar]), as on Linux.
                    const char *name = entry->data->name;
                    // And it stays a page of its file, if it is one.
                    size_t file_offset = 0;
                    struct fd *file = flags & (P_SHARED | P_ANONYMOUS) ? NULL :
                        mem_page_file(entry->data, entry->offset, &file_offset);
                    if (file != NULL)
                        fd_retain(file);
                    if (!failed)
                        failed = pt_map_accounted(mem, page, 1, copy, 0, flags, precharged, true, false, NULL) < 0;
                    if (!failed) {
                        struct data *copied = mem_pt(mem, page)->data;
                        copied->name = name;
                        copied->copied_from = file;
                        copied->copied_offset = file_offset;
                    } else if (file != NULL) {
                        defer_unmapped_close(file);
                    }
                }
                bool orphaned = failed && copy != MAP_FAILED && munmap(copy, PAGE_SIZE) < 0;
                if (ticket.active) {
                    if (orphaned) ish_memory_abandon_ticket(&ticket);
                    else {
                        uint64_t debt = anon_pages_finish_ticket(&ticket, !failed);
                        if (!failed) atomic_fetch_add(&mem_pt(mem, page)->data->policy_bytes, debt);
                    }
                }
            }
            write_wrunlock(&mem->lock);
            read_wrlock(&mem->lock);
            if (failed) return NULL;
            // Between the two locks a thread that waited for the write lock
            // may have forked, and the page is shared once more. That is no
            // fault of this access, which would end a program whose signal
            // frame it is. Each round follows another fork.
            entry = mem_pt(mem, page);
            if (entry != NULL && (pt_entry_flags(entry) & P_COW))
                goto have_entry;
        }
        // First write to an anonymous page: charge it now. Pages that have
        // never been written are zero and cost nothing against the cap.
        if (type == MEM_WRITE) {
            entry = mem_pt(mem, page);
            unsigned flags = entry != NULL ? pt_entry_flags(entry) : 0;
            if (entry != NULL && anon_page_needs_charge(flags) && P_WRITABLE(flags)) {
                if (!anon_charge_first_write(entry)) {
                    charge_refused = true;
                    return NULL;
                }
                __atomic_fetch_add(&mem->first_writes, 1, __ATOMIC_RELEASE);
            }
        }
        // First write through a mapping to a file page charged by the page
        // (a memfd): the file charges it once, whatever maps it.
        if (type == MEM_WRITE) {
            entry = mem_pt(mem, page);
            unsigned flags = entry != NULL ? pt_entry_flags(entry) : 0;
            if ((flags & (P_FILE_TOUCH | P_FILE_TOUCHED)) == P_FILE_TOUCH && P_WRITABLE(flags)) {
                struct fd *file = entry->data->fd;
                uint64_t offset = entry->offset +
                    (uint64_t) (entry->data->file_offset / real_page_size * real_page_size);
                if (file != NULL && file->ops->charge_write != NULL &&
                        file->ops->charge_write(file, offset) < 0) {
                    charge_refused = true;
                    return NULL;
                }
                __atomic_fetch_or(&entry->flags, P_FILE_TOUCHED, __ATOMIC_RELAXED);
            }
        }
        // Also invalidate ordinary writes to already-writable backing.
        // This runs before the caller copies the data (__user_write_mem), so
        // another thread can translate the page in between and keep a block
        // of the old bytes after a kernel write into code (read() into an
        // executable page). That is safe only because the guest must flush the
        // instruction cache for the written code afterwards (c_ic_ivau), which
        // drops such a block.
        asbestos_invalidate_page(mem->mmu.asbestos, page);
    }

    void *ptr = mem_ptr_nofault(mem, addr, type);
#ifndef NDEBUG
    // OpenMinis bea892fc/57c1f142: releasing mem->lock permits another
    // mapper or CoW resolver to replace backing. Equality is only meaningful
    // while the original read-lock interval remained uninterrupted.
    assert(remapped || old_ptr == NULL || old_ptr == ptr || type == MEM_WRITE_PTRACE);
#endif
    return ptr;
}

static void *mem_mmu_translate(struct mmu *mmu, addr_t addr, int type) {
    // Use mem_ptr instead of mem_ptr_nofault to properly handle:
    // 1. Copy-on-write (COW) pages - need to copy before write
    // 2. Growing stack pages (P_GROWSDOWN)
    struct mem *mem = container_of(mmu, struct mem, mmu);
    void *ptr = mem_ptr(mem, addr, type);
    // Translated code does not look at the protection of what it reads, so a
    // page without access gets no translation. (The host page's own protection
    // cannot stand for it where the page shares a 16 KiB one, see host_protect_none.)
    if (type == MEM_READ && ptr != NULL && !(pt_entry_flags(mem_pt(mem, PAGE(addr))) & P_RWX))
        return NULL;
    return ptr;
}

static void *mem_mmu_translate_write_nofault(struct mmu *mmu, addr_t addr) {
    return mem_ptr_nofault(container_of(mmu, struct mem, mmu), addr, MEM_WRITE);
}

static struct mmu_ops mem_mmu_ops = {
    .translate = mem_mmu_translate,
    .translate_write_nofault = mem_mmu_translate_write_nofault,
};

int mem_segv_reason(struct mem *mem, addr_t addr) {
    struct pt_entry *pt = mem_pt(mem, PAGE(addr));
    if (pt == NULL)
        return SEGV_MAPERR_;
    return SEGV_ACCERR_;
}

size_t real_page_size;
__attribute__((constructor)) static void get_real_page_size() {
    real_page_size = sysconf(_SC_PAGESIZE);
}

void mem_coredump(struct mem *mem, const char *file) {
    int fd = open(file, O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (fd < 0) {
        perror("open");
        return;
    }
    if (ftruncate(fd, 0xffffffff) < 0) {
        perror("ftruncate");
        return;
    }

    int pages = 0;
    for (page_t page = 0; page < MEM_PAGES; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL)
            continue;
        pages++;
        if (lseek(fd, (off_t)(page << PAGE_BITS), SEEK_SET) < 0) {
            perror("lseek");
            return;
        }
        if (write(fd, entry->data->data, PAGE_SIZE) < 0) {
            perror("write");
            return;
        }
    }
    printk("dumped %d pages\n", pages);
    close(fd);
}
