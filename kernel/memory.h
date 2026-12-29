#ifndef MEMORY_H
#define MEMORY_H

#include <stdatomic.h>
#include <unistd.h>
#include <stdbool.h>
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"
#include "misc.h"

// ARM64: 4-level page table for 48-bit address space
// L0[512] → L1[512] → L2[512] → L3[512 pt_entry]
// 9+9+9+9 = 36-bit page number + 12-bit offset = 48-bit address
#define PT_LEVELS 4
#define PT_BITS 9
#define PT_ENTRIES (1 << PT_BITS)  // 512

// Extract level index from page number (36-bit page number)
#define PT_INDEX(page, level) (((page) >> (PT_BITS * (3 - (level)))) & (PT_ENTRIES - 1))

// Page table intermediate node (L0, L1, L2)
struct pt_node {
    void *children[PT_ENTRIES]; // pt_node* for L0-L2, pt_entry* array for L3
};

// Lazy reservation for MAP_NORESERVE regions (JSC heap cage, etc.).
// Records address range and permissions without allocating page table entries.
// Pages are materialized on demand when faulted.
struct mem_reservation {
    page_t start;
    pages_t pages;
    unsigned flags;
    struct mem_reservation *next;
};

// A run of taken pages, [start, end): mapped or reserved (struct mem.extents).
struct mem_extent {
    page_t start, end;
};

// Mapped pages whose page-table entries have not been made yet: private
// anonymous pages of a large mapping that nothing has looked at. The entry of
// page start + i would have this backing and these flags, and the offset
// offset + i pages. Each page holds its reference on the backing already.
// A page is either in one of these or has an entry, never both. mem_pt makes
// the entries, a table's worth at a time, when a page is looked up, so
// that a mapping costs what is used of it and not its size (an 8 MiB thread
// stack, a 64 MiB malloc arena, a table of a gigabyte).
struct mem_deferred {
    page_t start;
    pages_t pages;
    struct data *data;
    size_t offset;
    unsigned flags;
};

// Sizes of an address space in pages, as /proc reports them.
struct mem_vm_counts {
    uint64_t size, data, stack;
    uint64_t resident; // mapped file pages and written anonymous ones
    uint64_t locked;
};

struct mem {
    struct pt_node *pgdir;  // L0 node (512 entries)
    int pgdir_used;

    struct mmu mmu;

    struct mem_reservation *reservations;

    // Every taken page (mapped, deferred or reserved), as sorted runs that
    // do not touch each other: what the search for a free place reads. When
    // no memory can be had to split a run, the pages between stay marked
    // taken: they are then not given out again, nothing worse.
    struct mem_extent *extents;
    size_t extent_count, extent_capacity;
    struct mem_extent first_extents[4];

    // A MAP_GROWSDOWN mapping was made: the search for a free place then keeps
    // STACK_GAP_PAGES free below each. (The stack a program starts with lies
    // far above the places searched.) Written with lock held for writing.
    bool grows_down;

    // Sorted by page.
    struct mem_deferred *deferred;
    size_t deferred_capacity;
    _Atomic size_t deferred_count;

    // Held for writing: the thread is alone in the address space. Held for
    // reading: no mapping goes away or changes protection, but new
    // entries may appear, for deferred pages (mem_pt) and for a new mapping
    // in a free place (kernel/mmap.c). Whoever adds them, or reads extents or
    // deferred, holds map_lock too, unless it holds this for writing.
    wrlock_t lock;
    // Innermost: nothing else is taken while it is held.
    lock_t map_lock;

    // The size counts /proc/PID/stat, statm and status last made (fs/proc/
    // pid.c), good while mmu.changes still equals vm_counts_changes - 1
    // (0: none made yet). Every change these counts follow bumps mmu.changes,
    // as the TLBs need it to. Under vm_counts_lock, taken with lock held.
    // A first write to an anonymous page changes the resident count, and a
    // mapping in a free place the sizes, without moving mmu.changes: they
    // move first_writes (atomic), which the counts also follow.
    lock_t vm_counts_lock;
    uint64_t vm_counts_changes;
    uint64_t vm_counts_first_writes;
    struct mem_vm_counts vm_counts;
    uint64_t first_writes;
};

