#include <string.h>
#include <sys/stat.h>
#include "kernel/memory.h"
#include "kernel/calls.h"
#include "fs/proc.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/tty.h"
#include "kernel/fsnotify.h"
#include "kernel/fs.h"
#include "kernel/vdso.h"
#include "util/sync.h"
#include "platform/platform.h"

static void proc_pid_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->pid);
}

// The thread whose state a /proc/PID file shows (pids_lock held): the one
// named, or, when that is the first thread of a process and has ended while
// others run on, another thread of the process, as the process lives on
// (its memory, files and handlers are theirs). NULL for one that is gone or
// mid-exit, whose sighand or group may already be freed.
static struct task *proc_live_task(struct task *task) {
    if (task == NULL || task->group == NULL || task->zombie)
        return NULL;
    if (!task->exiting && task->sighand != NULL)
        return task;
    if (!task_is_leader(task))
        return NULL;
    struct task *thread;
    list_for_each_entry(&task->group->threads, thread, group_links) {
        if (!thread->exiting && thread->sighand != NULL)
            return thread;
    }
    return NULL;
}

static struct task *proc_get_task(struct proc_entry *entry) {
    lock(&pids_lock);
    struct task *task = proc_live_task(pid_get_task(entry->pid));
    if (task == NULL)
        unlock(&pids_lock);
    return task;
}
static void proc_put_task(struct task *UNUSED(task)) {
    unlock(&pids_lock);
}

// As proc_get_task, but also returns a process that has ended, for the files
// Linux still shows for one: stat and status. That is a zombie (its parent
// has not waited for it), and one on its way there, which a big address space
// makes long. Its signal, file, fs and memory state is gone or going, without
// pids_lock: with *ended set, none of it may be looked at. Its group stays
// until the parent reaps it, which needs pids_lock, held until proc_put_task.
static struct task *proc_get_task_or_ended(struct proc_entry *entry, bool *ended) {
    lock(&pids_lock);
    struct task *named = pid_get_task_zombie(entry->pid);
    struct task *task = proc_live_task(named);
    *ended = task == NULL && named != NULL && named->group != NULL &&
        (named->zombie || (named->exiting && task_is_leader(named)));
    if (*ended)
        task = named;
    if (task == NULL)
        unlock(&pids_lock);
    return task;
}

// Pages of the address space as Linux counts them for VmSize, VmData and
// VmStk: mapped pages plus the whole of each lazy reservation, committed or
// not (Linux counts MAP_NORESERVE mappings the same way). The resident count
// (stat's rss, statm's resident, VmRSS) is the written anonymous pages
// (P_CHARGED) and every mapped page of a file: which file pages have been
// touched is not known, so it is high for a large file mapping little read.
// The peak size is not known: there is no VmHWM or VmPeak.

static bool proc_vm_data_flags(unsigned flags) {
    return (flags & P_WRITE) && !(flags & (P_SHARED | P_GROWSDOWN));
}

// The end of the stretch from page on that is either all inside one
// reservation (*reserved) or in none.
static page_t proc_vm_stretch_end(struct mem *mem, page_t page, bool *reserved) {
    page_t end = MEM_PAGES;
    *reserved = false;
    for (struct mem_reservation *r = mem->reservations; r != NULL; r = r->next) {
        if (r->pages == 0)
            continue;
        if (page >= r->start && page - r->start < r->pages) {
            *reserved = true;
            return r->start + r->pages;
        }
        if (r->start > page && r->start < end)
            end = r->start;
    }
    return end;
}

// Counts them page by page, with mem->lock held for reading.
static void proc_vm_walk(struct mem *mem, struct mem_vm_counts *vm) {
    for (struct mem_reservation *r = mem->reservations; r != NULL; r = r->next) {
        vm->size += r->pages;
        if (proc_vm_data_flags(r->flags))
            vm->data += r->pages;
    }
    page_t page = 0, stretch_end = 0;
    bool reserved = false;
    mem_count_deferred(mem, vm); // never written, so in size and data only
    if (mem_pt_present(mem, page) == NULL)
        mem_next_present(mem, &page);
    while (page < MEM_PAGES) {
        if (page >= stretch_end)
            stretch_end = proc_vm_stretch_end(mem, page, &reserved);
        struct pt_entry *pt = mem_pt_present(mem, page);
        // Pages mapped inside a reservation are counted with it above.
        if (pt != NULL) {
            unsigned flags = pt_entry_flags(pt);
            if (page_in_memory(flags))
                vm->resident++;
            if (flags & P_LOCKED)
                vm->locked++;
        }
        if (pt != NULL && !reserved) {
            unsigned flags = pt_entry_flags(pt);
            vm->size++;
            if (flags & P_GROWSDOWN)
                vm->stack++;
            else if (proc_vm_data_flags(flags))
                vm->data++;
        }
        mem_next_present(mem, &page);
    }
}

// Called without pids_lock, with a reference on the mm. The reservation
// list is searched once per stretch of pages, not once per page. The walk
// takes a while in a big address space, and ps and top read stat, statm and
// status of every process again and again, so the last counts are kept and
// used again while mmu.changes has not moved: every change they follow is
// made under the write lock and moves it (struct mem), but for first writes
// to anonymous pages and mappings in free places, which move first_writes.
static void proc_vm_count_locked(struct mem *mem, struct mem_vm_counts *vm) {
    uint64_t changes = __atomic_load_n(&mem->mmu.changes, __ATOMIC_ACQUIRE);
    uint64_t first_writes = __atomic_load_n(&mem->first_writes, __ATOMIC_ACQUIRE);
    lock(&mem->vm_counts_lock);
    bool known = mem->vm_counts_changes == changes + 1 && mem->vm_counts_first_writes == first_writes;
    if (known)
        *vm = mem->vm_counts;
    unlock(&mem->vm_counts_lock);
    if (!known) {
        *vm = (struct mem_vm_counts) {0};
        proc_vm_walk(mem, vm);
        lock(&mem->vm_counts_lock);
        mem->vm_counts = *vm;
        mem->vm_counts_changes = changes + 1;
        mem->vm_counts_first_writes = first_writes;
        unlock(&mem->vm_counts_lock);
    }
}

static void proc_vm_count(struct mem *mem, struct mem_vm_counts *vm) {
    read_wrlock(&mem->lock);
    proc_vm_count_locked(mem, vm);
    read_wrunlock(&mem->lock);
}

uint64_t mm_resident_pages(struct mm *mm, bool wait) {
    struct mem_vm_counts vm;
    if (wait)
        read_wrlock(&mm->mem.lock);
    else if (!read_wrtrylock(&mm->mem.lock))
        return 0;
    proc_vm_count_locked(&mm->mem, &vm);
    read_wrunlock(&mm->mem.lock);
    return vm.resident;
}

