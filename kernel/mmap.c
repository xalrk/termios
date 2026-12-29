#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/dev.h"
#include "kernel/resource.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/memory_policy.h"
#include "platform/platform.h"

extern struct dev_ops zero_dev;

#if ANON_MMAP_LIMIT_PAGES > 0
_Atomic long anon_page_count;

bool anon_pages_reserve(long pages) {
    if (pages < 0) return false;
    long count = atomic_load(&anon_page_count);
    do {
        if (count < 0 || pages > ANON_MMAP_LIMIT_PAGES || count > ANON_MMAP_LIMIT_PAGES - pages) {
            // A refusal turns into ENOMEM or a SIGSEGV on first touch far from
            // here. Log the first one and every 1024th after it.
            extern volatile bool g_trace_faults;
            static _Atomic unsigned long refusals;
            unsigned long n = atomic_fetch_add(&refusals, 1);
            if (g_trace_faults && n % 1024 == 0)
                printk("ANONCAP refused %ld pages: count=%ld limit=%ld refusals=%lu\n",
                    pages, count, (long)ANON_MMAP_LIMIT_PAGES, n + 1);
            return false;
        }
    } while (!atomic_compare_exchange_weak(&anon_page_count, &count, count + pages));
    return true;
}

void anon_pages_unreserve(long pages) {
    atomic_fetch_sub(&anon_page_count, pages);
}
#endif

_Atomic long shmem_page_count;

long shmem_page_limit(void) {
    static _Atomic long limit;
    long pages = atomic_load(&limit);
    if (pages == 0) {
        struct platform_sysinfo info = platform_get_sysinfo();
        uint64_t memory = (uint64_t) info.totalram * (info.mem_unit ? info.mem_unit : 1);
        if (memory == 0)
            memory = 1ull << 32;
#if ANON_MMAP_LIMIT_PAGES > 0
        if (memory > (uint64_t) ANON_MMAP_LIMIT_PAGES * PAGE_SIZE)
            memory = (uint64_t) ANON_MMAP_LIMIT_PAGES * PAGE_SIZE;
#endif
        pages = (long) (memory / 2 / PAGE_SIZE);
        atomic_store(&limit, pages);
    }
    return pages;
}

bool shmem_pages_charge(long pages, uint64_t *debt) {
    *debt = 0;
    long limit = shmem_page_limit();
    long count = atomic_load(&shmem_page_count);
    do {
        if (pages > limit || count > limit - pages)
            return false;
    } while (!atomic_compare_exchange_weak(&shmem_page_count, &count, count + pages));
    struct ish_memory_ticket ticket = {0};
    if (!ish_memory_reserve_ticket(pages, (uint64_t) pages * PAGE_SIZE, &ticket)) {
        atomic_fetch_sub(&shmem_page_count, pages);
        return false;
    }
    *debt = anon_pages_finish_ticket(&ticket, true);
    return true;
}

void shmem_pages_uncharge(long pages, uint64_t debt) {
    ish_memory_policy_release(debt);
#if ANON_MMAP_LIMIT_PAGES > 0
    anon_pages_unreserve(pages);
#endif
    atomic_fetch_sub(&shmem_page_count, pages);
}

struct mm *mm_new() {
    struct mm *mm = malloc(sizeof(struct mm));
    if (mm == NULL)
        return NULL;
    mem_init(&mm->mem);
    mm->start_brk = mm->brk = 0; // should get overwritten by exec
    mm->exefile = NULL;
    mm->lock_future = false;
    mm->membarriers = 0;
    mm->refcount = 1;
    return mm;
}

struct mm *mm_copy(struct mm *mm) {
    struct mm *new_mm = malloc(sizeof(struct mm));
    if (new_mm == NULL)
        return NULL;
    *new_mm = *mm;
    // Fix wrlock_init failing because it thinks it's reinitializing the same lock
    memset(&new_mm->mem.lock, 0, sizeof(new_mm->mem.lock));
    new_mm->refcount = 1;
    new_mm->lock_future = false;
    new_mm->membarriers = 0;
    mem_init(&new_mm->mem);
    fd_retain(new_mm->exefile);
    if (new_mm->exefile != NULL && new_mm->exefile->inode != NULL)
        inode_executing_add(new_mm->exefile->inode, 1);
    write_wrlock(&mm->mem.lock);
    pt_copy_on_write(&mm->mem, &new_mm->mem, 0, MEM_PAGES);
    write_wrunlock(&mm->mem.lock);
    ipc_copy_mm(mm, new_mm);
    return new_mm;
}

void mm_retain(struct mm *mm) {
    mm->refcount++;
}

void mm_release(struct mm *mm) {
    if (--mm->refcount == 0) {
        if (mm->exefile != NULL) {
            if (mm->exefile->inode != NULL)
                inode_executing_add(mm->exefile->inode, -1);
            fd_close(mm->exefile);
        }
        mem_destroy(&mm->mem);
        ipc_release_mm(mm);
        free(mm);
    }
}

#define MMAP_GROWSDOWN 0x0100

// Whether the limits on the address space and on data allow that many more
// pages, after those of [start, end) are gone. Call with mem->lock held.
static bool may_expand(struct mem *mem, pages_t pages, unsigned flags, page_t start, page_t end) {
    rlim_t_ size = rlimit(RLIMIT_AS_), data = rlimit(RLIMIT_DATA_);
    bool is_data = (flags & P_WRITE) && !(flags & (P_SHARED | P_GROWSDOWN));
    if (size == RLIM_INFINITY_ && (data == RLIM_INFINITY_ || !is_data))
        return true;
    struct mem_vm_counts now, replaced;
    mem_count_range(mem, 0, MEM_PAGES, &now);
    mem_count_range(mem, start, end, &replaced);
    if (size != RLIM_INFINITY_ && now.size - replaced.size + pages > size >> PAGE_BITS)
        return false;
    return data == RLIM_INFINITY_ || !is_data || now.data - replaced.data + pages <= data >> PAGE_BITS;
}

// Whether RLIMIT_MEMLOCK allows locking [start, end) and that many pages
// more. Call with mem->lock held.
static bool may_lock(struct mem *mem, page_t start, page_t end, pages_t more) {
    rlim_t_ limit = rlimit(RLIMIT_MEMLOCK_);
    if (limit == RLIM_INFINITY_ || superuser())
        return true;
    struct mem_vm_counts now, again;
    mem_count_range(mem, 0, MEM_PAGES, &now);
    mem_count_range(mem, start, end, &again);
    return now.locked - again.locked + (end - start) + more <= limit >> PAGE_BITS;
}