// Address space layout for ARM64 guest.
// 48-bit address space with 4-level page table and 48-bit JIT masks.
// Keep default stack and mmap allocations in the low 4GB region so that page
// table walks are shallow (L0[0]→L1[0]→L2→L3 — the first two levels are always
// index 0 and stay hot in cache). The 48-bit infrastructure remains available
// for explicit high-address mmap hints (e.g., V8 CodeRange).
#define STACK_TOP_PAGE    0xffffeULL        // guard page at 0xffffe000
#define STACK_INIT_PAGE   0xffffdULL        // initial stack page (growsdown)
#define STACK_TOP_ADDR    0xffffe000ULL     // SP starts here
#define MMAP_HOLE_START   0xefffdULL        // mmap search starts here
#define MMAP_HOLE_END     0x100ULL          // mmap search ends here (above guard pages)
// Upper bound for valid user addresses (page number, 48-bit / 4K = 36-bit)
#define USER_ADDR_MAX_PAGE  0xFFFFFFFFFULL

// A stack does not grow closer than this to an accessible mapping below it.
#define STACK_GAP_PAGES 256
// vm.max_map_count, which root may change. Only mappings apart from each other
// are counted (struct mem.extents), so nothing is refused that Linux allows.
extern _Atomic int max_map_count;
#define MAP_COUNT_MAX ((size_t) max_map_count)

// Initialize the address space
void mem_init(struct mem *mem);
// Uninitialize the address space
void mem_destroy(struct mem *mem);
// Closes the files whose last mapping this thread removed while it held
// mem->lock (pt_unmap_always defers those closes). Call with no mem->lock
// held: after each system call or fault, and after an unmap.
void mem_close_unmapped_files(void);
// Whether the page is private anonymous memory that only this address space
// maps, so its host page may have lost its access with the guest's
// (mprotect PROT_NONE). Call with mem->lock held.
bool mem_host_page_private(struct mem *mem, page_t page);
// Bump the memory-change generation (for page-backing mutations that bypass
// pt_map/pt_unmap, e.g. madvise MADV_DONTNEED in-place zeroing).
void mem_changed_pub(struct mem *mem);
// Return the pagetable entry for the given page, making it if it was deferred
struct pt_entry *mem_pt(struct mem *mem, page_t page);
// Increment *page, skipping over unallocated page directories. Intended to be
// used as the incremenent in a for loop to traverse mappings.
void mem_next_page(struct mem *mem, page_t *page);
// The same two for a walk that has no use for deferred pages (never looked
// at, so never written): these see only the entries that exist.
struct pt_entry *mem_pt_present(struct mem *mem, page_t page);
void mem_next_present(struct mem *mem, page_t *page);
// Adds the deferred pages to the size and data counts.
void mem_count_deferred(struct mem *mem, struct mem_vm_counts *vm);

#define BYTES_ROUND_DOWN(bytes) (PAGE(bytes) << PAGE_BITS)
#define BYTES_ROUND_UP(bytes) (PAGE_ROUND_UP(bytes) << PAGE_BITS)

#define LEAK_DEBUG 0

struct data {
    void *data; // immutable
    size_t size; // also immutable
    // Shared admitted debt is released only on final host-backing destruction.
    // memory.c temporarily uses the high bit to serialize bounded upgrade claims;
    // a held mapping ref prevents destruction while a claim is in flight.
    _Atomic uint64_t policy_bytes;
    _Atomic uint64_t refcount; // one for each page that maps it

