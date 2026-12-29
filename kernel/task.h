#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include "emu/cpu.h"
#include "kernel/mm.h"
#include "kernel/fs.h"
#include "kernel/signal.h"
#include "kernel/resource.h"
#include "fs/sockrestart.h"
#include "util/list.h"
#include "util/timer.h"
#include "util/sync.h"

// everything here is private to the thread executing this task and needs no
// locking, unless otherwise specified
struct task {
    struct cpu_state cpu;
    struct mm *mm; // locked by general_lock
    struct mem *mem; // pointer to mm.mem, for convenience
    pthread_t thread;
    // Set by the task's own host thread when it starts, after it has stored
    // its id in thread; a task that never started (an app session set up and
    // not run) has no thread of its own: thread may be a copy of its
    // parent's. Atomic access.
    bool started;
    uint64_t threadid;

    struct tgroup *group; // immutable
    struct list group_links;
    pid_t_ pid, tgid; // immutable
    uid_t_ uid, gid;
    uid_t_ euid, egid;
    uid_t_ suid, sgid;
    // File system ids: set to euid and egid whenever those change, and by
    // setfsuid and setfsgid: whose files these are and who opens them.
    uid_t_ fsuid, fsgid;
    // The mode of the file being made had setgid and execution by the group
    // before the umask was applied (new_file_gid).
    bool makes_setgid_program;
#define MAX_GROUPS 32
    unsigned ngroups;
    uid_t_ groups[MAX_GROUPS];
    // Capabilities are not checked: euid 0 may do everything, others nothing
    // of what needs one. These are what capset and prctl took away or set,
    // for capget, prctl and /proc to report (task_cap_permitted).
    uint64_t cap_perm_dropped, cap_eff_dropped, cap_bset_dropped, cap_inheritable;
    uint64_t cap_ambient; // as raised, see task_cap_ambient
    dword_t securebits;
    bool keep_caps; // prctl(PR_SET_KEEPCAPS)
    // Scheduling attributes, per thread and inherited by fork. Reported back
    // and checked as on Linux; the host schedules all threads alike.
    // Locked by pids_lock.
    struct {
        int nice; // -20 to 19
        int policy;
        int priority; // of a real-time policy, else 0
        bool reset_on_fork;
        uint64_t runtime, deadline, period; // SCHED_DEADLINE
        uint64_t cpus_excluded; // by sched_setaffinity
        int ioprio;
    } sched;
    uint64_t timer_slack_ns, default_timer_slack_ns;
    char comm[16] __strncpy_safe; // locked by general_lock
    // When the thread was made, on the clock of /proc/uptime
    // (task_boot_clock_ns): /proc/PID/stat's start time.
    uint64_t start_ns;
    bool did_exec; // for that one annoying setsid edge case

    struct fdtable *files;
    struct fs_info *fs;

    // locked by sighand->lock
    struct sighand *sighand;
    // Linux sigaltstack state is per-thread, not shared with the signal-action
    // table. Runtimes such as Go install one alternate signal stack per M/thread;
    // sharing this through sighand corrupts signal delivery between threads.
    addr_t altstack;
    dword_t altstack_size;
    dword_t altstack_flags; // SS_AUTODISARM, while there is one
    sigset_t_ blocked;
    sigset_t_ pending;
    sigset_t_ waiting; // if nonzero, an ongoing call to sigtimedwait is waiting on these
    struct list queue;
    cond_t pause; // please don't signal this
    // private
    sigset_t_ saved_mask;
    bool has_saved_mask;

    // Set when thread is in a blocking syscall (futex_wait, poll_wait, etc.)
    // Used for deadlock detection: if all threads are blocking, it's a hang.
    bool blocking;
    // Set while the thread runs a system call; /proc shows it as sleeping in
    // one that can wait (proc_task_waits).
    bool in_syscall;
    // Set while a native handler runs in the place of a program, which is
    // one long execve.
    bool in_handler;
    // Per-thread pipe for futex_wait wakeup (reused across calls to avoid
    // pipe creation overhead in Go runtime spin loops)
    int futex_pipe[2]; // [0]=read, [1]=write; -1 if not yet created

