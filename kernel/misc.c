#include <string.h>
#include <stdatomic.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/signal.h"

#define PR_SET_PDEATHSIG_ 1
#define PR_GET_PDEATHSIG_ 2
#define PR_GET_DUMPABLE_ 3
#define PR_SET_DUMPABLE_ 4
#define PR_GET_KEEPCAPS_ 7
#define PR_SET_KEEPCAPS_ 8
#define PR_SET_NAME_ 15
#define PR_GET_NAME_ 16
#define PR_CAPBSET_READ_ 23
#define PR_SET_CHILD_SUBREAPER_ 36
#define PR_GET_CHILD_SUBREAPER_ 37
#define PR_SET_NO_NEW_PRIVS_ 38
#define PR_GET_NO_NEW_PRIVS_ 39
#define PR_GET_SECCOMP_ 21
#define PR_SET_SECCOMP_ 22
#define PR_GET_TIMING_ 13
#define PR_SET_TIMING_ 14
#define PR_GET_SECUREBITS_ 27
#define PR_SET_SECUREBITS_ 28
#define PR_CAPBSET_DROP_ 24
#define PR_SET_TIMERSLACK_ 29
#define PR_GET_TIMERSLACK_ 30
#define PR_SET_THP_DISABLE_ 41
#define PR_GET_THP_DISABLE_ 42
#define PR_CAP_AMBIENT_ 47
#define PR_CAP_AMBIENT_IS_SET_ 1
#define PR_CAP_AMBIENT_RAISE_ 2
#define PR_CAP_AMBIENT_LOWER_ 3
#define PR_CAP_AMBIENT_CLEAR_ALL_ 4
#define SECBIT_NO_CAP_AMBIENT_RAISE_ (1 << 6)
#define SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED_ (1 << 7)
#define DEFAULT_TIMER_SLACK_NS 50000

