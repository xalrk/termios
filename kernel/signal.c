#include "debug.h"
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include "kernel/calls.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "kernel/native_offload.h"
#include "kernel/vdso.h"
#include "emu/interrupt.h"
#include "fs/poll.h"

#if is_gcc(9)
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#endif


int xsave_extra = 0;
int fxsave_extra = 0;
static void sigmask_set(sigset_t_ set);
static void altstack_to_user(struct task *task, struct stack_t_ *user_stack);
static int altstack_set(const struct stack_t_ *ss);
static bool signal_wait_detached(void);

struct signalfd_siginfo_ {
    uint32_t signo;
    int32_t err;
    int32_t code;
    uint32_t pid;
    uint32_t uid;
    uint32_t fd;
    uint32_t tid;
    uint32_t band;
    uint32_t overrun;
    uint32_t trapno;
    int32_t status;
    int32_t int_;
    uint64_t ptr;
    uint64_t utime;
    uint64_t stime;
    uint64_t addr;
    uint16_t addr_lsb;
    uint8_t pad[46];
};

_Static_assert(sizeof(struct signalfd_siginfo_) == 128, "signalfd_siginfo size");

static ssize_t signalfd_read(struct fd *fd, void *buf, size_t bufsize);
static int signalfd_close(struct fd *fd);
static int signalfd_getflags(struct fd *fd);
static int signalfd_setflags(struct fd *fd, dword_t flags);
// A signalfd is readable when the reading thread has one of its signals
// pending, its own or its process's, as on Linux. Called under the poll
// lock, so the pending sets are read without the sighand lock; a signal
// arriving after the read wakes the poll through signalfd_wake.
static int signalfd_poll(struct fd *fd) {
    sigset_t_ mask = (sigset_t_)(uintptr_t)fd->data;
    if (current == NULL)
        return 0;
    return (task_pending_signals(current) & mask) ? POLL_READ : 0;
}

// Open signalfds, so that a new pending signal can wake the polls watching
// them. Lock order: callers may hold pids_lock (as the exit path does when it
// wakes pidfd pollers); signalfds_lock comes before the poll locks.
static lock_t signalfds_lock = LOCK_INITIALIZER;
static struct fd **signalfds;
static size_t signalfds_count, signalfds_capacity;

static int signalfd_register(struct fd *fd) {
    lock(&signalfds_lock);
    if (signalfds_count == signalfds_capacity) {
        size_t capacity = signalfds_capacity ? signalfds_capacity * 2 : 16;
        struct fd **grown = realloc(signalfds, capacity * sizeof(*grown));
        if (grown == NULL) {
            unlock(&signalfds_lock);
            return _ENOMEM;
        }
        signalfds = grown;
        signalfds_capacity = capacity;
    }
    signalfds[signalfds_count++] = fd;
    unlock(&signalfds_lock);
    return 0;
}

static void signalfd_unregister(struct fd *fd) {
    lock(&signalfds_lock);
    for (size_t i = 0; i < signalfds_count; i++) {
        if (signalfds[i] == fd) {
            signalfds[i] = signalfds[--signalfds_count];
            break;
        }
    }
    unlock(&signalfds_lock);
}

// Called with no sighand lock held, after sig was made pending.
static void signalfd_wake(int sig) {
    if (__atomic_load_n(&signalfds_count, __ATOMIC_RELAXED) == 0)
        return;
    lock(&signalfds_lock);
    for (size_t i = 0; i < signalfds_count; i++) {
        if (sigset_has((sigset_t_)(uintptr_t)signalfds[i]->data, sig))
            poll_wakeup(signalfds[i], POLL_READ);
    }
    unlock(&signalfds_lock);
}
static const struct fd_ops signalfd_ops = {
    .poll_plain = true,
    .read = signalfd_read,
    .poll = signalfd_poll,
    .access = O_RDWR_,
    .stays = true,
    .close = signalfd_close,
    .getflags = signalfd_getflags,
    .setflags = signalfd_setflags,
};
static bool is_on_altstack(addr_t sp, struct task *task);

static int signal_is_blockable(int sig) {
    return sig != SIGKILL_ && sig != SIGSTOP_;
}

#define UNBLOCKABLE_MASK (sig_mask(SIGKILL_) | sig_mask(SIGSTOP_))

#define SIGNAL_IGNORE 0
#define SIGNAL_KILL 1
#define SIGNAL_CALL_HANDLER 2
#define SIGNAL_STOP 3

static int signal_default_action(int sig) {
    switch (sig) {
        case SIGURG_: case SIGCONT_: case SIGCHLD_: case SIGWINCH_:
            return SIGNAL_IGNORE;

        case SIGSTOP_: case SIGTSTP_: case SIGTTIN_: case SIGTTOU_:
            return SIGNAL_STOP;

        default:
            return SIGNAL_KILL;
    }
}

// Signals whose positive si_code values have a meaning of their own.
static bool signal_has_codes(int sig) {
    return sig == SIGILL_ || sig == SIGFPE_ || sig == SIGSEGV_ || sig == SIGBUS_ || sig == SIGTRAP_ ||
        sig == SIGCHLD_ || sig == SIGSYS_;
}

static int signal_action(struct sighand *sighand, int sig) {
    if (signal_is_blockable(sig)) {
        struct sigaction_ *action = &sighand->action[sig];
        if (action->handler == SIG_IGN_)
            return SIGNAL_IGNORE;
        if (action->handler != SIG_DFL_)
            return SIGNAL_CALL_HANDLER;
    }
    return signal_default_action(sig);
}

// Real-time signals (>= SIGRTMIN) queue: each delivery is a distinct instance
// and must not be coalesced. Standard signals coalesce (one pending bit).
// JSC's thread resume path uses RT signals (RTMIN/RT_1/RT_2); dropping a
// duplicate as "already pending" loses a resume and wedges the GC handshake.
#define SIGRTMIN_ 32

// task->sighand is cleared by the task's own do_exit (and by the stuck-thread
// cleanup) under pids_lock. Senders that hold pids_lock (kill, /proc) are
// safe; a timer thread is not one of them, and an interval ITIMER_REAL firing
// while its process exited read the pointer, locked it, and then found it
// NULL or freed. This lock makes "read the slot and take a reference" atomic
// against "clear the slot". It is a leaf: nothing else is locked while it is
// held.
static lock_t sighand_slot_lock = LOCK_INITIALIZER;

struct sighand *task_sighand_retain(struct task *task) {
    lock(&sighand_slot_lock);
    struct sighand *sighand = task->sighand;
    if (sighand != NULL)
        sighand->refcount++;
    unlock(&sighand_slot_lock);
    return sighand;
}

struct sighand *task_sighand_lock(struct task *task) {
    for (;;) {
        struct sighand *sighand = task_sighand_retain(task);
        if (sighand == NULL)
            return NULL;
        lock(&sighand->lock);
        if (task->sighand == sighand)
            return sighand;
        // Replaced meanwhile (sighand_unshare), or emptied: look again.
        unlock(&sighand->lock);
        sighand_release(sighand);
    }
}

int sighand_unshare(void) {
    struct sighand *old = current->sighand;
    // The count also takes in senders holding it for a moment.
    if (old->refcount == 1)
        return 0;
    lock(&pids_lock);
    // Every thread of a process uses its sighand, whose lock guards the
    // process's shared signal queue and its list of threads: a copy for
    // one thread while another is still there would leave them under two
    // locks. The caller has ended the others (exec_end_other_threads).
    struct task *task;
    list_for_each_entry(&current->group->threads, task, group_links) {
        if (task != current) {
            unlock(&pids_lock);
            return _EAGAIN;
        }
    }
    // A copy is needed only when another process shares it (CLONE_SIGHAND
    // without CLONE_THREAD); the other references are senders'.
    bool shared = false;
    for (dword_t id = 1; id <= MAX_PID && !shared; id++) {
        task = pid_get_task_zombie(id);
        shared = task != NULL && task->group != current->group && task->sighand == old;
    }
    if (!shared) {
        unlock(&pids_lock);
        return 0;
    }
    lock(&old->lock);
    struct sighand *new = sighand_copy(old);
    if (new == NULL) {
        unlock(&old->lock);
        unlock(&pids_lock);
        return _ENOMEM;
    }
    // Under the old one's lock: a sender that holds it and then finds the
    // slot changed looks again (task_sighand_lock).
    lock(&sighand_slot_lock);
    current->sighand = new;
    unlock(&sighand_slot_lock);
    unlock(&old->lock);
    unlock(&pids_lock);
    sighand_release(old);
    return 0;
}

// After a wait on the thread's own sighand lock: whether a group exit or an
// execve took the thread out of its process meanwhile (detach_stuck_thread
// empties its sighand slot). It then returns at once, touching nothing of
// the process, which may be gone; the sighand it waited on stays allocated
// until its host thread ends.
static bool signal_wait_detached(void) {
    return current->sighand == NULL;
}

struct sighand *task_sighand_detach(struct task *task) {
    lock(&sighand_slot_lock);
    struct sighand *sighand = task->sighand;
    task->sighand = NULL;
    unlock(&sighand_slot_lock);
    return sighand;
}

// The pending sets are written with atomic operations: signalfd_poll and
// task_signal_pending read them without the sighand lock.
static void pending_add(sigset_t_ *pending, int sig) {
    __atomic_fetch_or(pending, sig_mask(sig), __ATOMIC_RELAXED);
}

static void pending_del(sigset_t_ *pending, int sig) {
    __atomic_fetch_and(pending, ~sig_mask(sig), __ATOMIC_RELAXED);
}

// Called with the sighand lock held, after an entry for sig was taken off
// queue, a thread's own or its process's shared one, with its pending set.
// The pending bit says that an entry for sig is still queued: it stays set
// while another instance of a real-time signal waits, and is cleared with
// the last one, so sigwait and a signalfd see what is left.
static void sigpending_recalc(sigset_t_ *pending, struct list *queue, int sig) {
    struct sigqueue *sigqueue;
    list_for_each_entry(queue, sigqueue, queue) {
        if (sigqueue->info.sig == sig)
            return;
    }
    pending_del(pending, sig);
}

void sigqueue_free(struct task *task, struct sigqueue *sigqueue) {
    if (sigqueue->info.sig >= SIGRTMIN_)
        __atomic_fetch_sub(&task->group->rt_queued, 1, __ATOMIC_RELAXED);
    free(sigqueue);
}

// Linux's SYNCHRONOUS_MASK: a fault the thread itself caused goes before any
// other signal pending with it.
#define SYNCHRONOUS_MASK (sig_mask(SIGSEGV_) | sig_mask(SIGBUS_) | sig_mask(SIGILL_) | \
        sig_mask(SIGTRAP_) | sig_mask(SIGFPE_) | sig_mask(SIGSYS_))

// Those whose default action on Linux is to leave a core.
#define COREDUMP_MASK (SYNCHRONOUS_MASK | sig_mask(SIGQUIT_) | sig_mask(SIGABRT_) | \
        sig_mask(SIGXCPU_) | sig_mask(SIGXFSZ_))

