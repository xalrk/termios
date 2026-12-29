#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "fs/proc.h"
#include "kernel/mm.h"
#include "kernel/futex.h"
#include "kernel/ptrace.h"
#include "kernel/pidfd.h"
#include "fs/fd.h"
#include "fs/tty.h"
#include "platform/platform.h"
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
#endif

static void halt_system(void);

// Weak default: overridden by main.c in CLI builds.
// In iOS/Xcode builds where main.c is not linked into libish.a,
// this no-op prevents an undefined symbol error.
__attribute__((weak)) void restore_termios(void) {}

// pids_lock held.
static void group_free_timers(struct tgroup *group) {
    if (group->itimer) {
        timer_free(group->itimer);
        group->itimer = NULL;
    }
    cpu_timers_free(group);
    // POSIX timers live inside the group, which reap frees: stop them
    // now so none fires into freed memory. posix_timer_callback stops
    // waiting for pids_lock (held here) once tgroup is cleared, so
    // timer_free's wait for a running callback ends.
    for (int i = 0; i < TIMERS_MAX; i++)
        posix_timer_free(&group->posix_timers[i]);
}

// sighand: the one the task's slot held, still referenced; NULL if none.
static bool exit_tgroup(struct task *task, struct sighand *sighand) {
    struct tgroup *group = task->group;
    // Signal delivery walks the threads under the sighand lock alone. Not
    // held past here: timer_free below waits for a timer callback, which
    // may be sending a signal under that lock.
    if (sighand != NULL)
        lock(&sighand->lock);
    list_remove(&task->group_links);
    notify(&group->thread_left);
    bool group_dead = list_empty(&group->threads);
    // The process's shared signals go with its last thread.
    if (group_dead)
        signal_group_flush(group);
    if (sighand != NULL)
        unlock(&sighand->lock);
    if (group_dead) {
        // don't need to lock the group since the only pointers to it come from:
        // - other threads' current->group, but there are none left thanks to that list_empty call
        // - locking pids_lock first, which do_exit did
        group_free_timers(group);

        // The group will be removed from its group and session by reap_if_zombie,
        // because fish tries to set the pgid to that of an exited but not reaped
        // task.
        // https://github.com/Microsoft/WSL/issues/2786
    }
    return group_dead;
}

// The interval timer signals the thread that called setitimer. That thread
// going first, with the process living on, left the timer firing into it
// after it was freed. Before the thread empties its sighand slot, hand the
// timer to a thread that stays (SIGALRM is a process signal: any will do):
// a SIGALRM sent through the emptied slot was dropped. pids_lock held.
static void itimer_hand_on(struct task *task) {
    struct tgroup *group = task->group;
    if (group->itimer == NULL)
        return;
    struct task *heir = NULL, *other;
    list_for_each_entry(&group->threads, other, group_links) {
        if (other == task)
            continue;
        if (heir == NULL || (heir->exiting && !other->exiting))
            heir = other;
    }
    if (heir != NULL)
        timer_retarget(group->itimer, task, heir);
}

void (*exit_hook)(struct task *task, int code) = NULL;

static void waitid_decode_status(struct siginfo_ *info);

// The GUEST_SHUTDOWN lines are diagnostics, not guest output: the CLI's
// printk goes to the guest's stderr, so print them only when
// ISH_TRACE_SHUTDOWN=1 is in the host environment.
static bool trace_shutdown(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ISH_TRACE_SHUTDOWN");
        on = e != NULL && strcmp(e, "1") == 0;
    }
    return on;
}

#ifdef GUEST_ARM64
extern void arm64_fusion_stats_dump_if_enabled(void);
extern void arm64_block_stats_dump_if_enabled(void);
#endif

// Caller holds pids_lock. Another live thread of the process, else the
// nearest ancestor process marked with PR_SET_CHILD_SUBREAPER, else init.
static struct task *find_new_parent(struct task *task) {
    struct task *new_parent;
    list_for_each_entry(&task->group->threads, new_parent, group_links) {
        if (!new_parent->exiting)
            return new_parent;
    }
    struct task *ancestor = task->group->leader != NULL ? task->group->leader->parent : NULL;
    for (unsigned depth = 0; ancestor != NULL && depth < 4096; depth++) {
        if (ancestor->pid == 1)
            break;
        if (ancestor->group != NULL && ancestor->group->child_subreaper && !ancestor->exiting &&
                !ancestor->group->doing_group_exit) {
            // A live thread of that process.
            list_for_each_entry(&ancestor->group->threads, new_parent, group_links) {
                if (!new_parent->exiting)
                    return new_parent;
            }
        }
        struct task *next = ancestor->group != NULL && ancestor->group->leader != NULL ?
            ancestor->group->leader->parent : ancestor->parent;
        if (next == ancestor)
            break;
        ancestor = next;
    }
    return pid_get_task(1);
}

// Caller holds pids_lock. A process group left with no parent that could
// continue it, with a stopped process in it: as POSIX has it, it is hung up
// and continued, or it would stay stopped for ever.
static void hang_up_orphaned_locked(pid_t_ pgid) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL || !pgrp_orphaned_locked(pgid))
        return;
    struct tgroup *tgroup;
    bool stopped = false;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        lock(&tgroup->lock);
        stopped |= tgroup->stopped;
        unlock(&tgroup->lock);
    }
    if (!stopped)
        return;
    send_group_signal_locked(pgid, SIGHUP_, SIGINFO_NIL);
    send_group_signal_locked(pgid, SIGCONT_, SIGINFO_NIL);
}