int_t sys_prctl(dword_t option, addr_t arg2, addr_t arg3, addr_t arg4, addr_t arg5) {
    switch (option) {
        case PR_SET_KEEPCAPS_:
            if (arg2 > 1)
                return _EINVAL;
            current->keep_caps = arg2;
            return 0;
        case PR_GET_KEEPCAPS_:
            return current->keep_caps;
        case PR_GET_SECCOMP_:
            return current->seccomp_mode;
        case PR_SET_SECCOMP_:
            if (arg2 == SECCOMP_MODE_STRICT_)
                return seccomp_set_strict();
            return arg2 == SECCOMP_MODE_FILTER_ ? seccomp_set_filter(0, arg3) : _EINVAL;
        case PR_SET_TIMERSLACK_:
            // Kept and reported; the host's timers have their own.
            if ((int64_t) arg2 <= 0)
                current->timer_slack_ns = current->default_timer_slack_ns;
            else
                current->timer_slack_ns = arg2;
            return 0;
        case PR_GET_TIMERSLACK_: {
            uint64_t slack = current->timer_slack_ns != 0 ? current->timer_slack_ns : DEFAULT_TIMER_SLACK_NS;
            return slack > INT32_MAX ? INT32_MAX : (int_t) slack;
        }
        case PR_SET_THP_DISABLE_:
            // There are no huge pages to turn off.
            return arg3 != 0 || arg4 != 0 || arg5 != 0 ? _EINVAL : 0;
        case PR_GET_THP_DISABLE_:
            return arg2 != 0 || arg3 != 0 || arg4 != 0 || arg5 != 0 ? _EINVAL : 0;
        case PR_SET_NAME_: {
            // Linux keeps the first 15 bytes of a longer name.
            char name[16];
            if (user_read_string(arg2, name, sizeof(name)) == 1)
                return _EFAULT;
            STRACE("prctl(PR_SET_NAME, \"%s\")", name);
            lock(&current->general_lock);
            strcpy(current->comm, name);
            unlock(&current->general_lock);
            return 0;
        }
        case PR_GET_NAME_: {
            char name[16] = {0};
            lock(&current->general_lock);
            strncpy(name, current->comm, sizeof(name) - 1);
            unlock(&current->general_lock);
            STRACE("prctl(PR_GET_NAME) \"%s\"", name);
            return user_write(arg2, name, sizeof(name)) ? _EFAULT : 0;
        }
        case PR_SET_PDEATHSIG_:
            STRACE("prctl(PR_SET_PDEATHSIG, %d)", (int) arg2);
            if (arg2 >= NUM_SIGS)
                return _EINVAL;
            lock(&pids_lock);
            current->pdeathsig = (int) arg2;
            unlock(&pids_lock);
            return 0;
        case PR_GET_PDEATHSIG_: {
            lock(&pids_lock);
            int_t sig = current->pdeathsig;
            unlock(&pids_lock);
            return user_put(arg2, sig) ? _EFAULT : 0;
        }
        case PR_GET_DUMPABLE_:
            return current->group->not_dumpable ? 0 : 1;
        case PR_SET_DUMPABLE_:
            if (arg2 > 1)
                return _EINVAL;
            current->group->not_dumpable = arg2 == 0;
            return 0;
        case PR_CAPBSET_READ_:
            if (arg2 > CAP_LAST_CAP_)
                return _EINVAL;
            return !(current->cap_bset_dropped >> arg2 & 1);
        case PR_CAPBSET_DROP_:
            if (!(task_cap_effective(current) >> CAP_SETPCAP_ & 1))
                return _EPERM;
            if (arg2 > CAP_LAST_CAP_)
                return _EINVAL;
            current->cap_bset_dropped |= UINT64_C(1) << arg2;
            return 0;
        case PR_CAP_AMBIENT_:
            // Kept and reported, and nothing is allowed for it: a program
            // without root has no permitted capability to raise.
            if (arg2 == PR_CAP_AMBIENT_CLEAR_ALL_) {
                if (arg3 != 0 || arg4 != 0 || arg5 != 0)
                    return _EINVAL;
                current->cap_ambient = 0;
                return 0;
            }
            if (arg3 > CAP_LAST_CAP_ || arg4 != 0 || arg5 != 0)
                return _EINVAL;
            switch (arg2) {
                case PR_CAP_AMBIENT_IS_SET_:
                    return task_cap_ambient(current) >> arg3 & 1;
                case PR_CAP_AMBIENT_LOWER_:
                    current->cap_ambient &= ~(UINT64_C(1) << arg3);
                    return 0;
                case PR_CAP_AMBIENT_RAISE_:
                    if (!(task_cap_permitted(current) & current->cap_inheritable & (UINT64_C(1) << arg3)) ||
                            (current->securebits & SECBIT_NO_CAP_AMBIENT_RAISE_))
                        return _EPERM;
                    current->cap_ambient = task_cap_ambient(current) | UINT64_C(1) << arg3;
                    return 0;
            }
            return _EINVAL;
        case PR_GET_SECUREBITS_:
            return current->securebits;
        case PR_SET_SECUREBITS_:
            // Only what can be kept: root's own rights do not come from its
            // capabilities here, so they cannot be taken from it.
            if (!(task_cap_effective(current) >> CAP_SETPCAP_ & 1) ||
                    (arg2 & ~(addr_t) (SECBIT_NO_CAP_AMBIENT_RAISE_ | SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED_)) ||
                    ((current->securebits & SECBIT_NO_CAP_AMBIENT_RAISE_LOCKED_) && arg2 != current->securebits))
                return _EPERM;
            current->securebits = (dword_t) arg2;
            return 0;
        case PR_GET_TIMING_:
            return 0; // statistical, the only one
        case PR_SET_TIMING_:
            return arg2 != 0 ? _EINVAL : 0;
        case PR_SET_CHILD_SUBREAPER_:
            lock(&pids_lock);
            current->group->child_subreaper = arg2 != 0;
            unlock(&pids_lock);
            return 0;
        case PR_GET_CHILD_SUBREAPER_: {
            lock(&pids_lock);
            int_t value = current->group->child_subreaper;
            unlock(&pids_lock);
            return user_put(arg2, value) ? _EFAULT : 0;
        }
        case PR_SET_NO_NEW_PRIVS_:
            if (arg2 != 1 || arg3 != 0 || arg4 != 0 || arg5 != 0)
                return _EINVAL;
            current->no_new_privs = true;
            return 0;
        case PR_GET_NO_NEW_PRIVS_:
            if (arg2 != 0 || arg3 != 0 || arg4 != 0 || arg5 != 0)
                return _EINVAL;
            return current->no_new_privs ? 1 : 0;
        default:
            STRACE("prctl(%#x)", option);
            return _EINVAL;
    }
}

