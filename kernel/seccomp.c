// seccomp(2): a program gives up system calls for good, itself and whatever it
// starts. Everything here only takes away: a call that passes goes on to the
// checks it always had.
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/seccomp.h"
#include "kernel/signal.h"
#include "kernel/task.h"

#ifdef GUEST_ARM64

#define SECCOMP_SET_MODE_STRICT_ 0
#define SECCOMP_SET_MODE_FILTER_ 1
#define SECCOMP_GET_ACTION_AVAIL_ 2

#define SECCOMP_FILTER_FLAG_TSYNC_ 1
#define SECCOMP_FILTER_FLAG_LOG_ 2
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW_ 4
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH_ 16

#define SECCOMP_RET_KILL_PROCESS_ 0x80000000u
#define SECCOMP_RET_KILL_THREAD_ 0x00000000u
#define SECCOMP_RET_TRAP_ 0x00030000u
#define SECCOMP_RET_ERRNO_ 0x00050000u
#define SECCOMP_RET_USER_NOTIF_ 0x7fc00000u
#define SECCOMP_RET_TRACE_ 0x7ff00000u
#define SECCOMP_RET_LOG_ 0x7ffc0000u
#define SECCOMP_RET_ALLOW_ 0x7fff0000u
#define SECCOMP_RET_ACTION_FULL_ 0xffff0000u
#define SECCOMP_RET_DATA_ 0x0000ffffu

#define AUDIT_ARCH_AARCH64_ 0xc00000b7u
#define SYS_SECCOMP_ 1 // si_code
#define MAX_ERRNO_ 4095

struct seccomp_data_ {
    int_t nr;
    dword_t arch;
    qword_t instruction_pointer;
    qword_t args[6];
};
_Static_assert(sizeof(struct seccomp_data_) == 64, "struct seccomp_data");

struct bpf_insn_ {
    word_t code;
    byte_t jt, jf;
    dword_t k;
};
_Static_assert(sizeof(struct bpf_insn_) == 8, "struct sock_filter");

struct bpf_prog_ {
    word_t len;
    addr_t insns;
};
_Static_assert(sizeof(struct bpf_prog_) == 16, "struct sock_fprog");

// The parts of an instruction's code.
#define BPF_LD_W_ABS 0x20
#define BPF_LD_W_LEN 0x80
#define BPF_LDX_W_LEN 0x81
#define BPF_LD_IMM 0x00
#define BPF_LDX_IMM 0x01
#define BPF_LD_MEM 0x60
#define BPF_LDX_MEM 0x61
#define BPF_ST 0x02
#define BPF_STX 0x03
#define BPF_RET_K 0x06
#define BPF_RET_A 0x16
#define BPF_TAX 0x07
#define BPF_TXA 0x87
#define BPF_NEG 0x84
#define BPF_JA 0x05
#define BPF_CLASS(code) ((code) & 7)
#define BPF_ALU 4
#define BPF_JMP 5
#define BPF_OP(code) ((code) & 0xf0)
#define BPF_X 8

#define BPF_MEMWORDS 16
#define BPF_MAXINSNS 4096
#define MAX_INSNS_PER_PATH (32768)

// A filter and those set before it, which all have their say. Shared by the
// tasks that have it; never changed once a task does.
struct seccomp_filter {
    unsigned refs; // pids_lock
    struct seccomp_filter *prev;
    unsigned depth, total; // filters, and their instructions, down from here
    unsigned len;
    struct bpf_insn_ insns[];
};