// The address-space counts of a process, for stat and statm: the mm is
// taken under pids_lock and walked after it is dropped, as in status.
// Returns false for a process that is gone or has no address space.
static bool proc_task_vm(struct proc_entry *entry, struct mem_vm_counts *vm) {
    bool ended;
    struct task *task = proc_get_task_or_ended(entry, &ended);
    if (task == NULL)
        return false;
    lock(&task->general_lock);
    struct mm *mm = !ended && task->mm != NULL && task->mem != NULL ? task->mm : NULL;
    if (mm != NULL)
        mm_retain(mm);
    unlock(&task->general_lock);
    proc_put_task(task);
    if (mm == NULL)
        return false;
    proc_vm_count(&mm->mem, vm);
    mm_release(mm);
    return true;
}

// Whether a thread in a system call is waiting: the waits for polls, futexes,
// and children say so themselves (blocking), and the calls below can wait in
// the host. Any other is only passing through its call: shown as sleeping, it
// would be sent a signal before the wait that the signal is meant to end.
bool proc_task_waits(struct task *task) {
    if (task->blocking || task->in_handler)
        return true;
    if (!task->in_syscall)
        return false;
    switch (task->cpu.regs[8]) {
        case 25: case 32: // fcntl, flock
        case 56: case 63: case 64: case 65: case 66: // openat, read, write, readv, writev
        case 67: case 68: case 69: case 70: // pread64, pwrite64, preadv, pwritev
        case 71: case 82: case 83: // sendfile, fsync, fdatasync
        case 75: case 76: case 77: // vmsplice, splice, tee
        case 101: case 115: case 133: case 137: // nanosleep, clock_nanosleep, rt_sigsuspend, rt_sigtimedwait
        case 182: case 183: case 188: case 189: case 192: case 193: // message queues, semaphores
        case 202: case 203: case 206: case 207: case 211: case 212: // accept, connect, send and receive
        case 220: case 435: // clone, clone3: vfork
        case 242: case 243: case 269: // accept4, recvmmsg, sendmmsg
            return true;
    }
    return false;
}

// The state letter and name of /proc/PID/stat and status. Called with
// group->lock held. A thread is sleeping while it waits.
static const char *proc_task_state(struct task *task) {
    if (task->zombie)
        return "Z (zombie)";
    if (task->exiting)
        return "R (running)";
    if (task->group->stopped)
        return "T (stopped)";
    if (task->ptrace.stopped)
        return "t (tracing stop)";
    // A signal it is about to take has woken it already, as on Linux.
    if (proc_task_waits(task) && !task_signal_pending(task))
        return "S (sleeping)";
    return "R (running)";
}

// /proc/PID/stat, or with thread set /proc/PID/task/TID/stat: the thread's
// own CPU time and start time instead of its process's. As in status, the
// numbers are copied under the locks and printed after pids_lock, which
// every fork, exit and kill takes, is dropped; the address space is counted
// with no task lock held.
static int proc_stat_show(struct proc_entry *entry, struct proc_data *buf, bool thread) {
    struct mem_vm_counts vm = {0};
    proc_task_vm(entry, &vm);
    bool ended;
    struct task *task = proc_get_task_or_ended(entry, &ended);
    if (task == NULL)
        return _ESRCH;
    // pids_lock keeps task/sighand alive. Snapshot signals separately: signal
    // delivery holds sighand while writing a frame, and stack growth asks for
    // rlimit under group->lock. Holding group (or general) while acquiring
    // sighand reverses that order and can freeze all PID operations.
    uint32_t pending = 0, blocked = 0, ignored = 0, caught = 0;
    if (!ended) {
        lock(&task->sighand->lock);
        pending = task->pending & 0xffffffff;
        blocked = task->blocked & 0xffffffff;
        for (int sig = 1; sig < 32; sig++) {
            if (task->sighand->action[sig].handler == SIG_IGN_)
                ignored |= sig_mask(sig);
            else if (task->sighand->action[sig].handler != SIG_DFL_)
                caught |= sig_mask(sig);
        }
        unlock(&task->sighand->lock);
    }
    lock(&task->general_lock);
    lock(&task->group->lock);

    char comm[sizeof(task->comm)];
    memcpy(comm, task->comm, sizeof(comm));
    comm[sizeof(comm) - 1] = '\0';
    // A process reading its own stat is running, not in a system call.
    char state = task == current ? 'R' : proc_task_state(task)[0];
    pid_t_ ppid = task->parent ? task->parent->tgid : 0;
    pid_t_ pgid = task->group->pgid, sid = task->group->sid;
    struct tty *tty = task->group->tty;
    int tty_nr = tty ? dev_make(tty->driver->major, tty->num) : 0;
    int tty_pgrp = tty ? tty->fg_group : 0;
    // The CPU time of the whole process, as times() gives it, or of the
    // thread (pids_lock is held, from proc_get_task_or_ended: the threads
    // asked stay).
    struct cpu_time self = thread ? task_cpu_time(task) : group_cpu_time(task->group);
    struct cpu_time children = task->group->children_cpu_time;
    long threads = list_size(&task->group->threads);
    // The process's start time is its first thread's.
    uint64_t start_ns = thread ? task->start_ns : task->group->leader->start_ns;
    unsigned long stack_start = !ended && task->mm ? task->mm->stack_start : 0;
    int exit_signal = task->exit_signal;
    int nice = task->sched.nice;
    int policy = task->sched.policy;
    int rt_priority = task->sched.priority;
    // Addresses and the exit code are for those who may trace the process.
    addr_t start_brk = 0, arg_start = 0, arg_end = 0, env_start = 0, env_end = 0;
    dword_t exit_code = 0;
    if (task_may_access(task)) {
        if (!ended && task->mm != NULL) {
            start_brk = task->mm->start_brk;
            arg_start = task->mm->argv_start;
            arg_end = task->mm->argv_end;
            env_start = task->mm->env_start;
            env_end = task->mm->env_end;
        }
        if (task->zombie)
            exit_code = task->exit_code;
    } else {
        stack_start = 0;
    }

    unlock(&task->group->lock);
    unlock(&task->general_lock);
    proc_put_task(task);

    // The id named: the process's, also when another of its threads stands
    // in for a first thread that ended.
    proc_printf(buf, "%d ", entry->pid);
    proc_printf(buf, "(%.16s) ", comm);
    proc_printf(buf, "%c ", state);
    proc_printf(buf, "%d ", ppid);
    proc_printf(buf, "%d ", pgid);
    proc_printf(buf, "%d ", sid);
    proc_printf(buf, "%d ", tty_nr);
    proc_printf(buf, "%d ", tty_pgrp);
    proc_printf(buf, "%u ", 0); // flags

    // page faults (no data available)
    proc_printf(buf, "%lu ", 0l); // minor faults
    proc_printf(buf, "%lu ", 0l); // children minor faults
    proc_printf(buf, "%lu ", 0l); // major faults
    proc_printf(buf, "%lu ", 0l); // children major faults

    // In clock ticks.
    proc_printf(buf, "%llu ", (unsigned long long) clock_from_ns(self.user));
    proc_printf(buf, "%llu ", (unsigned long long) clock_from_ns(self.system));
    proc_printf(buf, "%lld ", (long long) clock_from_ns(children.user));
    proc_printf(buf, "%lld ", (long long) clock_from_ns(children.system));

    bool realtime = policy == SCHED_FIFO_ || policy == SCHED_RR_;
    proc_printf(buf, "%d ", realtime ? -1 - rt_priority : 20 + nice);
    proc_printf(buf, "%d ", nice);
    proc_printf(buf, "%ld ", threads);
    proc_printf(buf, "%ld ", 0l); // itimer value (deprecated, always 0)
    // Start time in clock ticks since boot.
    proc_printf(buf, "%llu ", (unsigned long long) clock_from_ns(start_ns));

    proc_printf(buf, "%llu ", (unsigned long long) vm.size << PAGE_BITS); // vsize
    proc_printf(buf, "%llu ", (unsigned long long) vm.resident); // rss
    proc_printf(buf, "%lu ", 0l); // rss limit

    // Fields that require debugger-only/kernel-internal address details.
    proc_printf(buf, "%lu ", 0l); // startcode
    proc_printf(buf, "%lu ", 0l); // endcode
    proc_printf(buf, "%lu ", stack_start);
    proc_printf(buf, "%lu ", 0l); // kstkesp
    proc_printf(buf, "%lu ", 0l); // kstkeip

    proc_printf(buf, "%lu ", (unsigned long) pending);
    proc_printf(buf, "%lu ", (unsigned long) blocked);
    proc_printf(buf, "%lu ", (unsigned long) ignored);
    proc_printf(buf, "%lu ", (unsigned long) caught);

    proc_printf(buf, "%lu ", 0l); // wchan (wtf)
    proc_printf(buf, "%lu ", 0l); // nswap
    proc_printf(buf, "%lu ", 0l); // cnswap
    proc_printf(buf, "%d ", exit_signal);
    proc_printf(buf, "%d ", 0); // processor
    proc_printf(buf, "%d ", realtime ? rt_priority : 0);
    proc_printf(buf, "%d ", policy);
    proc_printf(buf, "0 0 0 "); // time waited for disks, guest time, children's guest time
    proc_printf(buf, "0 0 "); // start and end of data
    proc_printf(buf, "%llu %llu %llu ", (unsigned long long) start_brk,
            (unsigned long long) arg_start, (unsigned long long) arg_end);
    proc_printf(buf, "%llu %llu ", (unsigned long long) env_start, (unsigned long long) env_end);
    proc_printf(buf, "%d\n", exit_code);
    return 0;
}