int_t sys_arch_prctl(int_t code, addr_t addr) {
    STRACE("arch_prctl(%#x, %#x)", code, addr);
    return _EINVAL;
}

#define MEMBARRIER_CMD_QUERY 0
#define MEMBARRIER_CMD_GLOBAL (1 << 0)
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED (1 << 1)
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED (1 << 2)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED (1 << 3)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE (1 << 5)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE (1 << 6)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ (1 << 7)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_RSEQ (1 << 8)

#define MEMBARRIER_SUPPORTED_CMDS \
    (MEMBARRIER_CMD_GLOBAL | \
     MEMBARRIER_CMD_GLOBAL_EXPEDITED | \
     MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED | \
     MEMBARRIER_CMD_PRIVATE_EXPEDITED | \
     MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED | \
     MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | \
     MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)

int_t sys_membarrier(int_t cmd, dword_t flags, int_t cpu_id) {
    STRACE("membarrier(%#x, %#x, %d)", cmd, flags, cpu_id);
    if (flags != 0)
        return _EINVAL;
    if (cmd == MEMBARRIER_CMD_QUERY)
        return MEMBARRIER_SUPPORTED_CMDS;
    if (!(cmd & MEMBARRIER_SUPPORTED_CMDS) || (cmd & ~MEMBARRIER_SUPPORTED_CMDS))
        return _EINVAL;
    if (cmd & (cmd - 1))
        return _EINVAL; // one at a time
    (void)cpu_id;
    // A process says first that it will use the ones for itself.
    switch (cmd) {
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_RSEQ:
            atomic_fetch_or(&current->mm->membarriers, cmd);
            break;
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ:
            // The register command is the next bit.
            if (!(atomic_load(&current->mm->membarriers) & (cmd << 1)))
                return _EPERM;
            break;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return 0;
}

#define RSEQ_FLAG_UNREGISTER 1
#define RSEQ_ABI_SIZE 32

int_t sys_rseq(addr_t rseq_addr, dword_t rseq_len, int_t flags, dword_t sig) {
    STRACE("rseq(%#llx, %u, %#x, %#x)", (unsigned long long)rseq_addr, rseq_len, flags, sig);
    if (flags & ~RSEQ_FLAG_UNREGISTER)
        return _EINVAL;

    if (flags & RSEQ_FLAG_UNREGISTER) {
        if (!current->rseq_registered || current->rseq_addr != rseq_addr || current->rseq_sig != sig)
            return _EINVAL;
        current->rseq_addr = 0;
        current->rseq_len = 0;
        current->rseq_sig = 0;
        current->rseq_registered = false;
        return 0;
    }

    if (current->rseq_registered || rseq_addr == 0 || rseq_len < RSEQ_ABI_SIZE)
        return _EINVAL;

    dword_t cpu = 0;
    qword_t rseq_cs = 0;
    dword_t abi_flags = 0;
    if (user_put(rseq_addr, cpu) ||
        user_put(rseq_addr + 4, cpu) ||
        user_put(rseq_addr + 8, rseq_cs) ||
        user_put(rseq_addr + 16, abi_flags))
        return _EFAULT;

    current->rseq_addr = rseq_addr;
    current->rseq_len = rseq_len;
    current->rseq_sig = sig;
    current->rseq_registered = true;
    return 0;
}

#define REBOOT_MAGIC1 0xfee1dead
#define REBOOT_MAGIC2 672274793
#define REBOOT_MAGIC2A 85072278
#define REBOOT_MAGIC2B 369367448
#define REBOOT_MAGIC2C 537993216

#define REBOOT_CMD_CAD_OFF 0
#define REBOOT_CMD_CAD_ON 0x89abcdef

int_t sys_reboot(int_t magic, int_t magic2, int_t cmd) {
    STRACE("reboot(%#x, %d, %d)", magic, magic2, cmd);
    if (!superuser())
        return _EPERM;
    if (magic != (int) REBOOT_MAGIC1 ||
            (magic2 != REBOOT_MAGIC2 &&
             magic2 != REBOOT_MAGIC2A &&
             magic2 != REBOOT_MAGIC2B &&
             magic2 != REBOOT_MAGIC2C))
        return _EINVAL;

    switch (cmd) {
        case REBOOT_CMD_CAD_ON:
        case REBOOT_CMD_CAD_OFF:
            return 0;
        default:
            return _EPERM;
    }
}