// Takes from one queue the entry Linux's next_signal picks: of the signals
// of set queued, a synchronous one first, else the lowest numbered, and of
// that signal the first sent. SIGKILL goes before them all. (The first entry of set was taken, whatever
// its number: a SIGINT sent before a SIGSEGV went first.)
static struct sigqueue *sigqueue_take_from(sigset_t_ *pending, struct list *queue, sigset_t_ set) {
    // pending has the bit of every signal queued (sigqueue_add sets it):
    // with none of set, the queue need not be walked. A process may have
    // thousands of blocked real-time signals queued, and this runs on the
    // way out of every system call.
    if ((__atomic_load_n(pending, __ATOMIC_RELAXED) & set) == 0)
        return NULL;
    sigset_t_ queued = 0;
    struct sigqueue *sigqueue;
    list_for_each_entry(queue, sigqueue, queue) {
        if (sigset_has(set, sigqueue->info.sig))
            sigset_add(&queued, sigqueue->info.sig);
    }
    if (queued == 0)
        return NULL;
    if (sigset_has(queued, SIGKILL_))
        queued = sig_mask(SIGKILL_);
    sigset_t_ first = (queued & SYNCHRONOUS_MASK) ? (queued & SYNCHRONOUS_MASK) : queued;
    int sig = __builtin_ctzll(first) + 1;
    list_for_each_entry(queue, sigqueue, queue) {
        if (sigqueue->info.sig == sig) {
            list_remove(&sigqueue->queue);
            sigpending_recalc(pending, queue, sig);
            return sigqueue;
        }
    }
    return NULL;
}

// Takes an entry for a signal in set off current's own queue, else off its
// process's shared queue, as Linux's dequeue_signal does. Called with the
// sighand lock held; the caller frees the entry.
static struct sigqueue *sigqueue_take_locked(sigset_t_ set) {
    struct sigqueue *sigqueue = sigqueue_take_from(&current->pending, &current->queue, set);
    struct tgroup *group = current->group;
    if (sigqueue == NULL)
        sigqueue = sigqueue_take_from(&group->shared_pending, &group->shared_queue, set);
    if (sigqueue != NULL && sigqueue->info.code == SI_TIMER_)
        sigqueue->info.timer.overrun = posix_timer_take_overrun(group, sigqueue->info.timer.timer);
    return sigqueue;
}

static bool queue_has_timer(struct list *queue, int_t timer_id) {
    struct sigqueue *sigqueue;
    list_for_each_entry(queue, sigqueue, queue) {
        if (sigqueue->info.code == SI_TIMER_ && sigqueue->info.timer.timer == timer_id)
            return true;
    }
    return false;
}

bool signal_timer_queued(struct task *task, int_t timer_id) {
    struct sighand *sighand = task_sighand_retain(task);
    if (sighand == NULL) {
        // It has ended, and its process may go on.
        struct task *thread;
        list_for_each_entry(&task->group->threads, thread, group_links) {
            if ((sighand = task_sighand_retain(thread)) != NULL)
                break;
        }
    }
    if (sighand == NULL)
        return false;
    lock(&sighand->lock);
    bool queued = (queue_has_timer(&task->queue, timer_id) || queue_has_timer(&task->group->shared_queue, timer_id));
    unlock(&sighand->lock);
    sighand_release(sighand);
    return queued;
}

static void queue_discard_timer(struct task *task, sigset_t_ *pending, struct list *queue, int_t timer_id) {
    struct sigqueue *sigqueue, *tmp;
    list_for_each_entry_safe(queue, sigqueue, tmp, queue) {
        if (sigqueue->info.code != SI_TIMER_ || sigqueue->info.timer.timer != timer_id)
            continue;
        int sig = sigqueue->info.sig;
        list_remove(&sigqueue->queue);
        sigpending_recalc(pending, queue, sig);
        sigqueue_free(task, sigqueue);
    }
}

void signal_timer_discard(int_t timer_id) {
    struct tgroup *group = current->group;
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    struct task *thread;
    list_for_each_entry(&group->threads, thread, group_links) {
        if (thread->sighand == sighand)
            queue_discard_timer(thread, &thread->pending, &thread->queue, timer_id);
    }
    queue_discard_timer(current, &group->shared_pending, &group->shared_queue, timer_id);
    unlock(&sighand->lock);
}

// Removes every entry for a signal in set from one queue. Sighand lock held.
static void sigqueue_discard(struct task *task, sigset_t_ *pending, struct list *queue, sigset_t_ set) {
    struct sigqueue *sigqueue, *tmp;
    list_for_each_entry_safe(queue, sigqueue, tmp, queue) {
        if (sigset_has(set, sigqueue->info.sig)) {
            list_remove(&sigqueue->queue);
            sigqueue_free(task, sigqueue);
        }
    }
    __atomic_fetch_and(pending, ~set, __ATOMIC_RELAXED);
}

void signal_group_flush(struct tgroup *group) {
    struct sigqueue *sigqueue, *tmp;
    list_for_each_entry_safe(&group->shared_queue, sigqueue, tmp, queue) {
        list_remove(&sigqueue->queue);
        if (sigqueue->info.sig >= SIGRTMIN_)
            __atomic_fetch_sub(&group->rt_queued, 1, __ATOMIC_RELAXED);
        free(sigqueue);
    }
    __atomic_store_n(&group->shared_pending, 0, __ATOMIC_RELAXED);
}

// Queues sig on one queue: a thread's own (pending, queue) or the shared one
// of its process (group). Called with the sighand lock held. Returns 1 when
// an entry was queued; 0 when none was: a standard signal already pending
// on that queue coalesces, as on Linux; and _EAGAIN when a refusable
// real-time signal is past the limit.
#define RT_QUEUE_CEILING 65536

static int sigqueue_add(struct tgroup *group, sigset_t_ *pending, struct list *queue,
        int sig, struct siginfo_ info, bool refusable) {
    if (sig < SIGRTMIN_ && sigset_has(*pending, sig))
        return 0;

    // Real-time signals queue one entry each, so a process may queue at
    // most RLIMIT_SIGPENDING of them (Linux counts them per user). Past
    // that, tkill, tgkill and sigqueue fail with EAGAIN as on Linux
    // (refusable: a real-time signal sent from user space by anything but
    // kill()). kill() and the kernel's own signals are not refused: Linux
    // then makes the signal pending without its details, so it arrives once
    // however often it is sent. Here that is one entry beyond the limit for
    // a signal with none queued (at most one per real-time signal number and
    // queue), and nothing when one is queued. Standard signals coalesce and
    // are never refused.
    if (sig >= SIGRTMIN_) {
        rlim_t_ limit = __atomic_load_n(&group->limits[RLIMIT_SIGPENDING_].cur, __ATOMIC_RELAXED);
        // Each entry is host memory outside the guest's own: a process
        // queues at most RT_QUEUE_CEILING whatever its limit (guest root may
        // raise that to infinity).
        if (limit > RT_QUEUE_CEILING)
            limit = RT_QUEUE_CEILING;
        int queued = __atomic_load_n(&group->rt_queued, __ATOMIC_RELAXED);
        if (queued >= 0 && (rlim_t_) queued >= limit) {
            if (refusable)
                return _EAGAIN;
            if (sigset_has(*pending, sig))
                return 0;
        }
    }
    struct sigqueue *sigqueue = malloc(sizeof(struct sigqueue));
    if (sigqueue == NULL)
        return refusable ? _EAGAIN : 0;
    if (sig >= SIGRTMIN_)
        __atomic_fetch_add(&group->rt_queued, 1, __ATOMIC_RELAXED);
    pending_add(pending, sig);
    sigqueue->info = info;
    sigqueue->info.sig = sig;
    sigqueue->cont_gen = __atomic_load_n(&group->cont_gen, __ATOMIC_ACQUIRE);
    list_add_tail(queue, &sigqueue->queue);
    return 1;
}

// Called with the sighand lock held, after sig was queued for task: on its
// own queue, or on its process's with task picked to take it. While task
// blocks sig, a signalfd read or sigwait of task waiting on task->pause
// looks again; else task's sleep is interrupted (its host call by SIGUSR1,
// its condition wait by a broadcast) and its CPU leaves the JIT loop.
// task is not freed meanwhile: an exiting thread takes this lock after
// emptying its sighand slot, before it is freed (do_exit), and the caller
// saw the slot set under the lock. waiting_cond_lock is a leaf lock, taken
// on its own by the waiting thread (wait_for).
static void signal_wake_locked(struct task *task, int sig) {
    if (sigset_has(task->blocked & ~task->waiting, sig) && signal_is_blockable(sig)) {
        notify(&task->pause);
        return;
    }
    if (task != current) {
        pthread_kill(task->thread, SIGUSR1);
        // Broadcast without the waiting thread's mutex (it may hold locks
        // taken before this one), so it can come between the sleeper's look
        // for signals and the start of its pthread wait, and be missed:
        // wait_for then counts it when the current slice of its wait ends
        // (cond_t's notify count), within a second.
        lock(&task->waiting_cond_lock);
        if (task->waiting_cond != NULL)
            notify(task->waiting_cond);
        unlock(&task->waiting_cond_lock);
    }
    // Leave the JIT loop at the next gadget boundary instead of waiting for
    // INT_TIMER (up to 1024 cycles).
    cpu_poke(&task->cpu);
}

// Whether task, a thread of a process with this sighand, can take sig now
// (Linux's wants_signal): it runs, and does not block sig or waits for it in
// sigtimedwait. Sighand lock held.
static bool thread_takes_signal(struct task *task, struct sighand *sighand, int sig) {
    return task->sighand == sighand && !task->exiting &&
        (!sigset_has(task->blocked, sig) || sigset_has(task->waiting, sig));
}

// Wakes threads of self's process for its shared pending signals in which,
// which self has just blocked, stops waiting for, or leaves with its exit,
// so that a thread that takes them does (Linux's retarget_shared_pending).
// Sighand lock held; self may have emptied its slot (exiting).
static void retarget_shared_locked(struct task *self, struct sighand *sighand, sigset_t_ which) {
    struct tgroup *group = self->group;
    which &= __atomic_load_n(&group->shared_pending, __ATOMIC_RELAXED);
    if (which == 0)
        return;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        if (task == self || task->sighand != sighand || task->exiting)
            continue;
        sigset_t_ wanted = which & (~task->blocked | task->waiting);
        if (wanted == 0)
            continue;
        signal_wake_locked(task, __builtin_ctzll(wanted) + 1);
        which &= ~wanted;
        if (which == 0)
            break;
    }
}

void signal_retarget_exiting(struct task *task, struct sighand *sighand) {
    retarget_shared_locked(task, sighand, ~task->blocked);
}

// A thread-directed signal: queued on task's own queue and task woken.
// Called with task's sighand locked, which the caller checked is still in
// task's slot. Returns _EAGAIN when a refusable real-time signal is over
// the queue limit, else 0.
static int deliver_signal_unlocked(struct task *task, int sig, struct siginfo_ info, bool refusable) {
    // Same lock as token publication: closes early-miss/late-queue race.
    if (native_cancel_request_locked(task, sig)) return 0;
    int queued = sigqueue_add(task->group, &task->pending, &task->queue, sig, info, refusable);
    if (queued > 0)
        signal_wake_locked(task, sig);
    return queued < 0 ? queued : 0;
}

void deliver_signal(struct task *task, int sig, struct siginfo_ info) {
    // NULL: detached, the task is past the point of taking signals.
    struct sighand *sighand = task_sighand_lock(task);
    if (sighand == NULL)
        return;
    deliver_signal_unlocked(task, sig, info, false);
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);
}

void force_signal(struct task *task, int sig, struct siginfo_ info) {
    struct sighand *sighand = task_sighand_lock(task);
    if (sighand == NULL)
        return;
    {
        // Like Linux's force_sig_fault(): a fault signal the task blocks or
        // ignores would leave it re-executing the faulting instruction for
        // ever, so take the default action instead.
        struct sigaction_ *action = &sighand->action[sig];
        bool blocked = sigset_has(task->blocked, sig);
        if (blocked || action->handler == SIG_IGN_) {
            action->handler = SIG_DFL_;
            if (blocked)
                sigset_del(&task->blocked, sig);
        }
        deliver_signal_unlocked(task, sig, info, false);
    }
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);
}

