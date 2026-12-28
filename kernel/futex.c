#include <setjmp.h>
#include "platform/native_fault.h"
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include "kernel/calls.h"

#define FUTEX_WAIT_ 0
#define FUTEX_WAKE_ 1
#define FUTEX_REQUEUE_ 3
#define FUTEX_CMP_REQUEUE_ 4
#define FUTEX_WAKE_OP_ 5
#define FUTEX_WAIT_BITSET_ 9
#define FUTEX_WAKE_BITSET_ 10
#define FUTEX_BITSET_MATCH_ANY_ 0xffffffff
#define FUTEX_PRIVATE_FLAG_ 128
#define FUTEX_CLOCK_REALTIME_ 256
#define FUTEX_CMD_MASK_ ~(FUTEX_PRIVATE_FLAG_ | FUTEX_CLOCK_REALTIME_)

// FUTEX_WAKE_OP val3 encoding (see Linux kernel futex.h)
#define FUTEX_OP_SET   0
#define FUTEX_OP_ADD   1
#define FUTEX_OP_OR    2
#define FUTEX_OP_ANDN  3
#define FUTEX_OP_XOR   4
#define FUTEX_OP_OPARG_SHIFT 8

#define FUTEX_OP_CMP_EQ 0
#define FUTEX_OP_CMP_NE 1
#define FUTEX_OP_CMP_LT 2
#define FUTEX_OP_CMP_LE 3
#define FUTEX_OP_CMP_GT 4
#define FUTEX_OP_CMP_GE 5

// What a futex word is known by. A word in memory only one process has is
// its address in that address space. A word in a shared mapping is the place
// in the shared object, so that processes that mapped it at different
// addresses, or mapped the same file separately, meet on it.
struct futex_key {
    const void *object;
    uint64_t offset;
};

struct futex {
    atomic_uint refcount;
    struct futex_key key;
    struct list queue;
    struct list chain; // locked by futex_hash_lock
};

struct futex_wait {
    cond_t cond;
    struct futex *futex; // will be changed by a requeue
    dword_t bitset;
    struct list queue;
    struct task *task;   // owning task (for per-thread futex_pipe wakeup)
};

#define FUTEX_HASH_BITS 12
#define FUTEX_HASH_SIZE (1 << FUTEX_HASH_BITS)
static lock_t futex_lock = LOCK_INITIALIZER;
static struct list futex_hash[FUTEX_HASH_SIZE];

static void __attribute__((constructor)) init_futex_hash() {
    for (int i = 0; i < FUTEX_HASH_SIZE; i++)
        list_init(&futex_hash[i]);
}

// Finds the key of the futex word at addr. With is_private the caller promised that
// no other process uses the word, and nothing is looked up.
static int futex_get_key(addr_t addr, bool is_private, struct futex_key *key) {
    if (addr % sizeof(dword_t) != 0)
        return _EINVAL;
    struct mem *mem = current->mem;
    *key = (struct futex_key) {.object = mem, .offset = addr};
    if (is_private)
        return 0;
    dword_t word;
    if (user_read(addr, &word, sizeof(word)))
        return _EFAULT;
    read_wrlock(&mem->lock);
    struct pt_entry *entry = mem_pt(mem, PAGE(addr));
    if (entry != NULL && (pt_entry_flags(entry) & P_SHARED)) {
        struct data *data = entry->data;
        if (data->fd != NULL) {
            // The backing starts at the host page below the mapping's offset.
            key->object = data->fd->inode != NULL ? (void *) data->fd->inode : (void *) data->fd;
            key->offset = data->file_offset / real_page_size * real_page_size + entry->offset + PGOFFSET(addr);
        } else if (data->shm_serial != 0) {
            // Odd, so not a pointer to one of the others.
            key->object = (void *) (uintptr_t) (data->shm_serial << 1 | 1);
            key->offset = entry->offset + PGOFFSET(addr);
        } else {
            key->object = data;
            key->offset = entry->offset + PGOFFSET(addr);
        }
    }
    read_wrunlock(&mem->lock);
    return 0;
}

