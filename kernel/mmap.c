#include <string.h>
#include <stdatomic.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/memory_policy.h"
#include "platform/platform.h"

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

// fd: the file to map with a reference held by the caller (NULL when the
// descriptor does not exist), looked up before mem->lock is taken so that the
// caller's release, which may be the last one, never runs under it.
static addr_t do_mmap(addr_t addr, uint64_t len, dword_t prot, dword_t flags, struct fd *fd, dword_t offset) {
    int err;
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!pages) return _EINVAL;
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

    if (flags & MMAP_SHARED)
        prot |= P_SHARED;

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
        if ((flags & MMAP_NORESERVE) && pages >= 0x10000) {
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
    } else {
        // fd must be valid
        if (fd == NULL || (fd->flags & O_PATH_))
            return _EBADF;
        if ((flags & MMAP_SHARED) && (prot & P_WRITE) && (fd->flags & O_ACCMODE_) == O_RDONLY_)
            return _EACCES;
        if (fd->ops->mmap == NULL)
            return _ENODEV;
        if (flags & MMAP_FIXED)
            mem_remove_reservations(current->mem, page, pages);
        // A written private page is a host copy: charged on its first write.
        if (!(flags & MMAP_SHARED))
            prot |= P_PRIVATE_COPY;
        if ((err = fd->ops->mmap(fd, current->mem, page, pages, offset, prot, flags)) < 0)
            return err;
        mem_pt(current->mem, page)->data->fd = fd_retain(fd);
        mem_pt(current->mem, page)->data->file_offset = offset;
    }
    return page << PAGE_BITS;
}

