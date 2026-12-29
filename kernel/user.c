#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include "kernel/calls.h"
#include "platform/native_fault.h"

// --- Copies that may fault on the host ---
//
// A guest page backed by a host file mapping has no host memory under it
// once it lies past the file's end: a mapping longer than its file, or a
// file another program truncated. A guest instruction touching it is
// recovered by the JIT's fault handler; a copy made here is not, and the
// host SIGBUS would end the app. Copies to and from such pages run with a
// recovery point that the fault adapters (main.c, platform/native_fault_app.c)
// jump back to, and the copy fails as an unmapped page would (EFAULT).
// The recovery point is honoured whatever in_jit says: while it is armed this
// thread runs only the memcpy below, also when the copy was reached from
// translated code (a copy-on-write on a translation miss).
static int __attribute__((noinline)) guarded_memcpy(void *dst, const void *src, size_t n) {
    sigjmp_buf env;
    sigjmp_buf *volatile saved = ish_copy_recovery_get();
    if (sigsetjmp(env, 0) != 0) {
        ish_copy_recovery_set(saved);
        return 1;
    }
    ish_copy_recovery_set(&env);
    memcpy(dst, src, n);
    ish_copy_recovery_set(saved);
    return 0;
}

int host_copy_guarded(void *dst, const void *src, size_t n) {
    return guarded_memcpy(dst, src, n);
}

// Whether the page holding addr is backed by a host file mapping.
static bool page_is_file_backed(struct mem *mem, addr_t addr) {
    struct pt_entry *entry = mem_pt(mem, PAGE(addr));
    return entry != NULL && entry->data != NULL && entry->data->fd != NULL;
}

static int user_memcpy(struct mem *mem, addr_t guest, void *dst, const void *src, size_t n) {
    if (page_is_file_backed(mem, guest))
        return guarded_memcpy(dst, src, n);
    memcpy(dst, src, n);
    return 0;
}

// [T-ish-mem-uaf-user-write] Snapshot task->mem once, under an acquire load,
// and bail if it's NULL. The do_exit_group safety valve can concurrently
// force-release a stuck sibling's mm and set task->mem = NULL (exit.c). Reading
// task->mem twice (once for the NULL check, once for the lock) or dereferencing
// it unguarded races that store — the classic symptom is EXC_BAD_ACCESS at
// address 0x38 (= offsetof(struct mem, lock)) from read_wrlock(&NULL->lock) or
// a freed mem. Combined with the A-side fix (the safety valve now leaks the mm
// instead of freeing it), a non-NULL snapshot here is guaranteed to stay valid
// for the duration of the copy.
#define USER_MEM_OR_FAULT(task) ({ \
    struct mem *_m = __atomic_load_n(&(task)->mem, __ATOMIC_ACQUIRE); \
    if (_m == NULL) return 1; \
    _m; \
})

// [T-ish-mem-uaf-user-write] These take an explicit `mem` snapshot (never read
// task->mem again inside) so the whole copy runs against one validated mem.
// Whether [addr, addr + count) lies inside the guest's address space. A range
// that wraps past 2^64 used to end the copy loops below before their first
// iteration, so the copy "succeeded" without copying; past the 48-bit space,
// the page table would alias the address to a lower page.
static bool user_range_ok(addr_t addr, size_t count) {
    if (count == 0)
        return true;
    addr_t last = addr + (count - 1);
    return last >= addr && PAGE(last) < MEM_PAGES;
}

// Bytes from p to the end of its page, at most left.
static size_t user_chunk(addr_t p, size_t left) {
    size_t chunk = PAGE_SIZE - PGOFFSET(p);
    return chunk < left ? chunk : left;
}

// Whether the page holding addr is mapped with no access at all (PROT_NONE).
// mem_ptr hands out a read pointer for any mapped page (the translator goes
// through it too), so the system-call side checks here: Linux's
// copy_from_user faults on such a page, and the call fails with EFAULT.
// Writes need P_WRITE in mem_ptr.
static bool page_no_access(struct mem *mem, addr_t addr) {
    struct pt_entry *entry = mem_pt(mem, PAGE(addr));
    return entry != NULL && !(__atomic_load_n(&entry->flags, __ATOMIC_RELAXED) & P_RWX);
}

// A debugger's read of a page without access. An anonymous page's host page
// may have no access either (mprotect PROT_NONE, kernel/memory.c): it is
// opened for reading for the copy and closed again.
static int force_read_no_access(struct mem *mem, addr_t addr, void *dst, const void *src, size_t n) {
    if (guarded_memcpy(dst, src, n) == 0)
        return 0;
    if (!mem_host_page_private(mem, PAGE(addr)))
        return 1;
    void *host_page = (void *) ((uintptr_t) src & ~(uintptr_t) (real_page_size - 1));
    if (mprotect(host_page, real_page_size, PROT_READ) < 0)
        return 1;
    int failed = guarded_memcpy(dst, src, n);
    mprotect(host_page, real_page_size, PROT_NONE);
    return failed;
}