// As Linux's prepare_signal, before sig is queued for a process: a continue
// takes back the stops still pending in it, and a stop the continues, blocked
// or not. Sighand lock held.
static void job_control_discard_locked(struct tgroup *group, struct sighand *sighand, int sig) {
    sigset_t_ set;
    if (sig == SIGCONT_)
        set = sig_mask(SIGSTOP_) | sig_mask(SIGTSTP_) | sig_mask(SIGTTIN_) | sig_mask(SIGTTOU_);
    else if (signal_default_action(sig) == SIGNAL_STOP)
        set = sig_mask(SIGCONT_);
    else
        return;
    struct task *thread;
    list_for_each_entry(&group->threads, thread, group_links) {
        if (thread->sighand == sighand && (__atomic_load_n(&thread->pending, __ATOMIC_RELAXED) & set))
            sigqueue_discard(thread, &thread->pending, &thread->queue, set);
    }
    if (__atomic_load_n(&group->shared_pending, __ATOMIC_RELAXED) & set)
        sigqueue_discard(group->leader, &group->shared_pending, &group->shared_queue, set);
}

// The thread of task's process that takes a process-directed sig, as Linux's
// complete_signal picks it: one waiting for it in sigtimedwait, else task
// itself (the thread the sender named) when it can, else the first thread
// that can. NULL when every thread blocks sig: it then waits on the shared
// queue for a thread to unblock it, a signalfd read or a sigwait. Sighand
// lock held, so the list of threads cannot change.
static struct task *process_signal_target_locked(struct task *task, struct sighand *sighand, int sig) {
    struct tgroup *group = task->group;
    struct task *thread;
    list_for_each_entry(&group->threads, thread, group_links) {
        if (thread->sighand == sighand && !thread->exiting && sigset_has(thread->waiting, sig))
            return thread;
    }
    if (thread_takes_signal(task, sighand, sig))
        return task;
    list_for_each_entry(&group->threads, thread, group_links) {
        if (thread_takes_signal(thread, sighand, sig))
            return thread;
    }
    return NULL;
}

// A process-directed signal: queued on the shared queue of task's process
// and a thread that can take it woken. `sighand` is the process's, locked,
// and seen in the slot of one of its threads; task is the thread the sender
// named, which may have exited. Returns _EAGAIN when a refusable real-time
// signal is over the queue limit, else 0.
static int queue_process_signal_locked(struct task *task, struct sighand *sighand, int sig,
        struct siginfo_ info, bool refusable) {
    struct tgroup *group = task->group;
    // A blocked signal is queued whatever its action, as on Linux: the
    // action may change before it is unblocked, and a signalfd, sigwait or
    // sigpending sees it meanwhile (PostgreSQL's latch waits in epoll for a
    // SIGURG, ignored by default, through a signalfd). Linux looks at the
    // mask of the thread named (for kill(), the leader's).
    bool blocked = sigset_has(task->blocked, sig) && signal_is_blockable(sig);
    // A tracer sees also what the process ignores.
    if (!blocked && !task->ptrace.traced && signal_action(sighand, sig) == SIGNAL_IGNORE)
        return 0;

    struct task *target = process_signal_target_locked(task, sighand, sig);
    struct task *native = target != NULL ? target : task;
    if (native->sighand == sighand && native_cancel_request_locked(native, sig))
        return 0;
    // Native offload: forward the signal to the host native process.
    if (native_offload_forward_signal(native, sig))
        return 0;

    int queued = sigqueue_add(group, &group->shared_pending, &group->shared_queue, sig, info, refusable);
    if (queued <= 0)
        return queued;
    if (target != NULL)
        signal_wake_locked(target, sig);
    // A thread that blocks it may read it from a signalfd: each such one
    // waiting on its pause looks again. A thread that does not block it is
    // not woken unless picked, as on Linux, or its sleep would end too.
    struct task *thread;
    list_for_each_entry(&group->threads, thread, group_links) {
        if (thread != target && thread->sighand == sighand &&
                sigset_has(thread->blocked & ~thread->waiting, sig))
            notify(&thread->pause);
    }
    return 0;
}

// A thread-directed signal (send_signal). Returns _EAGAIN when a refusable
// real-time signal is over the queue limit, else 0.
static int send_signal_status(struct task *task, int sig, struct siginfo_ info, bool refusable) {
    // signal zero is for testing whether a process exists
    if (sig == 0)
        return 0;
    if (task->zombie || task->exiting)
        return 0;
#ifdef GUEST_ARM64
    extern volatile bool g_trace_faults;
    if (g_trace_faults &&
        (sig == SIGTRAP_ || sig == SIGABRT_ || sig == SIGILL_ || sig == SIGSEGV_ || sig == SIGBUS_))
        fprintf(stderr, "SIGNAL_TRACE: sig=%d pc=0x%llx pid=%d\n",
                sig, (unsigned long long)task->cpu.pc, task->pid);
#endif

    // Eligible cooperative cancellation is a token request, not host kill or
    // asynchronous pthread cancellation. Cleanup precedes guest termination.
    if (native_cancel_request(task, sig)) return 0;
    // Native offload: forward signal to the host native process
    if (native_offload_forward_signal(task, sig))
        return 0;

    // Counted before the signal is queued: a stop signal queued after this
    // is applied, one queued before it is dropped when it is taken.
    if (sig == SIGCONT_ || sig == SIGKILL_)
        __atomic_fetch_add(&task->group->cont_gen, 1, __ATOMIC_ACQ_REL);

    struct sighand *sighand = task_sighand_retain(task);
    if (sighand == NULL)
        return 0;
    lock(&sighand->lock);
    // Detached since the reference was taken: the task is in do_exit and its
    // signal queue is being, or has been, emptied.
    if (task->sighand != sighand) {
        unlock(&sighand->lock);
        sighand_release(sighand);
        return 0;
    }
    // A blocked signal is queued whatever its action (queue_process_signal_locked).
    job_control_discard_locked(task->group, sighand, sig);
    bool blocked = sigset_has(task->blocked, sig) && signal_is_blockable(sig);
    int err = 0;
    if (blocked || task->ptrace.traced || signal_action(sighand, sig) != SIGNAL_IGNORE)
        err = deliver_signal_unlocked(task, sig, info, refusable);
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);

    if (sig == SIGCONT_ || sig == SIGKILL_) {
        lock(&task->group->lock);
        if (sig == SIGCONT_ && task->group->stopped)
            task->group->continued = task->group->continued_untold = true;
        task->group->stopped = false;
        notify(&task->group->stopped_cond);
        unlock(&task->group->lock);
    }
    return err;
}

void send_signal(struct task *task, int sig, struct siginfo_ info) {
    send_signal_status(task, sig, info, false);
}

bool signal_fatal_pending(void) {
    if (current->group->doing_group_exit)
        return true;
    struct sighand *sighand = current->sighand;
    if (sighand == NULL)
        return true;
    lock(&sighand->lock);
    sigset_t_ pending = task_pending_signals(current);
    bool fatal = sigset_has(pending, SIGKILL_);
    for (int sig = 1; !fatal && sig < NUM_SIGS; sig++) {
        if (sigset_has(pending, sig) && !sigset_has(current->blocked, sig) &&
                signal_action(sighand, sig) == SIGNAL_KILL)
            fatal = true;
    }
    unlock(&sighand->lock);
    return fatal;
}

// A process-directed signal to the process of task (send_process_signal).
// With pids_locked, the caller holds pids_lock and task may be any task of
// the process, also an exited thread or a zombie; without, task is a live
// thread of it. Returns _EAGAIN when a refusable real-time signal is over the
// queue limit, else 0.
static int send_process_signal_status(struct task *task, int sig, struct siginfo_ info,
        bool refusable, bool pids_locked) {
    if (sig == 0)
        return 0;
    struct tgroup *group = task->group;
    // The lock of the process's sighand, through the slot of a thread that
    // has not emptied it: the one named, else (pids_lock held, which the
    // exit path takes to empty a slot) any other.
    struct task *holder = task;
    bool counted = false;
retry:
    holder = task;
    struct sighand *sighand = task_sighand_retain(task);
    if (sighand == NULL && pids_locked) {
        struct task *thread;
        list_for_each_entry(&group->threads, thread, group_links) {
            sighand = task_sighand_retain(thread);
            if (sighand != NULL) {
                holder = thread;
                break;
            }
        }
    }
    if (sighand == NULL)
        return 0;

    // Counted before the signal is queued: a stop signal queued after this
    // is applied, one queued before it is dropped when it is taken.
    if ((sig == SIGCONT_ || sig == SIGKILL_) && !counted)
        __atomic_fetch_add(&group->cont_gen, 1, __ATOMIC_ACQ_REL);
    counted = true;

    lock(&sighand->lock);
    int err = 0;
    if (holder->sighand != sighand && holder->sighand != NULL) {
        // An execve gave the process a sighand of its own meanwhile.
        unlock(&sighand->lock);
        sighand_release(sighand);
        goto retry;
    }
    if (holder->sighand != sighand) {
        // That thread is exiting; without pids_lock no other is looked for.
    } else if (sig == SIGKILL_) {
        // As Linux's complete_signal for a fatal signal: every thread gets
        // SIGKILL on its own queue, so the process ends whichever thread
        // runs first, and a thread waiting in the kernel for its own SIGKILL
        // (a ptrace stop, a FUSE request) sees it.
        struct task *thread;
        list_for_each_entry(&group->threads, thread, group_links) {
            if (thread->sighand != sighand)
                continue;
            if (native_cancel_request_locked(thread, sig) ||
                    native_offload_forward_signal(thread, sig))
                continue;
            if (sigqueue_add(group, &thread->pending, &thread->queue, sig, info, false) > 0)
                signal_wake_locked(thread, sig);
        }
    } else {
        job_control_discard_locked(group, sighand, sig);
        err = queue_process_signal_locked(task, sighand, sig, info, refusable);
    }
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);

    if (sig == SIGCONT_ || sig == SIGKILL_) {
        lock(&group->lock);
        if (sig == SIGCONT_ && group->stopped)
            group->continued = group->continued_untold = true;
        group->stopped = false;
        notify(&group->stopped_cond);
        unlock(&group->lock);
    }
    return err;
}

void send_process_signal(struct task *task, int sig, struct siginfo_ info) {
    send_process_signal_status(task, sig, info, false, false);
}

bool background_signal_taken(int sig) {
    assert(sig == SIGTTIN_ || sig == SIGTTOU_);
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    bool taken = signal_action(sighand, sig) != SIGNAL_IGNORE &&
        !sigset_has(current->blocked, sig);
    unlock(&sighand->lock);
    return taken;
}

int send_group_signal_locked(dword_t pgid, int sig, struct siginfo_ info) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        return _ESRCH;
    struct tgroup *tgroup;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        send_process_signal_status(tgroup->leader, sig, info, false, true);
    }
    return 0;
}

void send_process_signal_locked(struct task *task, int sig, struct siginfo_ info) {
    send_process_signal_status(task, sig, info, false, true);
}

int send_group_signal(dword_t pgid, int sig, struct siginfo_ info) {
    lock(&pids_lock);
    int err = send_group_signal_locked(pgid, sig, info);
    unlock(&pids_lock);
    return err;
}

// Linux's sigio_perm: the ids the owner was named with, against those the
// process has now. pids_lock held, as below.
static bool io_signal_permitted(const struct fd_owner *owner, struct task *task) {
    return owner->euid == 0 || owner->euid == task->suid || owner->euid == task->uid ||
        owner->uid == task->suid || owner->uid == task->uid;
}

