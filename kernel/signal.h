#ifndef SIGNAL_H
#define SIGNAL_H

#include <stddef.h>
#include "misc.h"
#include "util/list.h"
#include "util/sync.h"
struct task;
struct tgroup;
struct sighand;

typedef qword_t sigset_t_;

#define SIG_ERR_ -1
#define SIG_DFL_ 0
#define SIG_IGN_ 1

#define SA_NOCLDSTOP_ 1
#define SA_NOCLDWAIT_ 2
#define SA_SIGINFO_ 4
#define SA_ONSTACK_ 0x08000000
#define SA_RESTART_ 0x10000000
#define SA_NODEFER_ 0x40000000
#define SA_RESETHAND_ 0x80000000

struct sigaction_ {
    addr_t handler;
    dword_t flags;
    addr_t restorer;
    sigset_t_ mask;
} __attribute__((packed));

#define NUM_SIGS 65 // 1 to 64; there is no signal 0

#define	SIGHUP_    1
#define	SIGINT_    2
#define	SIGQUIT_   3
#define	SIGILL_    4
#define	SIGTRAP_   5
#define	SIGABRT_   6
#define	SIGIOT_    6
#define	SIGBUS_    7
#define	SIGFPE_    8
#define	SIGKILL_   9
#define	SIGUSR1_   10
#define	SIGSEGV_   11
#define	SIGUSR2_   12
#define	SIGPIPE_   13
#define	SIGALRM_   14
#define	SIGTERM_   15
#define	SIGSTKFLT_ 16
#define	SIGCHLD_   17
#define	SIGCONT_   18
#define	SIGSTOP_   19
#define	SIGTSTP_   20
#define	SIGTTIN_   21
#define	SIGTTOU_   22
#define	SIGURG_    23
#define	SIGXCPU_   24
#define	SIGXFSZ_   25
#define	SIGVTALRM_ 26
#define	SIGPROF_   27
#define	SIGWINCH_  28
#define	SIGIO_     29
#define	SIGPWR_    30
#define SIGSYS_    31

#define SI_USER_ 0
#define SI_QUEUE_ -1
#define SI_TIMER_ -2
#define SI_MESGQ_ -3
#define SI_SIGIO_ -5
#define SI_TKILL_ -6
#define SI_KERNEL_ 128
// si_code values for SIGCHLD (see waitid(2))
#define CLD_EXITED_ 1
#define CLD_KILLED_ 2
#define CLD_DUMPED_ 3
#define CLD_TRAPPED_ 4
#define CLD_STOPPED_ 5
#define CLD_CONTINUED_ 6
// si_code values for SIGIO; the system headers have macros of these names.
#define IO_IN_ 1
#define IO_OUT_ 2
#define IO_MSG_ 3
#define IO_ERR_ 4
#define IO_PRI_ 5
#define IO_HUP_ 6
#define TRAP_TRACE_ 2
#define SEGV_MAPERR_ 1
#define SEGV_ACCERR_ 2
#define BUS_ADRERR_ 2

union sigval_ {
    int_t sv_int;
    addr_t sv_ptr;
};

struct siginfo_ {
    int_t sig;
    int_t sig_errno;
    int_t code;
#if defined(GUEST_ARM64)
    // 64-bit Linux aligns the _sifields union to 8 bytes, so si_pid/si_uid
    // start at offset 16, not offset 12. Signal handlers in runtimes such as
    // JavaScriptCore inspect these fields for thread-directed signals.
    int_t _pad0;
#endif
    union {
        struct {
            pid_t_ pid;
            uid_t_ uid;
        } kill;
        // sigqueue() and other negative si_code values: kill's fields and
        // the value sent.
        struct {
            pid_t_ pid;
            uid_t_ uid;
            union sigval_ value;
        } rt;
        struct {
            pid_t_ pid;
            uid_t_ uid;
            int_t status;
            clock_t_ utime;
            clock_t_ stime;
        } child;
        struct {
            addr_t addr;
        } fault;
        struct {
            addr_t addr;
            int_t syscall;
            dword_t arch;
        } sigsys;
        struct {
#if defined(GUEST_ARM64)
            sqword_t band;
#else
            int_t band;
#endif
            int_t fd;
        } io;
        struct {
            int_t timer;
            int_t overrun;
            union sigval_ value;
            int_t _private;
        } timer;
    };
};
#if defined(GUEST_ARM64)
// AArch64 Linux: si_utime and si_stime are longs at offsets 32 and 40.
_Static_assert(offsetof(struct siginfo_, child.utime) == 32, "siginfo si_utime on AArch64");
_Static_assert(offsetof(struct siginfo_, child.stime) == 40, "siginfo si_stime on AArch64");
_Static_assert(offsetof(struct siginfo_, io.fd) == 24, "siginfo si_fd on AArch64");
#endif