// fd: the file to map with a reference held by the caller (NULL when the
// descriptor does not exist), looked up before mem->lock is taken so that the
// caller's release, which may be the last one, never runs under it.
static addr_t do_mmap(addr_t addr, uint64_t len, dword_t prot, dword_t flags, struct fd *fd, off_t_ offset) {
    int err;
    if (len == 0)
        return _EINVAL;
    if (len > (USER_ADDR_MAX_PAGE << PAGE_BITS))
        return _ENOMEM;
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    page_t page;
    bool caller_hint_used = false;
    if (addr != 0 && PGOFFSET(addr) != 0) {
        // A hint is rounded up to a page, as on Linux; only MAP_FIXED needs
        // an aligned address.
        if (flags & MMAP_FIXED)
            return _EINVAL;
        addr = addr > (addr_t) -PAGE_SIZE ? 0 : (addr + PAGE_SIZE - 1) & ~(addr_t) (PAGE_SIZE - 1);
    }
    if (addr != 0) {
        page = PAGE(addr);
#ifdef GUEST_ARM64
        // ARM64 has a 48-bit guest page table, so high-address hints are
        // legitimate. Bun/JSC in particular reserves heap/cage regions at
        // high random hints and stores pointers derived from the returned
        // address. Falling back to a low address while the runtime still uses
        // high-derived metadata corrupts allocator freelists. Only reject
        // ranges outside the 48-bit user address space, and protect the low
        // 4GB stack gap from low-address hints.
        if (page > USER_ADDR_MAX_PAGE || pages > USER_ADDR_MAX_PAGE - page ||
                (page < 0x100000 && page + pages > STACK_TOP_PAGE)) {
            if (flags & MMAP_FIXED)
                return _ENOMEM;
            addr = 0;
            page = 0;
        }
#endif
        if (addr != 0 && !(flags & MMAP_FIXED) && !pt_is_hole(current->mem, page, pages))
            addr = 0;
#ifdef GUEST_ARM64
        if (addr != 0 && !(flags & MMAP_FIXED) && mem_range_has_reservation(current->mem, page, pages))
            addr = 0;
#endif
        if (addr != 0)
            caller_hint_used = true;
    }
    if (addr == 0) {
#ifdef GUEST_ARM64
        // Large no-reserve arenas (Bun/JSC heap cages, V8 code ranges, etc.)
        // should live in the 48-bit high address space instead of consuming
        // the scarce low 4GB mmap window. They are lazy reservations, so this
        // costs page-table metadata only as pages are touched.
        if ((flags & MMAP_NORESERVE) && pages >= 0x10000)
            page = pt_find_hole_high(current->mem, pages);
        else
#endif
        page = pt_find_hole(current->mem, pages);
        if (page == BAD_PAGE)
            return _ENOMEM;
    }

    // The range must be free, or the caller's program would lose a mapping.
    if ((flags & MMAP_FIXED_NOREPLACE) &&
            (!pt_is_hole(current->mem, page, pages) || mem_range_has_reservation(current->mem, page, pages)))
        return _EEXIST;

    if (current->mem->extent_count >= MAP_COUNT_MAX)
        return _ENOMEM;
    if (flags & MMAP_SHARED)
        prot |= P_SHARED;
    if ((flags & MMAP_GROWSDOWN) && ((flags & MMAP_SHARED) || !(flags & MMAP_ANONYMOUS)))
        return _EINVAL;
    if (flags & MMAP_GROWSDOWN)
        prot |= P_GROWSDOWN;
    if (!may_expand(current->mem, pages, prot, page, flags & MMAP_FIXED ? page + pages : page))
        return _ENOMEM;

    // A mapping of /dev/zero is anonymous memory.
    if (fd != NULL && fd->ops == &zero_dev.fd) {
        if ((flags & MMAP_SHARED) && (prot & P_WRITE) && (fd->flags & O_ACCMODE_) == O_RDONLY_)
            return _EACCES;
        if ((flags & MMAP_SHARED) && (fd->flags & O_ACCMODE_) == O_RDONLY_)
            prot |= P_NEVER_WRITE;
        flags |= MMAP_ANONYMOUS;
    }

    if (flags & MMAP_ANONYMOUS) {
        // Central allocation owns logical accounting/admission. Lazy PROT_NONE
        // reservations remain distinct from committed anonymous backing.
        // Pages are charged when first written, so the only refusal here is
        // for a private writable request that could never fit, as Linux's
        // heuristic overcommit does (MAP_NORESERVE is exempt there too).
        if (!(flags & (MMAP_SHARED | MMAP_NORESERVE)) && (prot & P_WRITE) &&
                !anon_range_can_fit(pages))
            return _ENOMEM;
#ifdef GUEST_ARM64
        if ((flags & MMAP_NORESERVE) && pages >= 0x10000 && !(flags & MMAP_GROWSDOWN)) {
            if (!(flags & MMAP_FIXED)) {
                if (!caller_hint_used) {
                    pages_t align_pages = pages;
                    if (align_pages > 0x40000) align_pages = 0x40000;
                    page_t aligned = (page / align_pages) * align_pages;
                    if (aligned >= MMAP_HOLE_END && pt_is_hole(current->mem, aligned, pages) && !mem_range_has_reservation(current->mem, aligned, pages))
                        page = aligned;
                }
                if (!pt_is_hole(current->mem, page, pages) || mem_range_has_reservation(current->mem, page, pages))
                    return _ENOMEM;
            }
            // MAP_FIXED replaces whatever was there, reservations included,
            // and gives back the charge of every written page it drops.
            if ((err = pt_replace_lazy(current->mem, page, pages, prot)) < 0)
                return err;
            return page << PAGE_BITS;
        }
#endif
        // On failure the old mapping stays: pt_map_nothing replaces old
        // pages only once nothing can fail.
        if ((err = pt_map_nothing(current->mem, page, pages, prot)) < 0) {
#ifdef GUEST_ARM64
            // A PROT_NONE reservation needs no host memory, only host address
            // space for the backing mmap, and that can run out first: threads
            // the exit safety valve leaked keep their whole guest address
            // space mapped in the host. Go's runtime dies at startup with
            // "failed to reserve page summary memory" when one of its
            // PROT_NONE reservations is refused. Fall back to a lazy
            // reservation, which only gets host backing for what is later
            // mprotect'ed or mapped over. Only on failure: a lazy page differs
            // from a mapped PROT_NONE one on a stray write, so the normal path
            // stays as it was. A MAP_FIXED one replaces what was there.
            if (err == _ENOMEM && !(prot & (P_RWX | P_SHARED)) &&
                    pt_replace_lazy(current->mem, page, pages, prot) == 0)
                return page << PAGE_BITS;
#endif
            return err;
        }
        // Reservations under the new pages are replaced too.
        if (flags & MMAP_FIXED)
            mem_remove_reservations(current->mem, page, pages);
        if (prot & P_GROWSDOWN)
            current->mem->grows_down = true;
    } else {
        // fd must be valid
        if (fd == NULL || (fd->flags & O_PATH_))
            return _EBADF;
        // A mapping reads the file, whatever its protection.
        if ((fd->flags & O_ACCMODE_) == O_WRONLY_)
            return _EACCES;
        if ((flags & MMAP_SHARED) && (prot & P_WRITE) && (fd->flags & O_ACCMODE_) == O_RDONLY_)
            return _EACCES;
        if ((prot & P_EXEC) && fd->mount != NULL && (fd_mount(fd)->flags & MS_NOEXEC_))
            return _EPERM;
        if (fd->ops->mmap == NULL)
            return _ENODEV;
        if (flags & MMAP_FIXED)
            mem_remove_reservations(current->mem, page, pages);
        // A written private page is a host copy: charged on its first write.
        if (!(flags & MMAP_SHARED))
            prot |= P_PRIVATE_COPY;
        if ((err = fd->ops->mmap(fd, current->mem, page, pages, offset, prot, flags)) < 0)
            return err;
        mem_set_file(mem_pt(current->mem, page), fd_retain(fd), offset);
    }
    return page << PAGE_BITS;
}

