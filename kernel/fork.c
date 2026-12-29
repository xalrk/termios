#include <time.h>
#include <stddef.h>
#include "debug.h"
#include "kernel/task.h"
#include "kernel/seccomp.h"
#include "fs/fd.h"
#include "kernel/calls.h"
#include "fs/tty.h"
#include "kernel/mm.h"
#include "kernel/ptrace.h"

// Architecture-specific register access for fork/clone
#if defined(GUEST_ARM64)
#define CPU_SP(cpu) ((cpu).sp)
#define CPU_RETVAL(cpu) ((cpu).regs[0])
#else
#define CPU_SP(cpu) ((cpu).esp)
#define CPU_RETVAL(cpu) ((cpu).eax)
#endif

#define CSIGNAL_ 0x000000ff
#define CLONE_VM_ 0x00000100
#define CLONE_FS_ 0x00000200
#define CLONE_FILES_ 0x00000400
#define CLONE_SIGHAND_ 0x00000800
#define CLONE_PTRACE_ 0x00002000
#define CLONE_VFORK_ 0x00004000
#define CLONE_PARENT_ 0x00008000
#define CLONE_THREAD_ 0x00010000
#define CLONE_NEWNS_ 0x00020000
#define CLONE_SYSVSEM_ 0x00040000
#define CLONE_SETTLS_ 0x00080000
#define CLONE_PARENT_SETTID_ 0x00100000
#define CLONE_CHILD_CLEARTID_ 0x00200000
#define CLONE_DETACHED_ 0x00400000
#define CLONE_UNTRACED_ 0x00800000
#define CLONE_CHILD_SETTID_ 0x01000000
#define CLONE_NEWCGROUP_ 0x02000000
#define CLONE_NEWUTS_ 0x04000000
#define CLONE_NEWIPC_ 0x08000000
#define CLONE_NEWUSER_ 0x10000000
#define CLONE_NEWPID_ 0x20000000
#define CLONE_NEWNET_ 0x40000000
#define CLONE_IO_ 0x80000000
#define CLONE_NEWTIME_ 0x00000080 // unshare only: clone has the exit signal there
#define IMPLEMENTED_FLAGS (CLONE_VM_|CLONE_FILES_|CLONE_FS_|CLONE_SIGHAND_|CLONE_SYSVSEM_|CLONE_VFORK_|CLONE_THREAD_|\
        CLONE_SETTLS_|CLONE_CHILD_SETTID_|CLONE_PARENT_SETTID_|CLONE_CHILD_CLEARTID_|CLONE_DETACHED_|\
        CLONE_PARENT_|CLONE_UNTRACED_|CLONE_PTRACE_|CLONE_IO_)

static struct tgroup *tgroup_copy(struct tgroup *old_group) {
    struct tgroup *group = malloc(sizeof(struct tgroup));
    if (group == NULL)
        return NULL;
    *group = *old_group;
    list_init(&group->threads);
    list_add(&old_group->pgroup, &group->pgroup);
    list_add(&old_group->session, &group->session);
    if (group->tty) {
        lock(&group->tty->lock);
        group->tty->refcount++;
        unlock(&group->tty->lock);
    }
    group->itimer = NULL;
    // The CPU time starts anew, the limit on it stays.
    group->cpu_itimers[0] = group->cpu_itimers[1] = group->cpu_limit = NULL;
    // POSIX timers are not inherited across fork
    for (int i = 0; i < TIMERS_MAX; i++) {
        group->posix_timers[i] = (struct posix_timer) {};
    }
    group->doing_group_exit = false;
    group->continued = group->continued_untold = false;
    group->child_subreaper = false;
    group->rt_queued = 0;
    group->uses_async = false;
    // A child starts with nothing pending, as on Linux.
    group->shared_pending = 0;
    list_init(&group->shared_queue);
    // A new process starts at no CPU time, and with no children's.
    group->ended_cpu_time = (struct cpu_time) {0};
    group->children_cpu_time = (struct cpu_time) {0};
    group->max_resident = group->children_max_resident = 0;
    group->detached_threads = 0;
    group->reaped = false;
    cond_init(&group->child_exit);
    cond_init(&group->thread_left);
    group->exec_ending_threads = false;
    cond_init(&group->stopped_cond);
    lock_init(&group->lock);
    cpu_limit_set(group);
    lock_init(&group->timers_lock);
    return group;
}

