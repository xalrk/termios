#include <limits.h>
#include <string.h>
#include "kernel/calls.h"
#include "platform/platform.h"

static bool resource_valid(int resource) {
    return resource >= 0 && resource < RLIMIT_NLIMITS_;
}

static int rlimit_get(struct task *task, int resource, struct rlimit_ *limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    *limit = group->limits[resource];
    unlock(&group->lock);
    return 0;
}

static int rlimit_set(struct task *task, int resource, struct rlimit_ limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    group->limits[resource] = limit;
    unlock(&group->lock);
    return 0;
}

rlim_t_ rlimit(int resource) {
    struct rlimit_ limit;
    if (rlimit_get(current, resource, &limit) != 0)
        die("invalid resource %d", resource);
    return limit.cur;
}

static int do_getrlimit32(int resource, struct rlimit32_ *rlimit32) {
    STRACE("getlimit(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#x, max=%#x}", rlimit.cur, rlimit.max);

    rlimit32->max = rlimit.max;
    rlimit32->cur = rlimit.cur;
    return 0;
}

dword_t sys_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_old_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;

    // This version of the call is for programs that aren't aware of rlim_t
    // being 64 bit. RLIM_INFINITY looks like -1 when truncated to 32 bits.
    if (rlimit.cur > INT_MAX)
        rlimit.cur = INT_MAX;
    if (rlimit.max > INT_MAX)
        rlimit.max = INT_MAX;

    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

static int check_setrlimit(int resource, struct rlimit_ new_limit) {
    if (superuser())
        return 0;
    struct rlimit_ old_limit;
    int err = rlimit_get(current, resource, &old_limit);
    if (err < 0)
        return err;
    if (new_limit.max > old_limit.max)
        return _EPERM;
    return 0;
}

