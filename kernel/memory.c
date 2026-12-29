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
static struct mmu_ops mem_mmu_ops;

#include "kernel/mm.h"
#include "kernel/memory_policy.h"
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
    mem->mmap_hint = 0;
    mem->reservations = NULL;
    mem->mmu.ops = &mem_mmu_ops;
    mem->mmu.asbestos = asbestos_new(&mem->mmu);
    mem->mmu.changes = 0;
#ifdef GUEST_ARM64
    lock_init(&mem->mmu.tlbs_lock);
    list_init(&mem->mmu.tlbs);
#endif
    wrlock_init(&mem->lock);
    lock_init(&mem->cow_lock);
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
    mem_changed(mem);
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
    res->start = start;
    res->pages = pages;
    res->flags = flags | P_ANONYMOUS;
    res->next = mem->reservations;
    mem->reservations = res;
    mem_changed(mem);
    return 0;
}

void mem_remove_reservations(struct mem *mem, page_t start, pages_t pages) {
    if (pages == 0)
        return;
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
    // A caller whose mapping then fails publishes nothing else (a MAP_FIXED
    // file mapping, kernel/mmap.c), and /proc's counts follow this.
    if (changed)
        mem_changed(mem);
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
        unsigned new_flags = flags | (old_flags & P_ANONYMOUS);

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
    if (changed) mem_changed(mem);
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
    write_wrunlock(&mem->lock);
    wrlock_destroy(&mem->lock);
    mem_close_unmapped_files();
#ifdef GUEST_ARM64
    // All guest quanta/cleanup detach before their final mm_release.
    assert(list_empty(&mem->mmu.tlbs));
    pthread_mutex_destroy(&mem->mmu.tlbs_lock.m);
#endif
}

// Navigate 4-level page table to find L3 entry, creating intermediate nodes as needed
static struct pt_entry *mem_pt_new(struct mem *mem, page_t page) {
    struct pt_node *l0 = mem->pgdir;
    int i0 = PT_INDEX(page, 0);
    struct pt_node *l1 = l0->children[i0];
    if (l1 == NULL) {
        l1 = l0->children[i0] = calloc(1, sizeof(struct pt_node));
        mem->pgdir_used++;
    }

    int i1 = PT_INDEX(page, 1);
    struct pt_node *l2 = l1->children[i1];
    if (l2 == NULL)
        l2 = l1->children[i1] = calloc(1, sizeof(struct pt_node));

    int i2 = PT_INDEX(page, 2);
    struct pt_entry *l3 = l2->children[i2];
    if (l3 == NULL)
        l3 = l2->children[i2] = calloc(PT_ENTRIES, sizeof(struct pt_entry));

    int i3 = PT_INDEX(page, 3);
    return &l3[i3];
}

struct pt_entry *mem_pt(struct mem *mem, page_t page) {
    struct pt_node *l0 = mem->pgdir;
    if (l0 == NULL) return NULL;

    struct pt_node *l1 = l0->children[PT_INDEX(page, 0)];
    if (l1 == NULL) return NULL;

    struct pt_node *l2 = l1->children[PT_INDEX(page, 1)];
    if (l2 == NULL) return NULL;

    struct pt_entry *l3 = l2->children[PT_INDEX(page, 2)];
    if (l3 == NULL) return NULL;

    struct pt_entry *entry = &l3[PT_INDEX(page, 3)];
    if (entry->data == NULL) return NULL;
    return entry;
}

static void mem_pt_del(struct mem *mem, page_t page) {
    struct pt_entry *entry = mem_pt(mem, page);
    if (entry != NULL)
        entry->data = NULL;
}

