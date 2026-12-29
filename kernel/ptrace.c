#include "ptrace.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/signal.h"
#include "task.h"
#include <string.h>

// Returns stopped child with the given pid, locked with the ptrace lock
// A stopped, traced child, with its ptrace lock held. pids_lock held.
static struct task *find_child_locked(pid_t_ pid) {
    struct task *child;
    list_for_each_entry(&current->children, child, siblings) {
        if (child->pid == pid) {
            lock(&child->ptrace.lock);
            if (child->ptrace.traced && child->ptrace.stopped)
                return child;

            unlock(&child->ptrace.lock);
        }
    }
    return NULL;
}

static struct task *find_child(pid_t_ pid) {
    lock(&pids_lock);
    struct task *child = find_child_locked(pid);
    unlock(&pids_lock);
    return child;
}

#if defined(GUEST_ARM64)
#define NT_PRSTATUS_ 1
#define NT_PRFPREG_ 2
#define NT_ARM_TLS_ 0x401

struct user_pt_regs_ {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};

struct user_fpsimd_state_ {
    __uint128_t vregs[32];
    uint32_t fpsr;
    uint32_t fpcr;
    uint32_t reserved[2];
};

union regset_ {
    struct user_pt_regs_ general;
    struct user_fpsimd_state_ fp;
    uint64_t tls;
};

// The size of a register set, or an error; read into *set.
static ssize_t regset_get(struct cpu_state *cpu, addr_t type, union regset_ *set) {
    memset(set, 0, sizeof(*set));
    switch (type) {
        case NT_PRSTATUS_:
            memcpy(set->general.regs, cpu->regs, sizeof(set->general.regs));
            set->general.sp = cpu->sp;
            set->general.pc = cpu->pc;
            set->general.pstate = arm64_get_nzcv(cpu);
            return sizeof(set->general);
        case NT_PRFPREG_:
            for (int i = 0; i < 32; i++)
                set->fp.vregs[i] = cpu->fp[i].q;
            set->fp.fpsr = cpu->fpsr;
            set->fp.fpcr = cpu->fpcr;
            return sizeof(set->fp);
        case NT_ARM_TLS_:
            set->tls = cpu->tls_ptr;
            return sizeof(set->tls);
    }
    return _EINVAL;
}

static void regset_put(struct cpu_state *cpu, addr_t type, const union regset_ *set) {
    switch (type) {
        case NT_PRSTATUS_:
            memcpy(cpu->regs, set->general.regs, sizeof(cpu->regs));
            cpu->sp = set->general.sp;
            cpu->pc = set->general.pc;
            arm64_set_nzcv(cpu, (uint32_t) set->general.pstate);
            break;
        case NT_PRFPREG_:
            for (int i = 0; i < 32; i++)
                cpu->fp[i].q = set->fp.vregs[i];
            cpu->fpsr = set->fp.fpsr;
            cpu->fpcr = set->fp.fpcr;
            break;
        case NT_ARM_TLS_:
            cpu->tls_ptr = set->tls;
            break;
    }
}

// PTRACE_GETREGSET and PTRACE_SETREGSET: data points to an iovec, whose
// length is set to what was copied. A shorter buffer takes the start of the
// set and leaves the rest.
static int ptrace_regset(struct task *child, addr_t type, addr_t data, bool write) {
    struct { uint64_t base, len; } iov;
    union regset_ set;
    if (user_get(data, iov))
        return _EFAULT;
    ssize_t size = regset_get(&child->cpu, type, &set);
    if (size < 0)
        return size;
    if (iov.len % sizeof(uint64_t) != 0)
        return _EINVAL;
    if (iov.len > (uint64_t) size)
        iov.len = size;
    if (write ? user_read(iov.base, &set, iov.len) : user_write(iov.base, &set, iov.len))
        return _EFAULT;
    if (write)
        regset_put(&child->cpu, type, &set);
    return user_put(data, iov) ? _EFAULT : 0;
}
#else
// Ensure stopped, ptrace locked, etc. before calling this
static void get_user_regs(struct cpu_state *cpu, struct user_regs_struct_ *user_regs_) {
    user_regs_->ebx = cpu->ebx;
    user_regs_->ecx = cpu->ecx;
    user_regs_->edx = cpu->edx;
    user_regs_->esi = cpu->esi;
    user_regs_->edi = cpu->edi;
    user_regs_->ebp = cpu->ebp;
    user_regs_->eax = cpu->eax;
//  user_regs_->xds = cpu->xds;
//  user_regs_->xes = cpu->xes;
//  user_regs_->xfs = cpu->xfs;
//  user_regs_->xgs = cpu->xgs;
    user_regs_->orig_eax = cpu->eax;
    user_regs_->eip = cpu->eip;
//  user_regs_->xcs = cpu->xcs;
    user_regs_->eflags = cpu->eflags;
    user_regs_->esp = cpu->esp;
//  user_regs_->xss = cpu->xss;
}