static int proc_pid_stat_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_stat_show(entry, buf, false);
}

static int proc_tid_stat_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_stat_show(entry, buf, true);
}

static void proc_print_mask(struct proc_data *buf, const char *name, sigset_t_ set) {
    proc_printf(buf, "%s:\t%016llx\n", name, (unsigned long long) set);
}

// Linux's bitmap format: groups of 32 bits in hex, highest first, separated
// by commas; the first group is only as wide as the bits it holds.
static void proc_print_cpu_mask(struct proc_data *buf, unsigned cpus) {
    unsigned groups = (cpus + 31) / 32;
    for (unsigned g = groups; g-- > 0;) {
        unsigned bits = cpus - g * 32 > 32 ? 32 : cpus - g * 32;
        uint32_t word = bits == 32 ? 0xffffffffu : (1u << bits) - 1;
        if (g == groups - 1)
            proc_printf(buf, "%0*x", (int) (bits + 3) / 4, word);
        else
            proc_printf(buf, ",%08x", word);
    }
}

// Every capability up to CAP_CHECKPOINT_RESTORE (40), as Linux gives root.

static int proc_pid_status_show(struct proc_entry *entry, struct proc_data *buf) {
    bool ended;
    struct task *task = proc_get_task_or_ended(entry, &ended);
    if (task == NULL)
        return _ESRCH;
    // Everything is copied first and printed after pids_lock is dropped.
    // Same lock order as stat: a signal snapshot under sighand->lock alone,
    // then general_lock (comm, mm) and group->lock. pids_lock, held from
    // proc_get_task, keeps the task and its group from being freed. A zombie
    // has no signal, fs, file or memory state left: as on Linux, its masks
    // are empty and Umask and the Vm lines are left out.
    sigset_t_ pending = 0, shared = 0, blocked = 0, ignored = 0, caught = 0;
    unsigned long queued = 0;
    if (!ended) {
        lock(&task->sighand->lock);
        pending = task->pending;
        blocked = task->blocked;
        for (int sig = 1; sig < NUM_SIGS; sig++) {
            if (task->sighand->action[sig].handler == SIG_IGN_)
                ignored |= sig_mask(sig);
            else if (task->sighand->action[sig].handler != SIG_DFL_)
                caught |= sig_mask(sig);
        }
        queued = list_size(&task->queue) + list_size(&task->group->shared_queue);
        shared = __atomic_load_n(&task->group->shared_pending, __ATOMIC_RELAXED);
        unlock(&task->sighand->lock);
    }

    bool has_umask = !ended && task->fs != NULL;
    mode_t_ umask = 0;
    if (has_umask) {
        struct fs_info *fs = task->fs; // read once, as in proc_fs_readlink
        lock(&fs->lock);
        umask = fs->umask;
        unlock(&fs->lock);
    }

    char comm[sizeof(task->comm)];
    struct mem_vm_counts vm = {0};
    lock(&task->general_lock);
    memcpy(comm, task->comm, sizeof(comm));
    comm[sizeof(comm) - 1] = '\0';
    // The address space is walked after pids_lock is dropped: a big one
    // takes a while, and pids_lock stops every fork, exit and kill.
    struct mm *mm = !ended && task->mm != NULL && task->mem != NULL ? task->mm : NULL;
    if (mm != NULL)
        mm_retain(mm);
    unlock(&task->general_lock);
    bool has_mm = mm != NULL;

    lock(&task->group->lock);
    // A process reading its own status is running, not in a system call.
    const char *state = task == current ? "R (running)" : proc_task_state(task);
    rlim_t_ sigpending_limit = task->group->limits[RLIMIT_SIGPENDING_].cur;
    unlock(&task->group->lock);

    // The id named (see stat).
    pid_t_ pid = entry->pid, tgid = task->tgid;
    pid_t_ ppid = task->parent != NULL ? task->parent->tgid : 0;
    pid_t_ tracer = task->ptrace.traced ? ppid : 0;
    pid_t_ pgid = task->group->pgid, sid = task->group->sid;
    uid_t_ uid = task->uid, euid = task->euid, suid = task->suid, fsuid = task->fsuid;
    uid_t_ gid = task->gid, egid = task->egid, sgid = task->sgid, fsgid = task->fsgid;
    bool no_new_privs = task->no_new_privs;
    int seccomp_mode = task->seccomp_mode;
    unsigned seccomp_filters = seccomp_filter_count(task);
    uint64_t cap_ambient = task_cap_ambient(task);
    uint64_t cap_inheritable = task->cap_inheritable, cap_permitted = task_cap_permitted(task);
    uint64_t cap_effective = task_cap_effective(task), cap_bounding = CAP_FULL_SET_ & ~task->cap_bset_dropped;
    unsigned ngroups = task->ngroups < MAX_GROUPS ? task->ngroups : MAX_GROUPS;
    uid_t_ groups[MAX_GROUPS];
    memcpy(groups, task->groups, ngroups * sizeof(groups[0]));
    unsigned long threads = list_size(&task->group->threads);
    // As in the fd directory: retain the table, drop pids_lock, then take
    // files->lock, since other paths take them in the opposite order.
    struct fdtable *files = ended ? NULL : fdtable_retain_task(task);
    proc_put_task(task);
    unsigned fdsize = 0;
    if (files != NULL) {
        lock(&files->lock);
        fdsize = files->size;
        unlock(&files->lock);
        fdtable_release(files);
    }
    if (mm != NULL) {
        proc_vm_count(&mm->mem, &vm);
        mm_release(mm);
    }

    proc_printf(buf, "Name:\t");
    for (const char *c = comm; *c; c++) {
        if (*c == '\n')
            proc_printf(buf, "\\n");
        else if (*c == '\\')
            proc_printf(buf, "\\\\");
        else
            proc_printf(buf, "%c", *c);
    }
    proc_printf(buf, "\n");
    if (has_umask)
        proc_printf(buf, "Umask:\t%04o\n", umask & 0777);
    proc_printf(buf, "State:\t%s\n", state);
    proc_printf(buf, "Tgid:\t%d\n", tgid);
    proc_printf(buf, "Ngid:\t0\n");
    proc_printf(buf, "Pid:\t%d\n", pid);
    proc_printf(buf, "PPid:\t%d\n", ppid);
    proc_printf(buf, "TracerPid:\t%d\n", tracer);
    proc_printf(buf, "Uid:\t%u\t%u\t%u\t%u\n", uid, euid, suid, fsuid);
    proc_printf(buf, "Gid:\t%u\t%u\t%u\t%u\n", gid, egid, sgid, fsgid);
    proc_printf(buf, "FDSize:\t%u\n", fdsize);
    proc_printf(buf, "Groups:\t");
    for (unsigned i = 0; i < ngroups; i++)
        proc_printf(buf, i ? " %u" : "%u", groups[i]);
    proc_printf(buf, "\n");
    proc_printf(buf, "NStgid:\t%d\n", tgid);
    proc_printf(buf, "NSpid:\t%d\n", pid);
    proc_printf(buf, "NSpgid:\t%d\n", pgid);
    proc_printf(buf, "NSsid:\t%d\n", sid);
    if (has_mm) {
        proc_printf(buf, "VmSize:\t%8llu kB\n", ((unsigned long long) vm.size << (PAGE_BITS - 10)));
        proc_printf(buf, "VmLck:\t%8llu kB\n", ((unsigned long long) vm.locked << (PAGE_BITS - 10)));
        proc_printf(buf, "VmRSS:\t%8llu kB\n", ((unsigned long long) vm.resident << (PAGE_BITS - 10)));
        proc_printf(buf, "VmData:\t%8llu kB\n", ((unsigned long long) vm.data << (PAGE_BITS - 10)));
        proc_printf(buf, "VmStk:\t%8llu kB\n", ((unsigned long long) vm.stack << (PAGE_BITS - 10)));
        proc_printf(buf, "VmSwap:\t%8d kB\n", 0);
    }
    proc_printf(buf, "Threads:\t%lu\n", threads);
    proc_printf(buf, "SigQ:\t%lu/%llu\n", queued, (unsigned long long) sigpending_limit);
    proc_print_mask(buf, "SigPnd", pending);
    proc_print_mask(buf, "ShdPnd", shared);
    proc_print_mask(buf, "SigBlk", blocked);
    proc_print_mask(buf, "SigIgn", ignored);
    proc_print_mask(buf, "SigCgt", caught);
    proc_print_mask(buf, "CapInh", cap_inheritable);
    proc_print_mask(buf, "CapPrm", cap_permitted);
    proc_print_mask(buf, "CapEff", cap_effective);
    proc_print_mask(buf, "CapBnd", cap_bounding);
    proc_print_mask(buf, "CapAmb", cap_ambient);
    proc_printf(buf, "NoNewPrivs:\t%d\n", no_new_privs ? 1 : 0);
    proc_printf(buf, "Seccomp:\t%d\n", seccomp_mode);
    proc_printf(buf, "Seccomp_filters:\t%u\n", seccomp_filters);
    unsigned cpus = PLATFORM_GUEST_CPU_COUNT;
    proc_printf(buf, "Cpus_allowed:\t");
    proc_print_cpu_mask(buf, cpus);
    proc_printf(buf, "\n");
    if (cpus > 1)
        proc_printf(buf, "Cpus_allowed_list:\t0-%u\n", cpus - 1);
    else
        proc_printf(buf, "Cpus_allowed_list:\t0\n");
    proc_printf(buf, "Mems_allowed:\t1\n");
    proc_printf(buf, "Mems_allowed_list:\t0\n");
    // Context switches are not counted.
    proc_printf(buf, "voluntary_ctxt_switches:\t0\n");
    proc_printf(buf, "nonvoluntary_ctxt_switches:\t0\n");
    return 0;
}