// Caller holds pids_lock: the children of task, a thread that has ended or
// is taken out of its process, go to new_parent.
static void reparent_children(struct task *task, struct task *new_parent) {
    struct task *child, *tmp;
    list_for_each_entry_safe(&task->children, child, tmp, siblings) {
        // An init that ends keeps its own: put back at the end of the list
        // walked here, they would come by again for ever.
        if (new_parent != task) {
            child->parent = new_parent;
            list_remove(&child->siblings);
            list_add_tail(&new_parent->children, &child->siblings);
        }
        // The signal the child's end was to send was the old process's choice.
        if (new_parent->group != task->group)
            child->exit_signal = SIGCHLD_;
        // As on Linux: the parent thread is gone, whoever adopts the child.
        // It is a kill() by the parent, which may not be allowed one any
        // more, or not yet.
        if (child->pdeathsig != 0)
            kill_process_locked(child, child->pdeathsig);
        // PTRACE_O_EXITKILL: a tracee does not outlive its tracer. One held
        // in a signal-delivery stop is let go, to take the SIGKILL.
        if (child->ptrace.traced && (child->ptrace.options & PTRACE_O_EXITKILL_)) {
            lock(&child->ptrace.lock);
            child->ptrace.stopped = false;
            notify(&child->ptrace.cond);
            unlock(&child->ptrace.lock);
            send_process_signal_locked(child, SIGKILL_, SIGINFO_NIL);
        } else if (child->ptrace.traced) {
            // Else it is let go and runs on untraced.
            lock(&child->ptrace.lock);
            child->ptrace.traced = false;
            child->ptrace.stopped = false;
            notify(&child->ptrace.cond);
            unlock(&child->ptrace.lock);
        }
        // The ended process may have been the shell of the child's group.
        if (new_parent->group != task->group && task_is_leader(child) &&
                child->group->pgid != task->group->pgid && child->group->sid == task->group->sid)
            hang_up_orphaned_locked(child->group->pgid);
    }
}

// Caller holds pids_lock, and is a thread of task's process that stays for
// now. Takes a thread that was told to end and did not
// (stuck in a host call, or in a wait no signal ends) out of its process,
// so that a group exit or an execve can go on without it: it leaves the
// list of threads and its sighand, gives up its files, and its children go
// to a thread that stays. Its host thread ends by itself when it next comes
// back from the kernel or into the run loop (it is marked exiting). Its mm
// is released by that host thread's cleanup, not here: it may still be using
// it (holding mem->lock in user_write).
static void detach_stuck_thread(struct task *task) {
    task->exiting = true;
    task_end_cpu_time(task);
    itimer_hand_on(task);
    // The list changes under the sighand lock too, which signal delivery
    // walks it with.
    struct sighand *stuck_sighand = task_sighand_detach(task);
    if (stuck_sighand != NULL)
        lock(&stuck_sighand->lock);
    list_remove(&task->group_links);
    if (stuck_sighand != NULL) {
        unlock(&stuck_sighand->lock);
        // Released by the thread's own cleanup: it may be asleep on this
        // lock (a pause, a sigtimedwait), and would wake in freed memory.
        task->sighand_release_deferred = stuck_sighand;
    }
    notify(&task->group->thread_left);
    // [T-ish-mem-uaf-user-write / T-ish-mm-leak-refcount-handoff]
    // DO NOT mm_release() a stuck thread's mm HERE. This thread
    // is, by definition, still running inside an uninterruptible
    // host syscall (e.g. sys_read → user_write blocked on a
    // pipe) and may still hold mem->lock and be about to
    // dereference task->mem. Freeing the mm now is a
    // use-after-free (EXC_BAD_ACCESS at 0x38 = offsetof(struct
    // mem, lock)). So keep task->mm/task->mem intact for now, but
    // DEFER the release to this thread's own pthread cleanup
    // handler (task_run_current), which runs only after the
    // thread has left the read_wrlock critical section — so it
    // both avoids the UAF and, unlike the old "accept the leak"
    // path, actually reclaims the whole guest address space once
    // the host pthread finally terminates. If the thread instead
    // unblocks and re-enters do_exit(), that mm_release()s and
    // clears the flag, so cleanup won't double-free.
    task->mm_release_deferred = true;
    // The same goes for the task, its group, its table of files and its fs:
    // the thread may be about to look at any of them. They stay until its
    // host thread ends (task_detached_end); the files themselves are closed
    // by the caller, once pids_lock is dropped.
    task->detached = true;
    task->group->detached_threads++;
    vfork_notify(task); // whoever waits for it to end
    // In a trace stop, it ends (signal_delivery_stop).
    lock(&task->ptrace.lock);
    notify(&task->ptrace.cond);
    unlock(&task->ptrace.lock);
    // Its children would otherwise wait as zombies for a parent that no
    // wait() of the process looks at any more. The caller is the thread of
    // the process that stays (an execve's, or a group exit's, which passes
    // them on as it exits).
    reparent_children(task, current);
    // Nobody finds it any more: not by its id, nor as a child of its parent,
    // which may be gone before it. A leader stands for the process until that
    // is reaped (release_zombie).
    if (!task_is_leader(task))
        task_unlink(task);
}

// pids_lock held: what the last host thread that could look at a reaped
// process's group leaves.
static void group_free(struct tgroup *group) {
    cond_destroy(&group->child_exit);
    cond_destroy(&group->thread_left);
    free(group);
}

void task_detached_end(struct task *task) {
    struct fdtable *files = task->files;
    struct fs_info *fs = task->fs;
    lock(&pids_lock);
    task->files = NULL;
    task->fs = NULL;
    unlock(&pids_lock);
    if (files != NULL)
        fdtable_release_given_up(files);
    if (fs != NULL)
        fs_info_release(fs);
    mem_close_unmapped_files();
    for (int i = 0; i < 2; i++) {
        if (task->futex_pipe[i] != -1)
            close(task->futex_pipe[i]);
        task->futex_pipe[i] = -1;
    }

    lock(&pids_lock);
    struct sigqueue *entry, *tmp;
    list_for_each_entry_safe(&task->queue, entry, tmp, queue) {
        list_remove(&entry->queue);
        sigqueue_free(task, entry);
    }
    struct tgroup *group = task->group;
    struct task *leader = group->leader;
    // A timer that a call still under way set since signals this thread.
    itimer_hand_on(task);
    if (list_empty(&group->threads))
        group_free_timers(group);
    // From here on a leader is one that has ended, for its process to reap.
    task->detached = false;
    current = NULL;
    bool last = --group->detached_threads == 0 && group->reaped;
    if (task != leader)
        task_free(task);
    if (last) {
        // What a call that was still under way gave the group since.
        task_leave_session(leader);
        list_remove_safe(&group->pgroup);
        group_free(group);
        task_free(leader);
    }
    unlock(&pids_lock);
}