// Skip over large unallocated regions efficiently by checking intermediate levels
void mem_next_page(struct mem *mem, page_t *page) {
    (*page)++;
    if (*page >= MEM_PAGES)
        return;

    struct pt_node *l0 = mem->pgdir;
    if (l0 == NULL) { *page = MEM_PAGES; return; }

    while (*page < MEM_PAGES) {
        int i0 = PT_INDEX(*page, 0);
        struct pt_node *l1 = l0->children[i0];
        if (l1 == NULL) {
            // Skip entire L0 region (2^27 pages)
            *page = (((*page >> (PT_BITS * 3)) + 1) << (PT_BITS * 3));
            continue;
        }

        int i1 = PT_INDEX(*page, 1);
        struct pt_node *l2 = l1->children[i1];
        if (l2 == NULL) {
            // Skip entire L1 region (2^18 pages)
            *page = (((*page >> (PT_BITS * 2)) + 1) << (PT_BITS * 2));
            continue;
        }

        int i2 = PT_INDEX(*page, 2);
        struct pt_entry *l3 = l2->children[i2];
        if (l3 == NULL) {
            // Skip entire L2 region (2^9 = 512 pages)
            *page = (((*page >> PT_BITS) + 1) << PT_BITS);
            continue;
        }
        // Found a populated L3 array — page might exist here
        return;
    }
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

// Scan downward from 'start' to MMAP_HOLE_END, skipping unallocated page table
// subtrees for efficiency (L0 covers 2^27 pages, L1 2^18, L2 2^9).
static page_t pt_find_hole_from(struct mem *mem, pages_t size, page_t start) {
    struct pt_node *l0 = mem->pgdir;
    page_t hole_end = 0;
    bool in_hole = false;

    page_t page = start;
    while (page > MMAP_HOLE_END) {
        // Fast-skip unallocated L0 subtrees
        int i0 = PT_INDEX(page, 0);
        struct pt_node *l1 = l0 ? l0->children[i0] : NULL;
        if (l1 == NULL) {
            page_t l0_base = (page_t)i0 << (PT_BITS * 3);
            if (!in_hole) { in_hole = true; hole_end = page + 1; }
            page_t effective_base = (l0_base > MMAP_HOLE_END) ? l0_base : MMAP_HOLE_END + 1;
            if (in_hole && hole_end - effective_base >= size)
                return hole_end - size;
            if (l0_base == 0) break;
            page = l0_base - 1;
            continue;
        }

        // Fast-skip unallocated L1 subtrees
        int i1 = PT_INDEX(page, 1);
        struct pt_node *l2 = l1->children[i1];
        if (l2 == NULL) {
            page_t l1_base = ((page_t)i0 << (PT_BITS * 3)) | ((page_t)i1 << (PT_BITS * 2));
            if (!in_hole) { in_hole = true; hole_end = page + 1; }
            page_t effective_base = (l1_base > MMAP_HOLE_END) ? l1_base : MMAP_HOLE_END + 1;
            if (in_hole && hole_end - effective_base >= size)
                return hole_end - size;
            if (l1_base == 0) break;
            page = l1_base - 1;
            continue;
        }

        // Fast-skip unallocated L2 subtrees
        int i2 = PT_INDEX(page, 2);
        struct pt_entry *l3 = l2->children[i2];
        if (l3 == NULL) {
            page_t l2_base = ((page_t)i0 << (PT_BITS * 3)) | ((page_t)i1 << (PT_BITS * 2)) | ((page_t)i2 << PT_BITS);
            if (!in_hole) { in_hole = true; hole_end = page + 1; }
            page_t effective_base = (l2_base > MMAP_HOLE_END) ? l2_base : MMAP_HOLE_END + 1;
            if (in_hole && hole_end - effective_base >= size)
                return hole_end - size;
            if (l2_base == 0) break;
            page = l2_base - 1;
            continue;
        }

        // L3 exists — check individual pages
        if (mem_pt(mem, page) != NULL) {
            in_hole = false;
        } else {
            if (!in_hole) { in_hole = true; hole_end = page + 1; }
            if (hole_end - page >= size)
                return page;
        }
        if (page == 0) break;
        page--;
    }
    return BAD_PAGE;
}

// Scan upward in the high address space (above 4GB) for large allocations
// that don't fit in the low region. Used for Wasm guard regions etc.
page_t pt_find_hole_high(struct mem *mem, pages_t size) {
    // Search from 0x100000 (4GB) upward to USER_ADDR_MAX_PAGE. Large
    // MAP_NORESERVE arenas are represented as reservations without allocating
    // page-table nodes, so an empty L0 subtree is not necessarily free. Walk
    // reservations inside each empty subtree before accepting a high hole.
    page_t page = 0x100000; // Start at 4GB

    while (page < USER_ADDR_MAX_PAGE) {
        int i0 = PT_INDEX(page, 0);
        struct pt_node *l0 = mem->pgdir;
        struct pt_node *l1 = l0 ? l0->children[i0] : NULL;
        page_t l0_size = (page_t)1 << (PT_BITS * 3);
        page_t l0_base = (page_t)i0 << (PT_BITS * 3);
        page_t subtree_end = l0_base + l0_size;
        if (subtree_end > USER_ADDR_MAX_PAGE)
            subtree_end = USER_ADDR_MAX_PAGE;

        if (l1 == NULL) {
            page_t candidate = l0_base < page ? page : l0_base;
            while (candidate < subtree_end) {
                struct mem_reservation *first = NULL;
                for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
                    page_t r_end = r->start + r->pages;
                    if (r_end <= candidate || r->start >= subtree_end)
                        continue;
                    if (r->start <= candidate) {
                        candidate = r_end;
                        first = r;
                        break;
                    }
                    if (first == NULL || r->start < first->start)
                        first = r;
                }
                if (first == NULL) {
                    if (subtree_end - candidate >= size)
                        return candidate;
                    break;
                }
                if (first->start > candidate) {
                    if (first->start - candidate >= size)
                        return candidate;
                    candidate = first->start + first->pages;
                }
            }
            page = subtree_end;
            continue;
        }

        // L1 exists — something is mapped here, skip the whole subtree.
        page = subtree_end;
    }
    return BAD_PAGE;
}