#define MMAP_LOCKED 0x2000
#define MMAP_POPULATE 0x8000
#define MMAP_NONBLOCK 0x10000
// Every flag Linux knows; MAP_SHARED_VALIDATE refuses the others.
#define MMAP_KNOWN_FLAGS (0x0f | MMAP_FIXED | MMAP_ANONYMOUS | MMAP_NORESERVE | MMAP_FIXED_NOREPLACE | \
        MMAP_GROWSDOWN | 0x0800 /* DENYWRITE */ | 0x1000 /* EXECUTABLE */ | MMAP_LOCKED | \
        MMAP_POPULATE | MMAP_NONBLOCK | 0x20000 /* STACK */ | 0x40000 /* HUGETLB */)
#define MMAP_TYPE 0x0f
#define MMAP_SHARED_VALIDATE 3
#define PROT_SEM_ 8

// The page an mmap without MAP_FIXED asks for, or 0 for anywhere. A hint is
// rounded up to a page, as on Linux, and must leave the stack's place below
// 4 GiB alone, as in do_mmap.
static page_t mmap_hint_page(addr_t addr, pages_t pages) {
    if (addr > (addr_t) -PAGE_SIZE)
        return 0;
    page_t page = PAGE_ROUND_UP(addr);
    if (page > USER_ADDR_MAX_PAGE || pages > USER_ADDR_MAX_PAGE - page ||
            (page < 0x100000 && page + pages > STACK_TOP_PAGE))
        return 0;
    return page;
}

// Has the pages of a range counted as written now, so that no later write to
// them is refused for lack of memory. Returns 0, or what stopped it.
static int populate(page_t start, page_t end) {
    struct mem *mem = current->mem;
    int err = 0;
    for (page_t page = start; page < end && err == 0; ) {
        // Other threads that wait to change mappings get their turn.
        page_t pause = end - page > 1024 ? page + 1024 : end;
        read_wrlock(&mem->lock);
        for (; page < pause && err == 0; page++)
            if (mem_ptr(mem, page << PAGE_BITS, MEM_WRITE) == NULL)
                err = mem_take_charge_refusal() ? _ENOMEM : _EFAULT;
        read_wrunlock(&mem->lock);
    }
    return err;
}

static addr_t mmap_common(addr_t addr, uint64_t len, dword_t prot, dword_t flags, fd_t fd_no, off_t_ offset) {
    STRACE("mmap(0x%llx, 0x%llx, 0x%x, 0x%x, %d, %lld)", (unsigned long long) addr, (unsigned long long) len,
            prot, flags, fd_no, (long long) offset);
    // Held for the whole call: a file system's mmap may drop mem->lock and
    // wait (FUSE), while another thread closes the descriptor.
    struct fd *fd FD_REF = flags & MMAP_ANONYMOUS ? NULL : f_get_retained(fd_no);
    if (!(flags & MMAP_ANONYMOUS) && fd == NULL)
        return _EBADF;
    if (len == 0 || PGOFFSET(offset) != 0)
        return _EINVAL;
    // Unlike mprotect, Linux ignores the bits it does not know.
    prot &= P_RWX;
    if ((flags & MMAP_TYPE) == MMAP_SHARED_VALIDATE) {
        if (flags & ~MMAP_KNOWN_FLAGS)
            return _EOPNOTSUPP;
        flags &= ~MMAP_PRIVATE;
    }
    if ((flags & MMAP_TYPE) != MMAP_SHARED && (flags & MMAP_TYPE) != MMAP_PRIVATE)
        return _EINVAL;
    if (flags & MMAP_ANONYMOUS)
        offset = 0;
    else if (offset < 0 || len > (uint64_t) INT64_MAX - offset)
        return _EOVERFLOW;
    if (flags & MMAP_FIXED_NOREPLACE)
        flags |= MMAP_FIXED;

    // The common case, private zeros wherever there is room: nothing mapped
    // is touched, so the other threads need not stop for it.
    if ((flags & (MMAP_ANONYMOUS | MMAP_PRIVATE | MMAP_FIXED | MMAP_NORESERVE | MMAP_LOCKED | MMAP_GROWSDOWN)) ==
            (MMAP_ANONYMOUS | MMAP_PRIVATE) &&
            rlimit(RLIMIT_AS_) == RLIM_INFINITY_ && rlimit(RLIMIT_DATA_) == RLIM_INFINITY_ &&
            !__atomic_load_n(&current->mm->lock_future, __ATOMIC_RELAXED)) {
        if (len > (USER_ADDR_MAX_PAGE << PAGE_BITS))
            return _ENOMEM;
        pages_t pages = PAGE_ROUND_UP(len);
        if ((prot & P_WRITE) && !anon_range_can_fit(pages))
            return _ENOMEM;
        int64_t page = mem_map_anywhere(current->mem, mmap_hint_page(addr, pages), pages, prot);
        if (page >= 0) {
            if ((flags & (MMAP_POPULATE | MMAP_NONBLOCK)) == MMAP_POPULATE && (prot & P_WRITE))
                populate(page, page + pages);
            return (addr_t) page << PAGE_BITS;
        }
        // do_mmap has another way for memory without access.
        if (page != _ENOMEM || (prot & P_RWX))
            return page;
    }

    if ((flags & MMAP_LOCKED) && !superuser() && rlimit(RLIMIT_MEMLOCK_) == 0)
        return _EPERM;
    write_wrlock(&current->mem->lock);
#ifdef ISH_PROFILE_COUNTERS
    uint64_t held_from = prof_now_ns();
#endif
    bool locked = (flags & MMAP_LOCKED) || current->mm->lock_future;
    bool refused = locked && (len > (USER_ADDR_MAX_PAGE << PAGE_BITS) || PAGE_ROUND_UP(len) > mem_entries_max() ||
        !may_lock(current->mem, 0, 0, PAGE_ROUND_UP(len)));
    addr_t res = refused ? (addr_t) _EAGAIN :
        do_mmap(addr, len, prot, flags, fd, offset);
    if (locked && PGOFFSET(res) == 0)
        pt_change_flags(current->mem, PAGE(res), PAGE_ROUND_UP(len), P_LOCKED, 0);
#ifdef ISH_PROFILE_COUNTERS
    prof_add(PROF_MMAP_HOLD_NS, prof_now_ns() - held_from);
#endif
    write_wrunlock(&current->mem->lock);
    // A page that cannot be had in advance is no error, as on Linux.
    if ((flags & (MMAP_POPULATE | MMAP_NONBLOCK | MMAP_PRIVATE | MMAP_ANONYMOUS)) ==
            (MMAP_POPULATE | MMAP_PRIVATE | MMAP_ANONYMOUS) && (prot & P_WRITE) && PGOFFSET(res) == 0)
        populate(PAGE(res), PAGE(res) + PAGE_ROUND_UP(len));
    return res;
}

addr_t sys_mmap2(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    return mmap_common(addr, len, prot, flags, fd_no, (off_t_) offset << PAGE_BITS);
}

#if defined(GUEST_ARM64)
// ARM64 mmap syscall: offset is passed directly (not shifted like mmap2)
// and takes 6 direct arguments.
addr_t sys_mmap64(addr_t addr, addr_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    return mmap_common(addr, len, prot, flags, fd_no, (off_t_) offset);
}
#endif

struct mmap_arg_struct {
    dword_t addr, len, prot, flags, fd, offset;
};