    struct {
        // Locks all ptrace-related things
        lock_t lock;
        cond_t cond;

        bool traced;
        bool stopped;
        int signal;
        int resume_signal; // what PTRACE_CONT lets through
        struct siginfo_ info;
        int trap_event;
        unsigned options; // PTRACE_SETOPTIONS (only PTRACE_O_EXITKILL acts)
    } ptrace;
    // prctl(PR_SET_PDEATHSIG): sent when the parent thread exits; not
    // inherited by fork (locked by pids_lock)
    int pdeathsig;
    // prctl(PR_SET_NO_NEW_PRIVS): exec ignores set-user and set-group ID
    // bits; inherited by fork and kept across exec, never cleared
    bool no_new_privs;
    // What seccomp(2) set (kernel/seccomp.c). Changed with pids_lock held.
    int seccomp_mode;
    struct seccomp_filter *seccomp_filter;

    // locked by pids_lock
    struct task *parent;
    struct list children;
    struct list siblings;

    addr_t clear_tid;
    addr_t robust_list;
    addr_t rseq_addr;
    dword_t rseq_len;
    dword_t rseq_sig;
    bool rseq_registered;

    // SA_RESTART support: on each syscall entry we snapshot the number and the
    // first arg (x0/ebx), which the return value overwrites. If the syscall is
    // interrupted (returns EINTR) and a signal with SA_RESTART is then
    // delivered, receive_signals rewinds PC to the syscall instruction and
    // restores the original first arg so the syscall re-executes — matching
    // Linux. Without it, JSC's SIGPWR-based GC safepoint handshake (which
    // registers SA_RESTART) livelocks on a futex that keeps returning EINTR.
    unsigned syscall_restart_num;
    uint64_t syscall_restart_arg0;
    uint64_t syscall_restart_pc; // cpu.pc at syscall entry (== svc_addr+4); the
                                 // SA_RESTART rewind only fires when cpu.pc still
                                 // equals this, so a stale syscall_restartable
                                 // flag can't corrupt PC on a later interrupt.
    bool syscall_restartable; // this syscall returned EINTR and may restart
    // How it restarts, as Linux's restart classes. With neither, it is
    // ERESTARTSYS: after a handler with SA_RESTART, or when none ran.
    // syscall_restart_nohand: only when no handler ran, never after one
    // (ERESTARTNOHAND: poll, select, an absolute sleep).
    // syscall_restart_block: the same, through restart_syscall, which goes
    // on with what is left (ERESTART_RESTARTBLOCK: a relative sleep).
    // syscall_restart_untaken: only when no signal was taken at all (an
    // epoll wait woken for a signal another thread took).
    bool syscall_restart_nohand;
    bool syscall_restart_block;
    // syscall_restart_always: after any handler too (ERESTARTNOINTR: a
    // priority-inheritance lock).
    bool syscall_restart_untaken;
    bool syscall_restart_always;
    // What restart_syscall goes on with: an interrupted relative sleep's
    // deadline on the monotonic clock, and where its remainder goes.
    bool restart_sleep;
    struct timespec restart_deadline;
    addr_t restart_rem_addr;

