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
#define FUTEX_LOCK_PI_ 6
#define FUTEX_UNLOCK_PI_ 7
#define FUTEX_TRYLOCK_PI_ 8
#define FUTEX_WAIT_BITSET_ 9
#define FUTEX_WAKE_BITSET_ 10
#define FUTEX_WAIT_REQUEUE_PI_ 11
#define FUTEX_CMP_REQUEUE_PI_ 12
#define FUTEX_LOCK_PI2_ 13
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

// The word of a priority-inheritance or robust lock: its owner's thread id
// and two flags.
#define FUTEX_WAITERS_ 0x80000000
#define FUTEX_OWNER_DIED_ 0x40000000
#define FUTEX_TID_MASK_ 0x3fffffff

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
    bool pi; // waits for a priority-inheritance lock, which is handed to it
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

// Makes current's wake-up pipe, which every futex wait of the thread uses, or
// empties it of earlier wake-ups. futex_lock held.
static int futex_pipe_ready(void) {
    if (current->futex_pipe[0] == -1) {
        if (pipe(current->futex_pipe) < 0)
            return _ENOMEM;
        fcntl(current->futex_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(current->futex_pipe[1], F_SETFL, O_NONBLOCK);
    }
    char buf[16];
    while (read(current->futex_pipe[0], buf, sizeof(buf)) > 0)
        continue;
    return 0;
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
        if ((err = futex_pipe_ready()) < 0) {
            futex_put(futex);
            return err;
        }

        struct futex_wait wait;
        wait.cond = COND_INITIALIZER;
        wait.futex = futex;
        wait.bitset = bitset;
        wait.task = current;
        wait.pi = false;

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
            // Check value periodically (every ~100ms instead of every 10ms),
            // unless moved to another futex, whose word this is not.
            lock(&futex_lock);
            bool moved = wait.futex != futex;
            unlock(&futex_lock);
            if (!moved) {
                dword_t now;
                if (user_read(uaddr, &now, sizeof(now))) { err = _EFAULT; break; }
                if (now != val) { err = 0; break; }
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

// Ends one wait, with futex_lock held: the waiter is blocked on its pipe.
static void futex_wake_one(struct futex_wait *wait) {
    if (wait->task->futex_pipe[1] != -1) {
        char c = 1;
        write(wait->task->futex_pipe[1], &c, 1);
    }
    list_remove(&wait->queue);
}

// Wake up to `max` waiters on the given futex that wait for one of the bits.
// Caller must hold futex_lock.
static unsigned futex_wake_queue(struct futex *futex, dword_t max, dword_t bitset) {
    struct futex_wait *wait, *tmp;
    unsigned woken = 0;
    list_for_each_entry_safe(&futex->queue, wait, tmp, queue) {
        if (woken >= max)
            break;
        if (wait->pi || !(wait->bitset & bitset))
            continue;
        futex_wake_one(wait);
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
        if (wait->pi)
            continue;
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

// Replaces a guest word that is *expected with value. *stored tells whether it
// was, and *expected what it was. Returns _EFAULT for a word that cannot be
// written.
static int futex_cas(addr_t uaddr, dword_t *expected, dword_t value, bool *stored) {
    *stored = false;
    read_wrlock(&current->mem->lock);
    uint32_t *ptr = mem_ptr(current->mem, uaddr, MEM_WRITE);
    bool ok = ptr != NULL && futex_atomic_cas(ptr, expected, value, stored);
    read_wrunlock(&current->mem->lock);
    return ok ? 0 : _EFAULT;
}

// --- Priority-inheritance locks ---
//
// The word holds the owner's thread id. A lock given up goes to the thread
// that waited longest, whose id is written before it wakes: no other thread
// can take it in between. The host schedules all threads alike, so no
// priority is lent to the owner.

static struct futex_wait *futex_first_pi(struct futex *futex) {
    struct futex_wait *wait;
    list_for_each_entry(&futex->queue, wait, queue) {
        if (wait->pi)
            return wait;
    }
    return NULL;
}

// futex_lock held. Gives a lock whose word is *word up: to the first waiter,
// else to nobody. died: its owner ended with it, which the word goes on to
// tell. Returns 0, _EFAULT, or _EAGAIN when the word was another by now.
static int futex_pi_pass_on(struct futex *futex, addr_t uaddr, dword_t *word, bool died) {
    struct futex_wait *next = futex_first_pi(futex);
    dword_t value = died ? FUTEX_OWNER_DIED_ : 0;
    if (next != NULL)
        value |= (dword_t) next->task->pid | FUTEX_WAITERS_;
    else if (died)
        value |= *word & FUTEX_WAITERS_;
    bool stored;
    if (futex_cas(uaddr, word, value, &stored) < 0)
        return _EFAULT;
    if (!stored)
        return _EAGAIN;
    if (next != NULL)
        futex_wake_one(next);
    return 0;
}

// Whether a thread that could give the lock up has the id.
static bool futex_owner_lives(dword_t tid) {
    lock(&pids_lock);
    struct task *task = pid_get_task_zombie(tid);
    bool lives = task != NULL && !task->zombie && !task->exiting;
    unlock(&pids_lock);
    return lives;
}

// deadline is on clock, NULL for none.
static int futex_lock_pi(addr_t uaddr, bool is_private, bool try, clockid_t clock, const struct timespec *deadline) {
    dword_t self = current->pid;
    struct futex_key key;
    int err = futex_get_key(uaddr, is_private, &key);
    if (err < 0)
        return err;
    struct futex *futex = futex_get(key);
    if (futex == NULL)
        return _ENOMEM;
    struct futex_wait wait = {.cond = COND_INITIALIZER, .futex = futex, .task = current, .pi = true};
    list_init(&wait.queue);
    dword_t word;
    // Take it if it is free, else say that it is waited for. futex_lock is
    // held from here to the wait's place in the queue.
    for (;;) {
        bool stored;
        if (futex_load(uaddr, &word)) {
            err = _EFAULT;
            goto out;
        }
        dword_t owner = word & FUTEX_TID_MASK_;
        if (owner == self) {
            err = _EDEADLK;
            goto out;
        }
        if (owner == 0) {
            dword_t value = self | (word & FUTEX_OWNER_DIED_) | (futex_first_pi(futex) != NULL ? FUTEX_WAITERS_ : 0);
            err = futex_cas(uaddr, &word, value, &stored);
            if (err < 0 || stored)
                goto out;
            continue;
        }
        if (try && (word & FUTEX_WAITERS_)) {
            err = _EAGAIN;
            goto out;
        }
        if (!(word & FUTEX_WAITERS_)) {
            // pids_lock is not taken with futex_lock held.
            unlock(&futex_lock);
            bool lives = futex_owner_lives(owner);
            lock(&futex_lock);
            if (!lives) {
                dword_t now;
                if (futex_load(uaddr, &now))
                    err = _EFAULT;
                else if (now != word)
                    continue;
                else
                    err = _ESRCH;
                goto out;
            }
            if (try) {
                err = _EAGAIN;
                goto out;
            }
            err = futex_cas(uaddr, &word, word | FUTEX_WAITERS_, &stored);
            if (err < 0)
                goto out;
            if (!stored)
                continue;
        }
        break;
    }
    if ((err = futex_pipe_ready()) < 0)
        goto out;
    list_add_tail(&futex->queue, &wait.queue);
    unlock(&futex_lock);

    current->blocking = true;
    struct pollfd pfd = {.fd = current->futex_pipe[0], .events = POLLIN};
    for (;;) {
        int poll_ms = 100;
        if (deadline != NULL) {
            struct timespec now;
            clock_gettime(clock, &now);
            struct timespec left = timespec_subtract(*deadline, now);
            if (!timespec_positive(left)) {
                err = _ETIMEDOUT;
                break;
            }
            // Never early: a part of a millisecond counts as one.
            if (left.tv_sec == 0 && left.tv_nsec < 100 * 1000000L)
                poll_ms = (int) ((left.tv_nsec + 999999) / 1000000);
        }
        if (poll(&pfd, 1, poll_ms) > 0)
            break;
        if (current->group->doing_group_exit || task_signal_pending(current)) {
            err = _EINTR;
            break;
        }
        // An owner that ended without giving the lock up, or a word that was
        // set free without the kernel: it goes to the first waiter.
        if (futex_load(uaddr, &word)) {
            err = _EFAULT;
            break;
        }
        dword_t owner = word & FUTEX_TID_MASK_;
        if (owner != self && (owner == 0 || !futex_owner_lives(owner))) {
            lock(&futex_lock);
            if (futex_first_pi(futex) == &wait)
                futex_pi_pass_on(futex, uaddr, &word, owner != 0 || (word & FUTEX_OWNER_DIED_));
            bool mine = list_null(&wait.queue);
            unlock(&futex_lock);
            if (mine)
                break;
        }
    }
    current->blocking = false;
    lock(&futex_lock);
    // Handed over after all, as the wait ended for another reason: the lock
    // is this thread's.
    if (list_null(&wait.queue))
        err = 0;
    list_remove_safe(&wait.queue);
out:
    futex_put(futex);
    // As on Linux, a handler never ends this wait: it is begun again.
    if (err == _EINTR)
        current->syscall_restart_always = true;
    return err;
}

static int futex_unlock_pi(addr_t uaddr, bool is_private) {
    struct futex_key key;
    int err = futex_get_key(uaddr, is_private, &key);
    if (err < 0)
        return err;
    dword_t word;
    if (futex_load(uaddr, &word))
        return _EFAULT;
    struct futex *futex = futex_get(key);
    if (futex == NULL)
        return _ENOMEM;
    do {
        if ((word & FUTEX_TID_MASK_) != (dword_t) current->pid)
            err = _EPERM;
        else
            err = futex_pi_pass_on(futex, uaddr, &word, false);
    } while (err == _EAGAIN);
    futex_put(futex);
    return err;
}

dword_t sys_futex(addr_t uaddr, dword_t op, dword_t val, addr_t timeout_or_val2, addr_t uaddr2, dword_t val3) {
    bool is_private = (op & FUTEX_PRIVATE_FLAG_) != 0;
    int cmd = op & FUTEX_CMD_MASK_;
    struct timespec timeout = {0};
    if ((cmd == FUTEX_LOCK_PI_ || cmd == FUTEX_LOCK_PI2_) && timeout_or_val2) {
        struct timespec_ timeout_;
        if (user_get(timeout_or_val2, timeout_))
            return _EFAULT;
        if ((int64_t) timeout_.sec < 0 || (int64_t) timeout_.nsec < 0 ||
                (int64_t) timeout_.nsec >= 1000000000)
            return _EINVAL;
        timeout.tv_sec = timeout_.sec;
        timeout.tv_nsec = timeout_.nsec;
    }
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
        case FUTEX_LOCK_PI_: // always on the wall clock
            return futex_lock_pi(uaddr, is_private, false, CLOCK_REALTIME, timeout_or_val2 ? &timeout : NULL);
        case FUTEX_LOCK_PI2_:
            return futex_lock_pi(uaddr, is_private, false, (op & FUTEX_CLOCK_REALTIME_) ? CLOCK_REALTIME : CLOCK_MONOTONIC,
                    timeout_or_val2 ? &timeout : NULL);
        case FUTEX_TRYLOCK_PI_:
            return futex_lock_pi(uaddr, is_private, true, CLOCK_REALTIME, NULL);
        case FUTEX_UNLOCK_PI_:
            return futex_unlock_pi(uaddr, is_private);
        case FUTEX_WAIT_REQUEUE_PI_:
        case FUTEX_CMP_REQUEUE_PI_:
            return _ENOSYS;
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

#define ROBUST_LIST_LIMIT 2048

// Marks a lock the ending thread still holds as its owner having died, and
// wakes one waiter, who then finds the mark.
// A priority-inheritance lock goes to that waiter with the mark.
static bool robust_lock_release(addr_t uaddr, bool pending, bool pi) {
    if (uaddr % sizeof(dword_t) != 0)
        return false;
    dword_t word;
    if (user_get(uaddr, word))
        return false;
    // Ended between giving the lock up and waking the next waiter.
    if (pending && word == 0 && !pi) {
        futex_wake(uaddr, 1);
        return true;
    }
    if ((word & FUTEX_TID_MASK_) != (dword_t) current->pid)
        return true;
    if (pi) {
        struct futex_key key;
        if (futex_get_key(uaddr, false, &key) < 0)
            return false;
        struct futex *futex = futex_get(key);
        if (futex == NULL)
            return false;
        int err;
        do {
            err = futex_pi_pass_on(futex, uaddr, &word, true);
        } while (err == _EAGAIN && (word & FUTEX_TID_MASK_) == (dword_t) current->pid);
        futex_put(futex);
        return err != _EFAULT;
    }
    for (;;) {
        bool stored;
        if (futex_cas(uaddr, &word, (word & FUTEX_WAITERS_) | FUTEX_OWNER_DIED_, &stored) < 0)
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

static void futex_exit_locks(void);

// When a thread ends or its process runs a new program, while the old memory
// is there: the locks it holds, then the word that says it runs.
void futex_exit_robust_list(void) {
    futex_exit_locks();
    addr_t clear_tid = current->clear_tid;
    current->clear_tid = 0;
    pid_t_ zero = 0;
    if (clear_tid != 0 && user_put(clear_tid, zero) == 0)
        futex_wake(clear_tid, 1);
}

// Walks the thread's list of held robust locks.
static void futex_exit_locks(void) {
    addr_t head_addr = current->robust_list;
    if (head_addr == 0)
        return;
    current->robust_list = 0;
    struct robust_list_head_ head;
    if (user_get(head_addr, head))
        return;
    // The low bit marks a priority-inheritance lock.
    addr_t pending = head.list_op_pending & ~(addr_t) 1;
    bool pending_pi = head.list_op_pending & 1;
    addr_t entry = head.list & ~(addr_t) 1;
    bool entry_pi = head.list & 1;
    for (int limit = ROBUST_LIST_LIMIT; entry != head_addr && limit > 0; limit--) {
        addr_t next;
        bool have_next = !user_get(entry, next);
        if (entry != pending && !robust_lock_release(entry + head.offset, false, entry_pi))
            return;
        if (!have_next)
            return;
        entry = next & ~(addr_t) 1;
        entry_pi = next & 1;
    }
    if (pending != 0)
        robust_lock_release(pending + head.offset, true, pending_pi);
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