// a reasonable default siginfo
static const struct siginfo_ SIGINFO_NIL = {
    .code = SI_KERNEL_,
};

struct sigqueue {
    struct list queue;
    struct siginfo_ info;
    // The group's continue count when the signal was sent: a stop signal
    // sent before a later SIGCONT or SIGKILL is not applied (send_signal).
    unsigned cont_gen;
};

#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_ 1
#define SIGEV_THREAD_ 2

struct sigevent_ {
    union sigval_ value;  // offset 0, size 8
    int_t signo;          // offset 8, size 4
    int_t method;         // offset 12, size 4
#ifdef GUEST_ARM64
    // ARM64: struct sigevent is 64 bytes with additional fields
    // sigev_notify_function, sigev_notify_attributes, padding
    union {
        pid_t_ tid;       // for SIGEV_THREAD_ID
        char _pad[48];    // padding to reach 64 bytes total (8+4+4+48=64)
    };
#else
    pid_t_ tid;
#endif
};

// Send a signal to one thread (Linux's PIDTYPE_PID: tkill, faults, SIGPIPE),
// on its own queue.
// you better make sure the task isn't gonna get freed under me (pids_lock or current)
void send_signal(struct task *task, int sig, struct siginfo_ info);
// Send a signal to the process task belongs to (kill, SIGCHLD, SIGALRM), on
// the process's shared queue; any of its threads that takes it may. task
// must be a live thread of the process that cannot exit meanwhile: current,
// or the thread an interval timer signals. With pids_lock held, use
// send_process_signal_locked, which takes any task of the process.
void send_process_signal(struct task *task, int sig, struct siginfo_ info);
// Frees an entry taken off task's queue (with task's sighand lock held, or
// by the exiting task itself).
void sigqueue_free(struct task *task, struct sigqueue *sigqueue);
// Whether current has a signal pending that will end its process: SIGKILL,
// a group exit, or one it neither blocks nor handles whose default action
// ends it (Linux's fatal_signal_pending, which complete_signal makes of
// those).
bool signal_fatal_pending(void);
// send a signal without regard for whether the signal is blocked or ignored
void deliver_signal(struct task *task, int sig, struct siginfo_ info);
// Deliver a fault signal; if the task blocks or ignores it, unblock it and
// reset it to the default action first (Linux force_sig_fault).
void force_signal(struct task *task, int sig, struct siginfo_ info);
// Whether current takes sig, SIGTTIN or SIGTTOU from its terminal: neither
// ignored nor blocked. Linux then sends it to the caller's whole process
// group (and fails the call with EIO when it would not be taken).
bool background_signal_taken(int sig);
// With pids_lock held: the SIGCHLD action of the process task belongs to
// (zero, the default, when none of its threads still has its handlers).
struct sigaction_ signal_child_action(struct task *task);
// The parent of current's process is told the process stopped (CLD_STOPPED
// with the stop signal) or went on (CLD_CONTINUED), as Linux's
// do_notify_parent_cldstop: its waits wake, and SIGCHLD is sent unless its
// action has SA_NOCLDSTOP.
void signal_notify_parent_cldstop(int code, int status);
// send a signal to all processes in a group, could return ESRCH
// kill(-pgid, sig) by the caller, with its permissions.
int kill_process_group(pid_t_ pgid, int sig);
int send_group_signal(dword_t pgid, int sig, struct siginfo_ info);
// The same, with pids_lock held.
int send_group_signal_locked(dword_t pgid, int sig, struct siginfo_ info);
// Sends to the process of task, as kill(2) does, also when task is a thread
// that has exited. Call with pids_lock held.
void send_process_signal_locked(struct task *task, int sig, struct siginfo_ info);
// Whether a signal of the POSIX timer is still queued, for the thread or its
// process. pids_lock held.
bool signal_timer_queued(struct task *task, int_t timer_id);
// Takes back what the caller's process still has queued of a POSIX timer.
void signal_timer_discard(int_t timer_id);
// kill() of the process task belongs to with a caller-made siginfo
// (pidfd_send_signal), permission checked, with pids_lock held. Returns
// _EAGAIN for a real-time signal past the queue limit.
int kill_process_info_locked(struct task *task, int sig, struct siginfo_ info);
// Empties the process's shared queue once its last thread is gone.
void signal_group_flush(struct tgroup *group);
// An exiting thread, its slot emptied and sighand locked: the shared
// signals it did not block go to a thread that takes them.
void signal_retarget_exiting(struct task *task, struct sighand *sighand);
// Tells the owner of a descriptor (fcntl F_SETOWN) of IO_IN_ to IO_HUP_ on
// it: the signal F_SETSIG chose, with number as si_fd, or SIGIO. Takes
// pids_lock.
struct fd_owner;
void send_io_signal(const struct fd_owner *owner, int_t number, int reason);
// SIGURG for urgent data on a socket, to the same owner.
void send_urgent_signal(const struct fd_owner *owner);
// kill() of the process task belongs to (permission checked), with pids_lock
// held.
int kill_process_locked(struct task *task, int sig);
// check for and deliver pending signals on current, and wait while its
// process is stopped
// must be called without pids_lock, current->group->lock, or current->sighand->lock
void receive_signals(void);
// set the signal mask, restore it to what it was before on the next receive_signals call
void sigmask_set_temp(sigset_t_ mask);