// Ensure stopped, ptrace locked, etc. before calling this
static void set_user_regs(struct cpu_state *cpu, struct user_regs_struct_ *user_regs_) {
    cpu->ebx = user_regs_->ebx;
    cpu->ecx = user_regs_->ecx;
    cpu->edx = user_regs_->edx;
    cpu->esi = user_regs_->esi;
    cpu->edi = user_regs_->edi;
    cpu->ebp = user_regs_->ebp;
    cpu->eax = user_regs_->eax;
//  cpu->xds = user_regs_->xds;
//  cpu->xes = user_regs_->xes;
//  cpu->xfs = user_regs_->xfs;
//  cpu->xgs = user_regs_->xgs;
//  cpu->eax = user_regs_->orig_eax;
    cpu->eip = user_regs_->eip;
//  cpu->xcs = user_regs_->xcs;
    cpu->eflags = user_regs_->eflags;
    cpu->esp = user_regs_->esp;
//  cpu->xss = user_regs_->xss;
}
#endif

// Lets a stopped child (locked) go on, with the signal sig or none.
static int ptrace_resume(struct task *child, addr_t sig) {
    if (sig >= NUM_SIGS)
        return _EIO;
    child->ptrace.resume_signal = (int) sig;
    child->ptrace.stopped = false;
    notify(&child->ptrace.cond);
    return 0;
}

// A request to a stopped child, whose ptrace lock is held.
static int ptrace_request(struct task *child, dword_t request, addr_t addr, addr_t data) {
    switch (request) {
        case PTRACE_PEEKTEXT_:
        case PTRACE_PEEKDATA_: {
            addr_t peek; // a word of the machine
            if (user_get_task(child, addr, peek))
                return _EIO;
            return user_put(data, peek) ? _EFAULT : 0;
        }
        case PTRACE_POKETEXT_:
        case PTRACE_POKEDATA_:
            return user_write_task_ptrace(child, addr, &data, sizeof(data)) ? _EIO : 0;

        case PTRACE_CONT_:
#if !defined(GUEST_ARM64)
            child->cpu.tf = false;
#endif
            return ptrace_resume(child, data);
        case PTRACE_DETACH_: {
            int err = ptrace_resume(child, data);
            if (err == 0) {
                child->ptrace.traced = false;
                child->ptrace.options = 0;
            }
            return err;
        }

#if defined(GUEST_ARM64)
        case PTRACE_GETREGSET_:
            return ptrace_regset(child, addr, data, false);
        case PTRACE_SETREGSET_:
            return ptrace_regset(child, addr, data, true);
#else
        case PTRACE_SINGLESTEP_:
            child->cpu.tf = true;
            return ptrace_resume(child, data);
        case PTRACE_PEEKUSER_: {
            dword_t peek;
            struct user_ user_ = {};
            get_user_regs(&child->cpu, &user_.user_regs);
            if (addr & (sizeof(peek) - 1) || addr >= sizeof(struct user_))
                return _EIO;
            memcpy(&peek, (char *) &user_ + addr, sizeof(peek));
            return user_put(data, peek) ? _EFAULT : 0;
        }
        case PTRACE_GETREGS_: {
            struct user_regs_struct_ user_regs_ = {};
            get_user_regs(&child->cpu, &user_regs_);
            return user_put(data, user_regs_) ? _EFAULT : 0;
        }
        case PTRACE_SETREGS_: {
            struct user_regs_struct_ user_regs_;
            if (user_get(data, user_regs_))
                return _EFAULT;
            set_user_regs(&child->cpu, &user_regs_);
            return 0;
        }
        // GDB needs the fpregs functions to exist if you want to evaluate things
        case PTRACE_GETFPREGS_: {
            struct user_fpregs_struct_ user_fpregs_ = {};
            return user_put(data, user_fpregs_) ? _EFAULT : 0;
        }
        case PTRACE_SETFPREGS_:
            return 0;
#endif

        case PTRACE_SETOPTIONS_:
            child->ptrace.options = (unsigned) data;
            return 0;
        case PTRACE_GETEVENTMSG_: {
            addr_t message = 0;
            return user_put(data, message) ? _EFAULT : 0;
        }
        case PTRACE_GETSIGINFO_:
            return user_put(data, child->ptrace.info) ? _EFAULT : 0;
        case PTRACE_SETSIGINFO_: {
            struct siginfo_ info;
            if (user_get(data, info))
                return _EFAULT;
            child->ptrace.info = info;
            return 0;
        }
    }
    // Also a single step and the stops at system calls, which would take
    // support in the interpreter.
    return _EIO;
}