page_t pt_find_hole(struct mem *mem, pages_t size) {
    page_t start = mem->mmap_hint;
    if (start == 0 || start > MMAP_HOLE_START || start <= MMAP_HOLE_END + size)
        start = MMAP_HOLE_START;

    // Try low address space with reservation awareness.
    // If a candidate overlaps a reservation, retry below the reservation.
    for (int attempt = 0; attempt < 10; attempt++) {
        page_t result = pt_find_hole_from(mem, size, start);
        if (result == BAD_PAGE)
            break;
        if (!mem_range_has_reservation(mem, result, size)) {
            mem->mmap_hint = (result > 0) ? result - 1 : 0;
            return result;
        }
        // Skip below the overlapping reservation
        for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
            if (r->start < result + size && r->start + r->pages > result) {
                start = (r->start > 0) ? r->start - 1 : 0;
                break;
            }
        }
    }

    // Wrap around from top
    if (start < MMAP_HOLE_START) {
        start = MMAP_HOLE_START;
        for (int attempt = 0; attempt < 10; attempt++) {
            page_t result = pt_find_hole_from(mem, size, start);
            if (result == BAD_PAGE)
                break;
            if (!mem_range_has_reservation(mem, result, size)) {
                mem->mmap_hint = (result > 0) ? result - 1 : 0;
                return result;
            }
            for (struct mem_reservation *r = mem->reservations; r; r = r->next) {
                if (r->start < result + size && r->start + r->pages > result) {
                    start = (r->start > 0) ? r->start - 1 : 0;
                    break;
                }
            }
        }
    }

    // Low 4GB exhausted — try high address space (above 4GB).
    page_t result = pt_find_hole_high(mem, size);
    if (result != BAD_PAGE && !mem_range_has_reservation(mem, result, size))
        return result;

    return BAD_PAGE;
}


bool pt_is_hole(struct mem *mem, page_t start, pages_t pages) {
    // mem_next_page steps over page-table subtrees that hold nothing.
    for (page_t page = start; page < page_range_end(start, pages); mem_next_page(mem, &page)) {
        if (mem_pt(mem, page) != NULL)
            return false;
    }
    if (mem_range_has_reservation(mem, start, pages))
        return false;
    return true;
}

// publish=false is only for filling pages that had no entry (see the lazy
// commit in mem_ptr): no TLB or block cache can hold anything for them.
static int pt_map_accounted(struct mem *mem, page_t start, pages_t pages,
        void *memory, size_t offset, unsigned flags, bool precharged, bool publish) {
    (void)precharged; // also buildable with anonymous accounting disabled
    if (memory == MAP_FAILED)
        return errno_map();

    // If this fails, the munmap in pt_unmap would probably fail.
    assert((uintptr_t) memory % real_page_size == 0 || memory == vdso_data);

    struct data *data = malloc(sizeof(struct data));
    if (data == NULL)
        return _ENOMEM;
    *data = (struct data) {
        .data = memory,
        .size = pages * PAGE_SIZE + offset,

#if LEAK_DEBUG
        .pid = current ? current->pid : 0,
        .dest = start << PAGE_BITS,
#endif
    };

    // Nothing can fail from here on: replace what was mapped, one unmap per
    // run of mapped pages, so a MAP_FIXED over a large mapping publishes one
    // change and releases its host pages together rather than page by page.
    for (page_t page = start; page < start + pages; mem_next_page(mem, &page)) {
        if (mem_pt(mem, page) == NULL)
            continue;
        page_t end = page + 1;
        while (end < start + pages && mem_pt(mem, end) != NULL)
            end++;
        pt_unmap_always(mem, page, end - page);
        page = end - 1;
    }
    // One reference per page, taken at once: the backing is not reachable
    // until these entries exist, and an atomic add per page dominated the
    // cost of mapping a large range (a 128 MiB thread stack).
    atomic_store(&data->refcount, (unsigned) pages);
    for (page_t page = start; page < start + pages; page++) {
        struct pt_entry *pt = mem_pt_new(mem, page);
        pt->data = data;
        pt->offset = ((page - start) << PAGE_BITS) + offset;
        pt->flags = flags;
    }
#if ANON_MMAP_LIMIT_PAGES > 0
    if (!precharged && anon_page_is_charged(flags))
        atomic_fetch_add(&anon_page_count, (long)pages);
#endif
    if (publish)
        mem_changed(mem);
    return 0;
}