addr_t sys_mmap(addr_t args_addr) {
    struct mmap_arg_struct args;
    if (user_get(args_addr, args))
        return _EFAULT;
    return mmap_common(args.addr, args.len, args.prot, args.flags, args.fd, args.offset);
}

// Whether a range lies in the part of the address space programs may use.
static bool user_range_ok(addr_t addr, uint64_t len) {
    addr_t top = USER_ADDR_MAX_PAGE << PAGE_BITS;
    return addr <= top && len <= top - addr;
}

int_t sys_munmap(addr_t addr, addr_t len) {
    STRACE("munmap(0x%llx, 0x%llx)", (unsigned long long)addr, (unsigned long long)len);
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (len == 0 || !user_range_ok(addr, len))
        return _EINVAL;
    write_wrlock(&current->mem->lock);
#ifdef ISH_PROFILE_COUNTERS
    uint64_t held_from = prof_now_ns();
#endif
    struct data *unused = NULL;
    // A hole in a mapping makes two of it.
    struct mem *mem = current->mem;
    page_t start = PAGE(addr);
    bool refused = mem->extent_count >= MAP_COUNT_MAX && start > 0 &&
        !pt_is_hole(mem, start - 1, 1) && !pt_is_hole(mem, start, 1) && !pt_is_hole(mem, start + pages, 1);
    if (!refused)
        pt_unmap_later(mem, start, pages, &unused);
#ifdef ISH_PROFILE_COUNTERS
    prof_add(PROF_MUNMAP_HOLD_NS, prof_now_ns() - held_from);
#endif
    write_wrunlock(&current->mem->lock);
    mem_free_unused(unused);
    mem_close_unmapped_files();
    return refused ? _ENOMEM : 0;
}

#define MREMAP_MAYMOVE_ 1
#define MREMAP_FIXED_ 2
#define MREMAP_DONTUNMAP_ 4

// The flags of a mapping that a new part of it has too.
#define MAPPING_FLAGS (P_RWX | P_SHARED | P_GROWSDOWN | P_WIPEONFORK | P_DONTFORK | P_NEVER_WRITE | \
        P_LOCKED | P_LOCKED_ONFAULT | P_FORKED)

// Maps part of a file with the flags of a mapping. Call with mem
// write-locked, which the file system may let go of (FUSE).
static int map_file_part(struct fd *file, page_t start, pages_t pages, off_t_ offset, unsigned flags) {
    if (file->ops->mmap == NULL)
        return _ENODEV;
    fd_retain(file);
    int prot = flags & MAPPING_FLAGS;
    if (!(flags & P_SHARED))
        prot |= P_PRIVATE_COPY;
    int err = file->ops->mmap(file, current->mem, start, pages, offset, prot,
            flags & P_SHARED ? MMAP_SHARED : MMAP_PRIVATE);
    if (err < 0) {
        fd_close(file);
        return err;
    }
    mem_set_file(mem_pt(current->mem, start), file, offset);
    return 0;
}

// Maps the pages that follow a mapping that grows: more zeros, or the next
// part of its file.
static int mremap_extend(struct pt_entry *last, page_t start, pages_t pages) {
    size_t offset;
    struct fd *file = mem_page_file(last->data, last->offset, &offset);
    if (file == NULL)
        return pt_map_nothing(current->mem, start, pages, last->flags & MAPPING_FLAGS);
    return map_file_part(file, start, pages, offset + PAGE_SIZE, last->flags);
}

static addr_t do_mremap(addr_t addr, uint64_t old_len, uint64_t new_len, dword_t flags, addr_t new_addr) {
    struct mem *mem = current->mem;
    page_t start = PAGE(addr);
    pages_t old_pages = PAGE_ROUND_UP(old_len);
    pages_t new_pages = PAGE_ROUND_UP(new_len);
    bool fixed = flags & MREMAP_FIXED_, keep_old = flags & MREMAP_DONTUNMAP_;
    // An old size of 0 maps shared memory at a second place.
    bool again = old_pages == 0;

    if (!mem_range_is_mapped(mem, start, again ? 1 : old_pages))
        return _EFAULT;
    // One mapping has one protection, and one file. A part of it that is an
    // untouched lazy reservation has no entries.
    struct pt_entry *any = NULL;
    struct fd *file = NULL;
    size_t file_offset = 0, offset;
    bool lazy = false;
    for (page_t page = start; page < start + (again ? 1 : old_pages); ) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL) {
            lazy = true;
            mem_next_page(mem, &page);
            continue;
        }
        if (any == NULL)
            file = mem_page_file(entry->data, entry->offset, &file_offset);
        else if (((entry->flags ^ any->flags) & (P_RWX | P_SHARED)) ||
                mem_page_file(entry->data, entry->offset, &offset) != file ||
                (file != NULL && offset != file_offset + ((page - start) << PAGE_BITS)))
            return _EFAULT;
        any = entry;
        page++;
    }
    struct mem_reservation *reservation = lazy ? mem_find_reservation(mem, start) : NULL;
    if (lazy && reservation == NULL)
        reservation = mem_find_reservation(mem, start + old_pages - 1);
    unsigned prot = any != NULL ? any->flags : reservation != NULL ? reservation->flags : 0;
    if (again && !(prot & P_SHARED))
        return _EINVAL;

    if (!fixed && !keep_old && !again && new_pages <= old_pages) {
        if (new_pages < old_pages)
            pt_unmap_always(mem, start + new_pages, old_pages - new_pages);
        return addr;
    }
    if (!(prot & P_SHARED) && (prot & P_WRITE) && !lazy && !anon_range_can_fit(new_pages))
        return _ENOMEM;

    pages_t extra = new_pages > old_pages ? new_pages - old_pages : 0;
    page_t old_end = start + old_pages;
    page_t target = fixed ? PAGE(new_addr) : 0;
    if (!may_expand(mem, keep_old ? new_pages : extra, prot, target, fixed ? target + new_pages : target))
        return _ENOMEM;
    if ((prot & P_LOCKED) && !may_lock(mem, 0, 0, extra))
        return _EAGAIN;
    if (!fixed && !keep_old && !again && user_range_ok(addr, new_len) && pt_is_hole(mem, old_end, extra) &&
            !mem_range_has_reservation(mem, old_end, extra)) {
        struct pt_entry *last = mem_pt(mem, old_end - 1);
        int err = last != NULL ? mremap_extend(last, old_end, extra) :
            pt_map_lazy(mem, old_end, extra, prot & P_RWX);
        return err < 0 ? (addr_t) err : addr;
    }
    if (!(flags & MREMAP_MAYMOVE_) || mem->extent_count >= MAP_COUNT_MAX)
        return _ENOMEM;
    // The second place shows the same backing, which has no more pages.
    if (again && file == NULL)
        for (page_t i = 0; i < new_pages; i++) {
            struct pt_entry *entry = mem_pt(mem, start + i);
            if (entry == NULL || entry->data != any->data || entry->offset != any->offset + ((size_t) i << PAGE_BITS))
                return _ENOMEM;
        }

    page_t new_start;
    if (fixed) {
        new_start = PAGE(new_addr);
        pt_unmap_always(mem, new_start, new_pages);
    } else {
        new_start = lazy ? pt_find_hole_high(mem, new_pages) : pt_find_hole(mem, new_pages);
        if (new_start == BAD_PAGE)
            return _ENOMEM;
    }
    if (lazy && (prot & P_SHARED) && keep_old)
        return _ENOMEM;
    // Held while no page shows it, or the lock is let go of (FUSE).
    struct fd *held FD_REF = file != NULL ? fd_retain(file) : NULL;
    (void) held;
    // Shared memory without a file: the old place, when it stays, shows the
    // same as the new one.
    if ((again || (keep_old && (prot & P_SHARED))) && file == NULL)
        return pt_map_again(mem, start, new_start, new_pages) ? new_start << PAGE_BITS : (addr_t) _ENOMEM;
    if (again || (keep_old && (prot & P_SHARED))) {
        int err = map_file_part(file, new_start, new_pages, file_offset, prot);
        return err < 0 ? (addr_t) err : new_start << PAGE_BITS;
    }
    pages_t moved = old_pages < new_pages ? old_pages : new_pages;
    // What can fail comes first; the old mapping stays until then.
    if (lazy) {
        int err = pt_map_lazy(mem, new_start, new_pages, prot & P_RWX);
        if (err < 0)
            return err;
    } else if (extra > 0) {
        int err = mremap_extend(mem_pt(mem, old_end - 1), new_start + moved, extra);
        if (err < 0)
            return err;
        // A FUSE file drops the lock to read: the place may be taken.
        if (!pt_is_hole(mem, new_start, moved)) {
            pt_unmap_always(mem, new_start + moved, extra);
            return _ENOMEM;
        }
    }
    int err = 0;
    if (pt_move(mem, start, new_start, moved) < 0) {
        pt_unmap_always(mem, new_start, new_pages);
        err = _ENOMEM;
    } else if (keep_old) {
        err = file != NULL ? map_file_part(file, start, old_pages, file_offset, prot) :
            pt_map_nothing(mem, start, old_pages, prot & (MAPPING_FLAGS & ~(P_LOCKED | P_LOCKED_ONFAULT)));
    } else {
        // What the smaller mapping leaves behind, and any reservation.
        pt_unmap_always(mem, start, old_pages);
    }
    return err < 0 ? (addr_t) err : new_start << PAGE_BITS;
}