static struct futex *futex_get_unlocked(struct futex_key key) {
    size_t hash = (((uintptr_t) key.object >> 4) ^ (key.offset >> 2)) % FUTEX_HASH_SIZE;
    struct list *bucket = &futex_hash[hash];
    struct futex *futex;
    list_for_each_entry(bucket, futex, chain) {
        if (futex->key.object == key.object && futex->key.offset == key.offset) {
            futex->refcount++;
            return futex;
        }
    }

    futex = malloc(sizeof(struct futex));
    if (futex == NULL)
        return NULL;
    futex->refcount = 1;
    futex->key = key;
    list_init(&futex->queue);
    list_add(bucket, &futex->chain);
    return futex;
}

// Returns the futex with the given key, and locks it
// Unlocked variant is available for times when you need to get two futexes at once
static struct futex *futex_get(struct futex_key key) {
    lock(&futex_lock);
    struct futex *futex = futex_get_unlocked(key);
    if (futex == NULL)
        unlock(&futex_lock);
    return futex;
}

static void futex_put_unlocked(struct futex *futex) {
    if (--futex->refcount == 0) {
        assert(list_empty(&futex->queue));
        list_remove(&futex->chain);
        free(futex);
    }
}

// Must be called on the result of futex_get when you're done with it
// Also has an unlocked version, for releasing the result of futex_get_unlocked
static void futex_put(struct futex *futex) {
    futex_put_unlocked(futex);
    unlock(&futex_lock);
}

// Through user_read: under the memory lock, and with the recovery point
// that turns a fault on a file mapping past its end into EFAULT.
static int futex_load(addr_t addr, dword_t *out) {
    return user_read(addr, out, sizeof(*out));
}

// The atomic operation of FUTEX_WAKE_OP on a host pointer to a guest word,
// with a recovery point: the word may lie in a file mapping past the file's
// end (kernel/user.c). Returns false if the access faulted.
static bool __attribute__((noinline)) futex_atomic_op(uint32_t *ptr, int op, uint32_t arg, uint32_t *old) {
    sigjmp_buf env;
    sigjmp_buf *volatile saved = ish_copy_recovery_get();
    if (sigsetjmp(env, 0) != 0) {
        ish_copy_recovery_set(saved);
        return false;
    }
    ish_copy_recovery_set(&env);
    switch (op) {
        case FUTEX_OP_SET: *old = __atomic_exchange_n(ptr, arg, __ATOMIC_SEQ_CST); break;
        case FUTEX_OP_ADD: *old = __atomic_fetch_add(ptr, arg, __ATOMIC_SEQ_CST); break;
        case FUTEX_OP_OR: *old = __atomic_fetch_or(ptr, arg, __ATOMIC_SEQ_CST); break;
        case FUTEX_OP_ANDN: *old = __atomic_fetch_and(ptr, ~arg, __ATOMIC_SEQ_CST); break;
        case FUTEX_OP_XOR: *old = __atomic_fetch_xor(ptr, arg, __ATOMIC_SEQ_CST); break;
    }
    ish_copy_recovery_set(saved);
    return true;
}