// There is one mount table for every process.
static int proc_pid_mountinfo_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_put_task(task);
    return proc_show_mountinfo(entry, buf);
}

static int proc_pid_mounts_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_put_task(task);
    return proc_show_mounts(entry, buf);
}

// In pages. Resident and text sizes are not known (see proc_vm_count).
static int proc_pid_statm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_put_task(task);
    struct mem_vm_counts vm = {0};
    proc_task_vm(entry, &vm);

    proc_printf(buf, "%llu ", (unsigned long long) vm.size); // total vm size
    proc_printf(buf, "%llu ", (unsigned long long) vm.resident); // vm resident size
    proc_printf(buf, "%lu ", 0l); // resident shared
    proc_printf(buf, "%lu ", 0l); // text
    proc_printf(buf, "%lu ", 0l); // lib (always 0 since linux 2.6)
    proc_printf(buf, "%llu ", (unsigned long long) (vm.data + vm.stack)); // data + stack
    proc_printf(buf, "%lu", 0l); // dirty (always 0 since linux 2.6)
    proc_printf(buf, "\n");
    return 0;
}

// The process's address space, with a reference (mm_release it), and
// pids_lock dropped: its memory is read with no pids_lock held, which every
// fork, exit and kill takes (a read may wait for the target's memory lock).
// NULL with *err set when the process is gone, or with *err 0 when it has no
// address space.
// traced: only for who may trace the process, checked at each read, since it
// may have raised its ids, or its number been given away, since the open.
static struct mm *proc_task_mm(struct proc_entry *entry, bool traced, int *err) {
    *err = 0;
    struct task *task = proc_get_task(entry);
    if (task == NULL) {
        *err = _ESRCH;
        return NULL;
    }
    if (traced && !task_may_access(task)) {
        proc_put_task(task);
        *err = _EACCES;
        return NULL;
    }
    lock(&task->general_lock);
    struct mm *mm = task->mm != NULL && task->mem != NULL ? task->mm : NULL;
    if (mm != NULL)
        mm_retain(mm);
    unlock(&task->general_lock);
    proc_put_task(task);
    return mm;
}