static int copy_task(struct task *task, dword_t flags, addr_t stack, addr_t ptid_addr, addr_t tls_addr, addr_t ctid_addr) {
    task->vfork = NULL;
    if (stack != 0)
        CPU_SP(task->cpu) = stack;

    int err;
    struct sighand *sighand = NULL;
    struct fs_info *fs = NULL;
    struct fdtable *files = NULL;
    struct mm *mm = task->mm;
    if (flags & CLONE_VM_) {
        mm_retain(mm);
    } else {
        task_set_mm(task, mm_copy(mm));
    }

    if (flags & CLONE_FILES_) {
        task->files->refcount++;
    } else {
        struct fdtable *copy = fdtable_copy(task->files);
        if (IS_ERR(copy)) {
            err = PTR_ERR(copy);
            goto fail_free_mem;
        }
        task->files = copy;
    }

    err = _ENOMEM;
    if (flags & CLONE_FS_) {
        task->fs->refcount++;
    } else {
        struct fs_info *copy = fs_info_copy(task->fs);
        if (copy == NULL)
            goto fail_free_files;
        task->fs = copy;
    }

    if (flags & CLONE_SIGHAND_) {
        task->sighand->refcount++;
    } else {
        struct sighand *copy = sighand_copy(task->sighand);
        if (copy == NULL)
            goto fail_free_fs;
        task->sighand = copy;
    }

    // Linux keeps sigaltstack state per thread. fork-style children inherit the
    // parent's alternate stack, but clone(CLONE_VM) children (normal pthreads,
    // including Go M threads) start with it disabled unless CLONE_VFORK is used.
    if ((flags & CLONE_VM_) && !(flags & CLONE_VFORK_)) {
        task->altstack = 0;
        task->altstack_size = 0;
    }

    // Everything that can fail comes before the task joins a thread group:
    // the failure path below does not take it out again. (A bad
    // CLONE_PARENT_SETTID address left a freed task in group->threads,
    // where signal delivery and exit walk it.)
    if (flags & CLONE_SETTLS_) {
#if defined(GUEST_ARM64)
        // On ARM64, the TLS argument is the actual TLS pointer value (for TPIDR_EL0),
        // not a pointer to a descriptor structure.
        task->cpu.tls_ptr = tls_addr;
#else
        err = task_set_thread_area(task, tls_addr);
        if (err < 0)
            goto fail_free_sighand;
#endif
    }

    err = _EFAULT;
    if (flags & CLONE_CHILD_SETTID_)
        if (user_put_task(task, ctid_addr, task->pid))
            goto fail_free_sighand;
    if (flags & CLONE_PARENT_SETTID_)
        if (user_put(ptid_addr, task->pid))
            goto fail_free_sighand;
    if (flags & CLONE_CHILD_CLEARTID_)
        task->clear_tid = ctid_addr;
    task->exit_signal = flags & CSIGNAL_;

    struct tgroup *old_group = task->group;
    lock(&pids_lock);
    lock(&old_group->lock);
    // A caller that a group exit or another thread's execve is ending makes
    // nothing: a thread joining now would be missed by the SIGKILL that
    // ends the others, and run the old program on after the execve. As
    // Linux's copy_process with a fatal signal pending; the caller dies of
    // its SIGKILL on the way out.
    if (old_group->doing_group_exit || old_group->exec_ending_threads ||
            current->ended_by_exec || current->exiting) {
        unlock(&old_group->lock);
        unlock(&pids_lock);
        err = _EINTR;
        goto fail_free_sighand;
    }
    if (!(flags & CLONE_THREAD_)) {
        struct tgroup *group = tgroup_copy(old_group);
        if (group == NULL) {
            unlock(&old_group->lock);
            unlock(&pids_lock);
            err = _ENOMEM;
            goto fail_free_sighand;
        }
        task->group = group;
        task->group->leader = task;
        task->tgid = task->pid;
        task->parent_exec = old_group->exec_count;
        // CLONE_PARENT: a sister of the caller's process, not a child of it,
        // and as such its end is told as the caller's own is.
        struct task *parent = current->group->leader->parent;
        if ((flags & CLONE_PARENT_) && parent != NULL) {
            list_remove(&task->siblings);
            task->parent = parent;
            list_add_tail(&parent->children, &task->siblings);
            task->exit_signal = current->group->leader->exit_signal;
            task->parent_exec = current->group->leader->parent_exec;
        }
    }
    seccomp_inherit(task);
    // Signal delivery walks the threads under the sighand lock alone.
    lock(&task->sighand->lock);
    list_add(&task->group->threads, &task->group_links);
    unlock(&task->sighand->lock);
    unlock(&old_group->lock);
    unlock(&pids_lock);

    // remember to do CLONE_SYSVSEM
    return 0;

    // Others can find the task by its pid already: it is shown as ended
    // before what it has goes.
fail_free_sighand:
    sighand = task->sighand;
fail_free_fs:
    fs = task->fs;
fail_free_files:
    files = task->files;
fail_free_mem:
    lock(&pids_lock);
    lock(&task->general_lock);
    task->exiting = true;
    mm = task->mm;
    task->mm = NULL;
    task->mem = NULL;
    task->files = NULL;
    task->fs = NULL;
    unlock(&task->general_lock);
    task_sighand_detach(task);
    unlock(&pids_lock);
    if (sighand != NULL)
        sighand_release(sighand);
    if (fs != NULL)
        fs_info_release(fs);
    if (files != NULL)
        fdtable_release(files);
    mm_release(mm);
    return err;
}