addr_t sys_mremap(addr_t addr, addr_t old_len, addr_t new_len, dword_t flags, addr_t new_addr) {
    STRACE("mremap(%#llx, %#llx, %#llx, %d, %#llx)", (unsigned long long) addr, (unsigned long long) old_len,
            (unsigned long long) new_len, flags, (unsigned long long) new_addr);
    if (flags & ~(MREMAP_MAYMOVE_ | MREMAP_FIXED_ | MREMAP_DONTUNMAP_))
        return _EINVAL;
    if ((flags & (MREMAP_FIXED_ | MREMAP_DONTUNMAP_)) && !(flags & MREMAP_MAYMOVE_))
        return _EINVAL;
    if (PGOFFSET(addr) != 0 || new_len == 0)
        return _EINVAL;
    if ((flags & MREMAP_DONTUNMAP_) && PAGE_ROUND_UP(old_len) != PAGE_ROUND_UP(new_len))
        return _EINVAL;
    if (new_len > (USER_ADDR_MAX_PAGE << PAGE_BITS))
        return _EINVAL;
    if (!user_range_ok(addr, old_len != 0 ? old_len : PAGE_SIZE))
        return _EFAULT;
    if (flags & MREMAP_FIXED_) {
        if (PGOFFSET(new_addr) != 0 || !user_range_ok(new_addr, new_len))
            return _EINVAL;
        // The two may not overlap.
        uint64_t source_len = old_len != 0 ? old_len : new_len;
        if (new_addr < addr + BYTES_ROUND_UP(source_len) && addr < new_addr + BYTES_ROUND_UP(new_len))
            return _EINVAL;
    }
    write_wrlock(&current->mem->lock);
    addr_t result = do_mremap(addr, old_len, new_len, flags, new_addr);
    write_wrunlock(&current->mem->lock);
    mem_close_unmapped_files();
    return result;
}

// Shows other pages of its file in part of a shared mapping, as Linux has
// done it since 4.0: with a mapping of its own.
int_t sys_remap_file_pages(addr_t addr, addr_t size, dword_t prot, addr_t pgoff, dword_t UNUSED(flags)) {
    STRACE("remap_file_pages(%#llx, %#llx, %#x, %#llx)", (unsigned long long) addr, (unsigned long long) size,
            prot, (unsigned long long) pgoff);
    addr = BYTES_ROUND_DOWN(addr);
    size = BYTES_ROUND_DOWN(size);
    pages_t pages = PAGE(size);
    if (prot != 0 || size == 0 || !user_range_ok(addr, size) || pgoff > (INT64_MAX >> PAGE_BITS) - pages)
        return _EINVAL;
    struct mem *mem = current->mem;
    write_wrlock(&mem->lock);
    struct pt_entry *first = mem_pt(mem, PAGE(addr));
    struct fd *file = first != NULL && (first->flags & P_SHARED) ? first->data->fd : NULL;
    unsigned shared = file != NULL ? first->flags & MAPPING_FLAGS : 0;
    for (page_t i = 1; i < pages && file != NULL; i++) {
        struct pt_entry *entry = mem_pt(mem, PAGE(addr) + i);
        if (entry == NULL || entry->data->fd != file || (entry->flags & MAPPING_FLAGS) != shared)
            file = NULL;
    }
    int err = _EINVAL;
    if (file != NULL) {
        fd_retain(file);
        err = map_file_part(file, PAGE(addr), pages, (off_t_) pgoff << PAGE_BITS, shared);
    }
    write_wrunlock(&mem->lock);
    if (file != NULL)
        fd_close(file);
    mem_close_unmapped_files();
    return err;
}

#define PROT_GROWSDOWN_ 0x01000000
#define PROT_GROWSUP_ 0x02000000

// The first page of the part of a stack that page is in and that has one
// protection, or BAD_PAGE when it is in none.
static page_t stack_start(struct mem *mem, page_t page) {
    struct pt_entry *entry = mem_pt(mem, page);
    if (entry == NULL || !(entry->flags & P_GROWSDOWN))
        return BAD_PAGE;
    unsigned prot = entry->flags & (P_RWX | P_GROWSDOWN);
    while (page > 0 && (entry = mem_pt(mem, page - 1)) != NULL && (entry->flags & (P_RWX | P_GROWSDOWN)) == prot)
        page--;
    return page;
}