// The same for a compare and exchange. Returns false if the access faulted;
// *stored tells whether *expected was there, and *expected what was.
static bool __attribute__((noinline)) futex_atomic_cas(uint32_t *ptr, uint32_t *expected, uint32_t value, bool *stored) {
    sigjmp_buf env;
    sigjmp_buf *volatile saved = ish_copy_recovery_get();
    if (sigsetjmp(env, 0) != 0) {
        ish_copy_recovery_set(saved);
        return false;
    }
    ish_copy_recovery_set(&env);
    *stored = __atomic_compare_exchange_n(ptr, expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    ish_copy_recovery_set(saved);
    return true;
}

static int futex_wait(addr_t uaddr, bool is_private, dword_t val, dword_t bitset, struct timespec *timeout) {
    if (bitset == 0)
        return _EINVAL;
    struct futex_key key;
    int err = futex_get_key(uaddr, is_private, &key);
    if (err < 0)
        return err;
    struct futex *futex = futex_get(key);
    if (futex == NULL)
        return _ENOMEM;
    dword_t tmp;
    if (futex_load(uaddr, &tmp))
        err = _EFAULT;
    else if (tmp != val)
        err = _EAGAIN;
    else {
        // Lazily create per-thread futex pipe (reused across all futex_wait calls)
        if (current->futex_pipe[0] == -1) {
            if (pipe(current->futex_pipe) < 0) {
                futex_put(futex);
                return _ENOMEM;
            }
            fcntl(current->futex_pipe[0], F_SETFL, O_NONBLOCK);
            fcntl(current->futex_pipe[1], F_SETFL, O_NONBLOCK);
        }
        // Drain any stale bytes from previous wakeups
        { char buf[16]; while (read(current->futex_pipe[0], buf, sizeof(buf)) > 0) {} }

        struct futex_wait wait;
        wait.cond = COND_INITIALIZER;
        wait.futex = futex;
        wait.bitset = bitset;
        wait.task = current;

        // Stay in queue so futex_wakelike can find us and write to our pipe
        list_add_tail(&futex->queue, &wait.queue);
        unlock(&futex_lock);

        // Calculate deadline for timed waits
        int64_t deadline_ns = 0; // 0 = infinite
        // So long that the deadline would overflow: no end.
        if (timeout && !timespec_is_forever(*timeout)) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            deadline_ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec
                        + (int64_t)timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
        }

        current->blocking = true;
        struct pollfd pfd = { .fd = current->futex_pipe[0], .events = POLLIN };
        for (;;) {
            // Compute poll timeout
            int poll_ms;
            if (deadline_ns) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
                int64_t remain_ns = deadline_ns - now_ns;
                if (remain_ns <= 0) { err = _ETIMEDOUT; break; }
                // [T-ish-futex-subms-timeout] This used to be
                // `remain_ms = remain / 1e6; if (remain_ms <= 0) ETIMEDOUT`:
                // integer truncation made every sub-millisecond timeout — and
                // the final <1 ms of every longer one — return ETIMEDOUT
                // WITHOUT waiting. Go's runtime sleeps on futexes for
                // "nanoseconds until the next timer", which is usually
                // sub-ms, so each wait came straight back, the scheduler
                // re-checked nanotime() and netpoll(0) and slept again: an
                // idle tsproxy burned ~35% of a core at ~98k syscalls/s
                // (futex / clock_gettime / epoll_pwait, [CPUTop] 2026-09-19).
                // Sub-ms remainders now sleep for exactly that long on the
                // host (a wake in the meantime is picked up by the 0 ms poll
                // below, so latency is bounded by the remainder itself);
                // ms-scale remainders poll for the whole milliseconds and
                // leave the fraction to the sub-ms branch on the next turn,
                // so a 1.5 ms wait is 1 ms of poll + 0.5 ms of sleep. A futex
                // may wake late by scheduling slack, never early.
                if (remain_ns < 1000000LL) {
                    struct timespec ts = { .tv_sec = 0, .tv_nsec = (long) remain_ns };
                    nanosleep(&ts, NULL);   // EINTR (signal) just falls through to the checks
                    poll_ms = 0;
                } else {
                    int64_t remain_ms = remain_ns / 1000000LL;   // >= 1 here
                    poll_ms = remain_ms > 100 ? 100 : (int)remain_ms;
                }
            } else {
                poll_ms = 100; // 100ms safety-net timeout for signal/stall checks
            }

            int ret = poll(&pfd, 1, poll_ms);
            if (ret > 0) {
                // Woken by pipe write — drain it
                char buf[16];
                while (read(current->futex_pipe[0], buf, sizeof(buf)) > 0) {}
                err = 0;
                break;
            }
            // ret == 0 (timeout) or ret < 0 (EINTR from signal) — check conditions

            if (current->group->doing_group_exit) {
                err = _EINTR; break;
            }
            if (current->sighand) {
                lock(&current->sighand->lock);
                bool sig_pending = task_signal_pending(current);
                unlock(&current->sighand->lock);
                if (sig_pending) { err = _EINTR; break; }
            }
            // Check value periodically (every ~100ms instead of every 10ms)
            dword_t now;
            if (user_read(uaddr, &now, sizeof(now))) { err = _EFAULT; break; }
            if (now != val) {
                // Unless it was moved to another futex, whose word this is not.
                lock(&futex_lock);
                bool moved = wait.futex != futex;
                unlock(&futex_lock);
                if (!moved) { err = 0; break; }
            }
        }
        current->blocking = false;

        // Remove from queue (pipe stays open for reuse)
        lock(&futex_lock);
        // Woken after all, as the wait ended for another reason: the waker
        // counted this thread, so the wake may not be lost.
        if (list_null(&wait.queue))
            err = 0;
        list_remove_safe(&wait.queue);
        futex_put_unlocked(wait.futex);
        unlock(&futex_lock);
        goto futex_wait_done;
    }
    futex_put(futex);