#define CLONE_PIDFD_ 0x00001000
#define CLONE_NAMESPACES_ (CLONE_NEWNS_ | CLONE_NEWCGROUP_ | CLONE_NEWUTS_ | CLONE_NEWIPC_ | \
        CLONE_NEWUSER_ | CLONE_NEWPID_ | CLONE_NEWNET_)

// There is one namespace of each kind. The answer is that of a Linux built
// without others; who may not ask is told that first.
static int namespaces_refused(uint64_t flags) {
    if ((flags & CLONE_NAMESPACES_ & ~(uint64_t) CLONE_NEWUSER_) &&
            !(task_cap_effective(current) >> CAP_SYS_ADMIN_ & 1))
        return _EPERM;
    return _EINVAL;
}

int_t sys_unshare(dword_t flags) {
    STRACE("unshare(%#x)", flags);
    if (flags & ~(CLONE_THREAD_ | CLONE_FS_ | CLONE_SIGHAND_ | CLONE_VM_ | CLONE_FILES_ | CLONE_SYSVSEM_ |
                CLONE_NAMESPACES_ | CLONE_NEWTIME_))
        return _EINVAL;
    if (flags & (CLONE_NAMESPACES_ | CLONE_NEWTIME_))
        return namespaces_refused(flags);
    // Threads share these for good: only a process of one thread has them to
    // itself already.
    if (flags & (CLONE_THREAD_ | CLONE_SIGHAND_ | CLONE_VM_)) {
        lock(&pids_lock);
        bool alone = list_size(&current->group->threads) == 1 &&
            (!(flags & CLONE_SIGHAND_) || current->sighand->refcount == 1);
        unlock(&pids_lock);
        if (!alone)
            return _EINVAL;
    }
    if (flags & CLONE_FILES_) {
        // As on Linux, a table wider than fs.nr_open allows is not copied.
        fd_t limit = atomic_load(&nr_open);
        lock(&current->files->lock);
        bool wide = false;
        for (fd_t f = limit; (unsigned) f < current->files->size; f++)
            wide |= current->files->files[f] != NULL;
        unlock(&current->files->lock);
        if (wide)
            return _EMFILE;
    }
    if (flags & (CLONE_FS_ | CLONE_FILES_)) {
        int err = task_unshare(flags & CLONE_FILES_, flags & CLONE_FS_);
        if (err < 0)
            return err;
    }
    // (Semaphore adjustments are kept for each process, never shared.)
    return 0;
}

// clone3-only flags, above the 32 bits clone() can pass
#define CLONE_CLEAR_SIGHAND_ 0x100000000ULL
#define CLONE_INTO_CGROUP_ 0x200000000ULL