enum mm_range { MM_ARGV, MM_ENV, MM_AUXV };

static int proc_mm_range_show(struct proc_entry *entry, struct proc_data *buf, enum mm_range which) {
    int err;
    struct mm *mm = proc_task_mm(entry, which != MM_ARGV, &err);
    if (mm == NULL)
        return err;
    // Set at exec, before the process runs: they do not change under it.
    addr_t start = which == MM_ARGV ? mm->argv_start : which == MM_ENV ? mm->env_start : mm->auxv_start;
    addr_t end = which == MM_ARGV ? mm->argv_end : which == MM_ENV ? mm->env_end : mm->auxv_end;
    size_t size = end - start;
    char *data = malloc(size != 0 ? size : 1);
    if (data == NULL) {
        err = _ENOMEM;
    } else {
        if (user_read_mm_mem(&mm->mem, start, data, size) == 0)
            proc_buf_append(buf, data, size);
        free(data);
    }
    mm_release(mm);
    return err;
}

static int proc_pid_auxv_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_mm_range_show(entry, buf, MM_AUXV);
}

static int proc_pid_cmdline_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_mm_range_show(entry, buf, MM_ARGV);
}

static int proc_pid_environ_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_mm_range_show(entry, buf, MM_ENV);
}

static int proc_pid_comm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    char comm[sizeof(task->comm)];
    lock(&task->general_lock);
    memcpy(comm, task->comm, sizeof(comm));
    unlock(&task->general_lock);
    proc_put_task(task);
    comm[sizeof(comm) - 1] = '\0';
    proc_printf(buf, "%s\n", comm);
    return 0;
}

// A thread's name, set by any thread of its process (pthread_setname_np).
static ssize_t proc_pid_comm_write(struct proc_entry *entry, struct proc_data *buf, off_t UNUSED(off)) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    ssize_t res = _EINVAL;
    if (task->group == current->group) {
        size_t length = buf->size < sizeof(task->comm) - 1 ? buf->size : sizeof(task->comm) - 1;
        const char *newline = memchr(buf->data, '\n', length);
        if (newline != NULL)
            length = newline - buf->data;
        lock(&task->general_lock);
        memset(task->comm, 0, sizeof(task->comm));
        memcpy(task->comm, buf->data, length);
        unlock(&task->general_lock);
        res = buf->size;
    }
    proc_put_task(task);
    return res;
}

static int proc_pid_oom_score_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0\n");
    return 0;
}

static int proc_pid_oom_score_adj_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int adj = task->group->oom_score_adj;
    proc_put_task(task);
    proc_printf(buf, "%d\n", adj);
    return 0;
}

static ssize_t proc_pid_oom_score_adj_write(struct proc_entry *entry, struct proc_data *buf, off_t UNUSED(off)) {
    char text[16];
    if (buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    text[buf->size] = '\0';
    char *end;
    long adj = strtol(text, &end, 10);
    if (end == text || (*end != '\0' && *end != '\n') || adj < -1000 || adj > 1000)
        return _EINVAL;
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    ssize_t res = buf->size;
    // Asking to be spared more than before takes root.
    if (adj < task->group->oom_score_adj && !superuser())
        res = _EACCES;
    else
        task->group->oom_score_adj = (int) adj;
    proc_put_task(task);
    return res;
}

static int proc_pid_cgroup_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0::/\n");
    return 0;
}

static void proc_print_limit(struct proc_data *buf, rlim_t_ limit) {
    char text[24] = "unlimited";
    if (limit != RLIM_INFINITY_)
        snprintf(text, sizeof(text), "%llu", (unsigned long long) limit);
    proc_printf(buf, "%-20s ", text);
}

static int proc_pid_limits_show(struct proc_entry *entry, struct proc_data *buf) {
    static const struct { const char *name, *unit; } names[RLIMIT_NLIMITS_] = {
        [RLIMIT_CPU_] = {"Max cpu time", "seconds"},
        [RLIMIT_FSIZE_] = {"Max file size", "bytes"},
        [RLIMIT_DATA_] = {"Max data size", "bytes"},
        [RLIMIT_STACK_] = {"Max stack size", "bytes"},
        [RLIMIT_CORE_] = {"Max core file size", "bytes"},
        [RLIMIT_RSS_] = {"Max resident set", "bytes"},
        [RLIMIT_NPROC_] = {"Max processes", "processes"},
        [RLIMIT_NOFILE_] = {"Max open files", "files"},
        [RLIMIT_MEMLOCK_] = {"Max locked memory", "bytes"},
        [RLIMIT_AS_] = {"Max address space", "bytes"},
        [RLIMIT_LOCKS_] = {"Max file locks", "locks"},
        [RLIMIT_SIGPENDING_] = {"Max pending signals", "signals"},
        [RLIMIT_MSGQUEUE_] = {"Max msgqueue size", "bytes"},
        [RLIMIT_NICE_] = {"Max nice priority", ""},
        [RLIMIT_RTPRIO_] = {"Max realtime priority", ""},
        [RLIMIT_RTTIME_] = {"Max realtime timeout", "us"},
    };
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    struct rlimit_ limits[RLIMIT_NLIMITS_];
    lock(&task->group->lock);
    memcpy(limits, task->group->limits, sizeof(limits));
    unlock(&task->group->lock);
    proc_put_task(task);
    proc_printf(buf, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
    for (int i = 0; i < RLIMIT_NLIMITS_; i++) {
        proc_printf(buf, "%-25s ", names[i].name);
        proc_print_limit(buf, limits[i].cur);
        proc_print_limit(buf, limits[i].max);
        proc_printf(buf, "%-10s\n", names[i].unit);
    }
    return 0;
}

// root: the reader's root (current_root_path), from which file paths are
// shown; "" shows them from the root of all mounts.
// smaps adds the size of each region and what of it is in memory.
// What a region of /proc/PID/maps has in common, besides its file.
#define REGION_FLAGS (P_RWX | P_SHARED | P_GROWSDOWN | P_WIPEONFORK | P_DONTFORK | \
        P_LOCKED | P_LOCKED_ONFAULT | P_FORKED)

// Whether b goes on where a ends: what Linux keeps as one mapping.
static bool proc_same_region(const struct mem_run *a, const struct mem_run *b) {
    if (b->start != a->end || ((a->flags ^ b->flags) & REGION_FLAGS))
        return false;
    size_t offset_a, offset_b, size = (size_t) (a->end - a->start) << PAGE_BITS;
    struct fd *file_a = mem_page_file(a->data, a->offset, &offset_a);
    struct fd *file_b = mem_page_file(b->data, b->offset, &offset_b);
    if (file_a != NULL || file_b != NULL)
        return file_a == file_b && offset_b == offset_a + size;
    const char *name_a = a->data != NULL ? a->data->name : NULL, *name_b = b->data != NULL ? b->data->name : NULL;
    if (name_a != name_b)
        return false;
    // Private zeros are all alike; shared memory is one mapping by its place
    // in one backing.
    return !(a->flags & P_SHARED) || (a->data == b->data && b->offset == a->offset + size);
}