struct sighand {
    atomic_uint refcount;
    struct sigaction_ action[NUM_SIGS];
    lock_t lock;
};
struct sighand *sighand_new(void);
struct sighand *sighand_copy(struct sighand *sighand);
void sighand_release(struct sighand *sighand);
// task->sighand read or cleared from a thread that does not hold pids_lock.
// retain: the slot's sighand with one more reference (release it), or NULL.
// detach: empties the slot and hands back what was in it, reference included.
struct task;
struct sighand *task_sighand_retain(struct task *task);
struct sighand *task_sighand_detach(struct task *task);
// The sighand in task's slot, locked and with a reference (unlock and
// release it), as Linux's lock_task_sighand; NULL once the slot is empty.
struct sighand *task_sighand_lock(struct task *task);
// execve: a sighand shared with another process (clone with CLONE_SIGHAND
// but not CLONE_THREAD) is replaced by a copy of current's own, as Linux's
// unshare_sighand, so that resetting the handlers leaves the other's alone.
int sighand_unshare(void);

dword_t sys_rt_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr, dword_t sigset_size);
dword_t sys_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr);
int64_t sys_rt_sigreturn(void);
int64_t sys_sigreturn(void);

#define SIG_BLOCK_ 0
#define SIG_UNBLOCK_ 1
#define SIG_SETMASK_ 2
typedef uint64_t sigset_t_;
dword_t sys_rt_sigprocmask(dword_t how, addr_t set, addr_t oldset, dword_t size);
int_t sys_rt_sigpending(addr_t set_addr, dword_t size);

int sigset_size_valid(dword_t size);
int user_get_sigset(addr_t addr, dword_t size, sigset_t_ *out);
int user_put_sigset(addr_t addr, dword_t size, sigset_t_ set);

static inline sigset_t_ sig_mask(int sig) {
    assert(sig >= 1 && sig < NUM_SIGS);
    return 1l << (sig - 1);
}

static inline bool sigset_has(sigset_t_ set, int sig) {
    return !!(set & sig_mask(sig));
}
static inline void sigset_add(sigset_t_ *set, int sig) {
    *set |= sig_mask(sig);
}
static inline void sigset_del(sigset_t_ *set, int sig) {
    *set &= ~sig_mask(sig);
}

#if defined(GUEST_ARM64)
struct stack_t_ {
    uint64_t stack;    // ss_sp: 8 bytes on ARM64
    int32_t flags;     // ss_flags: 4 bytes
    uint32_t _pad;     // padding for alignment
    uint64_t size;     // ss_size: 8 bytes on ARM64
};
#define MINSIGSTKSZ_ 5120
#else
struct stack_t_ {
    addr_t stack;
    dword_t flags;
    dword_t size;
};
#define MINSIGSTKSZ_ 2048
#endif
#define SS_ONSTACK_ 1
#define SS_DISABLE_ 2
#define SS_AUTODISARM_ (1u << 31)
dword_t sys_sigaltstack(addr_t ss, addr_t old_ss);

int_t sys_rt_sigsuspend(addr_t mask_addr, uint_t size);
int_t sys_pause(void);
int_t sys_rt_sigtimedwait(addr_t set_addr, addr_t info_addr, addr_t timeout_addr, uint_t set_size);
int_t sys_signalfd4(int_t fd_no, addr_t mask_addr, size_t mask_size, int_t flags);

dword_t sys_kill(pid_t_ pid, dword_t sig);
dword_t sys_tkill(pid_t_ tid, dword_t sig);
dword_t sys_tgkill(pid_t_ tgid, pid_t_ tid, dword_t sig);
int_t sys_rt_sigqueueinfo(pid_t_ pid, int_t sig, addr_t info_addr);
int_t sys_rt_tgsigqueueinfo(pid_t_ tgid, pid_t_ tid, int_t sig, addr_t info_addr);
// Copies a siginfo from the guest for sig, as Linux's
// __copy_siginfo_from_user: si_signo is set to sig.
int user_get_siginfo(addr_t addr, int sig, struct siginfo_ *info);

