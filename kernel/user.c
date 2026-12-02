#include <setjmp.h>
#include <signal.h>
#include <string.h>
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
    sigjmp_buf *volatile saved = ish_user_copy_recovery;
    if (sigsetjmp(env, 0) != 0) {
        ish_user_copy_recovery = saved;
        atomic_fetch_sub_explicit(&ish_user_copy_armed, 1, memory_order_relaxed);
        return 1;
    }
    ISH_COPY_ARM(&env, saved);
    memcpy(dst, src, n);
    ISH_COPY_DISARM(saved);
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
static int __user_read_mem(struct mem *mem, addr_t addr, void *buf, size_t count) {
    char *cbuf = (char *) buf;
    addr_t p = addr;
    while (p < addr + count) {
        addr_t chunk_end = (PAGE(p) + 1) << PAGE_BITS;
        if (chunk_end > addr + count)
            chunk_end = addr + count;
        const char *ptr = mem_ptr(mem, p, MEM_READ);
        if (ptr == NULL)
            return 1;
        if (user_memcpy(mem, p, &cbuf[p - addr], ptr, chunk_end - p))
            return 1;
        p = chunk_end;
    }
    return 0;
}

static int __user_write_mem(struct mem *mem, addr_t addr, const void *buf, size_t count, bool ptrace) {
    const char *cbuf = (const char *) buf;
    addr_t p = addr;
    while (p < addr + count) {
        addr_t chunk_end = (PAGE(p) + 1) << PAGE_BITS;
        if (chunk_end > addr + count)
            chunk_end = addr + count;
        char *ptr = mem_ptr(mem, p, ptrace ? MEM_WRITE_PTRACE : MEM_WRITE);
        if (ptr == NULL)
            return 1;
        if (user_memcpy(mem, p, ptr, &cbuf[p - addr], chunk_end - p))
            return 1;
        p = chunk_end;
    }
    return 0;
}

int user_read_task(struct task *task, addr_t addr, void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_read_mem(mem, addr, buf, count);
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
        if (p < addr)
            break;
        size_t chunk = (((addr_t) PAGE(p) + 1) << PAGE_BITS) - p;
        if (chunk > count - ok)
            chunk = count - ok;
        if (mem_ptr(mem, p, write ? MEM_WRITE : MEM_READ) == NULL)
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
    size_t i = 0;
    while (i < max) {
        if (__user_read_mem(mem, addr + i, &buf[i], sizeof(buf[i]))) {
            read_wrunlock(&mem->lock);
            return 1;
        }
        if (buf[i] == '\0')
            break;
        i++;
    }
    read_wrunlock(&mem->lock);
    return 0;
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