static void io_signal_task(const struct fd_owner *owner, struct task *task, int sig, struct siginfo_ info) {
    if (!io_signal_permitted(owner, task))
        return;
    int err = 0;
    if (sig != 0)
        err = owner->is_thread ? send_signal_status(task, sig, info, sig >= SIGRTMIN_) :
            send_process_signal_status(task, sig, info, sig >= SIGRTMIN_, true);
    // No signal chosen, or no room for another of it: plain SIGIO, which
    // says less and is not lost.
    if (sig == 0 || err < 0) {
        if (owner->is_thread)
            send_signal(task, SIGIO_, SIGINFO_NIL);
        else
            send_process_signal_locked(task, SIGIO_, SIGINFO_NIL);
    }
}

static void io_signal_owner(const struct fd_owner *owner, int sig, struct siginfo_ info) {
    if (owner->id == 0)
        return;
    lock(&pids_lock);
    struct pid *pid = pid_get(owner->id < 0 ? -owner->id : owner->id);
    // The number may have gone to another process since.
    if (pid != NULL && pid->serial == owner->serial) {
        if (owner->id > 0) {
            if (pid->task != NULL)
                io_signal_task(owner, pid->task, sig, info);
        } else {
            struct tgroup *group;
            list_for_each_entry(&pid->pgroup, group, pgroup)
                io_signal_task(owner, group->leader, sig, info);
        }
    }
    unlock(&pids_lock);
}

void send_io_signal(const struct fd_owner *owner, int_t number, int reason) {
    // As poll's events, with the bits only Linux's own table has.
    static const int bands[] = {
        [IO_IN_] = 0x041, [IO_OUT_] = 0x304, [IO_MSG_] = 0x441,
        [IO_ERR_] = 0x008, [IO_PRI_] = 0x082, [IO_HUP_] = 0x018,
    };
    int sig = owner->signal;
    struct siginfo_ info = {.code = reason, .io.band = bands[reason], .io.fd = number};
    if (signal_has_codes(sig))
        info.code = SI_SIGIO_;
    io_signal_owner(owner, sig, info);
}

void send_urgent_signal(const struct fd_owner *owner) {
    io_signal_owner(owner, SIGURG_, SIGINFO_NIL);
}

static addr_t sigreturn_trampoline(const char *name) {
    addr_t sigreturn_addr = vdso_symbol(name);
    if (sigreturn_addr == 0) {
#if defined(GUEST_ARM64)
        return 0;
#else
        die("sigreturn not found in vdso, this should never happen");
#endif
    }
    return current->mm->vdso + sigreturn_addr;
}

int sigset_size_valid(dword_t size) {
#if defined(GUEST_ARM64)
    return size >= sizeof(sigset_t_) && (size % sizeof(sigset_t_) == 0);
#else
    return size == sizeof(sigset_t_);
#endif
}

int user_get_sigset(addr_t addr, dword_t size, sigset_t_ *out) {
    if (!sigset_size_valid(size))
        return _EINVAL;
#if defined(GUEST_ARM64)
    uint64_t word = 0;
    if (user_read(addr, &word, sizeof(word)))
        return _EFAULT;
    *out = (sigset_t_) word;
    return 0;
#else
    if (user_get(addr, *out))
        return _EFAULT;
    return 0;
#endif
}

int user_put_sigset(addr_t addr, dword_t size, sigset_t_ set) {
    if (!sigset_size_valid(size))
        return _EINVAL;
#if defined(GUEST_ARM64)
    uint64_t word = (uint64_t) set;
    if (user_write(addr, &word, sizeof(word)))
        return _EFAULT;
    dword_t remaining = size - sizeof(word);
    addr_t pos = addr + sizeof(word);
    static const byte_t zeros[16] = {0};
    while (remaining > 0) {
        dword_t chunk = remaining > sizeof(zeros) ? sizeof(zeros) : remaining;
        if (user_write(pos, zeros, chunk))
            return _EFAULT;
        pos += chunk;
        remaining -= chunk;
    }
    return 0;
#else
    if (user_put(addr, set))
        return _EFAULT;
    return 0;
#endif
}

#if defined(GUEST_ARM64)
struct sigaction_arm64_kernel {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask[1];
};

static int user_get_sigaction_arm64(addr_t addr, dword_t sigset_size, struct sigaction_ *out) {
    uint64_t handler = 0;
    uint64_t flags = 0;
    uint64_t restorer = 0;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    sigset_t_ mask = 0;
    int err = user_get_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, &mask);
    if (err)
        return err;
    *out = (struct sigaction_) {
        .handler = (addr_t) handler,
        .flags = (dword_t) flags,
        .restorer = (addr_t) restorer,
        .mask = mask,
    };
    return 0;
}

static int user_put_sigaction_arm64(addr_t addr, dword_t sigset_size, const struct sigaction_ *in) {
    uint64_t handler = (uint64_t) in->handler;
    uint64_t flags = (uint64_t) in->flags;
    uint64_t restorer = (uint64_t) in->restorer;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    return user_put_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, in->mask);
}
#endif

#if defined(GUEST_ARM64)
// ARM64 signal handling - matches Linux kernel sigcontext layout

static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    // Store full ARM64 state needed for sigreturn
    // NOTE: Do NOT call arm64_sync_nzcv() here!
    // The JIT maintains cpu->nzcv directly (via mrs/str in store_flags).
    // The individual byte flags (nf/zf/cf/vf) are stale and must not
    // overwrite the correct nzcv value. See also: MEMORY.md NZCV lesson.

    // Clear the entire structure first
    memset(sc, 0, sizeof(*sc));

    sc->fault_address = cpu->segfault_addr;
    memcpy(sc->regs, cpu->regs, sizeof(cpu->regs));
    sc->sp = cpu->sp;
    sc->pc = cpu->pc;
    sc->pstate = cpu->nzcv;

    // Set up FPSIMD context in the extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)sc->__reserved;
    fpsimd->magic = FPSIMD_MAGIC;
    fpsimd->size = sizeof(struct fpsimd_context_);
    fpsimd->fpsr = cpu->fpsr;
    fpsimd->fpcr = cpu->fpcr;
    // Copy vector registers
    for (int i = 0; i < 32; i++) {
        fpsimd->vregs[i] = cpu->fp[i].q;
    }

    // Terminate the extension list with null entry
    uint32_t *term = (uint32_t *)(sc->__reserved + sizeof(struct fpsimd_context_));
    term[0] = 0;  // magic = 0 terminates
    term[1] = 0;  // size = 0
}
#else
static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    sc->ax = cpu->eax;
    sc->bx = cpu->ebx;
    sc->cx = cpu->ecx;
    sc->dx = cpu->edx;
    sc->di = cpu->edi;
    sc->si = cpu->esi;
    sc->bp = cpu->ebp;
    sc->sp = sc->sp_at_signal = cpu->esp;
    sc->ip = cpu->eip;
    collapse_flags(cpu);
    sc->flags = cpu->eflags;
    sc->trapno = cpu->trapno;
    if (cpu->trapno == INT_GPF)
        sc->cr2 = cpu->segfault_addr;
    // Remaining legacy compatibility sigcontext fields are left at zero.
    sc->oldmask = current->blocked & 0xffffffff;
}
#endif

static void setup_sigframe(struct siginfo_ *info, struct sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_sigreturn");
    frame->sig = info->sig;
    setup_sigcontext(&frame->sc, &current->cpu);
    frame->extramask = current->blocked >> 32;

    static const struct {
        uint16_t popmov;
        uint32_t nr_sigreturn;
        uint16_t int80;
    } __attribute__((packed)) retcode = {
        .popmov = 0xb858,
        .nr_sigreturn = 113,
        .int80 = 0x80cd,
    };
    memcpy(frame->retcode, &retcode, sizeof(retcode));
}

static void setup_rt_sigframe(struct siginfo_ *info, struct rt_sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_rt_sigreturn");
#if defined(GUEST_ARM64)
    if (frame->restorer == 0) {
        static const uint32_t rt_retcode[] = {
            0xd2801168, // mov x8, #139
            0xd4000001, // svc #0
        };
        memcpy(frame->retcode, rt_retcode, sizeof(rt_retcode));
    }
#endif
    frame->sig = info->sig;
    frame->info = *info;
    frame->uc.flags = 0;
    frame->uc.link = 0;
    altstack_to_user(current, &frame->uc.stack);
    setup_sigcontext(&frame->uc.mcontext, &current->cpu);
    frame->uc.sigmask = current->blocked;

#if !defined(GUEST_ARM64)
    static const struct {
        uint8_t mov;
        uint32_t nr_rt_sigreturn;
        uint16_t int80;
        uint8_t pad;
    } __attribute__((packed)) rt_retcode = {
        .mov = 0xb8,
        .nr_rt_sigreturn = 173,
        .int80 = 0x80cd,
    };
    memcpy(frame->retcode, &rt_retcode, sizeof(rt_retcode));
#endif
}

// A stop signal taken by receive_signal, applied by receive_signals after it
// drops sighand->lock (lock order: group->lock before sighand->lock), unless
// a SIGCONT or SIGKILL was sent after it (the group's cont_gen moved on).
static __thread int deferred_stop_sig;
static __thread unsigned deferred_stop_gen;

// Takes the process's sighand lock again, dropped for a wait or for guest
// memory. If the process went on without this thread meanwhile
// (detach_stuck_thread), its host thread ends here, holding nothing.
static void signal_relock(struct sighand *sighand) {
    lock(&sighand->lock);
    if (signal_wait_detached()) {
        unlock(&sighand->lock);
        pthread_exit(NULL);
    }
}