    // for display in /proc/pid/maps
    struct fd *fd;
    size_t file_offset;
    // The offset in the file of the first byte of this memory, below
    // file_offset where the mapping begins inside a host page.
    size_t file_start;
    // A copy of a page of a private file mapping (made on a write after a
    // fork): the file, with a reference, and the page's offset in it. The
    // mapping is still the file's in /proc/PID/maps, for MADV_DONTNEED, and
    // when it grows. fd stays NULL: no file is under the memory itself.
    struct fd *copied_from;
    size_t copied_offset;
    int jit_mod; // module cache; unconditional for app/kernel layout parity
    const char *name;
    // The System V segment this maps (kernel/ipc.c), or 0.
    uint64_t shm_serial;
    // Some of its pages were moved by mremap: neighbours in it need not be
    // neighbours in the address space.
    bool moved;
    struct data *next_unused; // see pt_unmap_later
#if LEAK_DEBUG
    int pid;
    addr_t dest;
#endif
};
struct pt_entry {
    struct data *data;
    size_t offset;
    unsigned flags;
};
// An entry's flags as read under mem->lock held for reading: a thread taking
// a first write in mem_ptr may set P_CHARGED or P_FILE_TOUCHED meanwhile with
// an atomic or, so a plain load would be a data race. Under the write lock a
// plain load is fine.
static inline unsigned pt_entry_flags(const struct pt_entry *entry) {
    return __atomic_load_n(&entry->flags, __ATOMIC_RELAXED);
}
// page flags
// P_READ and P_EXEC are ignored for now
#define P_READ (1 << 0)
#define P_WRITE (1 << 1)
#undef P_EXEC // defined in sys/proc.h on darwin
#define P_EXEC (1 << 2)
#define P_RWX (P_READ | P_WRITE | P_EXEC)
#define P_GROWSDOWN (1 << 3)
#define P_COW (1 << 4)
#define P_WRITABLE(flags) (flags & P_WRITE && !(flags & P_COW))
// Anonymous page counted in anon_page_count: written since it was mapped, or
// a shared anonymous page (charged when mapped). Kept across mprotect.
#define P_CHARGED (1 << 5)

// mapping was created with pt_map_nothing
#define P_ANONYMOUS (1 << 6)
// mapping was created with MAP_SHARED, should not CoW
#define P_SHARED (1 << 7)
// A page of a private file mapping (or anonymous backing a file mapping
// gives for its part past the end of the file): its first write makes a
// host copy, so it is charged on that write like a private anonymous page
// (P_CHARGED), and released when it is unmapped.
#define P_PRIVATE_COPY (1 << 8)
// A shared page of a file charged by the page when first written (a memfd):
// the first write through a mapping calls the file's charge_write, then
// P_FILE_TOUCHED is set on the entry. No effect on anon_page_count.
#define P_FILE_TOUCH (1 << 9)
#define P_FILE_TOUCHED (1 << 10)
// madvise's advice for fork: the child gets zeros here (MADV_WIPEONFORK), or
// nothing (MADV_DONTFORK).
#define P_WIPEONFORK (1 << 11)
#define P_DONTFORK (1 << 12)
// A shared page of a file sealed against writing: mprotect may not add it.
#define P_NEVER_WRITE (1 << 13)
// Locked in memory (mlock). Nothing is ever paged out; it is what mlock's
// callers can see of it.
#define P_LOCKED (1 << 14)
// Locked as it is used (MLOCK_ONFAULT): does not count as in memory before.
#define P_LOCKED_ONFAULT (1 << 15)
// A private page as fork gave it to the child. Linux does not join a mapping
// made later with one that was shared by a fork, and /proc/PID/maps shows it.
#define P_FORKED (1 << 16)

// Whether a page with these flags is in memory, as mincore and /proc say it:
// written, or locked, or of a file.
static inline bool page_in_memory(unsigned flags) {
    return !(flags & P_ANONYMOUS) || (flags & P_CHARGED) ||
        (flags & (P_LOCKED | P_LOCKED_ONFAULT)) == P_LOCKED;
}

bool pt_is_hole(struct mem *mem, page_t start, pages_t pages);
page_t pt_find_hole(struct mem *mem, pages_t size);

page_t pt_find_hole_high(struct mem *mem, pages_t size);
int pt_map_lazy(struct mem *mem, page_t start, pages_t pages, unsigned flags);
// pt_unmap_always + pt_map_lazy that cannot fail after the unmap.
int pt_replace_lazy(struct mem *mem, page_t start, pages_t pages, unsigned flags);
struct mem_reservation *mem_find_reservation(struct mem *mem, page_t page);
bool mem_range_has_reservation(struct mem *mem, page_t start, pages_t pages);
// Whether every page of the range is mapped or inside a lazy reservation.
bool mem_range_is_mapped(struct mem *mem, page_t start, pages_t pages);
// The first page from start on that is neither, or end.
page_t mem_mapped_end(struct mem *mem, page_t start, page_t end);