static void proc_maps_dump_from(struct mem *mem, struct proc_data *buf, const char *root, bool smaps) {
    if (mem == NULL)
        return;
    struct mm *mm = container_of(mem, struct mm, mem);

    read_wrlock(&mem->lock);
    struct mem_run region, run;
    bool more = mem_next_run(mem, 0, &run);
    while (more) {
        region = run;
        pages_t resident = 0, charged = 0;
        do {
            region.end = run.end;
            pages_t pages = run.end - run.start;
            if (run.data != NULL && page_in_memory(run.flags))
                resident += pages;
            if (run.data != NULL && (run.flags & P_CHARGED))
                charged += pages;
            more = mem_next_run(mem, run.end, &run);
        } while (more && proc_same_region(&region, &run));

        size_t file_offset = 0;
        struct fd *file = mem_page_file(region.data, region.offset, &file_offset);
        unsigned flags = region.flags;
        addr_t start = (addr_t) region.start << PAGE_BITS, end = (addr_t) region.end << PAGE_BITS;

        // output info
        char path[MAX_PATH] = "";
        unsigned long long inode = 0;
        dev_t_ dev = 0;
        if (region.data != NULL && region.data->name != NULL) {
            strcpy(path, region.data->name);
        } else if (file != NULL) {
            if (generic_getpath(file, path) == 0) {
                path_strip_root(path, root);
#ifdef __APPLE__
                // Linux itself says so in the path of a host file.
                struct stat host;
                if (fstat(file->real_fd, &host) == 0 && host.st_nlink == 0 && strlen(path) + 11 <= sizeof(path))
                    strcat(path, " (deleted)");
#endif
            }
            if (file->inode != NULL) {
                inode = file->inode->number;
                struct mount *mount = file->inode->mount;
                if (mount != NULL && mount->fs->dev != NULL)
                    dev = mount->fs->dev(mount);
            }
        } else if (region.start <= STACK_INIT_PAGE && STACK_INIT_PAGE < region.end) {
            strcpy(path, "[stack]");
        } else if ((flags & (P_SHARED | P_ANONYMOUS)) == (P_SHARED | P_ANONYMOUS)) {
            strcpy(path, "/dev/zero (deleted)");
        } else if (!(flags & P_SHARED) && start < mm->brk && end > mm->start_brk) {
            strcpy(path, "[heap]");
        }
        proc_printf(buf, "%08llx-%08llx %c%c%c%c %08llx %02x:%02x %-10llu %s\n",
                (unsigned long long) start, (unsigned long long) end,
                flags & P_READ ? 'r' : '-',
                flags & P_WRITE ? 'w' : '-',
                flags & P_EXEC ? 'x' : '-',
                flags & P_SHARED ? 's' : 'p',
                (unsigned long long) (file != NULL ? file_offset : 0),
                (unsigned) dev_major(dev), (unsigned) dev_minor(dev), inode, path);
        if (!smaps)
            continue;
        unsigned long long kb = PAGE_SIZE / 1024, pages = region.end - region.start;
        bool shared = flags & P_SHARED;
        unsigned long long clean = (resident - charged) * kb, dirty = charged * kb;
        unsigned long long locked = !(flags & P_LOCKED) ? 0 : flags & P_LOCKED_ONFAULT ? resident : pages;
        proc_printf(buf, "Size:           %8llu kB\n", pages * kb);
        proc_printf(buf, "KernelPageSize: %8llu kB\nMMUPageSize:    %8llu kB\n", kb, kb);
        proc_printf(buf, "Rss:            %8llu kB\nPss:            %8llu kB\n", clean + dirty, clean + dirty);
        proc_printf(buf, "Shared_Clean:   %8llu kB\nShared_Dirty:   %8llu kB\n", shared ? clean : 0, shared ? dirty : 0);
        proc_printf(buf, "Private_Clean:  %8llu kB\nPrivate_Dirty:  %8llu kB\n", shared ? 0 : clean, shared ? 0 : dirty);
        proc_printf(buf, "Referenced:     %8llu kB\nAnonymous:      %8llu kB\n", clean + dirty, dirty);
        proc_printf(buf, "Swap:           %8d kB\nLocked:         %8llu kB\n", 0, locked * kb);
        proc_printf(buf, "VmFlags:%s%s%s%s%s%s%s%s%s\n",
                flags & P_READ ? " rd" : "", flags & P_WRITE ? " wr" : "",
                flags & P_EXEC ? " ex" : "", shared ? " sh" : "",
                flags & P_GROWSDOWN ? " gd" : "", flags & P_DONTFORK ? " dc" : "",
                flags & P_LOCKED ? " lo" : "", flags & P_LOCKED_ONFAULT ? " lf" : "",
                flags & P_WIPEONFORK ? " wf" : "");
    }
    read_wrunlock(&mem->lock);
}

void proc_maps_dump(struct task *task, struct proc_data *buf) {
    proc_maps_dump_from(task->mem, buf, "", false);
}

static int proc_pid_regions_show(struct proc_entry *entry, struct proc_data *buf, bool smaps) {
    // Before pids_lock: the root's path may take file system locks.
    char root[MAX_PATH];
    if (current_root_path(root) < 0)
        root[0] = '\0';
    int err;
    struct mm *mm = proc_task_mm(entry, true, &err);
    if (mm == NULL)
        return err;
    // The file names of the mappings are found with no pids_lock held.
    proc_maps_dump_from(&mm->mem, buf, root, smaps);
    mm_release(mm);
    return 0;
}

static int proc_pid_maps_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_regions_show(entry, buf, false);
}

static int proc_pid_smaps_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_regions_show(entry, buf, true);
}

// /proc/PID/mem is bound to the address space it was opened on, and the
// opener must be allowed to trace the process, as on Linux: the check at
// open, and again at each access, refuses a process that raised its ids
// since (sudo's command, a set-user-ID program); a new program (execve)
// has a new address space, which the descriptor never reaches.
static int proc_pid_mem_open(struct proc_entry *entry) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = 0;
    if (!task_may_access(task)) {
        err = _EACCES;
    } else {
        lock(&task->general_lock);
        if (task->mm != NULL && task->mem != NULL) {
            entry->mm = task->mm;
            mm_retain(entry->mm);
        } else {
            err = _ESRCH;
        }
        unlock(&task->general_lock);
    }
    proc_put_task(task);
    return err;
}

// maps and auxv show the layout of the address space: like Linux, only to
// those who may trace the process.
static int proc_pid_access_open(struct proc_entry *entry) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = task_may_access(task) ? 0 : _EACCES;
    proc_put_task(task);
    return err;
}

// The task of an open /proc/PID/mem, with pids_lock and its general_lock
// held, or NULL with an error: gone, running another program, or no longer
// the opener's to reach.
static struct task *proc_mem_task(struct proc_entry *entry, int *err) {
    struct task *task = proc_get_task(entry);
    if (task == NULL) {
        *err = _ESRCH;
        return NULL;
    }
    if (!task_may_access(task)) {
        proc_put_task(task);
        *err = _EACCES;
        return NULL;
    }
    lock(&task->general_lock);
    if (entry->mm == NULL || task->mm != entry->mm || task->mem == NULL) {
        unlock(&task->general_lock);
        proc_put_task(task);
        *err = _EIO;
        return NULL;
    }
    return task;
}