static addr_t mmap_common(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    STRACE("mmap(0x%x, 0x%x, 0x%x, 0x%x, %d, %d)", addr, len, prot, flags, fd_no, offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

    // Held for the whole call: a file system's mmap may drop mem->lock and
    // wait (FUSE), while another thread closes the descriptor.
    struct fd *fd FD_REF = flags & MMAP_ANONYMOUS ? NULL : f_get_retained(fd_no);
    write_wrlock(&current->mem->lock);
    addr_t res = do_mmap(addr, len, prot, flags, fd, offset);
    write_wrunlock(&current->mem->lock);
    return res;
}

addr_t sys_mmap2(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    return mmap_common(addr, len, prot, flags, fd_no, offset << PAGE_BITS);
}

#if defined(GUEST_ARM64)
// ARM64 mmap syscall: offset is passed directly (not shifted like mmap2)
// and takes 6 direct arguments.
addr_t sys_mmap64(addr_t addr, addr_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    STRACE("mmap64(0x%llx, 0x%llx, 0x%x, 0x%x, %d, 0x%llx)", (unsigned long long)addr, (unsigned long long)len, prot, flags, fd_no, (unsigned long long)offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

    struct fd *fd FD_REF = flags & MMAP_ANONYMOUS ? NULL : f_get_retained(fd_no);
    write_wrlock(&current->mem->lock);
#ifdef ISH_PROFILE_COUNTERS
    uint64_t held_from = prof_now_ns();
#endif
    addr_t res = do_mmap(addr, len, prot, flags, fd, (dword_t)offset);
#ifdef ISH_PROFILE_COUNTERS
    prof_add(PROF_MMAP_HOLD_NS, prof_now_ns() - held_from);
#endif
    write_wrunlock(&current->mem->lock);
    return res;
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

int_t sys_munmap(addr_t addr, addr_t len) {
    STRACE("munmap(0x%llx, 0x%llx)", (unsigned long long)addr, (unsigned long long)len);
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (len == 0)
        return _EINVAL;
    write_wrlock(&current->mem->lock);
#ifdef ISH_PROFILE_COUNTERS
    uint64_t held_from = prof_now_ns();
#endif
    int err = pt_unmap_always(current->mem, PAGE(addr), pages);
#ifdef ISH_PROFILE_COUNTERS
    prof_add(PROF_MUNMAP_HOLD_NS, prof_now_ns() - held_from);
#endif
    write_wrunlock(&current->mem->lock);
    mem_close_unmapped_files();
    if (err < 0)
        return _EINVAL;
    return 0;
}

#define MREMAP_MAYMOVE_ 1
#define MREMAP_FIXED_ 2

addr_t sys_mremap(addr_t addr, dword_t old_len, dword_t new_len, dword_t flags) {
    STRACE("mremap(%#x, %#x, %#x, %d)", addr, old_len, new_len, flags);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (old_len == 0 || new_len == 0)
        return _EINVAL;
    if (flags & ~(MREMAP_MAYMOVE_ | MREMAP_FIXED_))
        return _EINVAL;
    if (flags & MREMAP_FIXED_) {
        FIXME("missing MREMAP_FIXED");
        return _EINVAL;
    }

    page_t start = PAGE(addr);
    pages_t old_pages = PAGE_ROUND_UP(old_len);
    pages_t new_pages = PAGE_ROUND_UP(new_len);
    addr_t result = addr;

    write_wrlock(&current->mem->lock);

    if (new_pages <= old_pages) {
        int err = pt_unmap(current->mem, start + new_pages, old_pages - new_pages);
        if (err < 0)
            result = _EFAULT;
        goto out;
    }

    struct pt_entry *entry = mem_pt(current->mem, start);
    if (entry == NULL) {
        result = _EFAULT;
        goto out;
    }
    // Pages of one mapping differ in P_CHARGED once some have been written.
    dword_t pt_flags = entry->flags & ~P_CHARGED;
    for (page_t page = start; page < start + old_pages; page++) {
        entry = mem_pt(current->mem, page);
        if (entry == NULL || (entry->flags & ~P_CHARGED) != pt_flags) {
            result = _EFAULT;
            goto out;
        }
    }
    if (!(pt_flags & P_ANONYMOUS)) {
        FIXME("mremap grow on file mappings");
        result = _EFAULT;
        goto out;
    }
    if (!(pt_flags & P_SHARED) && (pt_flags & P_WRITE) && !anon_range_can_fit(new_pages)) {
        result = _ENOMEM;
        goto out;
    }
    page_t extra_start = start + old_pages;
    pages_t extra_pages = new_pages - old_pages;
    bool is_prot_none = !(pt_flags & (P_READ | P_WRITE | P_EXEC));
    if (pt_is_hole(current->mem, extra_start, extra_pages)) {
        int err = pt_map_nothing(current->mem, extra_start, extra_pages, pt_flags);
        if (err < 0)
            result = err;
        goto out;
    }

    if (!(flags & MREMAP_MAYMOVE_)) {
        result = _ENOMEM;
        goto out;
    }

    page_t new_start = pt_find_hole(current->mem, new_pages);
    if (new_start == BAD_PAGE) {
        result = _ENOMEM;
        goto out;
    }
    int err = pt_map_nothing(current->mem, new_start, new_pages, pt_flags);
    if (err < 0) {
        result = err;
        goto out;
    }
    if (!is_prot_none) {
        for (pages_t i = 0; i < old_pages; i++) {
            struct pt_entry *src = mem_pt(current->mem, start + i);
            struct pt_entry *dst = mem_pt(current->mem, new_start + i);
            memcpy((char *)dst->data->data + dst->offset,
                   (char *)src->data->data + src->offset,
                   PAGE_SIZE);
            // The charge moves with the contents; the old page gives its
            // own back when it is unmapped below.
            if (anon_page_is_charged(src->flags) && !anon_page_is_charged(dst->flags)) {
                dst->flags |= P_CHARGED;
#if ANON_MMAP_LIMIT_PAGES > 0
                atomic_fetch_add(&anon_page_count, 1);
#endif
            }
        }
    }
    pt_unmap_always(current->mem, start, old_pages);
    result = new_start << PAGE_BITS;

out:
    write_wrunlock(&current->mem->lock);
    return result;
}

int_t sys_mprotect(addr_t addr, addr_t len, int_t prot) {
    STRACE("mprotect(0x%llx, 0x%llx, 0x%x)", (unsigned long long)addr, (unsigned long long)len, prot);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    pages_t pages = PAGE_ROUND_UP(len);
    write_wrlock(&current->mem->lock);
    int err = 0;
    // Write access to a shared map of a file opened read-only: EACCES.
    struct data *checked = NULL;
    for (page_t page = PAGE(addr); (prot & P_WRITE) && err == 0 && page < PAGE(addr) + pages;
            mem_next_page(current->mem, &page)) {
        struct pt_entry *pt = mem_pt(current->mem, page);
        if (pt == NULL || pt->data == checked)
            continue;
        checked = pt->data;
        if ((pt->flags & P_SHARED) && pt->data->fd != NULL && (pt->data->fd->flags & O_ACCMODE_) == O_RDONLY_)
            err = _EACCES;
    }
    if (err == 0)
        err = pt_set_flags(current->mem, PAGE(addr), pages, prot);
    write_wrunlock(&current->mem->lock);
    return err;
}

dword_t sys_madvise(addr_t addr, dword_t len, dword_t advice) {
    STRACE("madvise(0x%llx, 0x%x, %d)", (unsigned long long)addr, len, advice);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    // Lazy reservations count as mappings because they represent PROT_NONE
    // VMAs.
    bool written = false;
    page_t start = PAGE(addr), end = start + PAGE_ROUND_UP(len);
    read_wrlock(&current->mem->lock);
    // Linux applies the advice to the mapped parts of a range with unmapped
    // pages, then fails with ENOMEM.
    int result = mem_range_is_mapped(current->mem, start, end - start) ? 0 : _ENOMEM;
    // Only written anonymous pages (and writable pages without a file) can
    // hold anything that MADV_DONTNEED must drop. Empty page-table subtrees
    // (untouched reservations) are stepped over.
    for (page_t page = start; page < end && !written; mem_next_page(current->mem, &page)) {
        struct pt_entry *pt = mem_pt(current->mem, page);
        unsigned flags = pt != NULL ? pt_entry_flags(pt) : 0;
        if (pt != NULL && (anon_page_is_charged(flags) ||
                (!(flags & P_ANONYMOUS) && pt->data->fd == NULL)))
            written = true;
    }
    read_wrunlock(&current->mem->lock);

    // MADV_FREE (8) is purely advisory: the kernel MAY reclaim the pages under
    // memory pressure, but until then reads still return the old contents.
    // Eagerly zeroing them is both wrong (a subsequent read that races the
    // reclaim must see either old-or-zero, never a torn mix) and dangerous
    // under threads — another thread aliasing the page via a live TLB entry
    // would observe it turn to zero mid-computation. JSC's scavenger uses
    // MADV_FREE heavily; treat it as a no-op (safe: we just keep the memory).
    if (advice == 8 /* MADV_FREE */)
        return result;

    if (advice == 4 /* MADV_DONTNEED */ && written) {
        // Anonymous private pages become zero-fill and give back their
        // charge. File-backed private pages must retain their file contents;
        // zeroing those corrupts mapped executables and caches. One write
        // lock for the whole range: the uncharge must not race a write
        // through another thread's TLB. A range nobody has written skips it.
        write_wrlock(&current->mem->lock);
        int err = mem_discard_pages(current->mem, PAGE(addr), PAGE_ROUND_UP(len));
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

int_t sys_mlock(addr_t UNUSED(addr), dword_t UNUSED(len)) {
    return 0;
}

int_t sys_msync(addr_t UNUSED(addr), dword_t UNUSED(len), int_t UNUSED(flags)) {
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
        if (!pt_is_hole(&mm->mem, start, size) || !anon_range_can_fit(size))
            goto out;
        // pt_map_nothing owns admission and rollback, including brk growth.
        // A second caller-side charge would leak pages on subsequent shrink.
        int err = pt_map_nothing(&mm->mem, start, size, P_WRITE);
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