// Wakes the threads of group other than the caller that have not started
// their exit, three times 50 ms apart, so that one in a host call leaves
// it; then detaches those still there (detach_stuck_thread). Returns how
// many were detached. Called and returns with pids_lock held; drops it
// while it waits, and while it closes their files. Stops early, detaching
// nothing, when stop is set.
static int end_stuck_threads(struct tgroup *group, _Atomic bool *stop) {
    struct task *task;
    // Don't use pthread_cancel: it can corrupt malloc state if the thread
    // is cancelled inside malloc/free.
    for (int attempt = 0; attempt < 3; attempt++) {
        int still_alive = 0;
        list_for_each_entry(&group->threads, task, group_links) {
            if (task != current && !task->exiting) {
                still_alive++;
                cpu_poke(&task->cpu);
                if (task->thread)
                    pthread_kill(task->thread, SIGUSR1);
            }
        }
        if (still_alive == 0)
            return 0;
        unlock(&pids_lock);
        struct timespec ts = {0, 50 * 1000000L};  // 50ms
        nanosleep(&ts, NULL);
        lock(&pids_lock);
        if (stop != NULL && *stop)
            return 0;
    }
    int detached = 0;
    for (;;) {
        struct task *stuck = NULL;
        list_for_each_entry(&group->threads, task, group_links) {
            if (task != current && !task->exiting) {
                stuck = task;
                break;
            }
        }
        if (stuck == NULL)
            return detached;
        detach_stuck_thread(stuck);
        detached++;
        // A close may take pids_lock, or locks that others hold while they
        // wait for it. The thread may end meanwhile: hold its table.
        struct fdtable *files = stuck->files;
        if (files == NULL)
            continue;
        atomic_fetch_add(&files->refcount, 1);
        fdtable_give_up(files);
        unlock(&pids_lock);
        fdtable_release(files);
        lock(&pids_lock);
    }
}

// Frees an ended process, its leader and its group (pids_lock held): what
// reaping it leaves.
static void release_zombie(struct task *leader) {
    struct tgroup *group = leader->group;
    pidfd_notify_reaped(leader->pid);
    task_leave_session(leader);
    list_remove(&group->pgroup);
    if (group->detached_threads > 0) {
        // Host threads may still look at both (task_detached_end).
        group->reaped = true;
        task_unlink(leader);
        return;
    }
    group_free(group);
    task_destroy(leader);
}