// Takes one signal, called and left with the sighand lock held. Returns the
// signals the handler it set up blocks (0 when none ran), which no later
// signal of the same delivery may interrupt.
static sigset_t_ receive_signal(struct sighand *sighand, struct siginfo_ *info, unsigned cont_gen) {
    int sig = info->sig;
    STRACE("%d receiving signal %d\n", current->pid, sig);

    int action_type = signal_action(sighand, sig);
    switch (action_type) {
        case SIGNAL_IGNORE:
            return 0;

        case SIGNAL_STOP:
            // This runs under sighand->lock, and do_exit_group takes
            // group->lock and then (in deliver_signal) sighand->lock: never
            // take group->lock here. receive_signals records the stop once it
            // has dropped sighand->lock.
            deferred_stop_sig = sig;
            deferred_stop_gen = cont_gen;
            return 0;

        case SIGNAL_KILL:
            unlock(&sighand->lock); // do_exit must be called without this lock
#ifdef GUEST_ARM64
            if (sig == SIGTRAP_ || sig == SIGABRT_ || sig == SIGILL_ ||
                    sig == SIGSEGV_ || sig == SIGBUS_) {
                const struct cpu_state *cpu = &current->cpu;
                lock(&pids_lock);
                pid_t_ leader_pid = current->group->leader->pid;
                pid_t_ parent_pid = current->group->leader->parent ? current->group->leader->parent->pid : 0;
                unlock(&pids_lock);
                fprintf(stderr, "GUEST_FATAL: sig=%d pid=%d leader=%d parent=%d pc=0x%llx sp=0x%llx fp=0x%llx lr=0x%llx\n",
                        sig, current->pid, leader_pid, parent_pid,
                        (unsigned long long)cpu->pc,
                        (unsigned long long)cpu->sp,
                        (unsigned long long)cpu->regs[29],
                        (unsigned long long)cpu->regs[30]);
            }
#endif
            do_exit_group(sig);
    }

    // As on Linux, the action is read, and reset by SA_RESETHAND, under the
    // lock, and the frame is written without it: writing the guest's memory
    // can wait for the address space, which another process may share, while
    // an exit or a kill that holds pids_lock waits for this lock.
    struct sigaction_ action = sighand->action[sig];
    if (action.flags & SA_RESETHAND_)
        sighand->action[sig].handler = SIG_DFL_; // the flags stay
    unlock(&sighand->lock);

    bool need_siginfo = action.flags & SA_SIGINFO_;
#if defined(GUEST_ARM64)
    // ARM64 only provides __kernel_rt_sigreturn in the VDSO.
    // Always use an rt_sigframe for signal delivery.
    need_siginfo = true;

    // SA_RESTART: if this handler asked for automatic restart and the syscall
    // we're interrupting returned EINTR, rewind PC to the `svc #0` instruction
    // (4 bytes back) and restore the original first argument (x0), which the
    // return value clobbered. The signal frame we save next captures this
    // rewound PC, so when the handler returns via rt_sigreturn the syscall
    // re-executes instead of surfacing EINTR. Load-bearing for JSC's SIGPWR
    // GC-safepoint handshake, which registers SA_RESTART and otherwise
    // livelocks re-signalling a thread whose futex keeps returning EINTR.
    // syscall_restartable is a sticky flag: it stays set if an earlier EINTR
    // futex/epoll/read/write delivered a signal whose handler lacked SA_RESTART
    // (no rewind happened). Guarding the rewind on the flag alone is unsafe —
    // a later non-syscall interrupt (INT_TIMER every ~1024 blocks, INT_GPF on
    // demand-map/CoW) runs receive_signals() too, and if a NEW SA_RESTART signal
    // is pending it would rewind PC into the middle of ordinary code. Require
    // cpu.pc to still equal the interrupted syscall's return PC (svc_addr+4), so
    // the rewind can only fire when we truly are just past that svc.
    // The ERESTARTNOHAND and restart_syscall classes and epoll waits never
    // restart after a handler, SA_RESTART or not; a priority-inheritance lock
    // always does.
    bool after_handler = !current->syscall_restart_nohand && !current->syscall_restart_block &&
        !current->syscall_restart_untaken;
    if (((action.flags & SA_RESTART_) || current->syscall_restart_always) &&
            current->syscall_restartable && after_handler &&
            current->cpu.pc == current->syscall_restart_pc) {
        current->cpu.pc -= 4;
        current->cpu.regs[0] = current->syscall_restart_arg0;
    }
    // Either way a handler ran: without SA_RESTART it sees EINTR, and the
    // no-handler restart in receive_signals() must not fire as well.
    current->syscall_restartable = false;
#endif

    // setup the frame
    union {
        struct sigframe_ sigframe;
        struct rt_sigframe_ rt_sigframe;
    } frame = {};
    size_t frame_size;
    if (need_siginfo) {
        setup_rt_sigframe(info, &frame.rt_sigframe);
        frame_size = sizeof(frame.rt_sigframe);
    } else {
        setup_sigframe(info, &frame.sigframe);
        frame_size = sizeof(frame.sigframe);
    }

#if defined(GUEST_ARM64)
    addr_t old_sp = current->cpu.sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t old_sp = current->cpu.esp;
#endif
    addr_t sp = old_sp;
    if ((action.flags & SA_ONSTACK_) && current->altstack && !is_on_altstack(sp, current)) {
        sp = current->altstack + current->altstack_size;
    }
    if (xsave_extra) {
        // do as the kernel does
        // this is superhypermega condensed version of fpu__alloc_mathframe in
        // Linux kernel signal-frame FPU reserve marker behavior.
        sp -= xsave_extra;
        sp &=~ 0x3f;
        sp -= fxsave_extra;
    }
    sp -= frame_size;
#if defined(GUEST_ARM64)
    // ARM64 requires the stack to be 16-byte aligned.
    sp &= ~0xf;
    current->cpu.sp = sp;
#else
    // align sp + 4 on a 16-byte boundary because that's what the abi says
    sp = ((sp + 4) & ~0xf) - 4;
    current->cpu.esp = sp;
#endif

    // these have to be filled in after the location of the frame is known
    if (need_siginfo) {
        frame.rt_sigframe.pinfo = sp + offsetof(struct rt_sigframe_, info);
        frame.rt_sigframe.puc = sp + offsetof(struct rt_sigframe_, uc);
    }

    // install frame
    if (user_write(sp, &frame, frame_size)) {
        // As Linux's force_sigsegv: SIGSEGV instead, whose handler can still
        // run when it has a stack of its own (a program that watches for its
        // stack running out); any other has no room either.
        lock(&sighand->lock);
        struct sigaction_ *segv = &sighand->action[SIGSEGV_];
        bool handled = sig != SIGSEGV_ && (segv->flags & SA_ONSTACK_) &&
            segv->handler != SIG_DFL_ && segv->handler != SIG_IGN_ &&
            current->altstack && !is_on_altstack(old_sp, current);
        unlock(&sighand->lock);
        if (!handled) {
            printk("failed to install frame for %d at %#x\n", sig, sp);
            do_exit_group(SIGSEGV_);
        }
#if defined(GUEST_ARM64)
        current->cpu.sp = old_sp;
#else
        current->cpu.esp = old_sp;
#endif
        force_signal(current, SIGSEGV_, SIGINFO_NIL);
        signal_relock(sighand);
        return 0;
    }

    // set up registers for signal handler
#if defined(GUEST_ARM64)
    // ARM64 spec: exceptions clear the exclusive monitor
    current->cpu.excl_addr = UINT64_MAX;
    current->cpu.excl_pair_addr = UINT64_MAX;
    current->cpu.excl_pair_size = 0;
    // ARM64 ABI: x0=signum, x1=siginfo*, x2=ucontext*
    current->cpu.regs[0] = sig;
    current->cpu.regs[1] = frame.rt_sigframe.pinfo;
    current->cpu.regs[2] = frame.rt_sigframe.puc;
    current->cpu.pc = action.handler;
    // Set LR to the signal return trampoline.
    current->cpu.regs[30] = frame.rt_sigframe.restorer != 0
        ? frame.rt_sigframe.restorer
        : sp + offsetof(struct rt_sigframe_, retcode);
#else
    current->cpu.eax = sig;
    current->cpu.eip = action.handler;
    if (need_siginfo) {
        current->cpu.edx = frame.rt_sigframe.pinfo;
        current->cpu.ecx = frame.rt_sigframe.puc;
    }
#endif

    signal_relock(sighand);
    // The frame has the alternate stack, and the handler's return sets it
    // again: until then the handler may leave it for another one.
    if (current->altstack_flags & SS_AUTODISARM_) {
        current->altstack = 0;
        current->altstack_size = 0;
        current->altstack_flags = 0;
    }

    // Update the mask. By default the signal will be blocked while in the
    // handler, but sigaction is allowed to customize this. SIGKILL and
    // SIGSTOP are never blocked, as Linux's sigaction drops them from the
    // handler's mask.
    sigset_t_ handler_mask = action.mask;
    if (!(action.flags & SA_NODEFER_))
        sigset_add(&handler_mask, sig);
    handler_mask &= ~UNBLOCKABLE_MASK;
    current->blocked |= handler_mask;
    return handler_mask;
}

// Returns with the signal the tracer lets through in info->sig, or 0.
void signal_delivery_stop(int sig, struct siginfo_ *info) {
    struct sighand *sighand = current->sighand;
    lock(&current->ptrace.lock);
    current->ptrace.stopped = true;
    current->ptrace.signal = sig;
    current->ptrace.info = *info;
    current->ptrace.resume_signal = 0;
    unlock(&current->ptrace.lock);
    // The parent's process is told without this sighand lock: it may be
    // the parent's too (CLONE_SIGHAND), and pids_lock comes first.
    unlock(&sighand->lock);
    lock(&pids_lock);
    // Taken out of its process meanwhile, it has no parent any more.
    if (current->exiting) {
        unlock(&pids_lock);
        pthread_exit(NULL);
    }
    notify(&current->parent->group->child_exit);
    // A ptrace stop, as Linux's do_notify_parent_cldstop gives it.
    struct siginfo_ cld = {
        .code = CLD_TRAPPED_,
        .child.pid = current->pid,
        .child.uid = current->uid,
        .child.status = sig,
    };
    send_process_signal_locked(current->parent, SIGCHLD_, cld);
    unlock(&pids_lock);

    lock(&current->ptrace.lock);
    // A SIGKILL may have come before the stop.
    for (bool waited = false; current->ptrace.stopped; waited = true) {
        if (waited) {
            // In slices: a SIGKILL sent between the look for one below and the
            // start of the wait wakes nobody.
            struct timespec slice = {0, 100 * 1000000L};
            wait_for_ignore_signals(&current->ptrace.cond, &current->ptrace.lock, &slice);
        }
        // Its process may be gone: the host thread ends, holding nothing.
        if (waited && signal_wait_detached()) {
            unlock(&current->ptrace.lock);
            pthread_exit(NULL);
        }
        lock(&sighand->lock);
        bool got_sigkill = sigset_has(current->pending, SIGKILL_);
        unlock(&sighand->lock);
        if (got_sigkill) {
            STRACE("%d received a SIGKILL in signal delivery stop\n", current->pid);
            unlock(&current->ptrace.lock);
            do_exit_group(SIGKILL_);
        }
    }
    int resume = current->ptrace.resume_signal;
    if (resume == sig) {
        *info = current->ptrace.info; // perhaps changed (PTRACE_SETSIGINFO)
        info->sig = sig;
    } else {
        *info = (struct siginfo_) {.sig = resume, .code = SI_USER_};
    }
    unlock(&current->ptrace.lock);
    signal_relock(sighand);
}

// Takes what is pending. Returns whether the process was stopped meanwhile
// and went on again.
static bool take_signals(bool *took_signal) {
    struct tgroup *group = current->group;
    lock(&group->lock);
    bool was_stopped = group->stopped;
    unlock(&group->lock);

    struct sighand *sighand = current->sighand;
    if (sighand == NULL)
        return false;
    lock(&sighand->lock);

    // A saved mask means that the last system call was a call like sigsuspend
    // that changes the mask during the call. Only ignore a signal right now if
    // it was both blocked during the call and should still be blocked after
    // the call.
    sigset_t_ blocked = current->blocked;
    if (current->has_saved_mask) {
        blocked &= current->saved_mask;
        current->has_saved_mask = false;
        current->blocked = current->saved_mask;
    }
    sigset_t_ blocked_on_entry = blocked;

    // One signal at a time, the thread's own before its process's, each
    // looked up again: the lock is dropped in a ptrace stop and while a
    // handler's frame is written, and another thread may take a shared
    // signal meanwhile. A handler's mask holds off the signals after it, as
    // on Linux, until it returns. What comes after a stop waits until the
    // process goes on.
    struct sigqueue *sigqueue;
    while (deferred_stop_sig == 0 && (sigqueue = sigqueue_take_locked(~blocked)) != NULL) {
        *took_signal = true;
        struct siginfo_ info = sigqueue->info;
        unsigned cont_gen = sigqueue->cont_gen;
        sigqueue_free(current, sigqueue);

        if (current->ptrace.traced && info.sig != SIGKILL_) {
            // This notifies the parent, goes to sleep, and waits for the
            // parent to tell it to continue.
            // Any signals received while waiting are left on the queue, except
            // for SIGKILL_, which causes an immediate exit.
            signal_delivery_stop(info.sig, &info);
        }
        if (info.sig != 0) {
            blocked |= receive_signal(sighand, &info, cont_gen);
        }
    }
    // Shared signals this thread has just blocked (the mask of sigsuspend or
    // ppoll restored, a handler's mask added) go to a thread that takes
    // them.
    retarget_shared_locked(current, sighand, current->blocked & ~blocked_on_entry);
    unlock(&sighand->lock);

    if (deferred_stop_sig != 0) {
        // As on Linux, only SIGSTOP stops a process whose group no shell
        // could continue.
        bool orphaned = false;
        if (deferred_stop_sig != SIGSTOP_) {
            lock(&pids_lock);
            orphaned = pgrp_orphaned_locked(group->pgid);
            unlock(&pids_lock);
        }
        lock(&group->lock);
        // A continue sent since the stop was sent: Linux would have
        // discarded the pending stop. Checked under group->lock, which the
        // sender of that continue takes after counting it, to clear stopped.
        if (!orphaned && !group->doing_group_exit &&
                __atomic_load_n(&group->cont_gen, __ATOMIC_ACQUIRE) == deferred_stop_gen) {
            group->stopped = true;
            group->continued = group->continued_untold = false;
            group->group_exit_code = deferred_stop_sig << 8 | 0x7f;
        }
        unlock(&group->lock);
        deferred_stop_sig = 0;
    }

    // this got moved out of the switch case in receive_signal to fix locking problems
    lock(&group->lock);
    bool now_stopped = group->stopped;
    dword_t stop_status = group->group_exit_code;
    unlock(&group->lock);
    if (!now_stopped)
        return false;
    if (!was_stopped)
        signal_notify_parent_cldstop(CLD_STOPPED_, (stop_status >> 8) & 0xff);

    lock(&group->lock);
    while (group->stopped)
        wait_for_ignore_signals(&group->stopped_cond, &group->lock, NULL);
    bool tell_continued = group->continued_untold;
    group->continued_untold = false;
    unlock(&group->lock);
    if (tell_continued)
        signal_notify_parent_cldstop(CLD_CONTINUED_, SIGCONT_);
    return true;
}