int_t sys_mprotect(addr_t addr, addr_t len, int_t prot) {
    STRACE("mprotect(0x%llx, 0x%llx, 0x%x)", (unsigned long long)addr, (unsigned long long)len, prot);
    // glibc makes its stack executable with this.
    bool whole_stack = prot & PROT_GROWSDOWN_;
    if (PGOFFSET(addr) != 0 || (whole_stack && (prot & PROT_GROWSUP_)))
        return _EINVAL;
    if (len == 0)
        return 0;
    if (!user_range_ok(addr, len))
        return _ENOMEM;
    prot &= ~(PROT_SEM_ | PROT_GROWSDOWN_);
    if (prot & ~P_RWX)
        return _EINVAL;
    struct mem *mem = current->mem;
    page_t start = PAGE(addr), end = start + PAGE_ROUND_UP(len);
    write_wrlock(&mem->lock);
    int err = 0;
    if (whole_stack) {
        start = stack_start(mem, start);
        if (start == BAD_PAGE) {
            bool mapped = mem_range_is_mapped(mem, PAGE(addr), 1);
            write_wrunlock(&mem->lock);
            return mapped ? _EINVAL : _ENOMEM;
        }
    }
    // As on Linux, the pages before the first that cannot change do change:
    // before a hole (ENOMEM), a shared map of a file opened read-only that
    // would be written, or a file of a noexec mount that would run (EACCES).
    page_t stop = mem_mapped_end(mem, start, end);
    if (stop < end)
        err = _ENOMEM;
    struct data *checked = NULL;
    for (page_t page = start; (prot & (P_WRITE | P_EXEC)) && page < stop; mem_next_present(mem, &page)) {
        // Deferred pages are private and have no file.
        struct pt_entry *pt = mem_pt_present(mem, page);
        if (pt == NULL || pt->data == checked)
            continue;
        checked = pt->data;
        size_t offset;
        struct fd *file = mem_page_file(pt->data, pt->offset, &offset);
        if (((prot & P_EXEC) && file != NULL && file->mount != NULL && (fd_mount(file)->flags & MS_NOEXEC_)) ||
                ((prot & P_WRITE) && (pt->flags & P_NEVER_WRITE)) ||
                ((prot & P_WRITE) && (pt->flags & P_SHARED) && file != NULL &&
                    (file->flags & O_ACCMODE_) == O_RDONLY_)) {
            stop = page;
            err = _EACCES;
        }
    }
    if (stop > start && (prot & P_WRITE) && rlimit(RLIMIT_DATA_) != RLIM_INFINITY_) {
        // Private pages that become writable are data from then on.
        struct mem_vm_counts all;
        mem_count_range(mem, 0, MEM_PAGES, &all);
        struct mem_run run;
        pages_t more = 0;
        for (page_t page = start; page < stop && mem_next_run(mem, page, &run) && run.start < stop; page = run.end)
            if (!(run.flags & (P_WRITE | P_SHARED | P_GROWSDOWN)))
                more += (run.end < stop ? run.end : stop) - run.start;
        if (more > 0 && all.data + more > rlimit(RLIMIT_DATA_) >> PAGE_BITS) {
            write_wrunlock(&mem->lock);
            return _ENOMEM;
        }
    }
    if (stop > start) {
        int set = pt_set_flags(mem, start, stop - start, prot);
        if (set < 0)
            err = set;
    }
    write_wrunlock(&mem->lock);
    return err;
}

#define MADV_DONTNEED_ 4
#define MADV_FREE_ 8
#define MADV_REMOVE_ 9
#define MADV_DONTFORK_ 10
#define MADV_DOFORK_ 11
#define MADV_WIPEONFORK_ 18
#define MADV_KEEPONFORK_ 19
#define MADV_POPULATE_READ_ 22
#define MADV_POPULATE_WRITE_ 23
#define MADV_COLLAPSE_ 25
#define MADV_DONTNEED_LOCKED_ 24
#define MADV_HWPOISON_ 100
#define MADV_SOFT_OFFLINE_ 101

// The advice for fork is kept with the pages.
static int madvise_fork(page_t start, pages_t pages, dword_t advice) {
    struct mem *mem = current->mem;
    int err = 0;
    write_wrlock(&mem->lock);
    if (advice == MADV_WIPEONFORK_) {
        // Private anonymous memory only, as on Linux.
        for (page_t page = start; page < start + pages && err == 0; mem_next_present(mem, &page)) {
            struct pt_entry *entry = mem_pt_present(mem, page);
            if (entry != NULL && ((entry->flags & P_SHARED) || !(entry->flags & P_ANONYMOUS)))
                err = _EINVAL;
        }
    }
    if ((advice == MADV_WIPEONFORK_ || advice == MADV_DONTFORK_) && err == 0 && !mem_can_fill(mem, start, start + pages))
        err = _ENOMEM;
    if (err == 0)
        pt_change_flags(mem, start, pages,
            advice == MADV_WIPEONFORK_ ? P_WIPEONFORK : advice == MADV_DONTFORK_ ? P_DONTFORK : 0,
            advice == MADV_KEEPONFORK_ ? P_WIPEONFORK : advice == MADV_DOFORK_ ? P_DONTFORK : 0);
    write_wrunlock(&mem->lock);
    return err;
}

// MADV_REMOVE: shared memory, or a part of a file mapped shared, loses its
// contents for everyone. They become zeros here where Linux makes a hole.
static int madvise_remove(page_t start, pages_t pages) {
    struct mem *mem = current->mem;
    int err = 0;
    read_wrlock(&mem->lock);
    if (!mem_range_is_mapped(mem, start, pages))
        err = _ENOMEM;
    for (page_t page = start; page < start + pages; mem_next_page(mem, &page)) {
        struct pt_entry *entry = mem_pt(mem, page);
        if (entry == NULL)
            continue;
        unsigned flags = pt_entry_flags(entry);
        if ((flags & P_LOCKED) || !(flags & P_SHARED))
            err = _EINVAL;
        else if (!(flags & P_WRITE))
            err = _EACCES;
        if (err < 0 && err != _ENOMEM)
            break;
        // Charges the page as any write does. One past the end of its file
        // has nothing to lose.
        static const char zeros[PAGE_SIZE];
        void *at = mem_ptr(mem, page << PAGE_BITS, MEM_WRITE);
        if (at != NULL)
            host_copy_guarded(at, zeros, PAGE_SIZE);
        else if (mem_take_charge_refusal())
            err = _ENOMEM;
    }
    read_wrunlock(&mem->lock);
    return err;
}

static int madvise_populate(page_t start, page_t end, bool write) {
    struct mem *mem = current->mem;
    read_wrlock(&mem->lock);
    page_t stop = mem_mapped_end(mem, start, end);
    int err = stop < end ? _ENOMEM : 0;
    struct mem_run run;
    for (page_t page = start; page < stop && mem_next_run(mem, page, &run) && run.start < stop; page = run.end)
        if (!(run.flags & (write ? P_WRITE : P_RWX))) {
            stop = run.start;
            err = _EINVAL;
        }
    read_wrunlock(&mem->lock);
    // For reading there is nothing to do: a page nobody wrote takes no memory.
    int populated = write ? populate(start, stop) : 0;
    return populated < 0 ? populated : err;
}

