#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "kernel/native_offload.h"
#include "emu/tlb.h"
#include "platform/platform.h"
#include "fs/fd.h"

__thread struct task *current;

static struct pid pids[MAX_PID + 1] = {};
lock_t pids_lock = LOCK_INITIALIZER;

static bool pid_empty(struct pid *pid) {
    return pid->task == NULL && list_empty(&pid->session) && list_empty(&pid->pgroup);
}

struct pid *pid_get(dword_t id) {
    if (id >= sizeof(pids)/sizeof(pids[0]))
        return NULL;
    struct pid *pid = &pids[id];
    if (pid_empty(pid))
        return NULL;
    return pid;
}

struct task *pid_get_task_zombie(dword_t id) {
    struct pid *pid = pid_get(id);
    if (pid == NULL)
        return NULL;
    struct task *task = pid->task;
    return task;
}

struct task *pid_get_task(dword_t id) {
    struct task *task = pid_get_task_zombie(id);
    if (task != NULL && task->zombie)
        return NULL;
    return task;
}

uint64_t task_boot_clock_ns(void) {
    struct timespec ts;
#if defined(CLOCK_BOOTTIME)
    clockid_t clock = CLOCK_BOOTTIME;
#else
    clockid_t clock = CLOCK_MONOTONIC;
#endif
    if (clock_gettime(clock, &ts) < 0)
        return 0;
    return (uint64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

_Atomic int pid_last = 0;
#define PIDS_RESERVED 300

struct task *task_create_(struct task *parent) {
    lock(&pids_lock);
    int cur_pid = pid_last;
    int tried = 0;
    do {
        // Every number taken: looking on would keep pids_lock for ever.
        if (tried++ == 2 * MAX_PID) {
            unlock(&pids_lock);
            return NULL;
        }
        // As on Linux, pid_max itself is no number, and the lowest ones are
        // not used again: those of what started first.
        cur_pid++;
        if (cur_pid >= MAX_PID)
            cur_pid = PIDS_RESERVED;
    } while (!pid_empty(&pids[cur_pid]));
    pid_last = cur_pid;
    struct pid *pid = &pids[cur_pid];
    pid->id = cur_pid;
    pid->serial++;
    list_init(&pid->session);
    list_init(&pid->pgroup);

    // A parent that is exiting (init during a halt) gets no new children.
    struct task *task = parent != NULL && parent->exiting ? NULL : malloc(sizeof(struct task));
    if (task == NULL) {
        // Release pids_lock before bailing out. Returning while still holding
        // it wedged the whole kernel: every later task_create_, pid_get_task
        // and signal delivery blocks on this lock forever, so an allocation
        // failure turned into a total freeze instead of one failed fork.
        // Also roll back the pid slot claimed above, which would otherwise be
        // permanently reserved for a task that was never created.
        pid->id = 0;
        pid->task = NULL;
        unlock(&pids_lock);
        return NULL;
    }
    *task = (struct task) {};
    if (parent != NULL)
        *task = *parent;
    task->pid = pid->id;
    pid->task = task;
    task->start_ns = task_boot_clock_ns();
    task->started = false;
    task->cpu_time_counted = false;
    task->ended_by_exec = false;
    task->mm_release_deferred = false;
    task->sighand_release_deferred = NULL;
    task->detached = false;
    task->pdeathsig = 0;
    task->ptrace.options = 0;
    task->exit_signal = EXIT_SIGNAL_NONE; // clone sets it
    // Taken over as the task joins its process (seccomp_inherit).
    task->seccomp_mode = 0;
    task->seccomp_filter = NULL;
    // Offload state belongs to one execution, never a copied/forked child.
    task->native_pid = 0;
    task->is_native_proxy = false;
    task->native_cancel = NULL;

#ifdef GUEST_ARM64
    // Invalidate exclusive monitor after copying parent state.
    // Child must not inherit parent's reservation, as any context switch or
    // interrupt (including fork/clone) invalidates exclusive state.
    task->cpu.excl_addr = UINT64_MAX;
    task->cpu.excl_pair_addr = UINT64_MAX;
    task->cpu.excl_pair_size = 0;
#endif

    // The poke flag must not be inherited: poked_ptr would alias the parent's
    // _poked byte (cross-task pokes), and a copied _poked=true seeds a
    // permanent one-interrupt-per-block storm in the child.
    task->cpu.poked_ptr = &task->cpu._poked;
    task->cpu._poked = false;

    // Initialize blocking state for deadlock detection.
    task->blocking = false;
    // A new thread starts in user code, not in its parent's clone().
    task->in_syscall = false;
    task->in_handler = false;
    list_init(&task->children);
    list_init(&task->siblings);
    if (parent != NULL) {
        task->parent = parent;
        list_add_tail(&parent->children, &task->siblings); // a wait takes the oldest
    }
    unlock(&pids_lock);

    task->pending = 0;
    list_init(&task->queue);
    task->clear_tid = 0;
    task->robust_list = 0;
    task->rseq_addr = 0;
    task->rseq_len = 0;
    task->rseq_sig = 0;
    task->rseq_registered = false;
    task->futex_pipe[0] = -1;
    task->futex_pipe[1] = -1;
    task->did_exec = false;
    task->default_timer_slack_ns = task->timer_slack_ns;
    if (task->sched.reset_on_fork) {
        task->sched.reset_on_fork = false;
        task->sched.policy = 0;
        task->sched.priority = 0;
        if (task->sched.nice < 0)
            task->sched.nice = 0;
    }
    lock_init(&task->general_lock);

    task->sockrestart = (struct task_sockrestart) {};
    list_init(&task->sockrestart.listen);

    task->waiting_cond = NULL;
    task->waiting_lock = NULL;
    lock_init(&task->waiting_cond_lock);
    cond_init(&task->pause);

    lock_init(&task->ptrace.lock);
    cond_init(&task->ptrace.cond);
    return task;
}

// Deferred-free list for task structs.
// When a task is destroyed, its struct is not immediately freed — instead it's
// placed on this list. The NEXT call to task_destroy will free previously
// deferred structs. This gives leaked/exiting pthreads time to finish accessing
// `current` before the memory is recycled by malloc, preventing use-after-free
// heap corruption.
#define DEFERRED_FREE_MAX 64
static struct task *deferred_free_list[DEFERRED_FREE_MAX];
static int deferred_free_count = 0;
// Must be called with pids_lock held (task_destroy already requires this).
static void flush_deferred_frees(void) {
    for (int i = 0; i < deferred_free_count; i++) {
        free(deferred_free_list[i]);
        deferred_free_list[i] = NULL;
    }
    deferred_free_count = 0;
}

void task_unlink(struct task *task) {
    list_remove_safe(&task->siblings);
    struct pid *pid = pid_get(task->pid);
    if (pid != NULL && pid->task == task)
        pid->task = NULL;
    task->parent = NULL;
}

void task_destroy(struct task *task) {
    task_unlink(task);
    task_free(task);
}

void task_free(struct task *task) {
    seccomp_drop(task); // of one that never ran

    // Flush old deferred frees first — they've had time to quiesce.
    flush_deferred_frees();

    // Zero the struct to poison stale `current` references, then defer the
    // actual free. This way if a leaked pthread is still running, it will
    // hit zeroed fields (NULL group, NULL mem) and crash cleanly rather than
    // silently corrupting a newly-allocated task at the same address.
    memset(task, 0, sizeof(struct task));

    if (deferred_free_count < DEFERRED_FREE_MAX) {
        deferred_free_list[deferred_free_count++] = task;
    } else {
        // Overflow — free immediately (rare, only with 64+ concurrent exits)
        free(task);
    }
}

static void task_run_tlb_cleanup(void *arg) {
#ifdef GUEST_ARM64
    // Detach before freeing the TLB or releasing an orphaned thread's mm.
    tlb_detach((struct tlb *)arg);
#endif
    tlb_free((struct tlb *)arg);
    // [T-ish-mm-leak-refcount-handoff] If the do_exit_group safety valve
    // orphaned this thread (stuck in an uninterruptible host syscall) it
    // deferred the mm_release to here — this runs only when the host pthread
    // actually terminates, i.e. AFTER the thread has left the read_wrlock
    // critical section, so releasing now can't UAF the mem lock. This reclaims
    // the whole guest address space instead of leaking it forever. `current`
    // is a __thread TLS pointer, still valid inside pthread cleanup.
    struct task *self = current;
    if (self != NULL && self->exiting) {
        // It may be in the middle of being taken out of its process, which is
        // done with pids_lock held: what is deferred is all set after that.
        lock(&pids_lock);
        unlock(&pids_lock);
    }
    if (self != NULL && self->sighand_release_deferred != NULL) {
        sighand_release(self->sighand_release_deferred);
        self->sighand_release_deferred = NULL;
    }
    if (self != NULL && self->mm_release_deferred && self->mm != NULL) {
        self->mm_release_deferred = false;
        mm_release(self->mm);
        self->mm = NULL;
        self->mem = NULL;
    }
    if (self != NULL && self->detached)
        task_detached_end(self);
}

void task_run_current() {
    // Only now is task->thread surely this thread's own id: until
    // pthread_create has stored it (it may return after this thread runs),
    // it may be the id copied from the parent (init's, the app's thread),
    // which a halt must never signal. The same value either way.
    // The command-line build runs its first process on the main thread, whose
    // CPU time others read by this id as well.
    current->thread = pthread_self();
    __atomic_store_n(&current->started, true, __ATOMIC_RELEASE);
    native_offload_freeze_registry();
    struct cpu_state *cpu = &current->cpu;
    struct tlb *tlb = calloc(1, sizeof(struct tlb));
    if (!tlb) die("could not allocate TLB");

    // Register cleanup so the TLB (and its fiber_frame) is freed even when
    // the thread exits via pthread_exit() from deep in handle_interrupt()
    // (e.g. do_exit() after a native-offloaded execve, or SIGKILL path).
    // Without this, every guest process leaks ~304KB of TLB + ~48KB of
    // fiber_frame, dominating app memory after repeated ffmpeg invocations.
    pthread_cleanup_push(task_run_tlb_cleanup, tlb);

    while (true) {
        // Check for group exit before entering JIT — this catches threads
        // returning from blocking host syscalls (futex, nanosleep, etc.)
        // that were interrupted by SIGUSR1 from do_exit_group.
        // Also bail if our task struct was destroyed (current zeroed or NULLed).
        struct task *self = current;
        if (self == NULL || self->group == NULL) {
            // Task struct was destroyed under us (leaked thread).
            // Exit the host thread silently; cleanup handler frees tlb.
            pthread_exit(NULL);
        }
        // Taken out of its process by a group exit or an execve that could
        // not wait for it any longer (detach_stuck_thread): it must not run
        // the old program on. The cleanup handler releases its mm.
        if (self->exiting)
            pthread_exit(NULL);
        if (self->group->doing_group_exit) {
            do_exit(self->group->group_exit_code);
        }
        if (self->mem == NULL) {
            pthread_exit(NULL);
        }
        struct mem *mem = self->mem;
        read_wrlock_behind_writer(&mem->lock);
#ifdef GUEST_ARM64
        tlb_attach(tlb, &mem->mmu);
#endif
        tlb_refresh(tlb, &mem->mmu);
        int interrupt = cpu_run_to_interrupt(cpu, tlb);
#ifdef GUEST_ARM64
        tlb_detach(tlb);
#endif
        read_wrunlock(&mem->lock);
        // Nor start a system call with the files it gave up.
        if (self->exiting)
            pthread_exit(NULL);
        handle_interrupt(interrupt);
        // Files whose last mapping went in this call or fault.
        mem_close_unmapped_files();
    }

    // Never reached in practice (loop only exits via pthread_exit/do_exit),
    // but the pop is required for pthread_cleanup_push/pop balance.
    pthread_cleanup_pop(1);
}

static void *task_thread(void *vtask) {
    current = vtask;
    // A new thread inherits the signal mask of the thread that created it.
    // An app that starts guest processes from a GCD worker hands every guest
    // thread a mask with SIGUSR1 blocked (Darwin workqueue threads block all
    // asynchronous signals), and fork() passes it on. Then the SIGUSR1 that
    // delivers a guest signal never interrupts a blocking host read, write,
    // accept or flock: such a thread ignores SIGKILL and the exit safety
    // valve leaks it with its whole address space. Unblock it here so every
    // guest thread can be woken, whoever started it.
    sigset_t wake;
    sigemptyset(&wake);
    sigaddset(&wake, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &wake, NULL);
    update_thread_name();
    task_run_current();
    die("task_thread returned"); // above function call should never return
}

static pthread_attr_t task_thread_attr;
__attribute__((constructor)) static void create_attr() {
    pthread_attr_init(&task_thread_attr);
    pthread_attr_setdetachstate(&task_thread_attr, PTHREAD_CREATE_DETACHED);
}

// Dispose of a fully initialised task for which task_start failed. Unlike
// task_destroy (the final PID/struct teardown), this drops all owned resources.
// The task has never run, so there are no children or per-thread futex pipes.
void task_discard_unstarted(struct task *task) {
    lock(&pids_lock);
    lock(&task->general_lock);
    struct mm *mm = task->mm;
    struct fdtable *files = task->files;
    struct fs_info *fs = task->fs;
    task->mm = NULL;
    task->mem = NULL;
    task->files = NULL;
    task->fs = NULL;
    unlock(&task->general_lock);
    unlock(&pids_lock);
    // Resource destructors may take other locks and need a live current/group.
    mm_release(mm);
    fdtable_release(files);
    fs_info_release(fs);
    lock(&pids_lock);
    // As do_exit: the slot emptied, then the queues and the list of threads
    // (which signal delivery walks under the sighand lock) changed under it.
    struct sighand *sighand = task_sighand_detach(task);
    if (sighand != NULL)
        lock(&sighand->lock);
    struct sigqueue *entry, *tmp;
    list_for_each_entry_safe(&task->queue, entry, tmp, queue) {
        list_remove(&entry->queue);
        sigqueue_free(task, entry);
    }
    struct tgroup *group = task->group;
    list_remove(&task->group_links);
    notify(&group->thread_left);
    bool group_dead = list_empty(&group->threads);
    // A signal sent to a new process before it was given up.
    if (group_dead)
        signal_group_flush(group);
    if (sighand != NULL) {
        unlock(&sighand->lock);
        sighand_release(sighand);
    }
    if (group_dead) {
        cpu_timers_free(group);
        task_leave_session(task);
        list_remove(&group->pgroup);
        cond_destroy(&group->child_exit);
        cond_destroy(&group->thread_left);
        cond_destroy(&group->stopped_cond);
        pthread_mutex_destroy(&group->lock.m);
        free(group);
    }
    cond_destroy(&task->pause);
    cond_destroy(&task->ptrace.cond);
    pthread_mutex_destroy(&task->ptrace.lock.m);
    pthread_mutex_destroy(&task->waiting_cond_lock.m);
    pthread_mutex_destroy(&task->general_lock.m);
    task_destroy(task);
    unlock(&pids_lock);
}

int task_start(struct task *task) {
    native_offload_freeze_registry();
    int err = pthread_create(&task->thread, &task_thread_attr, task_thread, task);
    if (err != 0)
        return err == EAGAIN ? _EAGAIN : _ENOMEM;
    return 0;
}

int_t sys_sched_yield() {
    STRACE("sched_yield()");
    sched_yield();
    return 0;
}

void update_thread_name() {
    char name[16]; // As long as Linux will let us make this
    snprintf(name, sizeof(name), "-%d", current->pid);
    size_t pid_width = strlen(name);
    size_t name_width = snprintf(name, sizeof(name), "%s", current->comm);
    sprintf(name + (name_width < sizeof(name) - 1 - pid_width ? name_width : sizeof(name) - 1 - pid_width), "-%d", current->pid);
    platform_set_thread_name(name);
}