// signal frame structs. There's a good chance this should go in its own header file

// thanks kernel for giving me something to copy/paste
#if defined(GUEST_ARM64)
// ARM64 sigcontext matches Linux kernel (arch/arm64/include/uapi/asm/sigcontext.h)
#define FPSIMD_MAGIC 0x46508001
#define ESR_MAGIC    0x45535201

// FPSIMD context within the sigcontext extension area
struct fpsimd_context_ {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    __uint128_t vregs[32];
};

struct sigcontext_ {
    uint64_t fault_address;  // This was missing!
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    // Extension area for FPSIMD/ESR/SVE records. Linux arm64 aligns this area
    // to 16 bytes, which also makes ucontext.uc_mcontext land at offset 176
    // for musl/glibc aarch64. HotSpot's signal handler relies on that ABI
    // layout for implicit null-check recovery.
    uint8_t __reserved[4096] __attribute__((aligned(16)));
};
_Static_assert(offsetof(struct sigcontext_, __reserved) == 288, "AArch64 signal extension alignment");

struct ucontext_ {
    uint64_t flags;
    uint64_t link;
    struct stack_t_ stack;
    sigset_t_ sigmask;
    uint8_t __padding[128 - sizeof(sigset_t_)];  // Pad to fixed offset
    struct sigcontext_ mcontext;
};
_Static_assert(offsetof(struct ucontext_, mcontext) == 176, "AArch64 ucontext ABI");

struct sigframe_ {
    addr_t restorer;
    dword_t sig;
    struct sigcontext_ sc;
    dword_t extramask;
    char retcode[8];
};

struct rt_sigframe_ {
    addr_t restorer;
    int_t sig;
    addr_t pinfo;
    addr_t puc;
    union {
        struct siginfo_ info;
        char __pad[128];
    };
    struct ucontext_ uc;
    char retcode[8];
};
#else
struct sigcontext_ {
    word_t gs, __gsh;
    word_t fs, __fsh;
    word_t es, __esh;
    word_t ds, __dsh;
    dword_t di;
    dword_t si;
    dword_t bp;
    dword_t sp;
    dword_t bx;
    dword_t dx;
    dword_t cx;
    dword_t ax;
    dword_t trapno;
    dword_t err;
    dword_t ip;
    word_t cs, __csh;
    dword_t flags;
    dword_t sp_at_signal;
    word_t ss, __ssh;

    dword_t fpstate;
    dword_t oldmask;
    dword_t cr2;
};

struct ucontext_ {
    uint_t flags;
    uint_t link;
    struct stack_t_ stack;
    struct sigcontext_ mcontext;
    sigset_t_ sigmask;
} __attribute__((packed));

struct fpreg_ {
    word_t significand[4];
    word_t exponent;
};

struct fpxreg_ {
    word_t significand[4];
    word_t exponent;
    word_t padding[3];
};

struct xmmreg_ {
    uint32_t element[4];
};

struct fpstate_ {
    /* Regular FPU environment.  */
    dword_t cw;
    dword_t sw;
    dword_t tag;
    dword_t ipoff;
    dword_t cssel;
    dword_t dataoff;
    dword_t datasel;
    struct fpreg_ st[8];
    word_t status;
    word_t magic;

    /* FXSR FPU environment.  */
    dword_t _fxsr_env[6];
    dword_t mxcsr;
    dword_t reserved;
    struct fpxreg_ fxsr_st[8];
    struct xmmreg_ xmm[8];
    dword_t padding[56];
};

struct sigframe_ {
    addr_t restorer;
    dword_t sig;
    struct sigcontext_ sc;
    struct fpstate_ fpstate;
    dword_t extramask;
    char retcode[8];
};

struct rt_sigframe_ {
    addr_t restorer;
    int_t sig;
    addr_t pinfo;
    addr_t puc;
    union {
        struct siginfo_ info;
        char __pad[128];
    };
    struct ucontext_ uc;
    char retcode[8];
};
#endif

// On a 64-bit system with 32-bit emulation, the fpu state is stored in extra
// space at the end of the frame, not in the frame itself. We store the fpu
// state in the frame where it should be, and ptraceomatic will set this. If
// they are set we'll add some padding to the bottom to the frame to make
// everything align.
extern int xsave_extra;
extern int fxsave_extra;

#endif