noreturn void do_exit(int status) {
    // Files whose last mapping went in the call or fault that ends here:
    // this thread never returns to task_run_current, which closes them.
    mem_close_unmapped_files();
#ifdef GUEST_ARM64
    arm64_fusion_stats_dump_if_enabled();
    arm64_block_stats_dump_if_enabled();
#endif
    // If this thread was already taken out of its process by the safety valve,
    // just end the host thread: its cleanup handler gives up what the thread
    // still has, for which current must stay (task_run_tlb_cleanup).
    lock(&pids_lock);
    if (current->exiting) {
        unlock(&pids_lock);
        pthread_exit(NULL);
    }
    // Claim cleanup before slow reporting/teardown. The group-exit safety
    // valve must not unlink a thread that is already releasing its resources.
    current->exiting = true;
    bool last_thread = true;
    struct task *thread;
    list_for_each_entry(&current->group->threads, thread, group_links)
        last_thread &= thread->exiting;
    unlock(&pids_lock);

#ifdef ISH_JIT
    // Before mm teardown: recordings need live module/context metadata. Only
    // init writes the process-wide report, including exit() rather than just
    // exit_group(); child exits must not truncate the shared recording.
    if (current->pid == 1)
        jit_report();
#endif

    // Block SIGSEGV during exit to prevent cosmetic crashes from host
    // pthread stack unwinding (especially with many threads exiting at once).
    if (current->group->doing_group_exit) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGSEGV);
        sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_BLOCK, &set, NULL);
    }

    // has to happen before mm_release
    futex_exit_robust_list();

    // Unpublish under the same lock used by procfs before destroying mm
    // (OpenMinis 80e444f1). Keep release outside general_lock: memory teardown
    // may take other locks. Preserve our cleanup-handler ownership handoff.
    lock(&current->general_lock);
    struct mm *exiting_mm = current->mm;
    current->mm = NULL;
    current->mem = NULL;
    current->mm_release_deferred = false;
    unlock(&current->general_lock);
    // For ru_maxrss. Without waiting: a thread stuck in the host may have the
    // address space locked.
    uint64_t resident = exiting_mm != NULL && last_thread ? mm_resident_pages(exiting_mm, false) : 0;
    if (exiting_mm != NULL)
        mm_release(exiting_mm);
    if (current->files != NULL) {
        fdtable_release(current->files);
        current->files = NULL;
    }
    if (current->fs != NULL) {
        fs_info_release(current->fs);
        current->fs = NULL;
    }
    // Close per-thread futex wakeup pipe
    if (current->futex_pipe[0] != -1) {
        close(current->futex_pipe[0]);
        current->futex_pipe[0] = -1;
    }
    if (current->futex_pipe[1] != -1) {
        close(current->futex_pipe[1]);
        current->futex_pipe[1] = -1;
    }

    // sighand must be released below so it can be protected by pids_lock
    // since it can be accessed by other threads

    // the actual freeing needs pids_lock
    lock(&pids_lock);
    // save things that our parent might be interested in
    current->exit_code = status;
    // The thread's CPU time goes to the process's count of ended threads in
    // the same hold of pids_lock as it leaves the list of threads
    // (exit_tgroup, below), so that a process's time counts it once.
    task_end_cpu_time(current);
    seccomp_drop(current);
    if (resident > current->group->max_resident)
        current->group->max_resident = resident;
    // release the sighand (may already be NULL if another thread in the group
    // exited concurrently and released it, e.g. after safety-valve SIGUSR1)
    // A sender without pids_lock (a timer thread) may be adding to the queue
    // under the sighand's lock right now: empty the slot first, so a later
    // sender sees it gone, then empty the queue under that lock.
    // pids_lock -> sighand->lock is the order kill and /proc already use. No
    // exit starts with this lock held (receive_signal).
    itimer_hand_on(current);
    struct sighand *exit_sighand = task_sighand_detach(current);
    if (exit_sighand != NULL)
        lock(&exit_sighand->lock);
    struct sigqueue *sigqueue, *sigqueue_tmp;
    list_for_each_entry_safe(&current->queue, sigqueue, sigqueue_tmp, queue) {
        list_remove(&sigqueue->queue);
        sigqueue_free(current, sigqueue);
    }
    // The process's shared signals stay with it; those this thread could
    // have taken go to a thread that can, as Linux's exit_signals does.
    if (exit_sighand != NULL && !current->group->doing_group_exit)
        signal_retarget_exiting(current, exit_sighand);
    if (exit_sighand != NULL)
        unlock(&exit_sighand->lock);
    struct task *leader = current->group->leader;

    reparent_children(current, find_new_parent(current));

    bool group_dead = exit_tgroup(current, exit_sighand);
    if (exit_sighand != NULL)
        sighand_release(exit_sighand);
    // A parent that ignores SIGCHLD, or set SA_NOCLDWAIT, does not wait for
    // the process: it goes at once, as Linux's do_notify_parent decides.
    bool autoreap = false;
    if (group_dead) {
        // If already marked zombie by do_exit_group force path, skip
        if (leader->zombie)
            goto skip_zombie_notify;

        ipc_exit_group(current->group);

        // As on Linux, the end of a session leader hangs up the foreground
        // process group of its controlling terminal.
        struct tty *ctty = current->group->tty;
        if (ctty != NULL && current->group->sid == leader->pid) {
            lock(&ctty->lock);
            pid_t_ fg_group = ctty->fg_group;
            unlock(&ctty->lock);
            if (fg_group != 0)
                send_group_signal_locked(fg_group, SIGHUP_, SIGINFO_NIL);
            session_drop_tty(leader->pid);
        }

        // notify parent that we died
        struct task *parent = leader->parent;
        // A process is its leader: the last thread out of init's group need
        // not be init's first thread (java runs main on another thread), and
        // "reparenting" that group to pid 1 made init its own parent, so the
        // system never halted.
        if (parent == NULL && leader->pid != 1) {
            // Non-init process with no parent - try to find one
            // This can happen during reparenting or if parent exited first
            parent = pid_get_task(1); // Reparent to init
            if (parent != NULL)
                leader->parent = parent;
        }

        // The process's status, as wait reports it (reap_if_zombie): the
        // group exit's, else its leader's. The process is its leader, also
        // when another thread is the last to go.
        dword_t process_status = current->group->doing_group_exit ?
            current->group->group_exit_code : leader->exit_code;
        if (parent == NULL) {
            // init died
            if (trace_shutdown())
                printk("GUEST_SHUTDOWN: pid=%d leader=%d status=%d (no parent)\n",
                       current->pid, leader->pid, status);
            if (exit_hook != NULL)
                exit_hook(leader, process_status);
            halt_system();
        } else {
            leader->zombie = true;
            // Its end may leave its process group without a shell.
            if (parent->group->pgid != leader->group->pgid && parent->group->sid == leader->group->sid)
                hang_up_orphaned_locked(leader->group->pgid);
            notify(&parent->group->child_exit);
            // Wake any pidfd poller waiting on this pid.
            pidfd_notify_exit(leader->pid);
            // As Linux's do_notify_parent: the process's id, and CLD_EXITED,
            // CLD_KILLED or CLD_DUMPED with the exit code or signal, as
            // waitid gives them (the code was SI_KERNEL, with the raw wait
            // status, and the id the last thread's).
            struct siginfo_ info = {
                .child.pid = leader->pid,
                .child.uid = current->uid,
                .child.status = process_status,
                // The process's own time, every thread having ended.
                .child.utime = clock_from_ns(current->group->ended_cpu_time.user),
                .child.stime = clock_from_ns(current->group->ended_cpu_time.system),
            };
            waitid_decode_status(&info);
            // To the parent's process, as Linux's do_notify_parent. Not with
            // SIGCHLD ignored, which also ends the process unwaited for, as
            // SA_NOCLDWAIT does with the signal still sent. A traced process
            // is always left for its tracer.
            // A child may choose the signal, but not for a program its parent
            // has started since, which may have other ids.
            int exit_signal = leader->parent_exec == parent->group->exec_count ? leader->exit_signal : SIGCHLD_;
            if (exit_signal == SIGCHLD_ && !leader->ptrace.traced) {
                struct sigaction_ action = signal_child_action(parent);
                if (action.handler == SIG_IGN_ || (action.flags & SA_NOCLDWAIT_))
                    autoreap = true;
                if (action.handler == SIG_IGN_)
                    exit_signal = 0;
            }
            // clone takes any low byte, and one that is no signal is not sent.
            if (exit_signal > 0 && exit_signal < NUM_SIGS)
                send_process_signal_locked(parent, exit_signal, info);
        }

        if (parent != NULL && exit_hook != NULL)
            exit_hook(leader, process_status);
    skip_zombie_notify: ;
    }

    vfork_notify(current);
    struct task *self = current;
    // Normal exit has already released mm (no deferred cleanup ownership).
    // Once pids_lock is dropped, the parent can reap even a group leader and
    // free/reuse its struct before pthread cleanup runs. Never leave that
    // cleanup a dangling TLS pointer; non-leaders need the same handoff.
    current = NULL;
    if (self != leader)
        task_destroy(self);
    if (autoreap) {
        // Its waits find no child in it any more, and end with ECHILD when
        // it was the last.
        release_zombie(leader);
    }
    unlock(&pids_lock);

    pthread_exit(NULL);
}

// pids_lock held: the threads of group other than the caller.
static int other_threads_locked(struct tgroup *group) {
    int count = 0;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        if (task != current)
            count++;
    }
    return count;
}