    // locked by pids_lock
    dword_t exit_code;
    bool zombie;
    bool exiting;
    // Set by task_end_cpu_time, with pids_lock held, when the thread's CPU
    // time is added to group->ended_cpu_time; cpu_time is that time. Until
    // then its time is its running host thread's.
    bool cpu_time_counted;
    struct cpu_time cpu_time;
    // Sent SIGKILL by another thread's execve (Linux's de_thread): the
    // SIGKILL ends this thread only, not its process. Set with pids_lock
    // held.
    bool ended_by_exec;
    // [T-ish-mm-leak-refcount-handoff] Set by the do_exit_group safety valve
    // when it orphans a thread stuck in an uninterruptible host syscall: the
    // valve can't mm_release() now (the thread may still hold mem->lock inside
    // user_write → UAF, see T-ish-mem-uaf-user-write), so it hands the release
    // off to this thread's own pthread cleanup handler, which runs only after
    // the thread has left the read_wrlock critical section. Prevents the mm
    // (whole guest address space) from leaking forever when the thread never
    // re-enters do_exit(). Cleared once released so it never double-frees.
    bool mm_release_deferred;
    // The reference to its sighand of a thread taken out of its process the
    // same way: it may still be waiting on that sighand's lock, so the
    // reference goes in the same cleanup handler.
    struct sighand *sighand_release_deferred;
    // Taken out of its process that way, its host thread not yet at its end:
    // the task, its group, and its files' table stay until then
    // (task_detached_end). Locked by pids_lock.
    bool detached;

    // this structure is allocated on the stack of the parent's clone() call
    struct vfork_info {
        bool done;
        cond_t cond;
        lock_t lock;
    } *vfork;
    // EXIT_SIGNAL_NONE: started by the app and not by clone. init is told
    // nothing, and waits for it like for any other.
#define EXIT_SIGNAL_NONE (-1)
    int exit_signal;
    // The parent process's exec_count when this one was made: once it differs
    // the parent is told with SIGCHLD (task_exit_signal). Locked by pids_lock.
    unsigned parent_exec;

    // lock for anything that needs locking but is not covered by some other lock
    // specifically: comm, mm
    lock_t general_lock;

    struct task_sockrestart sockrestart;

    // Native offload: when is_native_proxy is true, this task is waiting
    // for a host-native process instead of running emulated code.
    pid_t native_pid;
    bool is_native_proxy;
    // Opt-in cooperative token, published/withdrawn under sighand->lock.
    struct native_cancel *native_cancel;

    // current condition/lock, so it can be notified in case of a signal
    cond_t *waiting_cond;
    lock_t *waiting_lock;
    lock_t waiting_cond_lock;
};

// current will always give the process that is currently executing
// if I have to stop using __thread, current will become a macro
extern __thread struct task *current;

static inline void task_set_mm(struct task *task, struct mm *mm) {
    task->mm = mm;
    task->mem = &task->mm->mem;
    task->cpu.mmu = &task->mem->mmu;
}

// Creates a new process, initializes most fields from the parent. Specify
// parent as NULL to create the init process. Returns NULL if out of memory.
// Ends with an underscore because there's a mach function by the same name
struct task *task_create_(struct task *parent);
// The time since boot in nanoseconds, on the clock /proc/uptime shows.
uint64_t task_boot_clock_ns(void);
// Removes the process from the process table and frees it. Must be called with pids_lock.
void task_destroy(struct task *task);
// Its two halves: out of the process table and its parent's children, and freed.
void task_unlink(struct task *task);
void task_free(struct task *task);
// The end of the host thread of a task that was taken out of its process.
void task_detached_end(struct task *task);

// misc
void vfork_notify(struct task *task);
pid_t_ task_setsid(struct task *task);
void task_leave_session(struct task *task);
// Whether the process group pgid is orphaned (pids_lock held): no process in
// it has a parent in another group of the same session, init aside, so no
// job control shell can continue it (Linux's is_current_pgrp_orphaned).
bool pgrp_orphaned_locked(pid_t_ pgid);
// A session leader ended: its session loses the controlling terminal
// (pids_lock held).
void session_drop_tty(pid_t_ sid);

// A timer on CPU time (kernel/time.c).
struct cpu_timer;

struct posix_timer {
    struct timer *timer;
    struct cpu_timer *cpu_timer; // instead of timer, for a CPU-time clock
    // Periods gone by since the signal last taken; what that one reported.
    _Atomic uint64_t missed;
    _Atomic int overrun;
    int_t timer_id;
    struct tgroup *tgroup;
    pid_t_ thread_pid;
    // SIGEV_THREAD_ID: the signal goes to that thread, else to the process.
    bool to_thread;
    int_t signal;
    union sigval_ sig_value;
};