// Whether the program can only end in a return, reads nothing but the call's
// data, and jumps forward within itself.
static bool filter_valid(const struct bpf_insn_ *insns, unsigned len) {
    for (unsigned pc = 0; pc < len; pc++) {
        const struct bpf_insn_ *in = &insns[pc];
        unsigned left = len - pc - 1;
        switch (in->code) {
            case BPF_LD_W_ABS:
                if (in->k >= sizeof(struct seccomp_data_) || (in->k & 3))
                    return false;
                continue;
            case BPF_LD_MEM: case BPF_LDX_MEM: case BPF_ST: case BPF_STX:
                if (in->k >= BPF_MEMWORDS)
                    return false;
                continue;
            case BPF_LD_W_LEN: case BPF_LDX_W_LEN: case BPF_LD_IMM: case BPF_LDX_IMM:
            case BPF_RET_K: case BPF_RET_A: case BPF_TAX: case BPF_TXA: case BPF_NEG:
                continue;
            case BPF_JA:
                if (in->k >= left)
                    return false;
                continue;
        }
        if (in->code & ~0xffu)
            return false;
        bool by_x = in->code & BPF_X;
        if (BPF_CLASS(in->code) == BPF_ALU) {
            switch (BPF_OP(in->code)) {
                case 0x00: case 0x10: case 0x20: case 0x40: case 0x50: case 0xa0: // add sub mul or and xor
                    continue;
                case 0x30: // div
                    if (!by_x && in->k == 0)
                        return false;
                    continue;
                case 0x60: case 0x70: // lsh rsh
                    if (!by_x && in->k >= 32)
                        return false;
                    continue;
            }
            return false;
        }
        if (BPF_CLASS(in->code) == BPF_JMP) {
            unsigned op = BPF_OP(in->code);
            if (op < 0x10 || op > 0x40 || in->jt >= left || in->jf >= left) // jeq jgt jge jset
                return false;
            continue;
        }
        return false;
    }
    word_t last = insns[len - 1].code;
    return last == BPF_RET_K || last == BPF_RET_A;
}

static dword_t filter_run(const struct seccomp_filter *filter, const struct seccomp_data_ *data) {
    dword_t a = 0, x = 0, mem[BPF_MEMWORDS] = {0};
    for (unsigned pc = 0; pc < filter->len; pc++) {
        const struct bpf_insn_ *in = &filter->insns[pc];
        switch (in->code) {
            case BPF_LD_W_ABS: memcpy(&a, (const char *) data + in->k, sizeof(a)); continue;
            case BPF_LD_W_LEN: a = sizeof(*data); continue;
            case BPF_LDX_W_LEN: x = sizeof(*data); continue;
            case BPF_LD_IMM: a = in->k; continue;
            case BPF_LDX_IMM: x = in->k; continue;
            case BPF_LD_MEM: a = mem[in->k]; continue;
            case BPF_LDX_MEM: x = mem[in->k]; continue;
            case BPF_ST: mem[in->k] = a; continue;
            case BPF_STX: mem[in->k] = x; continue;
            case BPF_RET_K: return in->k;
            case BPF_RET_A: return a;
            case BPF_TAX: x = a; continue;
            case BPF_TXA: a = x; continue;
            case BPF_NEG: a = -a; continue;
            case BPF_JA: pc += in->k; continue;
        }
        dword_t operand = in->code & BPF_X ? x : in->k;
        if (BPF_CLASS(in->code) == BPF_ALU) {
            switch (BPF_OP(in->code)) {
                case 0x00: a += operand; break;
                case 0x10: a -= operand; break;
                case 0x20: a *= operand; break;
                case 0x30:
                    if (operand == 0)
                        return SECCOMP_RET_KILL_THREAD_;
                    a /= operand;
                    break;
                case 0x40: a |= operand; break;
                case 0x50: a &= operand; break;
                case 0x60: a <<= operand & 31; break;
                case 0x70: a >>= operand & 31; break;
                case 0xa0: a ^= operand; break;
            }
        } else {
            bool yes = false;
            switch (BPF_OP(in->code)) {
                case 0x10: yes = a == operand; break;
                case 0x20: yes = a > operand; break;
                case 0x30: yes = a >= operand; break;
                case 0x40: yes = (a & operand) != 0; break;
            }
            pc += yes ? in->jt : in->jf;
        }
    }
    return SECCOMP_RET_KILL_PROCESS_; // not reached: a program ends in a return
}

static void seccomp_kill(bool process, int sig) {
    if (process)
        do_exit_group(sig);
    do_exit(sig);
}