// force: a read for another process's debugger (/proc/PID/mem), which on
// Linux also reads pages without access (FOLL_FORCE). Their host backing
// may have no access either, so that copy is guarded.
static int __user_read_mem(struct mem *mem, addr_t addr, void *buf, size_t count, bool force) {
    char *cbuf = (char *) buf;
    if (!user_range_ok(addr, count))
        return 1;
    size_t done = 0;
    while (done < count) {
        addr_t p = addr + done;
        size_t chunk = user_chunk(p, count - done);
        const char *ptr = mem_ptr(mem, p, MEM_READ);
        if (ptr == NULL)
            return 1;
        // After mem_ptr, which may let go of the lock: another thread may
        // have taken the page's access, and its host page's, meanwhile.
        bool no_access = page_no_access(mem, p);
        if (no_access && !force)
            return 1;
        if (no_access ? force_read_no_access(mem, p, &cbuf[done], ptr, chunk) : user_memcpy(mem, p, &cbuf[done], ptr, chunk))
            return 1;
        done += chunk;
    }
    return 0;
}

static int __user_write_mem(struct mem *mem, addr_t addr, const void *buf, size_t count, bool ptrace) {
    const char *cbuf = (const char *) buf;
    if (!user_range_ok(addr, count))
        return 1;
    size_t done = 0;
    while (done < count) {
        addr_t p = addr + done;
        size_t chunk = user_chunk(p, count - done);
        char *ptr = mem_ptr(mem, p, ptrace ? MEM_WRITE_PTRACE : MEM_WRITE);
        if (ptr == NULL)
            return 1;
        if (user_memcpy(mem, p, ptr, &cbuf[done], chunk))
            return 1;
        done += chunk;
    }
    return 0;
}

int user_read_task(struct task *task, addr_t addr, void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_read_mem(mem, addr, buf, count, false);
    read_wrunlock(&mem->lock);
    return res;
}

int user_read_mm_mem(struct mem *mem, addr_t addr, void *buf, size_t count) {
    read_wrlock(&mem->lock);
    int res = __user_read_mem(mem, addr, buf, count, false);
    read_wrunlock(&mem->lock);
    return res;
}

int user_write_mm_mem(struct mem *mem, addr_t addr, const void *buf, size_t count) {
    read_wrlock(&mem->lock);
    int res = __user_write_mem(mem, addr, buf, count, false);
    read_wrunlock(&mem->lock);
    return res;
}

int user_read_task_ptrace(struct task *task, addr_t addr, void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_read_mem(mem, addr, buf, count, true);
    read_wrunlock(&mem->lock);
    return res;
}

size_t user_accessible(addr_t addr, size_t count, bool write) {
    struct mem *mem = __atomic_load_n(&current->mem, __ATOMIC_ACQUIRE);
    if (mem == NULL)
        return 0;
    read_wrlock(&mem->lock);
    size_t ok = 0;
    while (ok < count) {
        addr_t p = addr + ok;
        if (p < addr || PAGE(p) >= MEM_PAGES)
            break;
        size_t chunk = user_chunk(p, count - ok);
        if (mem_ptr(mem, p, write ? MEM_WRITE : MEM_READ) == NULL || (!write && page_no_access(mem, p)))
            break;
        ok += chunk;
    }
    read_wrunlock(&mem->lock);
    return ok;
}

int user_read(addr_t addr, void *buf, size_t count) {
    return user_read_task(current, addr, buf, count);
}

int user_write_task(struct task *task, addr_t addr, const void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_write_mem(mem, addr, buf, count, false);
    read_wrunlock(&mem->lock);
    return res;
}

int user_write_task_ptrace(struct task *task, addr_t addr, const void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_write_mem(mem, addr, buf, count, true);
    read_wrunlock(&mem->lock);
    return res;
}

int user_write(addr_t addr, const void *buf, size_t count) {
    return user_write_task(current, addr, buf, count);
}

int user_read_string(addr_t addr, char *buf, size_t max) {
    if (addr == 0)
        return 1;
    struct mem *mem = USER_MEM_OR_FAULT(current);
    read_wrlock(&mem->lock);
    // A page at a time: the bytes after the terminator on its page are read
    // too, never a page past it.
    size_t i = 0;
    while (i < max) {
        size_t chunk = user_chunk(addr + i, max - i);
        if (__user_read_mem(mem, addr + i, &buf[i], chunk, false)) {
            read_wrunlock(&mem->lock);
            return 1;
        }
        const char *end = memchr(&buf[i], '\0', chunk);
        if (end != NULL) {
            i = end - buf;
            break;
        }
        i += chunk;
    }
    read_wrunlock(&mem->lock);
    // No terminator within max bytes: the buffer is cut and terminated, and
    // the caller is told (callers that take whatever fits check for 2).
    if (i == max) {
        if (max != 0)
            buf[max - 1] = '\0';
        return 2;
    }
    return 0;
}

int user_read_path(addr_t addr, char *buf, size_t max) {
    switch (user_read_string(addr, buf, max)) {
        case 0: return 0;
        case 2: return _ENAMETOOLONG;
        default: return _EFAULT;
    }
}

int user_write_string(addr_t addr, const char *buf) {
    if (addr == 0)
        return 1;
    struct mem *mem = USER_MEM_OR_FAULT(current);
    read_wrlock(&mem->lock);
    size_t i = 0;
    do {
        if (__user_write_mem(mem, addr + i, &buf[i], sizeof(buf[i]), false)) {
            read_wrunlock(&mem->lock);
            return 1;
        }
        i++;
    } while (buf[i - 1] != '\0');
    read_wrunlock(&mem->lock);
    return 0;
}