futex_wait_done:
    STRACE("%d end futex(FUTEX_WAIT)", current->pid);
    return err;
}

// Wake up to `max` waiters on the given futex that wait for one of the bits.
// Caller must hold futex_lock.
static unsigned futex_wake_queue(struct futex *futex, dword_t max, dword_t bitset) {
    struct futex_wait *wait, *tmp;
    unsigned woken = 0;
    list_for_each_entry_safe(&futex->queue, wait, tmp, queue) {
        if (woken >= max)
            break;
        if (!(wait->bitset & bitset))
            continue;
        // Wake via per-thread pipe write — waiter is blocked on poll(futex_pipe[0])
        if (wait->task->futex_pipe[1] != -1) {
            char c = 1;
            write(wait->task->futex_pipe[1], &c, 1);
        }
        list_remove(&wait->queue);
        woken++;
    }
    return woken;
}

static int futex_do_wake(addr_t uaddr, bool is_private, dword_t wake_max, dword_t bitset) {
    if (bitset == 0)
        return _EINVAL;
    struct futex_key key;
    int err = futex_get_key(uaddr, is_private, &key);
    if (err < 0)
        return err;
    struct futex *futex = futex_get(key);
    if (futex == NULL)
        return _ENOMEM;
    // As Linux: a count below one wakes one waiter.
    if ((int_t) wake_max < 1)
        wake_max = 1;
    unsigned woken = futex_wake_queue(futex, wake_max, bitset);
    futex_put(futex);
    return woken;
}

int futex_wake(addr_t uaddr, dword_t wake_max) {
    return futex_do_wake(uaddr, false, wake_max, FUTEX_BITSET_MATCH_ANY_);
}

// FUTEX_REQUEUE, and FUTEX_CMP_REQUEUE when expected is not NULL: that one
// first checks *uaddr == *expected and gives _EAGAIN on a mismatch.
// Returns the number woken, and for FUTEX_CMP_REQUEUE also those moved.
static int futex_requeue(addr_t uaddr, bool is_private, dword_t wake_max, dword_t requeue_max,
                         addr_t requeue_addr, const dword_t *expected) {
    if ((int_t) wake_max < 0 || (int_t) requeue_max < 0)
        return _EINVAL;
    struct futex_key key, key2;
    int err = futex_get_key(uaddr, is_private, &key);
    if (err == 0)
        err = futex_get_key(requeue_addr, is_private, &key2);
    if (err < 0)
        return err;
    struct futex *futex = futex_get(key);
    if (futex == NULL)
        return _ENOMEM;

    if (expected != NULL) {
        dword_t cur;
        if (futex_load(uaddr, &cur)) {
            futex_put(futex);
            return _EFAULT;
        }
        if (cur != *expected) {
            futex_put(futex);
            return _EAGAIN;
        }
    }

    struct futex *futex2 = futex_get_unlocked(key2);
    if (futex2 == NULL) {
        futex_put(futex);
        return _ENOMEM;
    }
    unsigned woken = futex_wake_queue(futex, wake_max, FUTEX_BITSET_MATCH_ANY_);
    unsigned requeued = 0;
    struct futex_wait *wait, *tmp;
    list_for_each_entry_safe(&futex->queue, wait, tmp, queue) {
        if (requeued >= requeue_max)
            break;
        requeued++;
        if (futex2 == futex)
            continue;
        list_remove(&wait->queue);
        list_add_tail(&futex2->queue, &wait->queue);
        assert(futex->refcount > 1); // this function keeps a reference
        futex->refcount--;
        futex2->refcount++;
        wait->futex = futex2;
    }
    futex_put_unlocked(futex2);
    futex_put(futex);
    return expected != NULL ? woken + requeued : woken;
}