int_t sys_madvise(addr_t addr, addr_t len, dword_t advice) {
    STRACE("madvise(0x%llx, 0x%llx, %d)", (unsigned long long)addr, (unsigned long long)len, advice);
    if (advice == MADV_HWPOISON_ || advice == MADV_SOFT_OFFLINE_)
        return superuser() ? _EINVAL : _EPERM; // no memory failure handling
    if ((advice > MADV_DONTNEED_ && advice < MADV_FREE_) || advice > MADV_COLLAPSE_)
        return _EINVAL;
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (len == 0)
        return 0;
    if (len > (addr_t) -PAGE_SIZE || addr + BYTES_ROUND_UP(len) < addr)
        return _EINVAL;
    if (!user_range_ok(addr, len))
        return _ENOMEM;
    if (advice == MADV_REMOVE_)
        return madvise_remove(PAGE(addr), PAGE_ROUND_UP(len));
    if (advice == MADV_POPULATE_READ_ || advice == MADV_POPULATE_WRITE_)
        return madvise_populate(PAGE(addr), PAGE(addr) + PAGE_ROUND_UP(len), advice == MADV_POPULATE_WRITE_);
    bool drop_locked = advice == MADV_DONTNEED_LOCKED_;
    if (drop_locked)
        advice = MADV_DONTNEED_;
    if (advice == MADV_WIPEONFORK_ || advice == MADV_KEEPONFORK_ || advice == MADV_DONTFORK_ || advice == MADV_DOFORK_) {
        int err = madvise_fork(PAGE(addr), PAGE_ROUND_UP(len), advice);
        if (err < 0)
            return err;
    }
    // Lazy reservations count as mappings because they represent PROT_NONE
    // VMAs.
    bool written = false;
    page_t start = PAGE(addr), end = start + PAGE_ROUND_UP(len);
    read_wrlock(&current->mem->lock);
    // Linux applies the advice to the mapped parts of a range with unmapped
    // pages, then fails with ENOMEM.
    int result = mem_range_is_mapped(current->mem, start, end - start) ? 0 : _ENOMEM;
    // Only written anonymous pages (and writable pages without a file) can
    // hold anything that MADV_DONTNEED must drop. Untouched reservations and
    // deferred pages, which have no entries, are stepped over.
    // MADV_FREE is for private anonymous memory. What comes before a locked
    // page is dropped all the same.
    bool refused = false;
    page_t stop = end;
    for (page_t page = start; page < end && !refused; mem_next_present(current->mem, &page)) {
        struct pt_entry *pt = mem_pt_present(current->mem, page);
        unsigned flags = pt != NULL ? pt_entry_flags(pt) : 0;
        if (advice == MADV_DONTNEED_)
            refused = (flags & P_LOCKED) && !drop_locked;
        else if (advice == MADV_FREE_)
            refused = pt != NULL && (flags & (P_ANONYMOUS | P_SHARED)) != P_ANONYMOUS;
        if (refused)
            stop = page;
        else if (pt != NULL && advice == MADV_DONTNEED_ && anon_page_is_charged(flags))
            written = true;
    }
    read_wrunlock(&current->mem->lock);
    if (refused)
        result = _EINVAL;

    // MADV_FREE (8) is purely advisory: the kernel MAY reclaim the pages under
    // memory pressure, but until then reads still return the old contents.
    // Eagerly zeroing them is both wrong (a subsequent read that races the
    // reclaim must see either old-or-zero, never a torn mix) and dangerous
    // under threads — another thread aliasing the page via a live TLB entry
    // would observe it turn to zero mid-computation. JSC's scavenger uses
    // MADV_FREE heavily; treat it as a no-op (safe: we just keep the memory).
    if (advice == MADV_FREE_)
        return result;

    if (advice == MADV_DONTNEED_ && written) {
        // Anonymous private pages become zero-fill and give back their
        // charge; written private pages of a file show the file again. One write
        // lock for the whole range: the uncharge must not race a write
        // through another thread's TLB. A range nobody has written skips it.
        write_wrlock(&current->mem->lock);
        int err = mem_discard_pages(current->mem, start, stop - start);
        write_wrunlock(&current->mem->lock);
        if (err < 0)
            return err;
    }
    return result;
}

dword_t sys_mbind(addr_t UNUSED(addr), dword_t UNUSED(len), int_t UNUSED(mode),
        addr_t UNUSED(nodemask), dword_t UNUSED(maxnode), uint_t UNUSED(flags)) {
    return 0;
}

// Nothing the guest has is ever paged out, so locking memory only has to
// answer as Linux does.
// set: P_LOCKED, with or without P_LOCKED_ONFAULT, or 0 to unlock.
static int mlock_range(addr_t addr, addr_t len, unsigned set) {
    len += PGOFFSET(addr);
    addr -= PGOFFSET(addr);
    if (len > (addr_t) -PAGE_SIZE || addr + BYTES_ROUND_UP(len) < addr)
        return _EINVAL;
    if (len == 0)
        return 0;
    if (!user_range_ok(addr, len))
        return _ENOMEM;
    write_wrlock(&current->mem->lock);
    if (set && (!may_lock(current->mem, PAGE(addr), PAGE(addr) + PAGE_ROUND_UP(len), 0) ||
                !mem_can_fill(current->mem, PAGE(addr), PAGE(addr) + PAGE_ROUND_UP(len)))) {
        write_wrunlock(&current->mem->lock);
        return _ENOMEM;
    }
    // What comes before a hole is locked or unlocked all the same.
    page_t start = PAGE(addr), end = start + PAGE_ROUND_UP(len);
    page_t stop = mem_mapped_end(current->mem, start, end);
    bool mapped = stop == end;
    pt_change_flags(current->mem, start, stop - start, set, (P_LOCKED | P_LOCKED_ONFAULT) & ~set);
    mem_changed_pub(current->mem); // the counts for /proc are made again
    // Pages without access are locked, but cannot be brought in.
    struct mem_run run;
    for (page_t page = start; set == P_LOCKED && mapped && page < end &&
            mem_next_run(current->mem, page, &run) && run.start < end; page = run.end)
        mapped = run.flags & P_RWX;
    write_wrunlock(&current->mem->lock);
    return mapped ? 0 : _ENOMEM;
}

int_t sys_mlock(addr_t addr, addr_t len) {
    return sys_mlock2(addr, len, 0);
}

#define MLOCK_ONFAULT_ 1
int_t sys_mlock2(addr_t addr, addr_t len, dword_t flags) {
    STRACE("mlock2(%#llx, %#llx, %#x)", (unsigned long long) addr, (unsigned long long) len, flags);
    if (flags & ~MLOCK_ONFAULT_)
        return _EINVAL;
    if (!superuser() && rlimit(RLIMIT_MEMLOCK_) == 0)
        return _EPERM;
    return mlock_range(addr, len, flags & MLOCK_ONFAULT_ ? P_LOCKED | P_LOCKED_ONFAULT : P_LOCKED);
}

int_t sys_munlock(addr_t addr, addr_t len) {
    STRACE("munlock(%#llx, %#llx)", (unsigned long long) addr, (unsigned long long) len);
    return mlock_range(addr, len, 0);
}

#define MCL_CURRENT_ 1
#define MCL_FUTURE_ 2
#define MCL_ONFAULT_ 4
int_t sys_mlockall(dword_t flags) {
    STRACE("mlockall(%#x)", flags);
    if (flags == 0 || flags == MCL_ONFAULT_ || (flags & ~(MCL_CURRENT_ | MCL_FUTURE_ | MCL_ONFAULT_)))
        return _EINVAL;
    rlim_t_ limit = rlimit(RLIMIT_MEMLOCK_);
    bool any = superuser() || limit == RLIM_INFINITY_;
    if (!any && limit == 0)
        return _EPERM;
    uint64_t size = 0;
    write_wrlock(&current->mem->lock);
    if ((flags & MCL_CURRENT_) && !any)
        for (page_t page = 0; page < MEM_PAGES && size <= limit; mem_next_page(current->mem, &page))
            if (mem_pt(current->mem, page) != NULL)
                size += PAGE_SIZE;
    bool fits = (any || size <= limit) &&
        (!(flags & MCL_CURRENT_) || mem_can_fill(current->mem, 0, MEM_PAGES));
    if (fits) {
        __atomic_store_n(&current->mm->lock_future, (flags & MCL_FUTURE_) != 0, __ATOMIC_RELAXED);
        if (flags & MCL_CURRENT_) {
            pt_change_flags(current->mem, 0, MEM_PAGES,
                flags & MCL_ONFAULT_ ? P_LOCKED | P_LOCKED_ONFAULT : P_LOCKED,
                flags & MCL_ONFAULT_ ? 0 : P_LOCKED_ONFAULT);
            mem_changed_pub(current->mem);
        }
    }
    write_wrunlock(&current->mem->lock);
    return fits ? 0 : _ENOMEM;
}