int pt_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags) {
    return pt_map_accounted(mem, start, pages, memory, offset, flags, false, true);
}

int pt_unmap(struct mem *mem, page_t start, pages_t pages) {
    for (page_t page = start; page < start + pages; page++)
        if (mem_pt(mem, page) == NULL)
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

// Gives back count page references of a backing at once, and destroys it
// when they were the last. A destroyed backing's host pages are not released
// separately: the munmap gives them all back.
static void unmap_put_backing(struct unmap_state *st, struct data *data, unsigned count) {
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
    // vdso wasn't allocated with mmap, it's just in our data segment
    if (data->data != vdso_data) {
        if (munmap(data->data, data->size) == 0)
            ish_memory_policy_release(atomic_load(&data->policy_bytes));
    }
    if (data->fd != NULL)
        defer_unmapped_close(data->fd);
    free(data);
}

int pt_unmap_always(struct mem *mem, page_t start, pages_t pages) {
    // Reset mmap_hint if freed region is above it, so pt_find_hole can
    // reuse the freed space on the next mmap(addr=0).
    if (start + pages - 1 > mem->mmap_hint)
        mem->mmap_hint = start + pages - 1;

    mem_remove_reservations(mem, start, pages);

    // A private anonymous entry that is neither CoW nor shared is the only
    // user of its offset in its backing. Once every guest page of a host page
    // has been removed here, nothing can reach that host page again. Emptied
    // host pages are collected into one range per backing and released after
    // the walk, unless the whole backing is unmapped anyway.
    struct unmap_state st = {0};
    size_t run_seen = 0, per_host_page = real_page_size / PAGE_SIZE;
    // Consecutive pages of one backing give their references back in one
    // atomic subtraction: `dropped` pages of `held` are gone but not yet
    // subtracted. An atomic per page dominated the cost of unmapping a large
    // range (a 128 MiB thread stack).
    struct data *held = NULL;
    unsigned dropped = 0;

    for (page_t page = start; page < start + pages; mem_next_page(mem, &page)) {
        struct pt_entry *pt = mem_pt(mem, page);
        if (pt == NULL)
            continue;

        asbestos_invalidate_page(mem->mmu.asbestos, page);
        struct data *data = pt->data;
        if (data != held) {
            unmap_put_backing(&st, held, dropped);
            held = data;
            dropped = 0;
        }
#if ANON_MMAP_LIMIT_PAGES > 0
        // Decrement per-page for anonymous mappings. This correctly handles
        // partial unmaps (munmap of subset of original mmap region) where the
        // data object's refcount doesn't reach 0 but the guest page is gone.
        if (anon_page_is_charged(pt->flags))
            atomic_fetch_sub(&anon_page_count, 1);
#endif
        unsigned flags = pt->flags;
        uintptr_t host_page = ((uintptr_t)data->data + pt->offset) & ~(uintptr_t)(real_page_size - 1);
        mem_pt_del(mem, page);
        // References left on the backing, this page's included. Exact for
        // the host page bookkeeping below: a backing with a private, non-CoW
        // page here has no user in another address space (fork makes every
        // page CoW, and a CoW write moves the page to a new backing), so only
        // this walk, under the write lock, changes its count.
        unsigned refs = atomic_load(&data->refcount) - dropped;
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
    unmap_put_backing(&st, held, dropped);
    release_host_pages(st.free_lo, st.free_hi);
    mem_changed(mem);
    return 0;
}

static int map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags, bool publish) {
    if (pages == 0) return 0;
    // Use host PROT_NONE for guest PROT_NONE mappings. Go runtime reserves
    // ~1.1GB of PROT_NONE address space for page summaries; allocating real
    // memory for these wastes physical RAM and causes iOS jetsam kills.
    int host_prot = PROT_READ | PROT_WRITE;
    if (!(flags & P_READ) && !(flags & P_WRITE) && !(flags & P_EXEC))
        host_prot = PROT_NONE;
    size_t map_size = (size_t)pages * PAGE_SIZE;
    flags = (flags | P_ANONYMOUS) & ~P_CHARGED;
    // Private pages are charged on their first write (mem_ptr), so untouched
    // address space costs nothing against the cap. Shared anonymous pages are
    // charged here, whatever their protection: Linux accounts shmem when it is
    // created, and any alias (a forked child, after an mprotect) may write
    // them without this mapping's page ever faulting.
    bool charge_now = (flags & P_SHARED) != 0;
    if (charge_now)
        flags |= P_CHARGED;
    // Host backing for accessible pages still goes through pressure admission.
    struct ish_memory_ticket ticket = {0};
    if (!ish_memory_reserve_ticket(charge_now ? (long)pages : 0,
            (flags & P_RWX) ? map_size : 0, &ticket))
        return _ENOMEM;
    void *memory = mmap(NULL, map_size, host_prot, MAP_PRIVATE | MAP_ANONYMOUS, 0, 0);
    int err = memory == MAP_FAILED ? _ENOMEM :
        pt_map_accounted(mem, start, pages, memory, 0, flags, true, publish);
    // Keep pending admission through cleanup, then transfer debt to the backing.
    if (err < 0 && memory != MAP_FAILED && munmap(memory, map_size) < 0) {
        // The guest map failed, but the host backing may still exist. Refund
        // logical pages without granting the pressure budget fictitious credit.
        ish_memory_abandon_ticket(&ticket);
        return err;
    }
    uint64_t debt = anon_pages_finish_ticket(&ticket, err == 0);
    if (err == 0) atomic_fetch_add(&mem_pt(mem, start)->data->policy_bytes, debt);
    return err;
}

int pt_map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    return map_nothing(mem, start, pages, flags, true);
}