// FUTEX_WAKE_OP: atomic RMW on *uaddr2, then wake up to val waiters on uaddr,
// and — if the old value of *uaddr2 satisfies the comparison — wake up to val2
// waiters on uaddr2. val3 encodes the op, oparg, cmp, and cmparg (see Linux).
static int futex_wake_op(addr_t uaddr, bool is_private, dword_t wake_max1, addr_t uaddr2,
                         dword_t wake_max2, dword_t val3) {
    int op_code = (val3 >> 28) & 0xf;
    int cmp_code = (val3 >> 24) & 0xf;
    // oparg/cmparg are 12-bit sign-extended.
    int32_t oparg  = (int32_t)((val3 << 8)) >> 20;  // bits [23:12] sign-extended
    int32_t cmparg = (int32_t)((val3 << 20)) >> 20; // bits [11:0] sign-extended

    bool shift = (op_code & FUTEX_OP_OPARG_SHIFT) != 0;
    op_code &= ~FUTEX_OP_OPARG_SHIFT;
    if (shift) {
        if (oparg < 0 || oparg > 31)
            return _EINVAL;
        oparg = 1 << oparg;
    }

    struct futex_key key1, key2;
    int err = futex_get_key(uaddr, is_private, &key1);
    if (err == 0)
        err = futex_get_key(uaddr2, is_private, &key2);
    if (err < 0)
        return err;

    // Atomic RMW on *uaddr2.
    // We must hold mem->lock across mem_ptr+atomic op so the mapping can't vanish.
    read_wrlock(&current->mem->lock);
    uint32_t *ptr = mem_ptr(current->mem, uaddr2, MEM_WRITE);
    if (ptr == NULL) {
        read_wrunlock(&current->mem->lock);
        return _EFAULT;
    }
    uint32_t oldval = 0;
    if (op_code != FUTEX_OP_SET && op_code != FUTEX_OP_ADD && op_code != FUTEX_OP_OR &&
            op_code != FUTEX_OP_ANDN && op_code != FUTEX_OP_XOR) {
        read_wrunlock(&current->mem->lock);
        return _ENOSYS;
    }
    bool ok = futex_atomic_op(ptr, op_code, (uint32_t) oparg, &oldval);
    read_wrunlock(&current->mem->lock);
    if (!ok)
        return _EFAULT;

    int32_t sold = (int32_t)oldval;
    bool cmp_true;
    switch (cmp_code) {
        case FUTEX_OP_CMP_EQ: cmp_true = (sold == cmparg); break;
        case FUTEX_OP_CMP_NE: cmp_true = (sold != cmparg); break;
        case FUTEX_OP_CMP_LT: cmp_true = (sold <  cmparg); break;
        case FUTEX_OP_CMP_LE: cmp_true = (sold <= cmparg); break;
        case FUTEX_OP_CMP_GT: cmp_true = (sold >  cmparg); break;
        case FUTEX_OP_CMP_GE: cmp_true = (sold >= cmparg); break;
        default: return _ENOSYS;
    }

    // Wake waiters on both queues. Acquire both futexes under futex_lock.
    lock(&futex_lock);
    struct futex *f1 = futex_get_unlocked(key1);
    if (f1 == NULL) { unlock(&futex_lock); return _ENOMEM; }
    unsigned total = futex_wake_queue(f1, wake_max1, FUTEX_BITSET_MATCH_ANY_);
    if (cmp_true) {
        struct futex *f2 = futex_get_unlocked(key2);
        if (f2 != NULL) {
            total += futex_wake_queue(f2, wake_max2, FUTEX_BITSET_MATCH_ANY_);
            futex_put_unlocked(f2);
        }
    }
    futex_put_unlocked(f1);
    unlock(&futex_lock);
    return total;
}