// The part clone() and clone3() share. flags holds clone3's 64-bit flags and
// the exit signal in CSIGNAL; pidfd_addr is where CLONE_PIDFD stores the pidfd.
static int_t do_clone(uint64_t flags, addr_t stack, addr_t ptid, addr_t tls, addr_t ctid, addr_t pidfd_addr) {
    if (flags & CLONE_NAMESPACES_)
        return namespaces_refused(flags);
    if ((dword_t) flags & ~CSIGNAL_ & ~(IMPLEMENTED_FLAGS | CLONE_PIDFD_)) {
        FIXME("unimplemented clone flags 0x%x", (dword_t) flags & ~CSIGNAL_ & ~IMPLEMENTED_FLAGS);
        return _EINVAL;
    }
    if ((flags & CLONE_PARENT_) && current->group->leader->parent == NULL)
        return _EINVAL; // init has none
    if (flags & CLONE_SIGHAND_ && !(flags & CLONE_VM_))
        return _EINVAL;
    if (flags & CLONE_THREAD_ && !(flags & CLONE_SIGHAND_))
        return _EINVAL;
    if ((flags & CLONE_PIDFD_) && (flags & (CLONE_THREAD_ | CLONE_DETACHED_)))
        return _EINVAL;

    struct task *task = task_create_(current);
    if (task == NULL)
        return _ENOMEM;
    int err = copy_task(task, flags, stack, ptid, tls, ctid);
    if (err < 0) {
        // FIXME: there is a window between task_create_ and task_destroy where
        // some other thread could get a pointer to the task.
        // FIXME: task_destroy doesn't free all aspects of the task, which
        // could cause leaks
        lock(&pids_lock);
        task_destroy(task);
        unlock(&pids_lock);
        return err;
    }
    CPU_RETVAL(task->cpu) = 0;
    if (flags & CLONE_CLEAR_SIGHAND_) {
        // Like Linux's flush_signal_handlers(): every handler goes back to
        // SIG_DFL, ignored signals stay ignored. The sighand is the child's
        // own copy (CLONE_SIGHAND is refused with this flag).
        for (int sig = 0; sig < NUM_SIGS; sig++) {
            struct sigaction_ *action = &task->sighand->action[sig];
            if (action->handler != SIG_IGN_)
                *action = (struct sigaction_) {.handler = SIG_DFL_};
        }
    }
    int_t pidfd = -1;
    if (flags & CLONE_PIDFD_) {
        // Made before the child runs, so it names the child even if the
        // child has already exited by the time the caller looks.
        pidfd = sys_pidfd_open(task->pid, 0);
        if (pidfd < 0 || user_put(pidfd_addr, pidfd)) {
            if (pidfd >= 0)
                f_close(pidfd);
            task_discard_unstarted(task);
            return pidfd < 0 ? pidfd : _EFAULT;
        }
    }

    struct vfork_info vfork;
    if (flags & CLONE_VFORK_) {
        lock_init(&vfork.lock);
        cond_init(&vfork.cond);
        vfork.done = false;
        task->vfork = &vfork;
    }

    // task might be destroyed by the time we finish, so save the pid
    pid_t pid = task->pid;

    if (current->ptrace.traced) {
        current->ptrace.trap_event = PTRACE_EVENT_FORK_;
        send_signal(current, SIGTRAP_, SIGINFO_NIL);
    }

    int start_err = task_start(task);
    if (start_err < 0) {
        if (pidfd >= 0)
            f_close(pidfd);
        if (flags & CLONE_VFORK_) {
            task->vfork = NULL;
            cond_destroy(&vfork.cond);
        }
        task_discard_unstarted(task);
        if (flags & CLONE_VFORK_)
            pthread_mutex_destroy(&vfork.lock.m);
        return start_err;
    }

    if (flags & CLONE_VFORK_) {
        lock(&vfork.lock);
        // Until the child execs or exits, or a signal is to end this
        // process (Linux's killable wait), looked for at each slice.
        while (!vfork.done) {
            struct timespec slice = {0, 100 * 1000000};
            wait_for_ignore_signals(&vfork.cond, &vfork.lock, &slice);
            if (vfork.done || !signal_fatal_pending())
                continue;
            // The child must let go of vfork, which is on this stack, before
            // it goes: vfork_notify drops it under the child's general_lock.
            unlock(&vfork.lock);
            lock(&pids_lock);
            struct task *child = pid_get_task_zombie(pid);
            if (child != NULL) {
                lock(&child->general_lock);
                if (child->vfork == &vfork)
                    child->vfork = NULL;
                unlock(&child->general_lock);
            }
            unlock(&pids_lock);
            lock(&vfork.lock);
            break;
        }
        // The child let go of vfork when it set done (vfork_notify), and it
        // is not looked at again: by now the child may have been reaped.
        unlock(&vfork.lock);
        cond_destroy(&vfork.cond);
    }

    return pid;
}