// Metadata flags that must be preserved across mprotect — they track
// allocation type and state, not user-visible protection bits. A written page
// keeps its contents, and so its charge, whatever its protection.
#define P_META_FLAGS (P_ANONYMOUS | P_GROWSDOWN | P_COW | P_SHARED | P_CHARGED | P_PRIVATE_COPY | \
        P_FILE_TOUCH | P_FILE_TOUCHED | P_WIPEONFORK | P_DONTFORK | \
        P_NEVER_WRITE | P_LOCKED)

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

// Whether every page of the range is mapped or inside a lazy reservation.
// Linux fails mprotect and madvise with ENOMEM otherwise. A reservation is
// stepped over whole, so a large untouched one costs one lookup.
bool mem_range_is_mapped(struct mem *mem, page_t start, pages_t pages) {
    page_t end = page_range_end(start, pages);
    for (page_t page = start; page < end; ) {
        if (mem_pt(mem, page) != NULL) {
            page++;
            continue;
        }
        struct mem_reservation *r = mem_find_reservation(mem, page);
        if (r == NULL)
            return false;
        page = page_range_end(r->start, r->pages);
    }
    return true;
}

// The host page under a guest page.
static uintptr_t host_page_of(struct pt_entry *entry) {
    return ((uintptr_t) entry->data->data + entry->offset) & ~(uintptr_t) (real_page_size - 1);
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

static bool host_protectable(const struct pt_entry *entry) {
    return entry != NULL && (pt_entry_flags(entry) & (P_ANONYMOUS | P_SHARED)) == P_ANONYMOUS &&
        entry->data->fd == NULL && entry->data->data != vdso_data && !entry->data->moved;
}

// Whether only this address space maps the backing of the entry at page. A
// copy-on-write page stays marked after the fork that shared it is gone;
// then every reference to the backing is a page here, at its place in order
// (a private anonymous backing is mapped at one place). Called with the
// memory lock held: no fork of this address space adds references meanwhile.
static bool backing_private(struct mem *mem, page_t page, const struct pt_entry *entry) {
    if (!(pt_entry_flags(entry) & P_COW))
        return true;
    struct data *data = entry->data;
    page_t below = entry->offset >> PAGE_BITS;
    if (below > page)
        return false;
    page_t base = page - below, count = data->size >> PAGE_BITS;
    unsigned refs = atomic_load(&data->refcount), here = 0;
    for (page_t p = base; p < base + count && p < MEM_PAGES; p++) {
        struct pt_entry *e = mem_pt(mem, p);
        if (e != NULL && e->data == data)
            here++;
    }
    return here == refs;
}

bool mem_host_page_private(struct mem *mem, page_t page) {
    struct pt_entry *entry = mem_pt(mem, page);
    return host_protectable(entry) && backing_private(mem, page, entry);
}

// Whether every guest page on the host page under page is protectable and
// without access; the backing is known to be private to this address space.
// Offsets of the backing mapped at no guest page (unmapped since) are
// unreachable; one inside a reservation may be mapped later.
static bool host_page_no_access(struct mem *mem, page_t page) {
    struct pt_entry *entry = mem_pt(mem, page);
    if (!host_protectable(entry) || (entry->flags & P_RWX) || real_page_size < PAGE_SIZE)
        return false;
    struct data *data = entry->data;
    size_t first = entry->offset & ~(size_t) (real_page_size - 1);
    for (size_t offset = first; offset < first + real_page_size && offset < data->size; offset += PAGE_SIZE) {
        if (offset == entry->offset)
            continue;
        page_t other = page + (offset > entry->offset ? (offset - entry->offset) >> PAGE_BITS :
            -(page_t) ((entry->offset - offset) >> PAGE_BITS));
        if (other >= MEM_PAGES)
            return false;
        struct pt_entry *e = mem_pt(mem, other);
        if (e == NULL || e->data != data || e->offset != offset) {
            if (mem_find_reservation(mem, other) != NULL)
                return false;
            continue;
        }
        if (!host_protectable(e) || (e->flags & P_RWX))
            return false;
    }
    return true;
}

// After pages [start, end) of one run (one backing, consecutive offsets,
// the same flags) lost all access: the host pages that may lose theirs.
static void host_protect_none(struct mem *mem, page_t start, page_t end) {
    struct pt_entry *first = mem_pt(mem, start), *last = mem_pt(mem, end - 1);
    if (!host_protectable(first) || last == NULL || real_page_size < PAGE_SIZE ||
            !backing_private(mem, start, first))
        return;
    uintptr_t lo = host_page_of(first), hi = host_page_of(last) + real_page_size;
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
    bool changed = false;
    if (!mem_range_is_mapped(mem, start, pages))
        return _ENOMEM;
    page_t end = page_range_end(start, pages);
    // Pages are handled in runs: neighbours on one backing, at consecutive
    // offsets, with the same flags (apart from P_CHARGED). A run needs the
    // same admission and host protection on every page, so each step below
    // does for several pages what used to be done page by page. Steps grow
    // 1, 2, 4, ... pages: a large run (a 128 MiB thread stack) takes a few
    // host calls instead of one per page, and a host failure still publishes
    // every step completed before it.
    for (page_t page = start; page < end; ) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL) {
            mem_next_page(mem, &page);
            continue;
        }
        struct data *backing = entry->data;
        unsigned old_flags = entry->flags;
        page_t run_end = page + 1;
        while (run_end < end) {
            struct pt_entry *next = mem_pt(mem, run_end);
            if (next == NULL || next->data != backing ||
                    next->offset != entry->offset + ((size_t) (run_end - page) << PAGE_BITS) ||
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
        if ((flags & P_WRITE) || (old_flags & P_ANONYMOUS)) prot |= PROT_WRITE;

        pages_t step = 1;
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
                uintptr_t lo = host_page_of(mem_pt(mem, p));
                uintptr_t hi = host_page_of(mem_pt(mem, q - 1)) + real_page_size;
                if (mprotect((void *) lo, hi - lo, prot) < 0) {
                    err = errno_map();
                    if (ticket.active) {
                        anon_pages_finish_ticket(&ticket, false);
                        atomic_store(&backing->policy_bytes, old_debt);
                    }
                    goto out;
                }
            }
            for (page_t i = p; i < q; i++) {
                struct pt_entry *e = mem_pt(mem, i);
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
    if (changed) mem_changed(mem);
    return err;
}

// Runs of pages without access in [start, end) whose host pages may have
// lost their access (host_protect_none): with open, those with a written
// page get read-write access back, one host call per run; without, every
// run is closed again where it can be.
static void host_runs_no_access(struct mem *mem, page_t start, page_t end, bool open) {
    for (page_t page = start; page < end; ) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL || !host_protectable(entry) || (entry->flags & P_RWX)) {
            mem_next_page(mem, &page);
            continue;
        }
        bool written = anon_page_is_charged(entry->flags);
        page_t run_end = page + 1;
        struct pt_entry *last = entry;
        while (run_end < end) {
            struct pt_entry *next = mem_pt(mem, run_end);
            if (next == NULL || next->data != entry->data ||
                    next->offset != entry->offset + ((size_t) (run_end - page) << PAGE_BITS) ||
                    !host_protectable(next) || (next->flags & P_RWX))
                break;
            written |= anon_page_is_charged(next->flags);
            last = next;
            run_end++;
        }
        if (open && written && backing_private(mem, page, entry)) {
            uintptr_t lo = host_page_of(entry), hi = host_page_of(last) + real_page_size;
            mprotect((void *) lo, hi - lo, PROT_READ | PROT_WRITE);
        } else if (!open) {
            host_protect_none(mem, page, run_end);
        }
        page = run_end;
    }
}