static ssize_t proc_pid_mem_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    int err;
    struct task *task = proc_mem_task(entry, &err);
    if (task == NULL)
        return err;
    int result = user_read_task_ptrace(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}

static ssize_t proc_pid_mem_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    int err;
    struct task *task = proc_mem_task(entry, &err);
    if (task == NULL)
        return err;
    int result = user_write_task_ptrace(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}

// /proc/PID/pagemap: 64 bits for each page of the address space opened, with
// bit 63 for one that is in memory and bit 61 for one of a file or shared.
// The place in physical memory is left 0, as Linux does for all but root.
static ssize_t proc_pid_pagemap_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    if (entry->mm == NULL)
        return 0;
    if (offset < 0 || offset % 8 != 0 || buf->size % 8 != 0)
        return _EINVAL;
    page_t page = (page_t) offset / 8;
    if (page >= MEM_PAGES)
        return 0;
    pages_t pages = buf->size / 8;
    if (pages > MEM_PAGES - page)
        pages = MEM_PAGES - page;
    memset(buf->data, 0, pages * 8);
    struct mem *mem = &entry->mm->mem;
    page_t end = page + pages;
    struct mem_run run;
    read_wrlock(&mem->lock);
    for (page_t at = page; at < end && mem_next_run(mem, at, &run) && run.start < end; at = run.end) {
        if (run.data == NULL || !page_in_memory(run.flags))
            continue;
        uint64_t value = (uint64_t) 1 << 63;
        if ((run.flags & P_SHARED) || (run.data->fd != NULL && !(run.flags & P_CHARGED)))
            value |= (uint64_t) 1 << 61;
        for (page_t i = run.start; i < run.end && i < end; i++)
            memcpy(buf->data + (i - page) * 8, &value, 8);
    }
    read_wrunlock(&mem->lock);
    return pages * 8;
}

static int proc_pid_mem_seek(struct proc_entry *UNUSED(entry), qword_t *position,
        off_t_ off, int whence) {
    if (whence == LSEEK_SET)
        *position = (qword_t) off;
    else if (whence == LSEEK_CUR)
        *position += (qword_t) off;
    else
        return _EINVAL;
    return 0;
}


static struct proc_dir_entry proc_pid_fd;
static struct proc_dir_entry proc_tid_fd;


static bool proc_pid_fd_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    struct task *task = proc_get_task(entry);
    // Task exited while its /proc/<pid>/fd dir was being iterated (e.g.
    // `find /proc` racing short-lived children). This function returns bool —
    // the old `return _ESRCH` here (-3) read as TRUE, so proc_readdir consumed
    // a next_entry that was never filled in (meta == NULL) and crashed in
    // proc_entry_getname (EXC_BAD_ACCESS at 0x10). No task = no more entries.
    if (task == NULL)
        return false;
    // Retain the fdtable, then drop pids_lock before taking files->lock. Other
    // paths take those locks in the opposite order, so overlapping them here
    // can deadlock concurrent /proc/<pid>/fd scans.
    struct fdtable *files = fdtable_retain_task(task);
    proc_put_task(task);
    if (files == NULL)
        return false;
    lock(&files->lock);
    while (*index < files->size && files->files[*index] == NULL)
        (*index)++;
    fd_t f = (*index)++;
    bool any_left = (unsigned) f < files->size;
    unlock(&files->lock);
    fdtable_release(files);
    *next_entry = (struct proc_entry) {&proc_pid_fd, .pid = entry->pid, .fd = f};
    return any_left;
}

static void proc_pid_fd_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->fd);
}

static int proc_pid_fd_readlink(struct proc_entry *entry, char *buf) {
    // The path is found with neither pids_lock nor the table's lock held: it
    // can take the locks of a file system.
    int err;
    struct fd *fd = task_fd_take(entry->pid, entry->fd, NULL, NULL, &err);
    if (fd == NULL)
        return err == _EPERM ? _EACCES : err == _EBADF ? _ENOENT : err;
    // Paths as the reader sees them, inside its chroot (generic_getpath_seen).
    err = generic_getpath_seen(fd, buf, NULL);
    fd_close(fd);
    return err;
}

static bool proc_pid_fdinfo_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    bool any_left = proc_pid_fd_readdir(entry, index, next_entry);
    if (any_left)
        next_entry->meta = &proc_pid_fdinfo;
    return any_left;
}

// The same directories of a thread: an entry has one parent (proc_lookup).
static bool proc_tid_fd_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    bool any_left = proc_pid_fd_readdir(entry, index, next_entry);
    if (any_left)
        next_entry->meta = &proc_tid_fd;
    return any_left;
}

static bool proc_tid_fdinfo_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    bool any_left = proc_pid_fd_readdir(entry, index, next_entry);
    if (any_left)
        next_entry->meta = &proc_tid_fdinfo;
    return any_left;
}

static void proc_show_watch(void *buf, int wd, ino_t ino, uint32_t mask) {
    proc_printf(buf, "inotify wd:%x ino:%llx sdev:0 mask:%x ignored_mask:0\n", wd, (unsigned long long) ino, mask);
}

// /proc/PID/fdinfo/N: the position and flags of an open file.
static int proc_pid_fdinfo_show(struct proc_entry *entry, struct proc_data *buf) {
    int err;
    bool cloexec = false;
    struct fd *fd = task_fd_take(entry->pid, entry->fd, NULL, &cloexec, &err);
    if (fd == NULL)
        return err == _EPERM ? _EACCES : err == _EBADF ? _ENOENT : err;
    off_t_ pos = 0;
    if (proc_fd_is_file(fd)) {
        // Perhaps the very file being read, which is locked.
        pos = __atomic_load_n(&fd->offset, __ATOMIC_RELAXED);
    } else if (S_ISREG(fd->type) && fd->ops->lseek != NULL && !(fd->flags & O_PATH_)) {
        lock(&fd->lock);
        pos = fd->ops->lseek(fd, 0, LSEEK_CUR);
        unlock(&fd->lock);
    }
    int flags = fd_getflags(fd);
    if (flags < 0)
        flags = fd->flags;
    proc_printf(buf, "pos:\t%lld\nflags:\t0%o\nmnt_id:\t%u\n", pos < 0 ? 0 : (long long) pos,
            (flags & ~O_CLOEXEC_) | (cloexec ? O_CLOEXEC_ : 0), fd->mount != NULL ? fd_mount(fd)->id : 0);
    if (fd->inode != NULL)
        proc_printf(buf, "ino:\t%llu\n", (unsigned long long) fd->inode->number);
    struct fsnotify_group *group = inotify_group(fd);
    if (group != NULL)
        fsnotify_group_each(group, proc_show_watch, buf);
    fd_close(fd);
    return 0;
}

static int proc_pid_exe_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    struct fd *exe = task->mm != NULL && task->mm->exefile != NULL ? fd_retain(task->mm->exefile) : NULL;
    unlock(&task->general_lock);
    proc_put_task(task);
    if (exe == NULL)
        return _ENOENT;
    int err = generic_getpath_seen(exe, buf, NULL);
    fd_close(exe);
    return err;
}