// struct thread_group is way too long to type comfortably
struct tgroup {
    // Changed with both pids_lock and the threads' sighand lock held, so
    // either one is enough to walk it (signal delivery does under the
    // sighand lock alone).
    struct list threads;
    struct task *leader; // immutable
    // The CPU time of the threads that ended (task_end_cpu_time), and of
    // the children waited for with theirs. Locked by pids_lock.
    struct cpu_time ended_cpu_time;
    struct cpu_time children_cpu_time;
    // The most pages the process, and any child waited for, was seen with
    // (mm_resident_pages): looked at when it asks and as it ends. pids_lock.
    uint64_t max_resident, children_max_resident;
    // Threads taken out of the process whose host threads still run and may
    // look at the group and its leader (detach_stuck_thread). Once the process
    // is reaped, the last of them frees both. Locked by pids_lock.
    unsigned detached_threads;
    bool reaped;

    // locked by pids_lock
    unsigned exec_count; // programs it has started
    // It has asked for a signal about a descriptor: receive_signals sends
    // what is due first (fd_async_deliver).
    atomic_bool uses_async;
    pid_t_ sid, pgid;
    struct list session;
    struct list pgroup;

    bool stopped;
    cond_t stopped_cond;
    // Locked by lock: a SIGCONT ended a stop. continued is what a wait with
    // WCONTINUED reports once; continued_untold that the parent is still to
    // get its CLD_CONTINUED, which the first thread to go on sends.
    bool continued;
    bool continued_untold;
    // SIGCONT and SIGKILL sent to the group so far (atomic). A stop signal
    // taken after a later continue was sent is dropped, as Linux discards a
    // pending stop when SIGCONT is sent (kernel/signal.c).
    unsigned cont_gen;
    // Real-time signals queued on the group's threads and on its shared
    // queue (atomic): at RLIMIT_SIGPENDING more are not queued
    // (kernel/signal.c).
    int rt_queued;
    // Signals sent to the process as a whole, as Linux's shared_pending:
    // any thread that does not block one (or waits for it in sigtimedwait)
    // takes it, after the signals sent to that thread itself. Locked by the
    // sighand lock, which every thread of the group shares (CLONE_THREAD
    // needs CLONE_SIGHAND); shared_pending is written with atomic
    // operations, so a check without the lock may read it.
    sigset_t_ shared_pending;
    struct list shared_queue;

    struct tty *tty;
    // itimer and posix_timers[] are guarded by timers_lock. Lock order:
    // timers_lock, then a timer's own lock, then group->lock and
    // sighand->lock. A timer callback runs holding its timer's lock and may
    // take group->lock (send_signal does for SIGCONT and SIGKILL), so code
    // holding group->lock must never wait for a timer's lock: the timer
    // syscalls take timers_lock, never group->lock, around timer_set and
    // timer_free. pids_lock is the exception: exit_tgroup waits for timer
    // locks while holding it, so callbacks only ever trylock pids_lock
    // (posix_timer_callback) or do not take it at all (the itimer).
    lock_t timers_lock;
    struct timer *itimer;
    struct cpu_timer *cpu_itimers[2]; // ITIMER_VIRTUAL and ITIMER_PROF
    struct cpu_timer *cpu_limit;      // RLIMIT_CPU
#define TIMERS_MAX 128
    struct posix_timer posix_timers[TIMERS_MAX];

    struct rlimit_ limits[RLIMIT_NLIMITS_];