int_t sys_munlockall(void) {
    STRACE("munlockall()");
    write_wrlock(&current->mem->lock);
    __atomic_store_n(&current->mm->lock_future, false, __ATOMIC_RELAXED);
    pt_change_flags(current->mem, 0, MEM_PAGES, 0, P_LOCKED | P_LOCKED_ONFAULT);
    mem_changed_pub(current->mem);
    write_wrunlock(&current->mem->lock);
    return 0;
}

#define MS_ASYNC_ 1
#define MS_INVALIDATE_ 2
#define MS_SYNC_ 4
int_t sys_msync(addr_t addr, addr_t len, dword_t flags) {
    STRACE("msync(%#llx, %#llx, %#x)", (unsigned long long) addr, (unsigned long long) len, flags);
    if ((flags & ~(MS_ASYNC_ | MS_INVALIDATE_ | MS_SYNC_)) || PGOFFSET(addr) != 0 ||
            ((flags & MS_ASYNC_) && (flags & MS_SYNC_)))
        return _EINVAL;
    if (len == 0)
        return 0;
    if (!user_range_ok(addr, len))
        return _ENOMEM;
    int err = 0;
    page_t start = PAGE(addr), end = start + PAGE_ROUND_UP(len);
    struct mem *mem = current->mem;
    read_wrlock(&mem->lock);
    if (!mem_range_is_mapped(mem, start, end - start))
        err = _ENOMEM;
    for (page_t page = start; (flags & MS_INVALIDATE_) && page < end && err != _EBUSY; mem_next_present(mem, &page)) {
        struct pt_entry *entry = mem_pt_present(mem, page);
        if (entry != NULL && (pt_entry_flags(entry) & P_LOCKED))
            err = _EBUSY;
    }
    // The host sees what the guest wrote as soon as it is written; MS_SYNC
    // also wants it on the disk. One host call for each run of one backing.
    for (page_t page = start; (flags & MS_SYNC_) && err != _EBUSY && page < end; ) {
        struct pt_entry *entry = mem_pt_present(mem, page);
        if (entry == NULL || !(pt_entry_flags(entry) & P_SHARED) || entry->data->fd == NULL) {
            mem_next_present(mem, &page);
            continue;
        }
        page_t run_end = page + 1;
        for (; run_end < end; run_end++) {
            struct pt_entry *next = mem_pt(mem, run_end);
            if (next == NULL || next->data != entry->data ||
                    next->offset != entry->offset + ((size_t) (run_end - page) << PAGE_BITS))
                break;
        }
        uintptr_t from = (uintptr_t) entry->data->data + entry->offset;
        uintptr_t to = from + ((size_t) (run_end - page) << PAGE_BITS);
        from &= ~(uintptr_t) (real_page_size - 1);
        if (msync((void *) from, to - from, MS_SYNC) < 0 && errno == EIO)
            err = _EIO;
        page = run_end;
    }
    read_wrunlock(&mem->lock);
    return err;
}

// Whether the host has a page of shared memory: which pages of it any of its
// processes has used is not recorded.
static bool host_page_in_memory(const struct pt_entry *entry) {
    uintptr_t host = ((uintptr_t) entry->data->data + entry->offset) & ~(uintptr_t) (real_page_size - 1);
    // One byte is written for each host page.
#ifdef __APPLE__
    char in = 0;
#else
    unsigned char in = 0;
#endif
    return mincore((void *) host, real_page_size, &in) < 0 || (in & 1);
}

// A page is in memory when it was written, or comes from a file.
int_t sys_mincore(addr_t addr, size_t len, addr_t vec_addr) {
    STRACE("mincore(%#llx, %#llx, %#llx)", (unsigned long long) addr, (unsigned long long) len, (unsigned long long) vec_addr);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (!user_range_ok(addr, len))
        return _ENOMEM;
    pages_t pages = PAGE_ROUND_UP(len);
    byte_t vec[1024];
    for (pages_t done = 0; done < pages; ) {
        pages_t n = pages - done < sizeof(vec) ? pages - done : sizeof(vec);
        read_wrlock(&current->mem->lock);
        bool mapped = mem_range_is_mapped(current->mem, PAGE(addr) + done, n);
        for (pages_t i = 0; i < n && mapped; i++) {
            struct pt_entry *entry = mem_pt(current->mem, PAGE(addr) + done + i);
            unsigned flags = entry != NULL ? pt_entry_flags(entry) : P_ANONYMOUS;
            vec[i] = page_in_memory(flags);
            if (entry != NULL && (flags & (P_ANONYMOUS | P_SHARED)) == (P_ANONYMOUS | P_SHARED) &&
                    (flags & (P_LOCKED | P_LOCKED_ONFAULT)) != P_LOCKED)
                vec[i] = host_page_in_memory(entry);
        }
        read_wrunlock(&current->mem->lock);
        if (!mapped)
            return _ENOMEM;
        if (user_write(vec_addr + done, vec, n))
            return _EFAULT;
        done += n;
    }
    return 0;
}

addr_t sys_brk(addr_t new_brk) {
    STRACE("brk(0x%x)", new_brk);
    struct mm *mm = current->mm;
    write_wrlock(&mm->mem.lock);
    if (new_brk < mm->start_brk)
        goto out;
    addr_t old_brk = mm->brk;

    if (new_brk > old_brk) {
        // expand heap: map region from old_brk to new_brk
        // round up because of the definition of brk: "the first location after the end of the uninitialized data segment." (brk(2))
        // if the brk is 0x2000, page 0x2000 shouldn't be mapped, but it should be if the brk is 0x2001.
        page_t start = PAGE_ROUND_UP(old_brk);
        pages_t size = PAGE_ROUND_UP(new_brk) - PAGE_ROUND_UP(old_brk);
        if (!user_range_ok(old_brk, new_brk - old_brk) || !pt_is_hole(&mm->mem, start, size) ||
                !anon_range_can_fit(size) || !may_expand(&mm->mem, size, P_WRITE, 0, 0))
            goto out;
        // pt_map_nothing owns admission and rollback, including brk growth.
        // A second caller-side charge would leak pages on subsequent shrink.
        int err = pt_map_nothing(&mm->mem, start, size, P_READ | P_WRITE);
        if (err < 0)
            goto out;
    } else if (new_brk < old_brk) {
        // shrink heap: unmap pages that are entirely above new_brk
        // PAGE_ROUND_UP(new_brk) is the first page we can safely unmap
        // (the page containing new_brk may still have live data below new_brk)
        page_t first_unmap = PAGE_ROUND_UP(new_brk);
        page_t last_unmap = PAGE_ROUND_UP(old_brk);
        if (first_unmap < last_unmap)
            pt_unmap_always(&mm->mem, first_unmap, last_unmap - first_unmap);
    }

    mm->brk = new_brk;
out:;
    addr_t brk = mm->brk;
    write_wrunlock(&mm->mem.lock);
    return brk;
}