dword_t sys_ptrace(dword_t request, dword_t pid, addr_t addr, addr_t data) {
    STRACE("ptrace(%#x, %d, %#llx, %#llx)", request, pid, (unsigned long long) addr, (unsigned long long) data);
    if (request == PTRACE_TRACEME_) {
        if (current->ptrace.traced)
            return _EPERM;
        current->ptrace.traced = true;
        return 0;
    }
    // Only PTRACE_O_EXITKILL, which needs no stops (kernel/exit.c).
    // Options that ask for syscall stops (PTRACE_O_TRACESYSGOOD, for
    // PTRACE_SYSCALL, which is not provided), or fork, clone, exec,
    // exit or seccomp stops are refused rather than accepted and
    // never delivered: strace probes PTRACE_O_TRACESYSGOOD and,
    // when it is accepted, waits for syscall stops.
    if (request == PTRACE_SETOPTIONS_ && (data & ~(addr_t) PTRACE_O_EXITKILL_))
        return _EINVAL;

    // Tracing starts with the child asking for it: attaching to a process is
    // not permitted, as where Linux restricts it (Yama's ptrace_scope).
    if (request == PTRACE_ATTACH_ || request == PTRACE_SEIZE_) {
        lock(&pids_lock);
        bool there = pid_get_task(pid) != NULL;
        unlock(&pids_lock);
        return there ? _EPERM : _ESRCH;
    }

    if (request == PTRACE_KILL_) {
        // It takes the SIGKILL on its way out of the stop. pids_lock keeps
        // another thread from reaping it meanwhile.
        lock(&pids_lock);
        struct task *killed = find_child_locked(pid);
        if (killed != NULL) {
            unlock(&killed->ptrace.lock);
            send_process_signal_locked(killed, SIGKILL_, SIGINFO_NIL);
            lock(&killed->ptrace.lock);
            ptrace_resume(killed, 0);
            unlock(&killed->ptrace.lock);
        }
        unlock(&pids_lock);
        return killed == NULL ? _ESRCH : 0;
    }
    struct task *child = find_child(pid);
    if (child == NULL)
        return _ESRCH;
    int err = ptrace_request(child, request, addr, data);
    unlock(&child->ptrace.lock);
    return err;
}

bool task_may_access(struct task *task) {
    if (current == NULL || superuser())
        return true;
    if (task == current || (task->group != NULL && task->group == current->group))
        return true;
    if (task->uid != current->euid || task->euid != current->euid || task->suid != current->euid)
        return false;
    if (task->gid != current->egid || task->egid != current->egid || task->sgid != current->egid)
        return false;
    return task->group != NULL && !task->group->not_dumpable;
}