void receive_signals() {
    // What the last call made ready for the process's own descriptors is
    // signalled before the call returns, as on Linux.
    if (atomic_load_explicit(&current->group->uses_async, memory_order_relaxed))
        fd_async_deliver();

    // A signal sent while the process was stopped is taken before it runs on.
    bool took_signal = false;
    while (take_signals(&took_signal))
        continue;

#if defined(GUEST_ARM64)
    // The signals that interrupted a restartable syscall ran no handler (they
    // were ignored, or stopped and continued us), or there were none left
    // (another thread took the process's signal that woke this one, or the
    // host call ended for no guest signal at all): Linux restarts the syscall
    // transparently, so the caller never sees this EINTR. A handler, if one
    // ran, has already settled it and cleared the flag. In a group exit the
    // EINTR stands: the SIGKILL that ends the thread is on its way.
    if (current->syscall_restartable && !current->group->doing_group_exit &&
            current->cpu.pc == current->syscall_restart_pc &&
            current->cpu.regs[0] == (uint64_t) (int64_t) _EINTR &&
            !(current->syscall_restart_untaken && took_signal)) {
        current->cpu.pc -= 4;
        current->cpu.regs[0] = current->syscall_restart_arg0;
        // A relative sleep goes on with what is left, as restart_syscall
        // does on Linux (x8 is the system call number).
        if (current->syscall_restart_block)
            current->cpu.regs[8] = 128;
        current->syscall_restartable = false;
    }
#endif
}

struct sigaction_ signal_child_action(struct task *task) {
    struct sigaction_ action = {.handler = SIG_DFL_};
    // A slot is emptied with pids_lock held (do_exit), so the one found
    // stays.
    struct task *thread;
    list_for_each_entry(&task->group->threads, thread, group_links) {
        struct sighand *sighand = thread->sighand;
        if (sighand == NULL)
            continue;
        lock(&sighand->lock);
        action = sighand->action[SIGCHLD_];
        unlock(&sighand->lock);
        break;
    }
    return action;
}

void signal_notify_parent_cldstop(int code, int status) {
    lock(&pids_lock);
    // The process's parent: a thread's own parent is the thread that made
    // it.
    struct task *leader = current->group->leader;
    struct task *parent = leader->parent;
    if (parent != NULL) {
        notify(&parent->group->child_exit);
        struct siginfo_ info = {
            .code = code,
            .child.pid = leader->pid,
            .child.uid = current->uid,
            .child.status = status,
        };
        // The process's time so far, as Linux gives it.
        struct cpu_time time = group_cpu_time(current->group);
        info.child.utime = clock_from_ns(time.user);
        info.child.stime = clock_from_ns(time.system);
        if (!(signal_child_action(parent).flags & SA_NOCLDSTOP_))
            send_process_signal_locked(parent, SIGCHLD_, info);
    }
    unlock(&pids_lock);
}

#if defined(GUEST_ARM64)
static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    memcpy(cpu->regs, context->regs, sizeof(cpu->regs));
    cpu->sp = context->sp;
    cpu->pc = context->pc;
    arm64_set_nzcv(cpu, (uint32_t)context->pstate);

    // Restore FPSIMD context from extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)context->__reserved;
    if (fpsimd->magic == FPSIMD_MAGIC) {
        cpu->fpsr = fpsimd->fpsr;
        cpu->fpcr = fpsimd->fpcr;
        for (int i = 0; i < 32; i++) {
            cpu->fp[i].q = fpsimd->vregs[i];
        }
    }
}
#else
static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    cpu->eax = context->ax;
    cpu->ebx = context->bx;
    cpu->ecx = context->cx;
    cpu->edx = context->dx;
    cpu->edi = context->di;
    cpu->esi = context->si;
    cpu->ebp = context->bp;
    cpu->esp = context->sp;
    cpu->eip = context->ip;
    collapse_flags(cpu);

    // Use AC, RF, OF, DF, TF, SF, ZF, AF, PF, CF
#define USE_FLAGS 0b1010000110111010101
    cpu->eflags = (context->flags & USE_FLAGS) | (cpu->eflags & ~USE_FLAGS);
}
#endif

int64_t sys_rt_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct rt_sigframe_ frame;
#if defined(GUEST_ARM64)
    addr_t sp = cpu->sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t sp = cpu->esp;
#endif
#if defined(GUEST_ARM64)
    // ARM64 keeps SP pointing at the start of the frame.
    addr_t frame_addr = sp;
#else
    // esp/sp points past the first field of the frame
    addr_t frame_addr = sp - offsetof(struct rt_sigframe_, sig);
#endif
    if (user_get(frame_addr, frame)) {
        deliver_signal(current, SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.uc.mcontext, cpu);

    lock(&current->sighand->lock);
    // As on Linux, with the stack pointer the program goes on with, and one
    // that cannot be set is passed over.
    altstack_set(&frame.uc.stack);
    sigmask_set(frame.uc.sigmask);
    unlock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    // Return the full 64-bit x0 from the restored context.
    // IMPORTANT: The caller (handle_interrupt) must NOT modify x0 after
    // this returns, because the full register state was restored from the
    // signal frame. We return int64_t to preserve all 64 bits.
    return (int64_t)cpu->regs[0];
#else
    return cpu->eax;
#endif
}

int64_t sys_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct sigframe_ frame;
#if defined(GUEST_ARM64)
    addr_t sp = cpu->sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t sp = cpu->esp;
#endif
#if defined(GUEST_ARM64)
    // ARM64 keeps SP pointing at the start of the frame.
    addr_t frame_addr = sp;
#else
    // esp/sp points past the first two fields of the frame
    addr_t frame_addr = sp - offsetof(struct sigframe_, sc);
#endif
    if (user_get(frame_addr, frame)) {
        deliver_signal(current, SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.sc, cpu);

    lock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    sigmask_set(current->blocked);
#else
    sigset_t_ oldmask = ((sigset_t_) frame.extramask << 32) | frame.sc.oldmask;
    sigmask_set(oldmask);
#endif
    unlock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    return (int64_t)cpu->regs[0];
#else
    return cpu->eax;
#endif
}

struct sighand *sighand_new() {
    struct sighand *sighand = malloc(sizeof(struct sighand));
    if (sighand == NULL)
        return NULL;
    memset(sighand, 0, sizeof(struct sighand));
    sighand->refcount = 1;
    lock_init(&sighand->lock);
    return sighand;
}

struct sighand *sighand_copy(struct sighand *sighand) {
    struct sighand *new_sighand = sighand_new();
    if (new_sighand == NULL)
        return NULL;
    memcpy(new_sighand->action, sighand->action, sizeof(new_sighand->action));
    return new_sighand;
}

void sighand_release(struct sighand *sighand) {
    if (--sighand->refcount == 0) {
        free(sighand);
    }
}

static int do_sigaction(int sig, const struct sigaction_ *action, struct sigaction_ *oldaction) {
    if (sig < 1 || sig >= NUM_SIGS)
        return _EINVAL;
    // Looking is allowed.
    if (action != NULL && !signal_is_blockable(sig))
        return _EINVAL;

    // An action that ignores the signal discards it where it is pending, in
    // every thread of the process and in the process's shared queue, also
    // while blocked, as Linux does.
    bool ignores = action != NULL && (action->handler == SIG_IGN_ ||
            (action->handler == SIG_DFL_ && signal_default_action(sig) == SIGNAL_IGNORE));
    // pids_lock keeps the list of the group's threads; it comes before
    // the sighand lock, as in kill.
    if (ignores)
        lock(&pids_lock);
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    if (oldaction)
        *oldaction = sighand->action[sig];
    if (action) {
        sighand->action[sig] = *action;
        sighand->action[sig].mask &= ~UNBLOCKABLE_MASK;
    }
    if (ignores) {
        struct task *task;
        list_for_each_entry(&current->group->threads, task, group_links) {
            // A thread whose slot is cleared is exiting and empties its
            // own queue under this lock.
            if (task->sighand != sighand)
                continue;
            sigqueue_discard(task, &task->pending, &task->queue, sig_mask(sig));
        }
        struct tgroup *group = current->group;
        sigqueue_discard(current, &group->shared_pending, &group->shared_queue, sig_mask(sig));
    }
    unlock(&sighand->lock);
    if (ignores)
        unlock(&pids_lock);
    return 0;
}

dword_t sys_rt_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr, dword_t sigset_size) {
    if (!sigset_size_valid(sigset_size))
        return _EINVAL;
    struct sigaction_ action = {}, oldaction;
    if (action_addr != 0) {
#if defined(GUEST_ARM64)
        int err = user_get_sigaction_arm64(action_addr, sigset_size, &action);
        if (err)
            return err;
#else
        if (user_get(action_addr, action))
            return _EFAULT;
#endif
    }
    STRACE("rt_sigaction(%d, %#x {handler=%#x, flags=%#x, restorer=%#x, mask=%#llx}, 0x%x, %d)", signum,
            action_addr, action.handler, action.flags, action.restorer,
            (unsigned long long) action.mask, oldaction_addr, sigset_size);

    int err = do_sigaction(signum,
            action_addr ? &action : NULL,
            oldaction_addr ? &oldaction : NULL);
    if (err < 0)
        return err;

    if (oldaction_addr != 0)
    {
#if defined(GUEST_ARM64)
        int err = user_put_sigaction_arm64(oldaction_addr, sigset_size, &oldaction);
        if (err)
            return err;
#else
        if (user_put(oldaction_addr, oldaction))
            return _EFAULT;
#endif
    }
    return err;
}

dword_t sys_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr) {
    return sys_rt_sigaction(signum, action_addr, oldaction_addr, 1);
}