dword_t sys_setrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit(%d, {cur=%#x, max=%#x})", resource, rlimit.cur, rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

// 64-bit getrlimit/setrlimit for ARM64 (struct rlimit with 64-bit cur/max)
dword_t sys_getrlimit64(dword_t resource, addr_t rlim_addr) {
    STRACE("getrlimit64(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#llx, max=%#llx}", (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_setrlimit64(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit64(%d, {cur=%#llx, max=%#llx})", resource, (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr) {
    STRACE("prlimit64(%d, %d)", pid, resource);
    if (pid != 0)
        return _EINVAL;

    if (old_limit_addr != 0) {
        struct rlimit_ rlimit;
        int err = rlimit_get(current, resource, &rlimit);
        if (err < 0)
            return err;
        STRACE(" old={cur=%#x, max=%#x}", rlimit.cur, rlimit.max);
        if (user_put(old_limit_addr, rlimit))
            return _EFAULT;
    }

    if (new_limit_addr != 0) {
        struct rlimit_ rlimit;
        if (user_get(new_limit_addr, rlimit))
            return _EFAULT;
        STRACE(" new={cur=%#x, max=%#x}", rlimit.cur, rlimit.max);
        int err = check_setrlimit(resource, rlimit);
        if (err < 0)
            return err;
        return rlimit_set(current, resource, rlimit);
    }
    return 0;
}

struct cpu_time task_cpu_time(struct task *task) {
    pthread_t thread = pthread_self();
    if (task != current) {
        if (task->cpu_time_counted)
            return task->cpu_time;
        // Not started: no host thread of its own yet, no time used.
        if (!__atomic_load_n(&task->started, __ATOMIC_ACQUIRE))
            return (struct cpu_time) {0};
        thread = task->thread;
    }
    struct platform_cpu_time host;
    platform_thread_cpu_time(thread, &host);
    return (struct cpu_time) {.user = host.user_ns, .system = host.system_ns};
}

struct cpu_time group_cpu_time(struct tgroup *group) {
    struct cpu_time time = group->ended_cpu_time;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        if (!task->cpu_time_counted)
            cpu_time_add(&time, task_cpu_time(task));
    }
    return time;
}

void task_end_cpu_time(struct task *task) {
    if (task->cpu_time_counted)
        return;
    task->cpu_time = task_cpu_time(task);
    task->cpu_time_counted = true;
    cpu_time_add(&task->group->ended_cpu_time, task->cpu_time);
}

static struct timeval_ timeval_from_ns(uint64_t ns) {
    return (struct timeval_) {
        .sec = ns / 1000000000,
        .usec = ns % 1000000000 / 1000,
    };
}

struct rusage_ rusage_from_cpu_time(struct cpu_time time) {
    // Only the times are kept.
    return (struct rusage_) {
        .utime = timeval_from_ns(time.user),
        .stime = timeval_from_ns(time.system),
    };
}

dword_t sys_getrusage(dword_t who, addr_t rusage_addr) {
    STRACE("getrusage(%d, %#llx)", (int_t) who, (unsigned long long) rusage_addr);
    struct cpu_time time;
    switch ((int_t) who) {
        case RUSAGE_SELF_:
            lock(&pids_lock);
            time = group_cpu_time(current->group);
            unlock(&pids_lock);
            break;
        case RUSAGE_THREAD_:
            time = task_cpu_time(current);
            break;
        case RUSAGE_CHILDREN_:
            // The children waited for, and the children they waited for.
            lock(&pids_lock);
            time = current->group->children_cpu_time;
            unlock(&pids_lock);
            break;
        default:
            return _EINVAL;
    }
    struct rusage_ rusage = rusage_from_cpu_time(time);
    if (user_put(rusage_addr, rusage))
        return _EFAULT;
    return 0;
}

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_getaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    if (pid != 0) {
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        unlock(&pids_lock);
        if (task == NULL)
            return _ESRCH;
    }

    unsigned cpus = PLATFORM_GUEST_CPU_COUNT;
    char cpuset[(PLATFORM_GUEST_CPU_COUNT + 7) / 8];
    if (cpusetsize < sizeof(cpuset))
        return _EINVAL;
    memset(cpuset, 0, sizeof(cpuset));
    for (unsigned i = 0; i < cpus; i++)
        bit_set(i, cpuset);
    if (user_write(cpuset_addr, cpuset, sizeof(cpuset)))
        return _EFAULT;
    // return the number of bytes written
    return sizeof(cpuset);
}
int_t sys_sched_setaffinity(pid_t_ UNUSED(pid), dword_t UNUSED(cpusetsize), addr_t UNUSED(cpuset_addr)) {
    // meh
    return 0;
}

int_t sys_getcpu(addr_t cpu_addr, addr_t node_addr, addr_t UNUSED(tcache_addr)) {
    STRACE("getcpu(%#llx, %#llx)", (unsigned long long)cpu_addr, (unsigned long long)node_addr);
    dword_t cpu = 0;
    dword_t node = 0;
    if (cpu_addr && user_put(cpu_addr, cpu))
        return _EFAULT;
    if (node_addr && user_put(node_addr, node))
        return _EFAULT;
    return 0;
}

int_t sys_getpriority(int_t which, pid_t_ who) {
    STRACE("getpriority(%d, %d)", which, who);
    return 20;
}
int_t sys_setpriority(int_t which, pid_t_ who, int_t prio) {
    STRACE("setpriority(%d, %d, %d)", which, who, prio);
    return 0;
}

// realtime scheduling stubs
int_t sys_sched_getparam(pid_t_ UNUSED(pid), addr_t param_addr) {
    int_t sched_priority = 0;
    if (user_put(param_addr, sched_priority))
        return _EFAULT;
    return 0;
}
int64_t sys_sched_setparam(pid_t_ UNUSED(pid), addr_t param_addr) {
    int_t sched_priority;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    // iSH does not emulate guest scheduling priority, but many managed
    // runtimes treat sched_setparam failure as fatal during worker setup.
    // Accept readable requests as a no-op compatibility success.
    return 0;
}
#define SCHED_OTHER_ 0
int_t sys_sched_getscheduler(pid_t_ UNUSED(pid)) {
    return SCHED_OTHER_;
}
int64_t sys_sched_setscheduler(pid_t_ UNUSED(pid), int_t UNUSED(policy), addr_t param_addr) {
    int_t sched_priority;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    // Same compatibility policy as sched_setparam: scheduling policy/priority
    // changes are not represented internally, but should not abort runtimes
    // that merely try to tune helper threads.
    return 0;
}

int_t sys_sched_get_priority_max(int_t policy) {
    STRACE("sched_get_priority_max(%d)", policy);
    if (policy == 0)
        return 0;
    return _EINVAL;
}

int_t sys_ioprio_get(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}
int_t sys_ioprio_set(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}