bool seccomp_allows(struct cpu_state *cpu) {
    int nr = (int) cpu->regs[8];
    int mode = __atomic_load_n(&current->seccomp_mode, __ATOMIC_ACQUIRE);
    if (mode == SECCOMP_MODE_STRICT_) {
        // read, write, exit, rt_sigreturn
        if (nr == 63 || nr == 64 || nr == 93 || nr == 139)
            return true;
        seccomp_kill(false, SIGKILL_);
    }
    struct seccomp_data_ data = {
        .nr = nr,
        .arch = AUDIT_ARCH_AARCH64_,
        .instruction_pointer = cpu->pc,
    };
    memcpy(data.args, cpu->regs, sizeof(data.args));
    // The strictest answer counts, and of equal ones the newest filter's.
    dword_t result = SECCOMP_RET_ALLOW_;
    struct seccomp_filter *filter = __atomic_load_n(&current->seccomp_filter, __ATOMIC_ACQUIRE);
    if (filter == NULL)
        result = SECCOMP_RET_KILL_PROCESS_;
    for (; filter != NULL; filter = filter->prev) {
        dword_t answer = filter_run(filter, &data);
        if ((sdword_t) (answer & SECCOMP_RET_ACTION_FULL_) < (sdword_t) (result & SECCOMP_RET_ACTION_FULL_))
            result = answer;
    }
    switch (result & SECCOMP_RET_ACTION_FULL_) {
        case SECCOMP_RET_ALLOW_:
        case SECCOMP_RET_LOG_:
            return true;
        case SECCOMP_RET_ERRNO_: {
            dword_t err = result & SECCOMP_RET_DATA_;
            cpu->regs[0] = (uint64_t) -(int64_t) (err > MAX_ERRNO_ ? MAX_ERRNO_ : err);
            return false;
        }
        case SECCOMP_RET_TRAP_: {
            struct siginfo_ info = {
                .sig_errno = result & SECCOMP_RET_DATA_,
                .code = SYS_SECCOMP_,
                .sigsys = {.addr = cpu->pc, .syscall = nr, .arch = AUDIT_ARCH_AARCH64_},
            };
            force_signal(current, SIGSYS_, info);
            return false;
        }
        case SECCOMP_RET_TRACE_:      // no tracer follows system calls
        case SECCOMP_RET_USER_NOTIF_: // and no listener can be had
            cpu->regs[0] = (uint64_t) (int64_t) _ENOSYS;
            return false;
        case SECCOMP_RET_KILL_THREAD_:
            seccomp_kill(false, SIGSYS_);
    }
    seccomp_kill(true, SIGSYS_);
    return false;
}

// --- Who has which filter --- (pids_lock held)

static void filter_release(struct seccomp_filter *filter) {
    while (filter != NULL && --filter->refs == 0) {
        struct seccomp_filter *prev = filter->prev;
        free(filter);
        filter = prev;
    }
}

void seccomp_inherit(struct task *task) {
    task->seccomp_filter = current->seccomp_filter;
    if (task->seccomp_filter != NULL)
        task->seccomp_filter->refs++;
    task->seccomp_mode = current->seccomp_mode;
    // Another thread may have set it for this one meanwhile (TSYNC).
    if (current->no_new_privs)
        task->no_new_privs = true;
}

void seccomp_drop(struct task *task) {
    struct seccomp_filter *filter = task->seccomp_filter;
    task->seccomp_filter = NULL;
    filter_release(filter);
}

unsigned seccomp_filter_count(struct task *task) {
    return task->seccomp_filter != NULL ? task->seccomp_filter->depth : 0;
}

int seccomp_set_strict(void) {
    lock(&pids_lock);
    int err = current->seccomp_mode == SECCOMP_MODE_FILTER_ ? _EINVAL : 0;
    if (err == 0)
        __atomic_store_n(&current->seccomp_mode, SECCOMP_MODE_STRICT_, __ATOMIC_RELEASE);
    unlock(&pids_lock);
    return err;
}

static bool filter_is_below(const struct seccomp_filter *filter, const struct seccomp_filter *top) {
    if (filter == NULL)
        return true;
    for (; top != NULL; top = top->prev)
        if (top == filter)
            return true;
    return false;
}