// Called with the sighand lock held. A signal the new mask unblocks while
// its action ignores it is dropped now, from the thread's own queue and its
// process's: Linux would take it at once and do nothing, and left pending it
// would end a sleep (sigsuspend, ppoll) that Linux continues. send_signal
// queues such signals only while blocked. A shared signal the new mask
// blocks goes to another thread that takes it.
static void sigmask_set(sigset_t_ set) {
    sigset_t_ old = current->blocked;
    current->blocked = (set & ~UNBLOCKABLE_MASK);
    sigset_t_ unblocked = old & ~current->blocked & task_pending_signals(current);
    sigset_t_ ignored = 0;
    for (sigset_t_ rest = unblocked; rest != 0; rest &= rest - 1) {
        int sig = __builtin_ctzll(rest) + 1;
        if (signal_action(current->sighand, sig) == SIGNAL_IGNORE)
            sigset_add(&ignored, sig);
    }
    if (ignored != 0) {
        struct tgroup *group = current->group;
        sigqueue_discard(current, &current->pending, &current->queue, ignored);
        sigqueue_discard(current, &group->shared_pending, &group->shared_queue, ignored);
    }
    retarget_shared_locked(current, current->sighand, current->blocked & ~old);
}

static void sigmask_set_temp_unlocked(sigset_t_ mask) {
    current->saved_mask = current->blocked;
    current->has_saved_mask = true;
    sigmask_set(mask);
}

void sigmask_set_temp(sigset_t_ mask) {
    lock(&current->sighand->lock);
    sigmask_set_temp_unlocked(mask);
    unlock(&current->sighand->lock);
}

static int do_sigprocmask(dword_t how, sigset_t_ set) {
    if (how == SIG_BLOCK_)
        sigmask_set(current->blocked | set);
    else if (how == SIG_UNBLOCK_)
        sigmask_set(current->blocked & ~set);
    else if (how == SIG_SETMASK_)
        sigmask_set(set);
    else
        return _EINVAL;
    return 0;
}

dword_t sys_rt_sigprocmask(dword_t how, addr_t set_addr, addr_t oldset_addr, dword_t size) {
    if (!sigset_size_valid(size))
        return _EINVAL;

    sigset_t_ set;
    if (set_addr != 0) {
        int err = user_get_sigset(set_addr, size, &set);
        if (err)
            return err;
    }
    STRACE("rt_sigprocmask(%s, %#llx, %#x, %d)",
            how == SIG_BLOCK_ ? "SIG_BLOCK" :
            how == SIG_UNBLOCK_ ? "SIG_UNBLOCK" :
            how == SIG_SETMASK_ ? "SIG_SETMASK" : "??",
            set_addr != 0 ? (long long) set : -1, oldset_addr, size);

    if (oldset_addr != 0) {
        int err = user_put_sigset(oldset_addr, size, current->blocked);
        if (err)
            return err;
    }
    if (set_addr != 0) {
        struct sighand *sighand = current->sighand;
        lock(&sighand->lock);
        int err = do_sigprocmask(how, set);
        unlock(&sighand->lock);
        if (err < 0)
            return err;
    }
    return 0;
}

int_t sys_rt_sigpending(addr_t set_addr, dword_t size) {
    STRACE("rt_sigpending(%#x, %d)", set_addr, size);
    // as defined by the standard: the thread's own and its process's
    sigset_t_ pending = task_pending_signals(current) & current->blocked;
    return user_put_sigset(set_addr, size, pending);
}

static void signalfd_fill_siginfo(struct signalfd_siginfo_ *out, const struct siginfo_ *in) {
    memset(out, 0, sizeof(*out));
    out->signo = in->sig;
    out->err = in->sig_errno;
    out->code = in->code;
    if (in->code == SI_USER_) {
        out->pid = in->kill.pid;
        out->uid = in->kill.uid;
    }
    // Linux's SIL_TIMER layout: the timer's id in ssi_tid and its overrun
    // in ssi_overrun (they went to ssi_pid and ssi_uid), and the value.
    if (in->code == SI_TIMER_) {
        out->tid = in->timer.timer;
        out->overrun = in->timer.overrun;
        out->int_ = in->timer.value.sv_int;
        out->ptr = in->timer.value.sv_ptr;
    } else if (in->code == SI_SIGIO_ || (in->code >= IO_IN_ && in->code <= IO_HUP_ &&
                (in->sig == SIGIO_ || !signal_has_codes(in->sig)))) {
        // Linux's SIL_POLL: what is ready, and on which descriptor.
        out->band = in->io.band;
        out->fd = in->io.fd;
        return;
    } else if (in->code < 0) {
        // Linux's SIL_RT layout for another negative si_code (tkill's
        // SI_TKILL, sigqueue's SI_QUEUE, a forged one sent to the caller's
        // own process): kill's fields and the value sent.
        out->pid = in->rt.pid;
        out->uid = in->rt.uid;
        out->int_ = in->rt.value.sv_int;
        out->ptr = in->rt.value.sv_ptr;
    }
    if (in->sig == SIGCHLD_) {
        out->pid = in->child.pid;
        out->uid = in->child.uid;
        out->status = in->child.status;
        out->utime = in->child.utime;
        out->stime = in->child.stime;
    }
    if (in->sig == SIGSEGV_ || in->sig == SIGBUS_ || in->sig == SIGILL_ || in->sig == SIGFPE_)
        out->addr = in->fault.addr;
}

// Takes a signal of mask, the thread's own before its process's.
static bool signalfd_dequeue_locked(sigset_t_ mask, struct siginfo_ *info) {
    struct sigqueue *sigqueue = sigqueue_take_locked(mask);
    if (sigqueue == NULL)
        return false;
    *info = sigqueue->info;
    sigqueue_free(current, sigqueue);
    return true;
}

static ssize_t signalfd_read(struct fd *fd, void *buf, size_t bufsize) {
    if (bufsize < sizeof(struct signalfd_siginfo_))
        return _EINVAL;
    sigset_t_ mask = (sigset_t_)(uintptr_t)fd->data;
    size_t count = 0;
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    for (;;) {
        struct siginfo_ info;
        if (signalfd_dequeue_locked(mask, &info)) {
            struct signalfd_siginfo_ out;
            signalfd_fill_siginfo(&out, &info);
            memcpy((char *)buf + count, &out, sizeof(out));
            count += sizeof(out);
            if (count + sizeof(out) > bufsize)
                break;
            continue;
        }
        if (count > 0)
            break;
        if (fd->flags & O_NONBLOCK_) {
            unlock(&sighand->lock);
            return _EAGAIN;
        }
        // A signal the thread does not block, its own or its process's,
        // ends the wait (restarted as read is), as on Linux; looping on it
        // would spin until another thread took it, or for ever.
        int err = wait_for(&current->pause, &sighand->lock, NULL);
        if (err < 0 || signal_wait_detached()) {
            unlock(&sighand->lock);
            return err < 0 ? err : _EINTR;
        }
    }
    unlock(&sighand->lock);
    return count;
}

static int signalfd_close(struct fd *fd) {
    signalfd_unregister(fd);
    return 0;
}

static int signalfd_getflags(struct fd *fd) {
    return fd->flags;
}

static int signalfd_setflags(struct fd *fd, dword_t flags) {
    fd->flags = (fd->flags & ~O_NONBLOCK_) | (flags & O_NONBLOCK_);
    return 0;
}

int_t sys_signalfd4(int_t fd_no, addr_t mask_addr, size_t mask_size, int_t flags) {
    STRACE("signalfd4(%d, %#x, %#zx, %#x)", fd_no, mask_addr, mask_size, flags);
    if (flags & ~(O_CLOEXEC_ | O_NONBLOCK_))
        return _EINVAL;
    sigset_t_ mask;
    int err = user_get_sigset(mask_addr, mask_size, &mask);
    if (err < 0)
        return err;
    // The kernel silently removes SIGKILL/SIGSTOP from the signalfd mask.
    sigset_del(&mask, SIGKILL_);
    sigset_del(&mask, SIGSTOP_);
    if (fd_no != -1) {
        struct fd *fd FD_REF = f_get_retained(fd_no);
        if (fd == NULL)
            return _EBADF;
        if (fd->ops != &signalfd_ops)
            return _EINVAL;
        fd->data = (void *)(uintptr_t)mask;
        return fd_no;
    }
    struct fd *fd = adhoc_fd_create_named(&signalfd_ops, "[signalfd]");
    if (fd == NULL)
        return _ENOMEM;
    fd->data = (void *)(uintptr_t)mask;
    fd->stat.mode = S_IFIFO | 0600;
    if (signalfd_register(fd) < 0) {
        fd_close(fd);
        return _ENOMEM;
    }
    return f_install(fd, flags);
}

// A stack that is taken away while a handler runs (SS_AUTODISARM) is never
// one the thread is on, for whoever asks.
static bool is_on_altstack(addr_t sp, struct task *task) {
    if (task->altstack != 0 && (task->altstack_flags & SS_AUTODISARM_))
        return false;
    return task->altstack != 0 && sp > task->altstack && sp <= task->altstack + task->altstack_size;
}

static void altstack_to_user(struct task *task, struct stack_t_ *user_stack) {
    user_stack->stack = task->altstack;
    user_stack->size = task->altstack_size;
    user_stack->flags = 0;
    if (task->altstack == 0)
        user_stack->flags |= SS_DISABLE_;
    else
        user_stack->flags |= task->altstack_flags;
#if defined(GUEST_ARM64)
    if (is_on_altstack(current->cpu.sp, task))
#else
    if (is_on_altstack(current->cpu.esp, task))
#endif
        user_stack->flags |= SS_ONSTACK_;
}

// Sets current's alternate stack, with the sighand lock held.
static int altstack_set(const struct stack_t_ *ss) {
#if defined(GUEST_ARM64)
    if (is_on_altstack(current->cpu.sp, current))
#else
    if (is_on_altstack(current->cpu.esp, current))
#endif
        return _EPERM;
    dword_t mode = ss->flags & ~SS_AUTODISARM_;
    if (mode != 0 && mode != SS_ONSTACK_ && mode != SS_DISABLE_)
        return _EINVAL;
    if (mode == SS_DISABLE_) {
        current->altstack = 0;
        current->altstack_size = 0;
        current->altstack_flags = 0;
        return 0;
    }
    if (ss->size < MINSIGSTKSZ_)
        return _ENOMEM;
    current->altstack = ss->stack;
    current->altstack_size = ss->size;
    current->altstack_flags = ss->flags & SS_AUTODISARM_;
    return 0;
}

dword_t sys_sigaltstack(addr_t ss_addr, addr_t old_ss_addr) {
    STRACE("sigaltstack(0x%x, 0x%x)", ss_addr, old_ss_addr);
    // The new one is read before the old one is written: they may be one
    // structure.
    struct stack_t_ ss = {}, old_ss = {};
    if (ss_addr != 0 && user_get(ss_addr, ss))
        return _EFAULT;
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    altstack_to_user(current, &old_ss);
    int err = ss_addr != 0 ? altstack_set(&ss) : 0;
    unlock(&sighand->lock);
    if (err < 0)
        return err;
    return old_ss_addr != 0 && user_put(old_ss_addr, old_ss) ? _EFAULT : 0;
}

int_t sys_rt_sigsuspend(addr_t mask_addr, uint_t size) {
    sigset_t_ mask;
    int err = user_get_sigset(mask_addr, size, &mask);
    if (err)
        return err;
    STRACE("sigsuspend(0x%llx) = ...\n", (long long) mask);

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    sigmask_set_temp_unlocked(mask);
    while (wait_for(&current->pause, &sighand->lock, NULL) != _EINTR && !signal_wait_detached())
        continue;
    unlock(&sighand->lock);
    STRACE("%d done sigsuspend", current->pid);
    return _EINTR;
}