noreturn void do_exit_group(int status) {
    // Leaked thread woke up after group already exited — bail silently.
    if (current->exiting)
        pthread_exit(NULL);
    struct tgroup *group = current->group;
    lock(&pids_lock);
    lock(&group->lock);
    // Ended by another thread's execve, not by a group exit: this thread
    // goes alone, and the process lives on in the new program.
    if (current->ended_by_exec && !group->doing_group_exit) {
        unlock(&group->lock);
        unlock(&pids_lock);
        do_exit(status);
    }
    bool is_group_leader = false;
    if (!group->doing_group_exit) {
        // In this order: a thread that sees the first without a lock ends
        // with the second (handle_interrupt).
        group->group_exit_code = status;
        group->doing_group_exit = true;
        is_group_leader = true;  // First thread to call exit_group
        // An execve waiting for the other threads stops waiting.
        notify(&group->thread_left);
    } else {
        status = group->group_exit_code;
    }

    // kill everyone else in the group
    int thread_count = 0;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        thread_count++;
        deliver_signal(task, SIGKILL_, SIGINFO_NIL);
        task->group->stopped = false;
        notify(&task->group->stopped_cond);
    }
    (void)is_group_leader;

    // Only the first thread (group leader) waits for others to exit
    // Other threads exit immediately to avoid deadlock
    if (is_group_leader && thread_count > 1) {
        unlock(&group->lock);

        // Wait for threads to exit (they're DETACHED so we can't join).
        // Each one notifies thread_left under pids_lock as it leaves the
        // group (exit_tgroup), so this wakes as the last one goes. (It looked
        // every 10ms, and every program with threads took 10ms more to end.)
        int max_wait_ms = 5000 + thread_count * 10;  // Scale with thread count
        if (max_wait_ms > 10000) max_wait_ms = 10000;  // Cap at 10s
        struct timespec start_time, deadline;
        clock_gettime(CLOCK_MONOTONIC, &start_time);
        deadline = start_time;
        deadline.tv_sec += max_wait_ms / 1000;
        deadline.tv_nsec += (max_wait_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }
        int last_remaining;
        while ((last_remaining = other_threads_locked(group)) > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            struct timespec left = timespec_subtract(deadline, now);
            if (!timespec_positive(left))
                break;
            wait_for_ignore_signals(&group->thread_left, &pids_lock, &left);
        }
        struct timespec end_time;
        clock_gettime(CLOCK_MONOTONIC, &end_time);
        struct timespec waited = timespec_subtract(end_time, start_time);
        int waited_ms = (int) (waited.tv_sec * 1000 + waited.tv_nsec / 1000000);

        if (last_remaining > 0) {
            // Threads are stuck in blocking syscalls and won't exit.
            printk("SAFETY-VALVE[exit]: pid=%d do_exit_group waited %dms, %d threads still stuck → force kill\n",
                   current->pid, waited_ms, last_remaining);
            // If threads are truly stuck in uninterruptible host syscalls,
            // we accept the leak rather than risking heap corruption: they
            // leave the thread group list, so that exit_tgroup() sees the
            // group as dead and notifies the parent.
            int leaked = end_stuck_threads(group, NULL);
            unlock(&pids_lock);
            if (leaked > 0)
                printk("SAFETY-VALVE[exit]: pid=%d leaked %d stuck host threads\n",
                       current->pid, leaked);
        } else {
            unlock(&pids_lock);
            // The threads have left the group, and touch nothing of it or of
            // the process any more; their remaining host teardown is their
            // TLB, their JIT scratch and their pthread.
            platform_release_thread_memory_pressure();
        }

        lock(&pids_lock);
        lock(&group->lock);
    }

    unlock(&group->lock);
    unlock(&pids_lock);

    do_exit(status);
}

// How long an execve waits for the threads it ends before it takes those
// still there out of the process: as long as a group exit waits, at most (a
// thread stuck in a host call must not hold it for ever).
#define EXEC_END_THREADS_MAX_MS 10000

bool exec_thread_ending(void) {
    lock(&pids_lock);
    bool ending = current->group->doing_group_exit || current->ended_by_exec;
    unlock(&pids_lock);
    return ending;
}

// pids_lock held, the other threads gone: an execve from a thread other
// than the first makes it the process's leader, with the process's id, as
// Linux's de_thread does. (It kept its own id, gettid() differed from
// getpid() in the new program, and the process went on as its first
// thread's, which had exited: /proc/PID refused it, and kill() checked that
// thread's ids.) Not for a leader that was taken out of the process while
// stuck in a host call, whose host thread may still use its task, nor a
// traced one.
static void exec_take_leader(void) {
    struct tgroup *group = current->group;
    struct task *leader = group->leader;
    if (leader == NULL || leader == current || !leader->exiting || leader->zombie || leader->detached ||
            leader->mm_release_deferred || leader->mm != NULL ||
            leader->ptrace.traced || current->ptrace.traced)
        return;
    pid_t_ tgid = leader->pid;
    pid_t_ tid = current->pid;
    struct pid *tgid_slot = pid_get(tgid);
    struct pid *tid_slot = pid_get(tid);
    if (tgid_slot == NULL || tid_slot == NULL || tgid_slot->task != leader || tid_slot->task != current)
        return;
    // Its children went to a thread that stays when it exited.
    if (!list_empty(&leader->children))
        reparent_children(leader, current);
    // The ids change hands: the process's id is this thread's, and the
    // thread's own goes with the old leader.
    tgid_slot->task = current;
    tid_slot->task = leader;
    current->pid = tgid;
    leader->pid = tid;
    // The leader's place among its parent's children.
    list_remove(&current->siblings);
    list_init(&current->siblings);
    current->parent = leader->parent;
    if (leader->parent != NULL)
        list_add_after(&leader->siblings, &current->siblings);
    list_remove(&leader->siblings);
    list_init(&leader->siblings);
    leader->parent = NULL;
    current->exit_signal = SIGCHLD_;
    current->start_ns = leader->start_ns;
    group->leader = current;
    task_destroy(leader);
}