int seccomp_set_filter(dword_t flags, addr_t args_addr) {
    if (flags & ~(SECCOMP_FILTER_FLAG_TSYNC_ | SECCOMP_FILTER_FLAG_LOG_ | SECCOMP_FILTER_FLAG_SPEC_ALLOW_ |
                SECCOMP_FILTER_FLAG_TSYNC_ESRCH_))
        return _EINVAL;
    struct bpf_prog_ prog;
    if (user_get(args_addr, prog))
        return _EFAULT;
    if (prog.len == 0 || prog.len > BPF_MAXINSNS)
        return _EINVAL;
    // Else a program that raises its ids could be run without a call it
    // counts on, such as the one that gives them up.
    if (!current->no_new_privs && !(task_cap_effective(current) >> CAP_SYS_ADMIN_ & 1))
        return _EACCES;
    size_t size = prog.len * sizeof(struct bpf_insn_);
    struct seccomp_filter *filter = malloc(sizeof(*filter) + size);
    if (filter == NULL)
        return _ENOMEM;
    *filter = (struct seccomp_filter) {.refs = 1, .len = prog.len};
    int err = 0;
    if (user_read(prog.insns, filter->insns, size))
        err = _EFAULT;
    else if (!filter_valid(filter->insns, prog.len))
        err = _EINVAL;
    if (err < 0) {
        free(filter);
        return err;
    }

    lock(&pids_lock);
    struct seccomp_filter *old = current->seccomp_filter;
    filter->depth = old != NULL ? old->depth + 1 : 1;
    filter->total = prog.len + (old != NULL ? old->total + 4 : 0);
    if (current->seccomp_mode == SECCOMP_MODE_STRICT_)
        err = _EINVAL;
    else if (filter->total > MAX_INSNS_PER_PATH)
        err = _ENOMEM;
    struct task *thread;
    if (err == 0 && (flags & SECCOMP_FILTER_FLAG_TSYNC_)) {
        // Every thread's filters must be among this one's, or it would lose
        // some: the first for which that is not so is the answer.
        list_for_each_entry(&current->group->threads, thread, group_links) {
            if (thread == current || thread->exiting)
                continue;
            if (thread->seccomp_mode == SECCOMP_MODE_STRICT_ || !filter_is_below(thread->seccomp_filter, old)) {
                err = flags & SECCOMP_FILTER_FLAG_TSYNC_ESRCH_ ? _ESRCH : thread->pid;
                break;
            }
        }
    }
    if (err != 0) {
        unlock(&pids_lock);
        free(filter);
        return err;
    }
    // current's hold on the old one passes to the new one.
    filter->prev = old;
    __atomic_store_n(&current->seccomp_filter, filter, __ATOMIC_RELEASE);
    __atomic_store_n(&current->seccomp_mode, SECCOMP_MODE_FILTER_, __ATOMIC_RELEASE);
    if (flags & SECCOMP_FILTER_FLAG_TSYNC_) {
        list_for_each_entry(&current->group->threads, thread, group_links) {
            if (thread == current || thread->exiting)
                continue;
            // The thread may be running its old filters right now: they stay,
            // being among the new one's.
            struct seccomp_filter *had = thread->seccomp_filter;
            filter->refs++;
            __atomic_store_n(&thread->seccomp_filter, filter, __ATOMIC_RELEASE);
            __atomic_store_n(&thread->seccomp_mode, SECCOMP_MODE_FILTER_, __ATOMIC_RELEASE);
            if (current->no_new_privs)
                thread->no_new_privs = true;
            filter_release(had);
        }
    }
    unlock(&pids_lock);
    return 0;
}

int_t sys_seccomp(dword_t op, dword_t flags, addr_t args_addr) {
    STRACE("seccomp(%u, %#x, %#llx)", op, flags, (unsigned long long) args_addr);
    switch (op) {
        case SECCOMP_SET_MODE_STRICT_:
            return flags != 0 || args_addr != 0 ? _EINVAL : seccomp_set_strict();
        case SECCOMP_SET_MODE_FILTER_:
            return seccomp_set_filter(flags, args_addr);
        case SECCOMP_GET_ACTION_AVAIL_: {
            dword_t action;
            if (flags != 0)
                return _EINVAL;
            if (user_get(args_addr, action))
                return _EFAULT;
            switch (action) {
                case SECCOMP_RET_KILL_PROCESS_: case SECCOMP_RET_KILL_THREAD_: case SECCOMP_RET_TRAP_:
                case SECCOMP_RET_ERRNO_: case SECCOMP_RET_LOG_: case SECCOMP_RET_ALLOW_:
                    return 0;
            }
            return _EOPNOTSUPP;
        }
    }
    return _EINVAL;
}

#else

int_t sys_seccomp(dword_t UNUSED(op), dword_t UNUSED(flags), addr_t UNUSED(args_addr)) { return _EINVAL; }
int seccomp_set_strict(void) { return _EINVAL; }
int seccomp_set_filter(dword_t UNUSED(flags), addr_t UNUSED(args_addr)) { return _EINVAL; }
bool seccomp_allows(struct cpu_state *UNUSED(cpu)) { return true; }
void seccomp_inherit(struct task *UNUSED(task)) {}
void seccomp_drop(struct task *UNUSED(task)) {}
unsigned seccomp_filter_count(struct task *UNUSED(task)) { return 0; }

#endif
