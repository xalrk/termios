// Actual page-table/syscall accounting, not the upstream standalone model.
#include <assert.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>
#include <pthread.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "emu/tlb.h"
#include "fs/real.h"
static bool fail_data, fail_map, fail_protect, align_maps;
static int fail_maps;
// MADV_DONTNEED of this page while the next host mapping is made (another
// thread taking the write lock while a lazy commit has dropped the read lock).
static page_t discard_on_map;
void *__real_malloc(size_t);
void *__wrap_malloc(size_t n) {
    if (fail_data && n == sizeof(struct data)) { fail_data = false; return NULL; }
    return __real_malloc(n);
}
void *__real_mmap64(void *, size_t, int, int, int, off_t);
void *__wrap_mmap64(void *a, size_t n, int p, int f, int fd, off_t o) {
    if (fail_map) { fail_map = false; errno = ENOMEM; return MAP_FAILED; }
    if (fail_maps > 0) { fail_maps--; errno = ENOMEM; return MAP_FAILED; }
    if (discard_on_map) {
        page_t page = discard_on_map;
        discard_on_map = 0;
        assert(mem_discard_pages(current->mem, page, 1) == 0);
    }
    if (align_maps && a == NULL) {
        // Simulated 16 KiB host pages: backings aligned like real ones.
        size_t extra = 1 << 16;
        char *m = __real_mmap64(NULL, n + extra, p, f, fd, o);
        if (m == MAP_FAILED) return m;
        char *aligned = (char *)(((uintptr_t)m + extra - 1) & ~(uintptr_t)(extra - 1));
        if (aligned > m) munmap(m, aligned - m);
        munmap(aligned + n, (size_t)(m + n + extra - (aligned + n)));
        return aligned;
    }
    return __real_mmap64(a, n, p, f, fd, o);
}
static struct pt_entry *charge_behind;
bool __real_anon_pages_reserve(long);
bool __wrap_anon_pages_reserve(long pages) {
    // Another thread charges this entry with the last free page just before.
    if (charge_behind) {
        __atomic_fetch_or(&charge_behind->flags, P_CHARGED, __ATOMIC_RELAXED);
        charge_behind = NULL;
    }
    return __real_anon_pages_reserve(pages);
}
// Host pages of [p, p + n) that are resident.
static unsigned resident(void *p, size_t n, unsigned char *vec) {
    assert(mincore(p, n, vec) == 0);
    unsigned r = 0;
    for (size_t i = 0; i < n / 4096; i++) r += vec[i] & 1;
    return r;
}
int __real_mprotect(void *, size_t, int);
int __wrap_mprotect(void *a, size_t n, int p) {
    if (fail_protect) { fail_protect = false; errno = ENOMEM; return -1; }
    return __real_mprotect(a, n, p);
}
#define RACERS 8
#define RACE_PAGES 64
static void *race_writer(void *task) {
    current = task;
    char value = 7;
    for (int i = 0; i < RACE_PAGES; i++)
        assert(user_write(0x60000 + i * 4096, &value, 1) == 0);
    return NULL;
}
static void count(long expected) {
    long actual = atomic_load(&anon_page_count);
    if (actual != expected) fprintf(stderr, "anon count: expected %ld got %ld\n", expected, actual);
    assert(actual == expected);
}
int main(void) {
    assert(mount_root(&realfs, "/") == 0);
    assert(become_first_process() == 0);
    count(0);
    fail_map = true;
    assert(pt_map_nothing(current->mem, 0x10, 3, P_READ) == _ENOMEM);
    assert(!fail_map); count(0);
    fail_data = true;
    assert(pt_map_nothing(current->mem, 0x10, 3, P_READ) == _ENOMEM);
    assert(!fail_data); count(0);
    // PROT_NONE is not charged, including fork and final unmap.
    assert(pt_map_nothing(current->mem, 0x10, 3, 0) == 0);
    count(0);
    assert(pt_unmap(current->mem, 0x10, 3) == 0);
    count(0);
    // Private anonymous pages are charged on their first write, by any path,
    // kernel-internal mappings included. Reads charge nothing.
    char value = 42, probe = 1;
    assert(pt_map_nothing(current->mem, 0x10, 3, P_READ | P_WRITE) == 0);
    count(0);
    assert(user_read(0x10000, &probe, 1) == 0 && probe == 0); count(0);
    assert(user_write(0x10000, &value, 1) == 0); count(1);
    assert(user_write(0x10008, &value, 1) == 0); count(1);
    assert(mem_pt(current->mem, 0x10)->flags & P_CHARGED);
    // Protection keeps written contents and their charge.
    assert(pt_set_flags(current->mem, 0x10, 3, 0) == 0); count(1);
    fail_protect = true;
    assert(pt_set_flags(current->mem, 0x10, 3, P_READ | P_WRITE) == _ENOMEM);
    assert(!fail_protect); count(1);
    assert(!(mem_pt(current->mem, 0x10)->flags & P_RWX));
    assert(pt_set_flags(current->mem, 0x10, 3, P_READ | P_WRITE) == 0); count(1);
    assert(user_write(0x11000, &value, 1) == 0); count(2);
    assert(user_write(0x12000, &value, 1) == 0); count(3);
    assert(pt_unmap(current->mem, 0x11, 1) == 0); count(2);
    // Replacing a written page gives its charge back.
    assert(pt_map_nothing(current->mem, 0x10, 1, P_READ | P_WRITE) == 0); count(1);
    assert(user_write(0x10000, &value, 1) == 0); count(2);
    struct mem child;
    mem_init(&child);
    assert(pt_map_nothing(current->mem, 0x20, 1, 0) == 0);
    // Fork duplicates the charge of written pages only.
    assert(pt_map_nothing(current->mem, 0x21, 1, P_READ | P_WRITE) == 0);
    assert(pt_copy_on_write(current->mem, &child, 0x10, 0x20) == 0); count(4);
    // CoW replaces one charged page by another, not an additional mapping.
    assert(user_write(0x10000, &value, 1) == 0); count(4);
    // The private copy of a never-written CoW page is a first write.
    assert(user_write(0x21000, &value, 1) == 0); count(5);
    mem_destroy(&child); count(3);
    assert(pt_unmap_always(current->mem, 0x10, 0x20) == 0); count(0);
    // A lazy reservation commits the aligned window of zero pages around a
    // fault and charges only the written page.
    assert(pt_map_lazy(current->mem, 0x30, 16, P_READ | P_WRITE) == 0); count(0);
    assert(user_write(0x35000, &value, 1) == 0); count(1);
    for (page_t p = 0x30; p < 0x40; p++) assert(mem_pt(current->mem, p) != NULL);
    assert(user_read(0x3f000, &probe, 1) == 0 && probe == 0); count(1);
    assert(pt_unmap_always(current->mem, 0x30, 16) == 0); count(0);
    // The window stops at the end of the reservation (a neighbour with other
    // protection) and at pages that are already mapped.
    assert(pt_map_lazy(current->mem, 0x40, 8, P_READ | P_WRITE) == 0);
    assert(pt_map_lazy(current->mem, 0x48, 8, P_READ) == 0);
    assert(user_write(0x47000, &value, 1) == 0); count(1);
    for (page_t p = 0x40; p < 0x48; p++) assert(mem_pt(current->mem, p) && (mem_pt(current->mem, p)->flags & P_WRITE));
    assert(mem_pt(current->mem, 0x48) == NULL);
    assert(pt_unmap_always(current->mem, 0x40, 16) == 0); count(0);
    assert(pt_map_lazy(current->mem, 0x50, 16, P_READ | P_WRITE) == 0);
    assert(pt_map_nothing(current->mem, 0x55, 1, P_READ) == 0);
    struct data *fixed = mem_pt(current->mem, 0x55)->data;
    assert(user_write(0x58000, &value, 1) == 0); count(1);
    assert(mem_pt(current->mem, 0x54) == NULL && mem_pt(current->mem, 0x56) && mem_pt(current->mem, 0x5f));
    assert(mem_pt(current->mem, 0x55)->data == fixed && !(mem_pt(current->mem, 0x55)->flags & P_WRITE));
    assert(pt_unmap_always(current->mem, 0x50, 16) == 0); count(0);
    // High virtual addresses retain the local 48-bit reservation semantics.
    page_t high = ((addr_t)1 << 40) >> PAGE_BITS;
    assert(pt_map_lazy(current->mem, high, 16, P_READ | P_WRITE) == 0);
    assert(user_write(high << PAGE_BITS, &value, 1) == 0); count(1);
    assert(pt_unmap_always(current->mem, high, 16) == 0); count(0);
    // Concurrent first writes to the same pages charge each page once.
    assert(pt_map_nothing(current->mem, 0x60, RACE_PAGES, P_READ | P_WRITE) == 0);
    pthread_t racers[RACERS];
    for (int i = 0; i < RACERS; i++) assert(pthread_create(&racers[i], NULL, race_writer, current) == 0);
    for (int i = 0; i < RACERS; i++) assert(pthread_join(racers[i], NULL) == 0);
    count(RACE_PAGES);
    assert(pt_unmap_always(current->mem, 0x60, RACE_PAGES) == 0); count(0);
    // mremap keeps the charge of written pages, partly written ranges included.
    addr_t a = sys_mmap64(0x100000, 8192, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000); count(0);
    assert(user_write(a + 4096, &value, 1) == 0); count(1);
    assert(sys_mremap(a, 8192, 12288, 0, 0) == a); count(1);
    assert(sys_munmap(a, 12288) == 0); count(0);
    // Force mremap's move path by obstructing in-place growth.
    a = sys_mmap64(0x100000, 8192, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000);
    assert(user_write(a + 4096, &value, 1) == 0); count(1);
    assert(pt_map_nothing(current->mem, PAGE(a) + 2, 1, P_READ) == 0); count(1);
    addr_t moved = sys_mremap(a, 8192, 16384, 1, 0);
    assert(moved != a && (int64_t)moved > 0); count(1);
    assert(user_read(moved + 4096, &probe, 1) == 0 && probe == value);
    assert(!(mem_pt(current->mem, PAGE(moved))->flags & P_CHARGED));
    assert(mem_pt(current->mem, PAGE(moved) + 1)->flags & P_CHARGED);
    assert(sys_munmap(moved, 16384) == 0); count(0);
    assert(pt_unmap(current->mem, PAGE(a) + 2, 1) == 0); count(0);
    // MADV_DONTNEED zeroes written pages and gives their charge back;
    // MADV_FREE keeps both.
    a = sys_mmap64(0x100000, 4 * 4096, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000);
    for (int i = 0; i < 4; i++) assert(user_write(a + i * 4096 + 7, &value, 1) == 0);
    count(4);
    assert(sys_madvise(a, 2 * 4096, 8) == 0); count(4);
    assert(sys_madvise(a, 2 * 4096, 4) == 0); count(2);
    assert(user_read(a + 7, &probe, 1) == 0 && probe == 0);
    assert(user_read(a + 3 * 4096 + 7, &probe, 1) == 0 && probe == value);
    assert(user_write(a + 7, &value, 1) == 0); count(3);
    // DONTNEED of a CoW page gives this mm a fresh page; the other keeps its copy.
    mem_init(&child);
    assert(pt_copy_on_write(current->mem, &child, PAGE(a), 4) == 0); count(6);
    assert(sys_madvise(a, 4 * 4096, 4) == 0); count(3);
    struct pt_entry *kept = mem_pt(&child, PAGE(a) + 3);
    assert(((char *)kept->data->data + kept->offset)[7] == value);
    assert(user_read(a + 3 * 4096 + 7, &probe, 1) == 0 && probe == 0);
    mem_destroy(&child); count(0);
    assert(sys_munmap(a, 4 * 4096) == 0); count(0);
    // MAP_FIXED over a lazy reservation drops the charge of the written
    // pages it replaces, also when it is a new reservation.
    addr_t res = (addr_t)1 << 36, res_len = (addr_t)0x10000 << PAGE_BITS;
    a = sys_mmap64(res, res_len, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_NORESERVE | MMAP_FIXED, -1, 0);
    assert(a == res && mem_pt(current->mem, PAGE(a)) == NULL); count(0);
    assert(user_write(a, &value, 1) == 0); count(1);
    assert(user_write(a + 0x100000, &value, 1) == 0); count(2);
    assert(sys_mmap64(a, 8192, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0) == a); count(1);
    assert(user_read(a, &probe, 1) == 0 && probe == 0);
    assert(sys_mmap64(a, res_len, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_NORESERVE | MMAP_FIXED, -1, 0) == a); count(0);
    assert(user_read(a + 0x100000, &probe, 1) == 0 && probe == 0); count(0);
    assert(sys_munmap(a, res_len) == 0); count(0);
    // Shared anonymous memory is charged when it is mapped.
    a = sys_mmap64(0x100000, 3 * 4096, P_READ | P_WRITE,
        MMAP_SHARED | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000); count(3);
    assert(user_write(a, &value, 1) == 0); count(3);
    assert(sys_munmap(a, 3 * 4096) == 0); count(0);
    // A private writable request that can never fit fails at mmap time;
    // MAP_NORESERVE takes it.
    addr_t huge = ((addr_t)ANON_MMAP_LIMIT_PAGES + 1) << PAGE_BITS;
    assert((int64_t)sys_mmap64(0, huge, P_READ | P_WRITE, MMAP_PRIVATE | MMAP_ANONYMOUS, -1, 0) == _ENOMEM);
    a = sys_mmap64(0, huge, P_READ | P_WRITE, MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_NORESERVE, -1, 0);
    assert((int64_t)a > 0); count(0);
    assert(sys_munmap(a, huge) == 0);
    // At the cap the first write is refused, and says so; nothing is charged.
    a = sys_mmap64(0x100000, 8192, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000);
    atomic_store(&anon_page_count, ANON_MMAP_LIMIT_PAGES);
    assert(user_write(a, &value, 1) != 0 && mem_take_charge_refusal());
    count(ANON_MMAP_LIMIT_PAGES);
    assert(!(mem_pt(current->mem, PAGE(a))->flags & P_CHARGED));
    atomic_store(&anon_page_count, 0);
    assert(user_write(a, &value, 1) == 0 && !mem_take_charge_refusal()); count(1);
    assert(sys_munmap(a, 8192) == 0); count(0);
    // brk: growth charges nothing until written, shrink refunds the writes.
    addr_t saved_start = current->mm->start_brk, saved_brk = current->mm->brk;
    current->mm->start_brk = current->mm->brk = 0x400000;
    assert(sys_brk(0x401001) == 0x401001); count(0);
    assert(user_write(0x401000, &value, 1) == 0); count(1);
    assert(sys_brk(0x400000) == 0x400000); count(0);
    fail_map = true;
    assert(sys_brk(0x401001) == 0x400000); assert(!fail_map); count(0);
    atomic_store(&anon_page_count, ANON_MMAP_LIMIT_PAGES);
    assert(sys_brk(0x401001) == 0x401001); count(ANON_MMAP_LIMIT_PAGES);
    atomic_store(&anon_page_count, 0);
    assert(sys_brk(0x400000) == 0x400000); count(0);
    current->mm->start_brk = saved_start; current->mm->brk = saved_brk;
    // A failed cap reservation (shared memory is charged at map time) leaves
    // no map or stale charge.
    atomic_store(&anon_page_count, ANON_MMAP_LIMIT_PAGES);
    assert(pt_map_nothing(current->mem, 0x40, 1, P_READ | P_SHARED) == _ENOMEM);
    count(ANON_MMAP_LIMIT_PAGES);
    assert(mem_pt(current->mem, 0x40) == NULL);
    atomic_store(&anon_page_count, 0);
    // Shared anonymous memory is charged when mapped, PROT_NONE included:
    // an mprotect and a fork must not let its written pages escape the cap.
    assert(pt_map_nothing(current->mem, 0x70, 4, P_SHARED) == 0); count(4);
    assert(pt_set_flags(current->mem, 0x70, 4, P_READ | P_WRITE) == 0); count(4);
    mem_init(&child);
    assert(pt_copy_on_write(current->mem, &child, 0x70, 4) == 0); count(8);
    for (int i = 0; i < 4; i++) assert(user_write(0x70000 + i * 4096, &value, 1) == 0);
    count(8);
    assert(pt_unmap(current->mem, 0x70, 4) == 0); count(4);
    mem_destroy(&child); count(0);
    // MADV_DONTNEED keeps shared contents and their charge.
    a = sys_mmap64(0x100000, 2 * 4096, P_READ | P_WRITE,
        MMAP_SHARED | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000); count(2);
    assert(user_write(a + 9, &value, 1) == 0);
    assert(sys_madvise(a, 2 * 4096, 4) == 0); count(2);
    assert(user_read(a + 9, &probe, 1) == 0 && probe == value);
    assert(sys_munmap(a, 2 * 4096) == 0); count(0);
    // A shared lazy reservation commits (and charges) only the faulting page.
    assert(pt_map_lazy(current->mem, 0x80, 16, P_READ | P_WRITE | P_SHARED) == 0); count(0);
    assert(user_write(0x85000, &value, 1) == 0); count(1);
    assert(mem_pt(current->mem, 0x84) == NULL && mem_pt(current->mem, 0x86) == NULL);
    assert(pt_unmap_always(current->mem, 0x80, 16) == 0); count(0);
    // A lazy commit with no backing at all is a refusal (SIGBUS), like the cap.
    assert(pt_map_lazy(current->mem, 0x80, 16, P_READ | P_WRITE) == 0);
    fail_maps = 2;
    assert(user_write(0x85000, &value, 1) != 0 && mem_take_charge_refusal());
    assert(fail_maps == 0 && mem_pt(current->mem, 0x85) == NULL); count(0);
    assert(pt_unmap_always(current->mem, 0x80, 16) == 0);
    // Two threads first-writing one page with one free page left: the one
    // that loses the reservation still writes, since the page is charged.
    assert(pt_map_nothing(current->mem, 0x80, 1, P_READ | P_WRITE) == 0);
    atomic_store(&anon_page_count, ANON_MMAP_LIMIT_PAGES);
    charge_behind = mem_pt(current->mem, 0x80);
    assert(user_write(0x80000, &value, 1) == 0);
    assert(!charge_behind); count(ANON_MMAP_LIMIT_PAGES);
    atomic_store(&anon_page_count, 1);
    assert(pt_unmap(current->mem, 0x80, 1) == 0); count(0);
    // A failed MAP_FIXED leaves the old mapping in place.
    a = sys_mmap64(0x100000, 2 * 4096, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000);
    assert(user_write(a + 4096, &value, 1) == 0); count(1);
    fail_map = true;
    assert((int64_t)sys_mmap64(a, 2 * 4096, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0) == _ENOMEM);
    assert(!fail_map && user_read(a + 4096, &probe, 1) == 0 && probe == value); count(1);
    assert(sys_munmap(a, 2 * 4096) == 0); count(0);
    // Unmapping part of a lazy window gives back the host pages no guest
    // page uses any more; the kept page and its contents stay.
    unsigned char vec[16];
    assert(pt_map_lazy(current->mem, 0x90, 16, P_READ | P_WRITE) == 0);
    for (int i = 0; i < 16; i++) assert(user_write(0x90000 + i * 4096, &value, 1) == 0);
    count(16);
    char *host = (char *)mem_pt(current->mem, 0x9f)->data->data;
    assert(resident(host, 1 << 16, vec) == 16);
    assert(pt_unmap_always(current->mem, 0x90, 15) == 0); count(1);
    assert(resident(host, 1 << 16, vec) == 1 && (vec[15] & 1));
    assert(user_read(0x9f000, &probe, 1) == 0 && probe == value);
    assert(pt_unmap_always(current->mem, 0x9f, 1) == 0); count(0);
    // The same with simulated 16 KiB host pages (4 guest pages per host page).
    size_t saved_page_size = real_page_size;
    real_page_size = 16384;
    align_maps = true;
    assert(pt_map_lazy(current->mem, 0xa0, 16, P_READ | P_WRITE) == 0);
    for (int i = 0; i < 16; i++) assert(user_write(0xa0000 + i * 4096, &value, 1) == 0);
    host = (char *)mem_pt(current->mem, 0xa5)->data->data;
    assert(pt_unmap_always(current->mem, 0xa0, 5) == 0);
    assert(pt_unmap_always(current->mem, 0xa6, 10) == 0); count(1);
    // Host pages 0, 2 and 3 are released; host page 1 (guest pages 4-7, all
    // written) still backs guest page 5 and stays.
    assert(resident(host, 1 << 16, vec) == 4 && (vec[4] & vec[5] & vec[6] & vec[7] & 1));
    assert(user_read(0xa5000, &probe, 1) == 0 && probe == value);
    assert(pt_unmap_always(current->mem, 0xa5, 1) == 0); count(0);
    // Making one guest page readable must not take host write access from
    // written neighbours sharing its (simulated) 16 KiB host page.
    assert(pt_map_lazy(current->mem, 0xa0, 16, P_READ | P_WRITE) == 0);
    assert(user_write(0xa0000, &value, 1) == 0); count(1);
    assert(pt_set_flags(current->mem, 0xa1, 1, 0) == 0);
    assert(pt_set_flags(current->mem, 0xa1, 1, P_READ) == 0);
    for (int i = 0; i < 4; i++)
        if (i != 1) assert(user_write(0xa0000 + i * 4096 + 1, &value, 1) == 0);
    count(3);
    assert(pt_unmap_always(current->mem, 0xa0, 16) == 0); count(0);
    align_maps = false;
    real_page_size = saved_page_size;
    // A cross-page store whose second page commits a lazy window drops the
    // memory lock; a MADV_DONTNEED of the first page in that gap uncharges
    // it, so the store must translate the first page again (and charge it)
    // instead of writing through the old pointer.
    assert(pt_map_lazy(current->mem, 0xc0, 32, P_READ | P_WRITE) == 0);
    assert(user_write(0xcf000, &value, 1) == 0); count(1);
    struct tlb *tlb = calloc(1, sizeof(*tlb));
    assert(tlb != NULL);
    tlb_refresh(tlb, &current->mem->mmu);
    const char across[4] = {1, 2, 3, 4};
    char back[4];
    discard_on_map = 0xcf;
    read_wrlock(&current->mem->lock);
    assert(__tlb_write_cross_page(tlb, 0xd0000 - 2, across, 4));
    read_wrunlock(&current->mem->lock);
    assert(discard_on_map == 0);
    assert(mem_pt(current->mem, 0xcf)->flags & P_CHARGED);
    assert(mem_pt(current->mem, 0xd0)->flags & P_CHARGED);
    count(2);
    assert(user_read(0xd0000 - 2, back, 4) == 0 && memcmp(back, across, 4) == 0);
    tlb_free(tlb);
    assert(pt_unmap_always(current->mem, 0xc0, 32) == 0); count(0);
    puts("anon-accounting-actual-kernel-ok");
    return 0;
}