int exec_end_other_threads(void) {
    struct tgroup *group = current->group;
    lock(&pids_lock);
    // A group exit, or another thread's execve, already under way ends this
    // thread too (Linux's de_thread gives EAGAIN).
    if (group->doing_group_exit || group->exec_ending_threads || current->ended_by_exec) {
        unlock(&pids_lock);
        return _EAGAIN;
    }
    if (other_threads_locked(group) == 0) {
        exec_take_leader();
        unlock(&pids_lock);
        return 0;
    }
    group->exec_ending_threads = true;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        if (task != current) {
            task->ended_by_exec = true;
            deliver_signal(task, SIGKILL_, SIGINFO_NIL);
        }
    }
    lock(&group->lock);
    group->stopped = false;
    notify(&group->stopped_cond);
    unlock(&group->lock);

    // Each thread that leaves notifies thread_left under pids_lock, as does
    // a group exit starting. No thread joins meanwhile: copy_task refuses
    // while exec_ending_threads is set.
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += EXEC_END_THREADS_MAX_MS / 1000;
    bool stuck_ended = false;
    while (other_threads_locked(group) > 0 && !group->doing_group_exit) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        struct timespec left = timespec_subtract(deadline, now);
        if (timespec_positive(left)) {
            wait_for_ignore_signals(&group->thread_left, &pids_lock, &left);
            continue;
        }
        if (!stuck_ended) {
            // The new program must never share the process with a thread of
            // the old one (it would run on under another sighand, and the
            // process's shared signal queue and thread list would be changed
            // under two locks). Those that did not end are taken out of the
            // process, as a group exit does with its stuck threads.
            int detached = end_stuck_threads(group, &group->doing_group_exit);
            if (detached > 0)
                printk("exec: pid=%d: %d thread(s) did not end in %d ms, detached\n",
                        current->pid, detached, EXEC_END_THREADS_MAX_MS);
            stuck_ended = true;
            continue;
        }
        // Those left had started their exit, which ends without waiting
        // for anything the guest does.
        struct timespec slice = {1, 0};
        wait_for_ignore_signals(&group->thread_left, &pids_lock, &slice);
    }
    group->exec_ending_threads = false;
    bool exiting = group->doing_group_exit;
    if (!exiting)
        exec_take_leader();
    unlock(&pids_lock);
    if (exiting)
        return _EAGAIN;
    return 0;
}

// always called from init process
// A task to stop: not the caller, and running on a host thread of its own.
// One that was set up and never started (a session the app was preparing)
// would wait for signals it never takes, and its thread field may be a copy
// of its parent's, which a host SIGTERM would hit.
static bool halt_target(struct task *task) {
    return task != NULL && task != current && __atomic_load_n(&task->started, __ATOMIC_ACQUIRE);
}

static int halt_count_tasks(void) {
    int n = 0;
    for (int i = 2; i <= MAX_PID; i++) {
        if (halt_target(pid_get_task(i)))
            n++;
    }
    return n;
}

// always called from init process, by do_exit with pids_lock held
static void halt_system(void) {
    for (int state = 0; state < 3; state++) {
        int tasks_found = 0;
        for (int i = 2; i <= MAX_PID; i++) {
            struct task *task = pid_get_task(i);
            // The caller can be any thread of init's group, not only pid 1.
            if (halt_target(task)) {
                tasks_found++;
                switch (state) {
                case 0:
                    deliver_signal(task, SIGTERM_, SIGINFO_NIL);
                    break;
                case 1:
                    deliver_signal(task, SIGKILL_, SIGINFO_NIL);
                    break;
                case 2:
                    pthread_kill(task->thread, SIGTERM);
                }
            }
        }
        if (tasks_found == 0 || state == 2)
            break;
        // Give them up to a second to exit. Wait without pids_lock: exiting
        // takes it, so holding it here - as this used to, through a whole
        // sleep(1) per state - kept every task signalled above from
        // finishing its exit, and a process that happened to be exiting when
        // init did (an officecli resident just closed) reached state 2, whose
        // host SIGTERM ended iSH with status 143 before the unmount below.
        for (int waited = 0; waited < 1000 && tasks_found != 0; waited += 10) {
            unlock(&pids_lock);
            struct timespec ts = {0, 10 * 1000000L};
            nanosleep(&ts, NULL);
            lock(&pids_lock);
            tasks_found = halt_count_tasks();
        }
        if (tasks_found == 0)
            break;
    }

    // unmount all filesystems
    lock(&mounts_lock);
    struct mount *mount, *tmp;
    list_for_each_entry_safe(&mounts, mount, tmp, mounts) {
        mount_remove(mount);
    }
    unlock(&mounts_lock);

    // Restore host terminal settings before exiting.
    // _exit() does not call atexit handlers, so we must do this explicitly.
    extern void restore_termios(void);
    restore_termios();

    if (trace_shutdown())
        printk("GUEST_SHUTDOWN: exiting host process\n");

    // Force exit the entire host process. Orphaned guest threads
    // (stuck in JIT loops after do_exit_group force cleanup) keep
    // the host process alive indefinitely. _exit is safe here since
    // init dying means we're shutting down completely.
    _exit(0);
}

dword_t sys_exit(dword_t status) {
    STRACE("exit(%d)\n", status);
    do_exit(status << 8);
}

dword_t sys_exit_group(dword_t status) {
    STRACE("exit_group(%d)\n", status);
    do_exit_group(status << 8);
}

#define WNOHANG_ (1 << 0)
#define WUNTRACED_ (1 << 1)
#define WEXITED_ (1 << 2)
#define WCONTINUED_ (1 << 3)
#define WNOWAIT_ (1 << 24)
#define __WNOTHREAD_ (1 << 29)
#define __WALL_ (1 << 30)
#define __WCLONE_ (1 << 31)

#define P_ALL_ 0
#define P_PID_ 1
#define P_PGID_ 2
#define P_PIDFD_ 3

// The most of a process and of the children it waited for (pids_lock held).
static uint64_t group_max_resident(struct tgroup *group) {
    return group->max_resident > group->children_max_resident ? group->max_resident : group->children_max_resident;
}

// returns false if the task cannot be reaped and true if the task was reaped
static bool reap_if_zombie(struct task *task, struct siginfo_ *info_out, struct rusage_ *rusage_out, int options) {
    if (!task->zombie)
        return false;
    lock(&task->group->lock);

    dword_t exit_code = task->exit_code;
    if (task->group->doing_group_exit)
        exit_code = task->group->group_exit_code;
    info_out->child.status = exit_code;

    // As Linux: the child's time and that of the children it waited for,
    // which go to the children's time of the process that waits (pids_lock
    // held, by do_wait).
    struct cpu_time time = task->group->ended_cpu_time;
    cpu_time_add(&time, task->group->children_cpu_time);
    if (!(options & WNOWAIT_))
        cpu_time_add(&current->group->children_cpu_time, time);
    uint64_t resident = group_max_resident(task->group);
    if (!(options & WNOWAIT_) && resident > current->group->children_max_resident)
        current->group->children_max_resident = resident;
    if (rusage_out != NULL)
        *rusage_out = rusage_from(time, resident);

    unlock(&task->group->lock);

    // WNOWAIT means don't destroy the child, instead leave it so it could be waited for again.
    if (options & WNOWAIT_)
        return true;

    release_zombie(task);
    return true;
}