// Pages that are alike: consecutive places of one backing with the same
// flags, or a part of a lazy reservation that has no pages yet (data NULL).
struct pt_entry;
struct mem_run {
    page_t start, end;
    struct data *data;
    size_t offset;
    unsigned flags;
};
// The first run at page or after it, cut off before page. False when nothing
// follows. Makes no entries for deferred pages. Call with mem->lock held.
bool mem_next_run(struct mem *mem, page_t page, struct mem_run *run);
// The file that a page shows and the page's offset in it, or NULL.
struct fd *mem_page_file(const struct data *data, size_t offset, size_t *file_offset);
// Says that the backing of a mapping just made, which begins with this entry,
// shows a file from that offset on. The backing keeps the reference.
void mem_set_file(struct pt_entry *first, struct fd *file, size_t offset);
// Pages of [start, end) that are taken, that count as data (private and
// writable, no stack), and that are locked.
void mem_count_range(struct mem *mem, page_t start, page_t end, struct mem_vm_counts *counts);
void mem_remove_reservations(struct mem *mem, page_t start, pages_t pages);
// Maps private anonymous memory in a free place, at hint if that is free (0:
// anywhere). Takes mem->lock for reading only, so no other thread is held up.
// Returns the page, or an error as a negative number.
int64_t mem_map_anywhere(struct mem *mem, page_t hint, pages_t pages, unsigned flags);
int mem_set_reservation_flags(struct mem *mem, page_t start, pages_t pages, unsigned flags);

// Map memory + offset into fake memory, unmapping existing mappings. Takes
// ownership of memory. It will be freed with:
// munmap(memory, pages * PAGE_SIZE)
int pt_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags);
// Map empty space into fake memory
int pt_map_nothing(struct mem *mem, page_t page, pages_t pages, unsigned flags);
// Unmap fake memory, return -1 if any part of the range isn't mapped and 0 otherwise
int pt_unmap(struct mem *mem, page_t start, pages_t pages);
// like pt_unmap but doesn't care if part of the range isn't mapped
int pt_unmap_always(struct mem *mem, page_t start, pages_t pages);
// The same, but backings that nothing maps any more go on the *unused list
// instead of back to the host: that takes several times as long as all the
// rest, and with mem->lock released (mem_free_unused) it holds nobody up.
void pt_unmap_later(struct mem *mem, page_t start, pages_t pages, struct data **unused);
void mem_free_unused(struct data *unused);
// Moves the mapped pages of a range to another, which must be unmapped, with
// their backing, flags and charges. Call with mem write-locked. When it
// fails for lack of memory, nothing has moved.
int pt_move(struct mem *mem, page_t from, page_t to, pages_t pages);
// Maps the pages of a shared mapping at a second, free place as well. False
// when there is no memory for it.
bool pt_map_again(struct mem *mem, page_t from, page_t to, pages_t pages);
// Sets and clears P_WIPEONFORK, P_DONTFORK and P_LOCKED on the mapped pages of a range.
void pt_change_flags(struct mem *mem, page_t start, pages_t pages, unsigned set, unsigned clear);
// Set the flags on memory
int pt_set_flags(struct mem *mem, page_t start, pages_t pages, int flags);
// Copy pages from src memory to dst memory using copy-on-write
int pt_copy_on_write(struct mem *src, struct mem *dst, page_t start, page_t pages);
// MADV_DONTNEED: written private anonymous pages become zero and uncharged,
// and those of a file show the file again.
// Call with mem write-locked.
int mem_discard_pages(struct mem *mem, page_t start, pages_t pages);
// Maps the file again under a private page that the host cannot back. Darwin
// keeps the size a file had when it was mapped private, and a page the file
// has got since faults for ever. Returns whether there is something to try
// again: not for shared pages, which follow the file by themselves.
bool mem_map_file_again(struct mem *mem, page_t page);

// Must call with mem read-locked.
void *mem_ptr(struct mem *mem, addr_t addr, int type);
// memcpy that returns nonzero instead of ending the process when the host
// faults on src or dst (a file page past its file's end; kernel/user.c).
int host_copy_guarded(void *dst, const void *src, size_t n);
// True if the last mem_ptr call on this thread returned NULL because the
// first write to an anonymous page was refused by the anonymous page cap or
// memory admission, or because the page to copy for a copy-on-write has no
// host memory under it any more (its file was truncated). Either is a
// SIGBUS for a guest access. Clears the indication.
bool mem_take_charge_refusal(void);
// See kernel/memory.c: the translator's no-wait mode for mem->lock upgrades.
extern __thread bool mem_upgrade_no_wait;
extern __thread bool mem_upgrade_refused;
int mem_segv_reason(struct mem *mem, addr_t addr);

extern size_t real_page_size;

#endif