int_t sys_pause() {
    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    while (wait_for(&current->pause, &sighand->lock, NULL) != _EINTR && !signal_wait_detached())
        continue;
    unlock(&sighand->lock);
    return _EINTR;
}

// Which signals of set a wait for them takes, with the sighand lock held. One
// that is not blocked and ends the process does so also during the wait, as
// Linux's complete_signal has it, but for those that would leave a core.
static sigset_t_ sigwait_takes(struct sighand *sighand, sigset_t_ set) {
    // Nothing may end init this way.
    if (current->ptrace.traced || current->tgid == 1)
        return set;
    sigset_t_ open = set & ~current->blocked & ~COREDUMP_MASK;
    for (int sig = 1; open != 0 && sig < NUM_SIGS; sig++) {
        if (sigset_has(open, sig) && signal_action(sighand, sig) == SIGNAL_KILL)
            sigset_del(&set, sig);
    }
    return set;
}

int_t sys_rt_sigtimedwait(addr_t set_addr, addr_t info_addr, addr_t timeout_addr, uint_t set_size) {
    sigset_t_ set;
    int err = user_get_sigset(set_addr, set_size, &set);
    if (err)
        return err;
    struct timespec timeout;
    if (timeout_addr != 0) {
        struct timespec_ fake_timeout;
        if (user_get(timeout_addr, fake_timeout))
            return _EFAULT;
        // As Linux: a timespec out of range is EINVAL (it was taken as is,
        // and a negative time made the wait return at once).
        if ((int64_t) fake_timeout.sec < 0 || (int64_t) fake_timeout.nsec < 0 ||
                (int64_t) fake_timeout.nsec >= 1000000000)
            return _EINVAL;
        timeout.tv_sec = fake_timeout.sec;
        timeout.tv_nsec = fake_timeout.nsec;
    }
    STRACE("sigtimedwait(%#llx, %#x, %#x) = ...\n", (long long) set, info_addr, timeout_addr);
    // As on Linux, SIGKILL and SIGSTOP cannot be waited for: they are never
    // taken here, and a SIGKILL still ends the process.
    set &= ~UNBLOCKABLE_MASK;
    // The wait ends at a fixed time: wakeups that bring no signal of set
    // (another thread's signal, a signalfd's) do not extend it.
    struct timespec deadline;
    if (timeout_addr != 0) {
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        // A huge timeout overflowed the deadline and ended the wait at once.
        deadline = timespec_add_capped(deadline, timeout);
    }

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    assert(current->waiting == 0);
    current->waiting = set;
    // A signal in `set` is normally BLOCKED by the caller — that is how
    // sigwait/sigtimedwait are used (bind9's isc_app_run blocks SIGTERM/SIGINT
    // in every thread and waits for them here). wait_for() classifies a wakeup
    // as "real" only when (pending & ~blocked) != 0, so a delivery of a blocked
    // signal — the only kind this syscall exists to consume — always reads as a
    // spurious wakeup: deliver_signal queues it and notifies waiting_cond, we
    // wake, wait_for returns 0, and the old `while (wait_err == 0)` loop went
    // straight back to sleep. Forever. Field case: bind-tools nslookup prints
    // its answer, isc_app_shutdown raises SIGTERM at the sigwaiting main
    // thread, the wake is discarded, and the process hangs with
    // pending=0x4002 blocked=0x4003 (SIGTERM+SIGINT delivered, never consumed);
    // Ctrl-C dies the same way, and only unblockable SIGKILL gets through.
    // The loop must therefore check for awaited-signal arrival itself, before
    // every sleep — which also consumes a signal that was already pending on
    // entry, as POSIX requires — and once more after the wait ends, as
    // Linux's do_sigtimedwait does: a signal sent to the process (the
    // shared queue) as the time runs out is taken, not left behind.
    int wait_err = 0;
    struct sigqueue *sigqueue;
    for (;;) {
        sigqueue = sigqueue_take_locked(sigwait_takes(sighand, set));
        if (sigqueue != NULL || wait_err != 0)
            break;
        struct timespec left, *timeout_left = NULL;
        if (timeout_addr != 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            left.tv_sec = deadline.tv_sec - now.tv_sec;
            left.tv_nsec = deadline.tv_nsec - now.tv_nsec;
            if (left.tv_nsec < 0) {
                left.tv_sec--;
                left.tv_nsec += 1000000000;
            }
            if (left.tv_sec < 0 || (left.tv_sec == 0 && left.tv_nsec == 0)) {
                wait_err = _ETIMEDOUT;
                continue;
            }
            timeout_left = &left;
        }
        wait_err = wait_for(&current->pause, &sighand->lock, timeout_left);
        if (signal_wait_detached()) {
            current->waiting = 0;
            unlock(&sighand->lock);
            return _EINTR;
        }
    }
    current->waiting = 0;
    // Shared signals of set still pending (another instance), which this
    // thread no longer waits for, go to a thread that takes them.
    retarget_shared_locked(current, sighand, set & current->blocked);
    unlock(&sighand->lock);
    if (sigqueue == NULL) {
        if (wait_err == _ETIMEDOUT) {
            STRACE("sigtimedwait timed out\n");
            return _EAGAIN;
        }
        return _EINTR;
    }
    struct siginfo_ info = sigqueue->info;
    sigqueue_free(current, sigqueue);
    if (info_addr != 0)
        if (user_put(info_addr, info))
            return _EFAULT;
    STRACE("done sigtimedwait = %d\n", info.sig);
    return info.sig;
}

static bool kill_permitted(struct task *task) {
    return superuser() ||
        current->uid == task->uid ||
        current->uid == task->suid ||
        current->euid == task->uid ||
        current->euid == task->suid;
}

// The siginfo of kill(), tkill() and tgkill(): the sender's process id, as
// on Linux, not its thread's.
static struct siginfo_ kill_info(int code) {
    return (struct siginfo_) {
        .code = code,
        .kill.pid = current->tgid,
        .kill.uid = current->uid,
    };
}

// Linux refuses a real-time signal past the queue limit with EAGAIN when
// user space sent it by anything but kill() (__send_signal).
static bool signal_refusable(int sig, struct siginfo_ info) {
    return sig >= SIGRTMIN_ && info.code != SI_USER_;
}

// Sends sig with info to task's process, or with to_thread to that thread
// alone, if the caller may signal it. Called with pids_lock held. Whether
// there is such a signal comes after whether there is such a process.
static int kill_task(struct task *task, int sig, struct siginfo_ info, bool to_thread) {
    if (sig < 0 || sig >= NUM_SIGS)
        return _EINVAL;
    if (!kill_permitted(task))
        return _EPERM;
    // Until it is waited for, an ended process still takes (and ignores) one.
    if (task->zombie)
        return 0;
    bool refusable = signal_refusable(sig, info);
    if (to_thread)
        return send_signal_status(task, sig, info, refusable);
    return send_process_signal_status(task, sig, info, refusable, true);
}

// kill(pid, sig) of the process task belongs to, with pids_lock held.
int kill_process_locked(struct task *task, int sig) {
    return kill_task(task, sig, kill_info(SI_USER_), false);
}

int kill_process_info_locked(struct task *task, int sig, struct siginfo_ info) {
    return kill_task(task, sig, info, false);
}

// Called with pids_lock held; the caller releases it.
static int kill_group(pid_t_ pgid, int sig, struct siginfo_ info) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        return _ESRCH;
    if (list_empty(&pid->pgroup))
        return _ESRCH;
    struct tgroup *tgroup;
    int err = _EPERM;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        int kill_err = kill_task(tgroup->leader, sig, info, false);
        // killing a group should return an error only if no process can be signaled
        if (err == _EPERM)
            err = kill_err;
    }
    return err;
}

int kill_process_group(pid_t_ pgid, int sig) {
    lock(&pids_lock);
    int err = kill_group(pgid, sig, kill_info(SI_USER_));
    unlock(&pids_lock);
    return err;
}

// Every process but init and the caller's own.
static int kill_everything(int sig, struct siginfo_ info) {
    int err = _ESRCH;
    for (int i = 2; i <= MAX_PID; i++) {
        struct task *task = pid_get_task(i);
        if (task == NULL || task->group == current->group || !task_is_leader(task))
            continue;
        int kill_err = kill_task(task, sig, info, false);
        // As Linux: no error for those the caller may not signal.
        if (kill_err != _EPERM)
            err = kill_err;
        else if (err == _ESRCH)
            err = 0;
    }
    return err;
}

// kill() and the calls like it: pid names a process (or, at most 0, a
// process group or every process), or with to_thread a thread, of the
// process tgid when that is nonzero.
static int do_kill(pid_t_ pid, int sig, pid_t_ tgid, struct siginfo_ info, bool to_thread) {
    STRACE("kill(%d, %d)", pid, sig);
    if (pid == 0)
        pid = -current->group->pgid;

    int err;
    lock(&pids_lock);

    if (pid == -1) {
        err = kill_everything(sig, info);
    } else if (pid < 0) {
        err = kill_group(-pid, sig, info);
    } else {
        struct task *task = pid_get_task_zombie(pid);
        if (task == NULL) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        // If tgid is nonzero, it must be correct
        if (tgid != 0 && task->tgid != tgid) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        // tkill/tgkill name a thread; kill names the process.
        err = kill_task(task, sig, info, to_thread);
    }

    unlock(&pids_lock);
    return err;
}

dword_t sys_kill(pid_t_ pid, dword_t sig) {
    return do_kill(pid, sig, 0, kill_info(SI_USER_), false);
}
dword_t sys_tgkill(pid_t_ tgid, pid_t_ tid, dword_t sig) {
    if (tid <= 0 || tgid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, tgid, kill_info(SI_TKILL_), true);
}
dword_t sys_tkill(pid_t_ tid, dword_t sig) {
    if (tid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, 0, kill_info(SI_TKILL_), true);
}

int user_get_siginfo(addr_t addr, int sig, struct siginfo_ *info) {
    if (user_get(addr, *info))
        return _EFAULT;
    info->sig = sig;
    return 0;
}

// sigqueue(): the caller's siginfo, value included, goes with the signal.
// Not even root may pass off a signal as the kernel's (si_code > 0) or as
// kill()'s or tkill()'s to another process (Linux's do_rt_sigqueueinfo).
int_t sys_rt_sigqueueinfo(pid_t_ pid, int_t sig, addr_t info_addr) {
    STRACE("rt_sigqueueinfo(%d, %d, %#llx)", pid, sig, (unsigned long long) info_addr);
    struct siginfo_ info;
    int err = user_get_siginfo(info_addr, sig, &info);
    if (err < 0)
        return err;
    if ((info.code >= 0 || info.code == SI_TKILL_) && pid != current->pid)
        return _EPERM;
    // POSIX.1b names a process here, never a process group.
    if (pid <= 0)
        return _ESRCH;
    return do_kill(pid, sig, 0, info, false);
}

// pthread_sigqueue(): as rt_sigqueueinfo, to one thread.
int_t sys_rt_tgsigqueueinfo(pid_t_ tgid, pid_t_ tid, int_t sig, addr_t info_addr) {
    STRACE("rt_tgsigqueueinfo(%d, %d, %d, %#llx)", tgid, tid, sig, (unsigned long long) info_addr);
    struct siginfo_ info;
    int err = user_get_siginfo(info_addr, sig, &info);
    if (err < 0)
        return err;
    if (tid <= 0 || tgid <= 0)
        return _EINVAL;
    if ((info.code >= 0 || info.code == SI_TKILL_) && tid != current->pid)
        return _EPERM;
    return do_kill(tid, sig, tgid, info, true);
}