static bool notify_if_stopped(struct task *task, struct siginfo_ *info_out, int options) {
    lock(&task->group->lock);
    dword_t exit_code = task->group->stopped ? task->group->group_exit_code : 0;
    if (exit_code != 0 && !(options & WNOWAIT_))
        task->group->group_exit_code = 0;
    unlock(&task->group->lock);
    if (exit_code == 0)
        return false;
    info_out->child.status = exit_code;
    return true;
}

// A process that a SIGCONT ended the stop of, once (WCONTINUED).
static bool notify_if_continued(struct task *task, struct siginfo_ *info_out, int options) {
    lock(&task->group->lock);
    bool continued = task->group->continued;
    if (continued && !(options & WNOWAIT_))
        task->group->continued = false;
    unlock(&task->group->lock);
    if (!continued)
        return false;
    info_out->child.status = 0xffff;
    return true;
}

static bool reap_if_needed(struct task *task, struct siginfo_ *info_out, struct rusage_ *rusage_out, int options) {
    assert(task_is_leader(task));
    if ((options & WUNTRACED_ && notify_if_stopped(task, info_out, options)) ||
        (options & WCONTINUED_ && !task->zombie && notify_if_continued(task, info_out, options))) {
        // As Linux's getrusage(RUSAGE_BOTH) of the child: its time so far
        // and its waited-for children's (pids_lock held, by do_wait).
        if (rusage_out != NULL) {
            struct cpu_time time = group_cpu_time(task->group);
            cpu_time_add(&time, task->group->children_cpu_time);
            *rusage_out = rusage_from(time, group_max_resident(task->group));
        }
        info_out->sig = SIGCHLD_;
        return true;
    }
    if (options & WEXITED_ && reap_if_zombie(task, info_out, rusage_out, options)) {
        info_out->sig = SIGCHLD_;
        return true;
    }
    lock(&task->ptrace.lock);
    if (task->ptrace.stopped && task->ptrace.signal) {
        // I had this code here because it made something work, but it's now
        // making GDB think we support events (we don't). I can't remember what
        // it fixed but until then commenting it out for now.
        info_out->child.status = /* task->ptrace.trap_event << 16 |*/ task->ptrace.signal << 8 | 0x7f;
        if (!(options & WNOWAIT_))
            task->ptrace.signal = 0;
        unlock(&task->ptrace.lock);
        return true;
    }
    unlock(&task->ptrace.lock);
    return false;
}

// Whether a wait with these options is for the child (pids_lock held). As on
// Linux, one whose end is not told with SIGCHLD is waited for with __WCLONE
// or __WALL only, and __WNOTHREAD leaves out the other threads' children. One
// that has ended will not stop or go on any more: a wait for that alone fails.
static bool wait_is_for(struct task *task, int options) {
    if (task->zombie && !(options & WEXITED_))
        return false;
    if ((options & __WNOTHREAD_) && task->parent != current)
        return false;
    if ((options & __WALL_) || task->ptrace.traced)
        return true;
    return (task->exit_signal != SIGCHLD_ && task->exit_signal != EXIT_SIGNAL_NONE) == !!(options & __WCLONE_);
}

int do_wait(int idtype, pid_t_ id, struct siginfo_ *info, struct rusage_ *rusage, int options) {
    if (idtype != P_ALL_ && idtype != P_PID_ && idtype != P_PGID_)
        return _EINVAL;
    if (options & ~(WNOHANG_|WUNTRACED_|WEXITED_|WCONTINUED_|WNOWAIT_|__WNOTHREAD_|__WALL_|__WCLONE_))
        return _EINVAL;

    lock(&pids_lock);
    int err;
    bool got_signal = false;

retry:
    ;
    if (idtype != P_PID_) {
        // look for a zombie child: a child of any thread of the process, as
        // on Linux (each thread keeps the children it forked)
        bool no_children = true;
        struct task *parent;
        list_for_each_entry(&current->group->threads, parent, group_links) {
            struct task *task;
            list_for_each_entry(&parent->children, task, siblings) {
                if (!task_is_leader(task))
                    continue;
                if (idtype == P_PGID_ && task->group->pgid != id)
                    continue;
                if (!wait_is_for(task, options))
                    continue;
                no_children = false;
                info->child.pid = task->pid;
                // Must be read before reap_if_needed: reaping runs
                // task_destroy, which memsets the task struct.
                info->child.uid = task->uid;
                if (reap_if_needed(task, info, rusage, options))
                    goto found_something;
            }
        }
        if (no_children) {
            err = _ECHILD;
            goto error;
        }
    } else {
        // check if this child is a zombie
        struct task *task = pid_get_task_zombie(id);
        err = _ECHILD;
        if (task == NULL || task->parent == NULL || task->parent->group != current->group)
            goto error;
        // A thread's id is no child's.
        if (!task_is_leader(task) || !wait_is_for(task, options))
            goto error;
        info->child.pid = id;
        info->child.uid = task->uid;
        if (reap_if_needed(task, info, rusage, options))
            goto found_something;
    }

    // WNOHANG leaves the info in an implementation-defined state. set the pid
    // to 0 so wait4 can pass that along correctly. Clear uid alongside it so a
    // "no child ready" result doesn't report the uid of a candidate we scanned.
    info->child.pid = 0;
    info->child.uid = 0;
    if (options & WNOHANG_) {
        info->sig = SIGCHLD_;
        goto found_something;
    }

    err = _EINTR;
    if (got_signal)
        goto error;

    // no matching zombie found, wait for one.
    // Use a bounded 1-second timeout to work around macOS condvar issues
    // (pthread_cond_wait can block forever under thread contention).
    current->blocking = true;
    {
        struct timespec waitpid_timeout = {.tv_sec = 1, .tv_nsec = 0};
        int wait_err = wait_for(&current->group->child_exit, &pids_lock, &waitpid_timeout);
        if (wait_err == _EINTR) {
            // Signal received during wait. A timeout is expected here: wait4
            // polls once per second to avoid host condvar stalls and must not
            // be reported to the guest as EINTR.
            got_signal = true;
        }
    }
    current->blocking = false;
    // [T-ish-leaked-thread-poll] Same hazard as poll_wait: a thread leaked by
    // do_exit_group's safety valve while it slept here would go on to rescan
    // current->group (freed) with pids_lock held. Bail out; `error` unlocks.
    if ((current->exiting || current->group == NULL)) {
        err = _EINTR;
        goto error;
    }
    goto retry;

    info->sig = SIGCHLD_;
found_something:
    unlock(&pids_lock);
    return 0;

error:
    unlock(&pids_lock);
    return err;
}