static void proc_pid_task_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->pid);
}

static struct proc_dir_entry proc_pid_task;

// One directory per thread of the process, in order of thread id; *index is
// the last id listed, so threads that come or go meanwhile are seen or
// skipped, never listed twice.
static bool proc_pid_task_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    lock(&pids_lock);
    struct task *task = pid_get_task_zombie(entry->pid);
    pid_t_ next = 0;
    if (task != NULL && task->group != NULL && !task->zombie) {
        struct task *thread;
        list_for_each_entry(&task->group->threads, thread, group_links) {
            if (thread->exiting || (unsigned long) thread->pid <= *index)
                continue;
            if (next == 0 || thread->pid < next)
                next = thread->pid;
        }
    }
    unlock(&pids_lock);
    if (next == 0)
        return false;
    *index = next;
    *next_entry = (struct proc_entry) {&proc_pid_task, .pid = next};
    return true;
}

static int proc_fs_readlink(struct proc_entry *entry, char *buf, bool root) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    if (task->fs == NULL || !task_may_access(task)) {
        int err = task->fs == NULL ? _ENOENT : _EACCES;
        proc_put_task(task);
        return err;
    }
    // Read once: a child still being made shares its parent's until it gets
    // its own, and the lock taken here must be the one released.
    struct fs_info *fs = task->fs;
    lock(&fs->lock);
    struct fd *dir = fd_retain(root ? fs->root : fs->pwd);
    unlock(&fs->lock);
    proc_put_task(task);
    int err = generic_getpath_seen(dir, buf, NULL);
    fd_close(dir);
    // The path of a mount's root is empty.
    if (err == 0 && buf[0] == '\0')
        strcpy(buf, "/");
    return err;
}

static int proc_pid_cwd_readlink(struct proc_entry *entry, char *buf) {
    return proc_fs_readlink(entry, buf, false);
}

static int proc_pid_root_readlink(struct proc_entry *entry, char *buf) {
    return proc_fs_readlink(entry, buf, true);
}


struct proc_children proc_pid_children = PROC_CHILDREN({
    {"auxv", .open = proc_pid_access_open, .show = proc_pid_auxv_show},
    {"cgroup", .show = proc_pid_cgroup_show},
    {"cmdline", .show = proc_pid_cmdline_show},
    {"comm", S_IFREG | 0644, .show = proc_pid_comm_show, .pwrite = proc_pid_comm_write},
    {"cwd", S_IFLNK, .readlink = proc_pid_cwd_readlink},
    {"environ", S_IFREG | 0400, .open = proc_pid_access_open, .show = proc_pid_environ_show},
    {"exe", S_IFLNK, .readlink = proc_pid_exe_readlink},
    {"fd", S_IFDIR | 0500, .readdir = proc_pid_fd_readdir},
    {"fdinfo", S_IFDIR | 0500, .readdir = proc_pid_fdinfo_readdir},
    {"limits", .show = proc_pid_limits_show},
    {"maps", .open = proc_pid_access_open, .show = proc_pid_maps_show, .kept = true},
    {"mem", S_IFREG | 0600, .open = proc_pid_mem_open, .pread = proc_pid_mem_pread,
        .pwrite = proc_pid_mem_pwrite, .seek = proc_pid_mem_seek},
    {"mountinfo", .show = proc_pid_mountinfo_show},
    {"mounts", .show = proc_pid_mounts_show},
    {"oom_score", .show = proc_pid_oom_score_show},
    {"oom_score_adj", S_IFREG | 0644, .show = proc_pid_oom_score_adj_show, .pwrite = proc_pid_oom_score_adj_write},
    {"pagemap", S_IFREG | 0400, .open = proc_pid_mem_open, .pread = proc_pid_pagemap_pread,
        .seek = proc_pid_mem_seek},
    {"root", S_IFLNK, .readlink = proc_pid_root_readlink},
    {"smaps", .open = proc_pid_access_open, .show = proc_pid_smaps_show, .kept = true},
    {"stat", .show = proc_pid_stat_show},
    {"statm", .show = proc_pid_statm_show},
    {"status", .show = proc_pid_status_show},
    {"task", S_IFDIR, .readdir = proc_pid_task_readdir},
});

struct proc_dir_entry proc_pid = {NULL, S_IFDIR,
    .children = &proc_pid_children, .getname = proc_pid_getname};

// /proc/PID/task/TID: what top -H, ps -L and debuggers read of each thread.
static struct proc_children proc_tid_children = PROC_CHILDREN({
    {"cgroup", .show = proc_pid_cgroup_show},
    {"cmdline", .show = proc_pid_cmdline_show},
    {"comm", S_IFREG | 0644, .show = proc_pid_comm_show, .pwrite = proc_pid_comm_write},
    {"cwd", S_IFLNK, .readlink = proc_pid_cwd_readlink},
    {"environ", S_IFREG | 0400, .open = proc_pid_access_open, .show = proc_pid_environ_show},
    {"exe", S_IFLNK, .readlink = proc_pid_exe_readlink},
    {"fd", S_IFDIR | 0500, .readdir = proc_tid_fd_readdir},
    {"fdinfo", S_IFDIR | 0500, .readdir = proc_tid_fdinfo_readdir},
    {"limits", .show = proc_pid_limits_show},
    {"maps", .open = proc_pid_access_open, .show = proc_pid_maps_show, .kept = true},
    {"oom_score", .show = proc_pid_oom_score_show},
    {"oom_score_adj", S_IFREG | 0644, .show = proc_pid_oom_score_adj_show, .pwrite = proc_pid_oom_score_adj_write},
    {"pagemap", S_IFREG | 0400, .open = proc_pid_mem_open, .pread = proc_pid_pagemap_pread,
        .seek = proc_pid_mem_seek},
    {"root", S_IFLNK, .readlink = proc_pid_root_readlink},
    {"smaps", .open = proc_pid_access_open, .show = proc_pid_smaps_show, .kept = true},
    {"stat", .show = proc_tid_stat_show},
    {"statm", .show = proc_pid_statm_show},
    {"status", .show = proc_pid_status_show},
});

static struct proc_dir_entry proc_pid_fd = {NULL, S_IFLNK,
    .getname = proc_pid_fd_getname, .readlink = proc_pid_fd_readlink};

struct proc_dir_entry proc_pid_fdinfo = {NULL, S_IFREG | 0400,
    .getname = proc_pid_fd_getname, .show = proc_pid_fdinfo_show};

static struct proc_dir_entry proc_tid_fd = {NULL, S_IFLNK,
    .getname = proc_pid_fd_getname, .readlink = proc_pid_fd_readlink};

struct proc_dir_entry proc_tid_fdinfo = {NULL, S_IFREG | 0400,
    .getname = proc_pid_fd_getname, .show = proc_pid_fdinfo_show};

static struct proc_dir_entry proc_pid_task = {NULL, S_IFDIR,
    .children = &proc_tid_children, .getname = proc_pid_task_getname};