dword_t sys_futex(addr_t uaddr, dword_t op, dword_t val, addr_t timeout_or_val2, addr_t uaddr2, dword_t val3) {
    bool is_private = (op & FUTEX_PRIVATE_FLAG_) != 0;
    int cmd = op & FUTEX_CMD_MASK_;
    struct timespec timeout = {0};
    if ((cmd == FUTEX_WAIT_ || cmd == FUTEX_WAIT_BITSET_) && timeout_or_val2) {
        struct timespec_ timeout_;
        if (user_get(timeout_or_val2, timeout_))
            return _EFAULT;
        // As Linux's timespec64_valid, before the futex word is looked at.
        if ((int64_t) timeout_.sec < 0 || (int64_t) timeout_.nsec < 0 ||
                (int64_t) timeout_.nsec >= 1000000000)
            return _EINVAL;
        if (cmd == FUTEX_WAIT_BITSET_) {
            // FUTEX_WAIT_BITSET takes an absolute deadline; convert it to
            // relative for our futex_wait implementation. As on Linux the
            // deadline is on CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME is
            // set; reading a monotonic deadline against the wall clock made
            // it look long past, so timed waits returned at once and callers
            // waiting until a deadline spun. The guest's CLOCK_MONOTONIC is
            // the host's (clockid_to_real in time.c).
            struct timespec now;
            clock_gettime((op & FUTEX_CLOCK_REALTIME_) ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
            timeout.tv_sec = timeout_.sec - now.tv_sec;
            timeout.tv_nsec = timeout_.nsec - now.tv_nsec;
            if (timeout.tv_nsec < 0) {
                timeout.tv_sec--;
                timeout.tv_nsec += 1000000000;
            }
            if (timeout.tv_sec < 0) {
                timeout.tv_sec = 0;
                timeout.tv_nsec = 0;
            }
        } else {
            timeout.tv_sec = timeout_.sec;
            timeout.tv_nsec = timeout_.nsec;
        }
    }
    switch (cmd) {
        case FUTEX_WAIT_:
            STRACE("futex(FUTEX_WAIT, %#x, %d, 0x%x {%ds %dns}) = ...\n", uaddr, val, timeout_or_val2, timeout.tv_sec, timeout.tv_nsec);
            return futex_wait(uaddr, is_private, val, FUTEX_BITSET_MATCH_ANY_, timeout_or_val2 ? &timeout : NULL);
        case FUTEX_WAIT_BITSET_:
            STRACE("futex(FUTEX_WAIT_BITSET, %#x, %d, mask=%#x) = ...\n", uaddr, val, val3);
            return futex_wait(uaddr, is_private, val, val3, timeout_or_val2 ? &timeout : NULL);
        case FUTEX_WAKE_:
            STRACE("futex(FUTEX_WAKE, %#x, %d)", uaddr, val);
            return futex_do_wake(uaddr, is_private, val, FUTEX_BITSET_MATCH_ANY_);
        case FUTEX_WAKE_BITSET_:
            STRACE("futex(FUTEX_WAKE_BITSET, %#x, %d, mask=%#x)", uaddr, val, val3);
            return futex_do_wake(uaddr, is_private, val, val3);
        case FUTEX_REQUEUE_:
            STRACE("futex(FUTEX_REQUEUE, %#x, %d, %#x)", uaddr, val, uaddr2);
            return futex_requeue(uaddr, is_private, val, timeout_or_val2, uaddr2, NULL);
        case FUTEX_CMP_REQUEUE_:
            STRACE("futex(FUTEX_CMP_REQUEUE, %#x, %d, %#x, expected=%d)", uaddr, val, uaddr2, val3);
            return futex_requeue(uaddr, is_private, val, timeout_or_val2, uaddr2, &val3);
        case FUTEX_WAKE_OP_:
            STRACE("futex(FUTEX_WAKE_OP, %#x, %d, %#x, %d, %#x)", uaddr, val, uaddr2, timeout_or_val2, val3);
            return futex_wake_op(uaddr, is_private, val, uaddr2, timeout_or_val2, val3);
    }
    STRACE("futex(%#x, %d, %d, timeout=%#x, %#x, %d) ", uaddr, op, val, timeout_or_val2, uaddr2, val3);
    // Loud diagnostic — these should be rare now that CMP_REQUEUE and WAKE_OP are implemented.
    // Returning _EINVAL instead of _ENOSYS lets most userspace libraries fall back to
    // FUTEX_WAKE/WAIT rather than treating it as "kernel too old" and aborting.
    printk("SYS_FUTEX: unsupported op=%d (cmd=%d) uaddr=%#x val=%d uaddr2=%#x val3=%#x pid=%d comm=%s\n",
           op, cmd, uaddr, val, uaddr2, val3, current->pid, current->comm);
    return _EINVAL;
}

struct robust_list_head_ {
    addr_t list;
    int64_t offset;
    addr_t list_op_pending;
};

#define FUTEX_WAITERS_ 0x80000000
#define FUTEX_OWNER_DIED_ 0x40000000
#define FUTEX_TID_MASK_ 0x3fffffff
#define ROBUST_LIST_LIMIT 2048

// Marks a lock the ending thread still holds as its owner having died, and
// wakes one waiter, who then finds the mark.
static bool robust_lock_release(addr_t uaddr, bool pending) {
    if (uaddr % sizeof(dword_t) != 0)
        return false;
    dword_t word;
    if (user_get(uaddr, word))
        return false;
    // Ended between giving the lock up and waking the next waiter.
    if (pending && word == 0) {
        futex_wake(uaddr, 1);
        return true;
    }
    if ((word & FUTEX_TID_MASK_) != (dword_t) current->pid)
        return true;
    for (;;) {
        bool stored = false;
        read_wrlock(&current->mem->lock);
        uint32_t *ptr = mem_ptr(current->mem, uaddr, MEM_WRITE);
        bool ok = ptr != NULL &&
            futex_atomic_cas(ptr, &word, (word & FUTEX_WAITERS_) | FUTEX_OWNER_DIED_, &stored);
        read_wrunlock(&current->mem->lock);
        if (!ok)
            return false;
        if (stored)
            break;
        if ((word & FUTEX_TID_MASK_) != (dword_t) current->pid)
            return true;
    }
    if (word & FUTEX_WAITERS_)
        futex_wake(uaddr, 1);
    return true;
}

// Walks the thread's list of held robust locks when it ends.
void futex_exit_robust_list(void) {
    addr_t head_addr = current->robust_list;
    if (head_addr == 0)
        return;
    current->robust_list = 0;
    struct robust_list_head_ head;
    if (user_get(head_addr, head))
        return;
    // The low bit marks a priority-inheritance lock.
    addr_t pending = head.list_op_pending & ~(addr_t) 1;
    addr_t entry = head.list & ~(addr_t) 1;
    for (int limit = ROBUST_LIST_LIMIT; entry != head_addr && limit > 0; limit--) {
        addr_t next;
        bool have_next = !user_get(entry, next);
        if (entry != pending && !robust_lock_release(entry + head.offset, false))
            return;
        if (!have_next)
            return;
        entry = next & ~(addr_t) 1;
    }
    if (pending != 0)
        robust_lock_release(pending + head.offset, true);
}

int_t sys_set_robust_list(addr_t robust_list, dword_t len) {
    STRACE("set_robust_list(%#x, %d)", robust_list, len);
    if (len != sizeof(struct robust_list_head_))
        return _EINVAL;
    current->robust_list = robust_list;
    return 0;
}

int_t sys_get_robust_list(pid_t_ pid, addr_t robust_list_ptr, addr_t len_ptr) {
    STRACE("get_robust_list(%d, %#x, %#x)", pid, robust_list_ptr, len_ptr);

    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid);
    addr_t robust_list = 0;
    int err = 0;
    if (task == NULL)
        err = _ESRCH;
    else if (task != current && !superuser() && current->euid != task->uid)
        err = _EPERM;
    else
        robust_list = task->robust_list;
    unlock(&pids_lock);
    if (err < 0)
        return err;

    qword_t len = sizeof(struct robust_list_head_);
    if (user_put(len_ptr, len) || user_put(robust_list_ptr, robust_list))
        return _EFAULT;
    return 0;
}