int mem_discard_pages(struct mem *mem, page_t start, pages_t pages) {
    int err = 0;
    bool changed = false;
    page_t end = page_range_end(start, pages);
    // Written pages without access are zeroed below through their host
    // pages, which may have no access (host_protect_none): opened first.
    host_runs_no_access(mem, start, end, true);
    for (page_t page = start; page < end; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL)
            continue;
        unsigned flags = entry->flags;
        if (!(flags & P_ANONYMOUS)) {
            // File-backed private pages keep their file contents.
            if (entry->data->fd != NULL || !P_WRITABLE(flags))
                continue;
        } else if (!anon_page_is_charged(flags)) {
            // Never written: zero.
            continue;
        } else if (flags & P_SHARED) {
            // Linux drops only this mapping's page-table entry; the shared
            // contents stay for every mapper, this one included.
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
        // access were opened by host_runs_no_access above).
        asbestos_invalidate_page(mem->mmu.asbestos, page);
        memset((char *)entry->data->data + entry->offset, 0, PAGE_SIZE);
        if (flags & P_ANONYMOUS) {
            entry->flags = flags & ~P_CHARGED;
#if ANON_MMAP_LIMIT_PAGES > 0
            anon_pages_unreserve(1);
#endif
        }
        changed = true;
    }
    // Close them again (zeroed pages count as unwritten now: every run).
    host_runs_no_access(mem, start, end, false);
    // Under the write lock no other thread is inside a quantum; publishing
    // before it is released drops every TLB entry that could still write a
    // page that is uncharged again.
    if (changed)
        mem_changed(mem);
    return err;
}

