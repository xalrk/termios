// Actual page-table/syscall accounting, not the upstream standalone model.
#include <assert.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <errno.h>
#include <pthread.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "fs/real.h"
static bool fail_data, fail_map, fail_protect;
void *__real_malloc(size_t);
void *__wrap_malloc(size_t n) {
    if (fail_data && n == sizeof(struct data)) { fail_data = false; return NULL; }
    return __real_malloc(n);
}
void *__real_mmap64(void *, size_t, int, int, int, off_t);
void *__wrap_mmap64(void *a, size_t n, int p, int f, int fd, off_t o) {
    if (fail_map) { fail_map = false; errno = ENOMEM; return MAP_FAILED; }
    return __real_mmap64(a, n, p, f, fd, o);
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
    assert(sys_mremap(a, 8192, 12288, 0) == a); count(1);
    assert(sys_munmap(a, 12288) == 0); count(0);
    // Force mremap's move path by obstructing in-place growth.
    a = sys_mmap64(0x100000, 8192, P_READ | P_WRITE,
        MMAP_PRIVATE | MMAP_ANONYMOUS | MMAP_FIXED, -1, 0);
    assert(a == 0x100000);
    assert(user_write(a + 4096, &value, 1) == 0); count(1);
    assert(pt_map_nothing(current->mem, PAGE(a) + 2, 1, P_READ) == 0); count(1);
    addr_t moved = sys_mremap(a, 8192, 16384, 1);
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
    puts("anon-accounting-actual-kernel-ok");
    return 0;
}