dword_t sys_clone(dword_t flags, addr_t stack, addr_t ptid, addr_t tls, addr_t ctid) {
    STRACE("clone(0x%x, 0x%x, 0x%x, 0x%x, 0x%x)", flags, stack, ptid, tls, ctid);
    // clone() has one pointer for both the parent's tid and the pidfd.
    if ((flags & CLONE_PIDFD_) && (flags & CLONE_PARENT_SETTID_))
        return _EINVAL;
    return do_clone(flags, stack, ptid, tls, ctid, ptid);
}

struct clone_args_ {
    qword_t flags;
    qword_t pidfd;
    qword_t child_tid;
    qword_t parent_tid;
    qword_t exit_signal;
    qword_t stack;
    qword_t stack_size;
    qword_t tls;
    qword_t set_tid;
    qword_t set_tid_size;
    qword_t cgroup;
};

// Sizes of the published struct clone_args versions: 64 (Linux 5.3), 80 (adds
// set_tid and set_tid_size, 5.5) and 88 (adds cgroup, 5.7).
#define CLONE_ARGS_SIZE_VER0 64
#define CLONE_ARGS_SIZE_VER2 88

dword_t sys_clone3(addr_t args_addr, size_t size) {
    STRACE("clone3(%#llx, %llu)", (unsigned long long)args_addr, (unsigned long long)size);

    // As Linux's copy_struct_from_user: smaller than the first version is
    // EINVAL; a newer, larger struct is fine as long as everything this
    // kernel does not know is zero, else E2BIG.
    if (size < CLONE_ARGS_SIZE_VER0)
        return _EINVAL;
    if (size > PAGE_SIZE)
        return _E2BIG;
    struct clone_args_ args = {};
    size_t known = size < sizeof(args) ? size : sizeof(args);
    if (user_read(args_addr, &args, known))
        return _EFAULT;
    for (size_t off = known; off < size; off++) {
        char byte;
        if (user_get(args_addr + off, byte))
            return _EFAULT;
        if (byte != 0)
            return _E2BIG;
    }

    // clone3_args_valid(). The pidfd, child_tid and parent_tid words are only
    // used with their flags (glibc fills them in regardless).
    uint64_t flags = args.flags;
    if (flags & ~(0xffffffffULL | CLONE_CLEAR_SIGHAND_ | CLONE_INTO_CGROUP_))
        return _EINVAL;
    if (flags & (CLONE_DETACHED_ | CSIGNAL_))
        return _EINVAL;
    if ((flags & CLONE_SIGHAND_) && (flags & CLONE_CLEAR_SIGHAND_))
        return _EINVAL;
    if (args.exit_signal & ~(uint64_t) CSIGNAL_ || args.exit_signal >= NUM_SIGS)
        return _EINVAL;
    if ((flags & (CLONE_THREAD_ | CLONE_PARENT_)) && args.exit_signal != 0)
        return _EINVAL;
    if ((args.stack == 0) != (args.stack_size == 0))
        return _EINVAL;
    if (args.set_tid_size > 32 /* MAX_PID_NS_LEVEL */ ||
            (args.set_tid == 0) != (args.set_tid_size == 0))
        return _EINVAL;
    // Choosing the child's pid needs CAP_CHECKPOINT_RESTORE on Linux; iSH
    // cannot choose pids at all, so it refuses as for an unprivileged caller.
    if (args.set_tid_size != 0)
        return _EPERM;
    // There are no cgroup2 directories to name, so no descriptor is one.
    if (flags & CLONE_INTO_CGROUP_)
        return _EBADF;

    // clone3 takes the lowest address and size of the stack; clone wants
    // the initial stack pointer.
    addr_t stack = (addr_t) (args.stack + args.stack_size);
    return do_clone((flags & ~CLONE_INTO_CGROUP_) | args.exit_signal, stack,
            (addr_t) args.parent_tid, (addr_t) args.tls, (addr_t) args.child_tid,
            (addr_t) args.pidfd);
}

dword_t sys_fork() {
    return sys_clone(SIGCHLD_, 0, 0, 0, 0);
}

dword_t sys_vfork() {
    return sys_clone(CLONE_VFORK_ | CLONE_VM_ | SIGCHLD_, 0, 0, 0, 0);
}

void vfork_notify(struct task *task) {
    lock(&task->general_lock);
    if (task->vfork) {
        lock(&task->vfork->lock);
        task->vfork->done = true;
        notify(&task->vfork->cond);
        unlock(&task->vfork->lock);
        // The parent goes on as soon as it sees done, and the structure is
        // on its stack: drop it here, so that the parent need not touch this
        // task again.
        task->vfork = NULL;
    }
    unlock(&task->general_lock);
}