void pt_move(struct mem *mem, page_t from, page_t to, pages_t pages) {
    for (page_t page = from; page < from + pages; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL)
            continue;
        asbestos_invalidate_page(mem->mmu.asbestos, page);
        struct pt_entry *moved = mem_pt_new(mem, to + (page - from));
        moved->data = entry->data;
        moved->offset = entry->offset;
        moved->flags = entry->flags;
        moved->data->moved = true;
        mem_pt_del(mem, page);
    }
    mem_changed(mem);
}

void pt_change_flags(struct mem *mem, page_t start, pages_t pages, unsigned set, unsigned clear) {
    for (page_t page = start; page < start + pages; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry != NULL)
            entry->flags = (entry->flags | set) & ~clear;
    }
}

int pt_copy_on_write(struct mem *src, struct mem *dst, page_t start, page_t pages) {
#if ANON_MMAP_LIMIT_PAGES > 0
    long anon_copied = 0;
#endif
    for (page_t page = start; page < start + pages; mem_next_page(src, &page)) {
        struct pt_entry *entry = mem_pt(src, page);
        if (entry == NULL)
            continue;
        if (pt_unmap_always(dst, page, 1) < 0)
            return -1;
        if (entry->flags & P_DONTFORK)
            continue;
        if (entry->flags & P_WIPEONFORK) {
            unsigned flags = entry->flags & (P_RWX | P_WIPEONFORK);
            if (map_nothing(dst, page, 1, flags, false) < 0)
                return -1;
            continue;
        }
        if (!(entry->flags & P_SHARED))
            entry->flags |= P_COW;
        entry->data->refcount++;
        struct pt_entry *dst_entry = mem_pt_new(dst, page);
        dst_entry->data = entry->data;
        dst_entry->offset = entry->offset;
        dst_entry->flags = entry->flags & ~P_LOCKED;
#if ANON_MMAP_LIMIT_PAGES > 0
        if (anon_page_is_charged(entry->flags))
            anon_copied++;
#endif
    }
#if ANON_MMAP_LIMIT_PAGES > 0
    // The child process now has its own set of anonymous pages.
    // These will be decremented per-page when the child's mm is freed.
    atomic_fetch_add(&anon_page_count, anon_copied);
#endif
    for (struct mem_reservation *r = src->reservations; r; r = r->next) {
        struct mem_reservation *copy = malloc(sizeof(struct mem_reservation));
        if (copy) {
            *copy = *r;
            copy->next = dst->reservations;
            dst->reservations = copy;
        }
    }
    mem_changed(src);
    mem_changed(dst);
    return 0;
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
        page_t p = page;
        mem_next_page(mem, &p);
        while (p < MEM_PAGES && mem_pt(mem, p) == NULL)
            mem_next_page(mem, &p);
        if (p >= MEM_PAGES)
            goto check_reservation;
        if ((pt_entry_flags(mem_pt(mem, p)) & (P_GROWSDOWN | P_WRITE)) != (P_GROWSDOWN | P_WRITE))
            goto check_reservation;

        // Enforce RLIMIT_STACK: don't grow stack beyond the limit.
        // Stack top is at STACK_TOP_PAGE (guard page), stack grows down from STACK_INIT_PAGE.
        pages_t guard_page = STACK_TOP_PAGE;
        rlim_t_ stack_limit = rlimit(RLIMIT_STACK_);
        if (stack_limit != RLIM_INFINITY_) {
            pages_t stack_pages = guard_page - page;
            if ((uint64_t)stack_pages * PAGE_SIZE > stack_limit)
                return NULL;
        }

        // Lock upgrade: release read, acquire write.
        // In JIT context (inside fiber_enter), other threads hold mem->lock
        // READ from their task_run_current, so write_wrlock deadlocks.
        // Use trylock: if contended, return NULL for INT_GPF retry from
        // handle_interrupt where the lock upgrade is safe.
#ifndef NDEBUG
        remapped = true;
#endif
        read_wrunlock(&mem->lock);
        if (in_jit || mem_upgrade_no_wait) {
            if (!write_wrtrylock(&mem->lock)) {
                // Can't get write lock — other threads hold/read-wait on this
                // writer-preferred rwlock. Re-acquire read without blocking a
                // queued writer, then return NULL for GPF retry outside JIT.
                reacquire_read_after_failed_jit_upgrade(&mem->lock);
                mem_upgrade_refused = mem_upgrade_no_wait;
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
        p = page;
        mem_next_page(mem, &p);
        while (p < MEM_PAGES && mem_pt(mem, p) == NULL) mem_next_page(mem, &p);
        stack_limit = rlimit(RLIMIT_STACK_);
        bool within_limit = stack_limit == RLIM_INFINITY_ ||
            (uint64_t)(guard_page - page) * PAGE_SIZE <= stack_limit;
        if (p < MEM_PAGES &&
                (mem_pt(mem, p)->flags & (P_GROWSDOWN | P_WRITE)) == (P_GROWSDOWN | P_WRITE) &&
                within_limit && mem_find_reservation(mem, page) == NULL &&
                pt_map_nothing(mem, page, 1, P_READ | P_WRITE | P_GROWSDOWN) >= 0)
            mem_changed(mem);
        write_wrunlock(&mem->lock);
        read_wrlock(&mem->lock);

        entry = mem_pt(mem, page);
        goto have_entry;

check_reservation: ;
        struct mem_reservation *res = mem_find_reservation(mem, page);
        if (res == NULL)
            return NULL;
#ifndef NDEBUG
        remapped = true;
#endif
        read_wrunlock(&mem->lock);
        if (in_jit || mem_upgrade_no_wait) {
            if (!write_wrtrylock(&mem->lock)) {
                reacquire_read_after_failed_jit_upgrade(&mem->lock);
                mem_upgrade_refused = mem_upgrade_no_wait;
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
            // and bumping the generation would flush every thread's TLB and
            // block cache for nothing.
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
                    if (!failed)
                        failed = pt_map_accounted(mem, page, 1, copy, 0, flags, precharged, true) < 0;
                    if (!failed)
                        mem_pt(mem, page)->data->name = name;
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