    // From https://twitter.com/tblodt/status/957706819236904960
    // > there are two distinct ways for a p̶r̶o̶c̶e̶s̶s̶ thread group to exit:
    // > 
    // > - each thread calls exit
    // > wait will return the exit code for the group leader
    // > 
    // > - any thread calls exit_group
    // > the SIGNAL_GROUP_EXIT flag will be set and wait will return the status passed to exit_group
    //
    // TODO locking
    _Atomic bool doing_group_exit; // set with pids_lock and lock held
    // prctl(PR_SET_DUMPABLE): kept across fork, reset by exec
    bool not_dumpable;
    // prctl(PR_SET_CHILD_SUBREAPER): orphaned descendants are given to this
    // process instead of init; not inherited by fork (pids_lock)
    bool child_subreaper;
    dword_t group_exit_code;
    // /proc/PID/oom_score_adj: kept for its readers, across fork and exec
    int oom_score_adj;

    cond_t child_exit;
    // Notified with pids_lock held when a thread leaves threads: what a
    // group exit and an execve wait on for the other threads to be gone.
    cond_t thread_left;
    // Set, with pids_lock held, while an execve of one of the threads ends
    // the others (exec_end_other_threads).
    bool exec_ending_threads;

    dword_t personality;

    // for everything in this struct not locked by something else
    lock_t lock;
};

static inline bool task_is_leader(struct task *task) {
    return task->group->leader == task;
}

// The signals pending for task: its own and its process's. Exact with the
// sighand lock held, else a hint.
static inline sigset_t_ task_pending_signals(struct task *task) {
    sigset_t_ shared = task->group != NULL ?
        __atomic_load_n(&task->group->shared_pending, __ATOMIC_RELAXED) : 0;
    return __atomic_load_n(&task->pending, __ATOMIC_RELAXED) | shared;
}

// Whether task has a pending signal it does not block, one that ends an
// interruptible wait.
static inline bool task_signal_pending(struct task *task) {
    return (task_pending_signals(task) & ~task->blocked) != 0;
}

struct pid {
    dword_t id;
    dword_t serial; // goes up with every task that gets the number
    struct task *task;
    struct list session;
    struct list pgroup;
};

// synchronizes obtaining a pointer to a task and freeing that task
// Lock order: pids_lock comes before every tty's lock (fs/tty.h); a tty
// locked first must be unlocked before pids_lock is taken.
extern lock_t pids_lock;
// these functions must be called with pids_lock
struct pid *pid_get(dword_t pid);
struct task *pid_get_task(dword_t pid);
struct task *pid_get_task_zombie(dword_t id); // don't return null if the task exists as a zombie

#define MAX_PID (1 << 15) // oughta be enough
// The last process or thread id given out (/proc/sys/kernel/ns_last_pid).
extern _Atomic int pid_last;

// TODO document
// pthread_create returns positive error codes; every caller must handle failure.
int task_start(struct task *task) __attribute__((warn_unused_result));
// Only for fully initialised tasks whose host thread never started; no locks held.
void task_discard_unstarted(struct task *task);
void task_run_current(void);

extern void (*exit_hook)(struct task *task, int code);

#define superuser() (current != NULL && current->euid == 0)
// May pass over the permissions of files: setfsuid gives that up for a while.
#define fs_superuser() (superuser() && current->fsuid == 0)

#define CAP_DAC_READ_SEARCH_ 2
#define CAP_SETPCAP_ 8
#define CAP_SYS_ADMIN_ 21
#define CAP_LEASE_ 28
#define CAP_LAST_CAP_ 40 // CAP_CHECKPOINT_RESTORE
#define CAP_FULL_SET_ ((UINT64_C(1) << (CAP_LAST_CAP_ + 1)) - 1)
uint64_t task_cap_permitted(struct task *task);
uint64_t task_cap_effective(struct task *task);
uint64_t task_cap_ambient(struct task *task);

// Linux's ptrace_may_access without capabilities: whether the current task
// may read or change task's memory. Root may; otherwise the task must belong
// to the caller (its real, effective and saved ids all the caller's
// effective ones) and must not have raised its ids (not_dumpable: a
// set-user-ID program or the administrator command). pids_lock held.
bool task_may_access(struct task *task);

// Update the thread name to match the current task, in the format "comm-pid".
// Will ensure that the -pid part always fits, then will fit as much of comm as possible.
void update_thread_name(void);

#endif