// Convert the raw wait(2) status word that do_wait produces into the
// (si_code, si_status) pair waitid(2) is specified to return. The encodings
// come from the places that write child.status:
//   sys_exit/sys_exit_group  do_exit(status << 8)   -> low byte 0
//   deliver SIGNAL_KILL      do_exit_group(sig)     -> low byte is the signal
//   deliver SIGNAL_STOP      sig << 8 | 0x7f
//   ptrace stop              signal << 8 | 0x7f
// Nothing in iSH sets the 0x80 core-dump bit today, so CLD_DUMPED is
// unreachable in practice; it is handled anyway so this stays correct if
// core dumps are ever implemented.
static void waitid_decode_status(struct siginfo_ *info) {
    dword_t status = info->child.status;
    info->sig = SIGCHLD_;
    if ((status & 0xff) == 0x7f) {
        // stopped: WIFSTOPPED, signal in the high byte
        info->code = CLD_STOPPED_;
        info->child.status = (status >> 8) & 0xff;
    } else if (status == 0xffff) {
        // continued: WIFCONTINUED. Nothing produces this yet (SIGCONT does not
        // set group_exit_code), but decode it so the case is not silently
        // misreported as an exit if WCONTINUED support lands.
        info->code = CLD_CONTINUED_;
        info->child.status = SIGCONT_;
    } else if ((status & 0x7f) != 0) {
        // terminated by a signal: WIFSIGNALED, signal in the low 7 bits
        info->code = (status & 0x80) ? CLD_DUMPED_ : CLD_KILLED_;
        info->child.status = status & 0x7f;
    } else {
        // normal exit: WIFEXITED, exit code in the high byte
        info->code = CLD_EXITED_;
        info->child.status = (status >> 8) & 0xff;
    }
}

dword_t sys_waitid(int_t idtype, pid_t_ id, addr_t info_addr, int_t options, addr_t rusage_addr) {
    STRACE("waitid(%d, %d, %#x, %#x)", idtype, id, info_addr, options);
    if (!(options & (WEXITED_ | WUNTRACED_ | WCONTINUED_)))
        return _EINVAL;
    if ((idtype == P_PID_ && id <= 0) || ((idtype == P_PGID_ || idtype == P_PIDFD_) && id < 0))
        return _EINVAL;
    if (idtype == P_PIDFD_) {
        bool nonblock;
        id = pidfd_get_pid(id, &nonblock);
        if (id < 0)
            return id == _ESRCH ? _ECHILD : id;
        idtype = P_PID_;
        if (nonblock && !(options & WNOHANG_)) {
            // Asked not to wait through the descriptor: EAGAIN, not 0.
            struct siginfo_ probe = {};
            int err = do_wait(P_PID_, id, &probe, NULL, options | WNOHANG_ | WNOWAIT_);
            if (err < 0)
                return err;
            if (probe.child.pid == 0)
                return _EAGAIN;
        }
    } else if (idtype == P_PGID_ && id == 0) {
        id = current->group->pgid;
    }
    struct siginfo_ info = {};
    struct rusage_ rusage = {};
    int_t res = do_wait(idtype, id, &info, &rusage, options);
    if (res < 0)
        return res;
    if (info.child.pid == 0) {
        // Nothing yet (WNOHANG): all zero.
        info = (struct siginfo_) {};
        return info_addr != 0 && user_put(info_addr, info) ? _EFAULT : 0;
    }
    // do_wait hands back the raw wait(2)-encoded status, which is what wait4
    // wants but not what waitid does: waitid must report the decoded value in
    // si_status and say which kind of event it was in si_code.
    waitid_decode_status(&info);
    if (rusage_addr != 0 && user_put(rusage_addr, rusage))
        return _EFAULT;
    if (info_addr != 0 && user_put(info_addr, info))
        return _EFAULT;
    return 0;
}

dword_t sys_wait4(pid_t_ id, addr_t status_addr, dword_t options, addr_t rusage_addr) {
    STRACE("wait4(%d, %#x, %#x, %#x)", id, status_addr, options, rusage_addr);
    if (options & (WNOWAIT_ | WEXITED_))
        return _EINVAL;
    if (id == INT32_MIN)
        return _ESRCH; // the group would have no number

    int idtype;
    if (id > 0)
        idtype = P_PID_;
    else if (id == -1)
        idtype = P_ALL_;
    else {
        idtype = P_PGID_;
        if (id == 0)
            id = current->group->pgid;
        else
            id = -id;
    }

    struct siginfo_ info = {.child.pid = 0xbaba};
    // A reaped, stopped or continued child fills this in; a traced one
    // leaves it as it is, and it is copied out either way.
    struct rusage_ rusage = {};
    int_t res = do_wait(idtype, id, &info, &rusage, options | WEXITED_);
    if (res < 0 || (res == 0 && info.child.pid == 0))
        return res;
    if (status_addr != 0 && user_put(status_addr, info.child.status))
        return _EFAULT;
    if (rusage_addr != 0 && user_put(rusage_addr, rusage))
        return _EFAULT;
    return info.child.pid;
}

dword_t sys_waitpid(pid_t_ pid, addr_t status_addr, dword_t options) {
    return sys_wait4(pid, status_addr, options, 0);
}
