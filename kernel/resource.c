#include <limits.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/proc.h"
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
    // rlimit() reads the soft limit without the lock.
    __atomic_store_n(&group->limits[resource].cur, limit.cur, __ATOMIC_RELAXED);
    __atomic_store_n(&group->limits[resource].max, limit.max, __ATOMIC_RELAXED);
    unlock(&group->lock);
    return 0;
}

// A new RLIMIT_CPU of a process (0: the caller's) takes effect. No lock held.
static void cpu_limit_changed(pid_t_ pid) {
    bool done = false;
    while (!done) {
        lock(&pids_lock);
        struct task *task = pid == 0 ? current : pid_get_task(pid);
        done = task == NULL || cpu_limit_set(task->group);
        unlock(&pids_lock);
        if (!done)
            nanosleep(&(struct timespec) {0, 20 * 1000}, NULL);
    }
}

// Takes no lock: a stack that grows asks for its limit with mem->lock held,
// and also sighand->lock when it grows for a signal's frame. Both are taken
// after group->lock elsewhere (fork, exit_group), which would then wait for
// this thread while it waits for them.
rlim_t_ rlimit(int resource) {
    if (!resource_valid(resource))
        die("invalid resource %d", resource);
    return __atomic_load_n(&current->group->limits[resource].cur, __ATOMIC_RELAXED);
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

_Atomic int nr_open = NR_OPEN_MAX;
_Atomic int sched_rr_timeslice_ms = RR_TIMESLICE_MS;

static int check_setrlimit(struct task *task, int resource, struct rlimit_ new_limit) {
    if (!resource_valid(resource) || new_limit.cur > new_limit.max)
        return _EINVAL;
    if (resource == RLIMIT_NOFILE_ && new_limit.max > (rlim_t_) atomic_load(&nr_open))
        return _EPERM;
    if (superuser())
        return 0;
    struct rlimit_ old_limit;
    int err = rlimit_get(task, resource, &old_limit);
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
    int err = check_setrlimit(current, resource, rlimit);
    if (err < 0)
        return err;
    err = rlimit_set(current, resource, rlimit);
    if (err == 0 && resource == RLIMIT_CPU_)
        cpu_limit_changed(0);
    return err;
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
    int err = check_setrlimit(current, resource, rlimit);
    if (err < 0)
        return err;
    err = rlimit_set(current, resource, rlimit);
    if (err == 0 && resource == RLIMIT_CPU_)
        cpu_limit_changed(0);
    return err;
}

dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr) {
    STRACE("prlimit64(%d, %d)", pid, resource);
    struct rlimit_ new_limit, old_limit;
    if (new_limit_addr != 0 && user_get(new_limit_addr, new_limit))
        return _EFAULT;
    if (!resource_valid(resource))
        return _EINVAL;

    // The other process cannot go away while pids_lock is held.
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid);
    int err = 0;
    if (task == NULL)
        err = _ESRCH;
    else if (task->group != current->group && !superuser() &&
            (current->uid != task->uid || current->uid != task->euid || current->uid != task->suid ||
             current->gid != task->gid || current->gid != task->egid || current->gid != task->sgid))
        err = _EPERM;
    if (err == 0 && new_limit_addr != 0)
        err = check_setrlimit(task, resource, new_limit);
    if (err == 0)
        err = rlimit_get(task, resource, &old_limit);
    if (err == 0 && new_limit_addr != 0)
        err = rlimit_set(task, resource, new_limit);
    unlock(&pids_lock);
    if (err < 0)
        return err;
    if (new_limit_addr != 0 && resource == RLIMIT_CPU_)
        cpu_limit_changed(pid);
    if (old_limit_addr != 0 && user_put(old_limit_addr, old_limit))
        return _EFAULT;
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

struct rusage_ rusage_from(struct cpu_time time, uint64_t resident) {
    // Only the times and the memory are kept.
    return (struct rusage_) {
        .utime = timeval_from_ns(time.user),
        .stime = timeval_from_ns(time.system),
        .maxrss = resident << (PAGE_BITS - 10),
    };
}

dword_t sys_getrusage(dword_t who, addr_t rusage_addr) {
    STRACE("getrusage(%d, %#llx)", (int_t) who, (unsigned long long) rusage_addr);
    struct cpu_time time;
    uint64_t resident = 0;
    if ((int_t) who != RUSAGE_CHILDREN_) {
        resident = mm_resident_pages(current->mm, true);
        lock(&pids_lock);
        if (resident > current->group->max_resident)
            current->group->max_resident = resident;
        resident = current->group->max_resident;
        unlock(&pids_lock);
    }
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
            resident = current->group->children_max_resident;
            unlock(&pids_lock);
            break;
        default:
            return _EINVAL;
    }
    struct rusage_ rusage = rusage_from(time, resident);
    if (user_put(rusage_addr, rusage))
        return _EFAULT;
    return 0;
}

// The task a scheduling call names, 0 for the caller. Caller holds pids_lock.
static struct task *sched_find_task(pid_t_ pid) {
    return pid == 0 ? current : pid_get_task_zombie(pid);
}

// Whether the caller may change that task's scheduling.
static bool sched_may_change(struct task *task) {
    return superuser() || current->euid == task->euid || current->euid == task->uid;
}

#define GUEST_CPU_MASK (PLATFORM_GUEST_CPU_COUNT >= 64 ? UINT64_MAX : (UINT64_C(1) << PLATFORM_GUEST_CPU_COUNT) - 1)

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_getaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    uint64_t cpus;
    // Linux takes and fills whole words.
    if (cpusetsize < sizeof(cpus) || cpusetsize % sizeof(cpus) != 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    cpus = task == NULL ? 0 : GUEST_CPU_MASK & ~task->sched.cpus_excluded;
    unlock(&pids_lock);
    if (task == NULL)
        return _ESRCH;
    if (user_put(cpuset_addr, cpus))
        return _EFAULT;
    // return the number of bytes written
    return sizeof(cpus);
}

// The mask is kept and reported; the host places the threads.
int_t sys_sched_setaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_setaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    uint64_t cpus = 0;
    if (user_read(cpuset_addr, &cpus, cpusetsize < sizeof(cpus) ? cpusetsize : sizeof(cpus)))
        return _EFAULT;
    int err = 0;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    if (task == NULL)
        err = _ESRCH;
    else if (!sched_may_change(task))
        err = _EPERM;
    else if ((cpus & GUEST_CPU_MASK) == 0)
        err = _EINVAL;
    else
        task->sched.cpus_excluded = GUEST_CPU_MASK & ~cpus;
    unlock(&pids_lock);
    return err;
}

int_t sys_getcpu(addr_t cpu_addr, addr_t node_addr, addr_t UNUSED(tcache_addr)) {
    STRACE("getcpu(%#llx, %#llx)", (unsigned long long)cpu_addr, (unsigned long long)node_addr);
    // The first one the thread may run on.
    dword_t cpu = __builtin_ctzll(GUEST_CPU_MASK & ~current->sched.cpus_excluded);
    dword_t node = 0;
    if (cpu_addr && user_put(cpu_addr, cpu))
        return _EFAULT;
    if (node_addr && user_put(node_addr, node))
        return _EFAULT;
    return 0;
}

#define PRIO_PROCESS_ 0
#define PRIO_PGRP_ 1
#define PRIO_USER_ 2
#define NICE_MIN (-20)
#define NICE_MAX 19

// Whether a getpriority, setpriority or ioprio call (which numbered as
// getpriority does) means this task.
static bool prio_selects(struct task *task, int_t which, dword_t who) {
    switch (which) {
        case PRIO_PROCESS_:
            return task->pid == (pid_t_) (who == 0 ? (dword_t) current->pid : who);
        case PRIO_PGRP_:
            return task->group->pgid == (pid_t_) (who == 0 ? (dword_t) current->group->pgid : who);
        case PRIO_USER_:
            return task->uid == (who == 0 ? current->uid : who);
    }
    return false;
}

static pid_t_ prio_first_id(int_t which, dword_t who) {
    if (which != PRIO_PROCESS_)
        return 1;
    return who == 0 ? current->pid : (pid_t_) who;
}

// Goes through the tasks the call means. Caller holds pids_lock.
#define for_each_prio_task(id, task, which, who) \
    for (pid_t_ id = prio_first_id(which, who); id > 0 && id <= MAX_PID; id = which == PRIO_PROCESS_ ? 0 : id + 1) \
        if ((task = pid_get_task(id)) != NULL && prio_selects(task, which, who))

int_t sys_getpriority(int_t which, pid_t_ who) {
    STRACE("getpriority(%d, %d)", which, who);
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    int res = _ESRCH;
    lock(&pids_lock);
    struct task *task;
    for_each_prio_task(id, task, which, who) {
        // 40 to 1 for -20 to 19: an error is negative.
        int prio = 20 - task->sched.nice;
        if (prio > res)
            res = prio;
    }
    unlock(&pids_lock);
    return res;
}

int_t sys_setpriority(int_t which, pid_t_ who, int_t prio) {
    STRACE("setpriority(%d, %d, %d)", which, who, prio);
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    if (prio < NICE_MIN)
        prio = NICE_MIN;
    if (prio > NICE_MAX)
        prio = NICE_MAX;
    // RLIMIT_NICE is the best nice value allowed, counted from 20 down.
    rlim_t_ nice_limit = rlimit(RLIMIT_NICE_);
    int res = _ESRCH;
    lock(&pids_lock);
    struct task *task;
    for_each_prio_task(id, task, which, who) {
        if (!sched_may_change(task)) {
            res = _EPERM;
            continue;
        }
        if (prio < task->sched.nice && !superuser() && (rlim_t_) (20 - prio) > nice_limit) {
            res = _EACCES;
            continue;
        }
        task->sched.nice = prio;
        if (res == _ESRCH)
            res = 0;
    }
    unlock(&pids_lock);
    return res;
}

// Scheduling policies are checked, kept and reported as on Linux, but the
// host schedules all threads alike.
#define SCHED_OTHER_ 0
#define SCHED_BATCH_ 3
#define SCHED_IDLE_ 5
#define SCHED_DEADLINE_ 6
#define SCHED_RESET_ON_FORK_ 0x40000000

static bool sched_is_rt(int_t policy) {
    return policy == SCHED_FIFO_ || policy == SCHED_RR_;
}
static bool sched_policy_valid(int_t policy) {
    return sched_is_rt(policy) || policy == SCHED_OTHER_ || policy == SCHED_BATCH_ ||
            policy == SCHED_IDLE_ || policy == SCHED_DEADLINE_;
}

struct sched_attr_ {
    dword_t size;
    dword_t policy;
    qword_t flags;
    int_t nice;
    dword_t priority;
    qword_t runtime;
    qword_t deadline;
    qword_t period;
    dword_t util_min;
    dword_t util_max;
};
#define SCHED_ATTR_SIZE_VER0 48
#define SCHED_FLAG_RESET_ON_FORK_ 1
#define SCHED_FLAG_RECLAIM_ 2
#define SCHED_FLAG_DL_OVERRUN_ 4

// Policy -1 keeps the policy (sched_setparam).
static int sched_change(pid_t_ pid, int_t policy, const struct sched_attr_ *attr, bool set_nice) {
    if (pid < 0)
        return _EINVAL;
    rlim_t_ rtprio_limit = rlimit(RLIMIT_RTPRIO_);
    rlim_t_ nice_limit = rlimit(RLIMIT_NICE_);
    int err = 0;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    if (task == NULL) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    bool reset_on_fork = attr->flags & SCHED_FLAG_RESET_ON_FORK_;
    if (policy == -1) {
        policy = task->sched.policy;
        reset_on_fork = task->sched.reset_on_fork;
    }
    int priority = attr->priority;
    if (!sched_policy_valid(policy) || (sched_is_rt(policy) ? priority < 1 || priority > 99 : priority != 0))
        err = _EINVAL;
    else if (policy == SCHED_DEADLINE_ && (attr->runtime < 1024 || attr->deadline == 0 ||
                attr->runtime > attr->deadline || (int64_t) attr->deadline < 0 ||
                (attr->period != 0 && (attr->period < attr->deadline || (int64_t) attr->period < 0))))
        err = _EINVAL;
    else if (!superuser()) {
        if (!sched_may_change(task) || policy == SCHED_DEADLINE_)
            err = _EPERM;
        else if (sched_is_rt(policy) && ((policy != task->sched.policy && rtprio_limit == 0) ||
                    (priority > task->sched.priority && (rlim_t_) priority > rtprio_limit)))
            err = _EPERM;
        else if (task->sched.policy == SCHED_IDLE_ && policy != SCHED_IDLE_ &&
                (rlim_t_) (20 - task->sched.nice) > nice_limit)
            err = _EPERM;
        else if (set_nice && attr->nice < task->sched.nice && (rlim_t_) (20 - attr->nice) > nice_limit)
            err = _EPERM;
        else if (task->sched.reset_on_fork && !reset_on_fork)
            err = _EPERM;
    }
    if (err == 0) {
        task->sched.policy = policy;
        task->sched.priority = priority;
        task->sched.reset_on_fork = reset_on_fork;
        if (set_nice && (policy == SCHED_OTHER_ || policy == SCHED_BATCH_))
            task->sched.nice = attr->nice;
        if (policy == SCHED_DEADLINE_) {
            task->sched.runtime = attr->runtime;
            task->sched.deadline = attr->deadline;
            task->sched.period = attr->period != 0 ? attr->period : attr->deadline;
        }
    }
    unlock(&pids_lock);
    return err;
}

int_t sys_sched_getparam(pid_t_ pid, addr_t param_addr) {
    STRACE("sched_getparam(%d, %#x)", pid, param_addr);
    if (pid < 0 || param_addr == 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    int_t sched_priority = task != NULL ? task->sched.priority : 0;
    unlock(&pids_lock);
    if (task == NULL)
        return _ESRCH;
    return user_put(param_addr, sched_priority) ? _EFAULT : 0;
}
int64_t sys_sched_setparam(pid_t_ pid, addr_t param_addr) {
    STRACE("sched_setparam(%d, %#x)", pid, param_addr);
    int_t sched_priority;
    if (pid < 0 || param_addr == 0)
        return _EINVAL;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    struct sched_attr_ attr = {.priority = sched_priority};
    return sched_change(pid, -1, &attr, false);
}
int_t sys_sched_getscheduler(pid_t_ pid) {
    STRACE("sched_getscheduler(%d)", pid);
    if (pid < 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    int_t policy = task == NULL ? _ESRCH :
            task->sched.policy | (task->sched.reset_on_fork ? SCHED_RESET_ON_FORK_ : 0);
    unlock(&pids_lock);
    return policy;
}
int64_t sys_sched_setscheduler(pid_t_ pid, int_t policy, addr_t param_addr) {
    STRACE("sched_setscheduler(%d, %d, %#x)", pid, policy, param_addr);
    int_t sched_priority;
    if (pid < 0 || policy < 0 || param_addr == 0)
        return _EINVAL;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    struct sched_attr_ attr = {
        .priority = sched_priority,
        .flags = policy & SCHED_RESET_ON_FORK_ ? SCHED_FLAG_RESET_ON_FORK_ : 0,
    };
    policy &= ~SCHED_RESET_ON_FORK_;
    if (policy == SCHED_DEADLINE_) // needs sched_setattr
        return _EINVAL;
    return sched_change(pid, policy, &attr, false);
}

int_t sys_sched_setattr(pid_t_ pid, addr_t attr_addr, dword_t flags) {
    STRACE("sched_setattr(%d, %#x, %#x)", pid, attr_addr, flags);
    if (attr_addr == 0 || pid < 0 || flags != 0)
        return _EINVAL;
    struct sched_attr_ attr = {0};
    dword_t size;
    if (user_get(attr_addr, size))
        return _EFAULT;
    if (size == 0)
        size = SCHED_ATTR_SIZE_VER0;
    if (size < SCHED_ATTR_SIZE_VER0 || size > PAGE_SIZE) {
        size = sizeof(attr);
        return user_put(attr_addr, size) ? _EFAULT : _E2BIG;
    }
    // A longer one is taken if nothing is set that is not known here.
    for (dword_t off = sizeof(attr); off < size; off++) {
        char byte;
        if (user_get(attr_addr + off, byte))
            return _EFAULT;
        if (byte != 0) {
            size = sizeof(attr);
            return user_put(attr_addr, size) ? _EFAULT : _E2BIG;
        }
    }
    if (user_read(attr_addr, &attr, size < sizeof(attr) ? size : sizeof(attr)))
        return _EFAULT;
    if ((int_t) attr.policy < 0 || (attr.flags & ~(qword_t) (SCHED_FLAG_RESET_ON_FORK_ |
                    SCHED_FLAG_RECLAIM_ | SCHED_FLAG_DL_OVERRUN_)))
        return _EINVAL;
    if (attr.nice < NICE_MIN)
        attr.nice = NICE_MIN;
    if (attr.nice > NICE_MAX)
        attr.nice = NICE_MAX;
    return sched_change(pid, attr.policy, &attr, true);
}

int_t sys_sched_getattr(pid_t_ pid, addr_t attr_addr, dword_t size, dword_t flags) {
    STRACE("sched_getattr(%d, %#x, %d, %#x)", pid, attr_addr, size, flags);
    if (attr_addr == 0 || pid < 0 || size < SCHED_ATTR_SIZE_VER0 || size > PAGE_SIZE || flags != 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    if (task == NULL) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    struct sched_attr_ attr = {
        .size = size < sizeof(attr) ? size : sizeof(attr),
        .policy = task->sched.policy,
        .flags = task->sched.reset_on_fork ? SCHED_FLAG_RESET_ON_FORK_ : 0,
        .priority = task->sched.priority,
        .util_max = 1024,
    };
    if (task->sched.policy == SCHED_DEADLINE_) {
        attr.runtime = task->sched.runtime;
        attr.deadline = task->sched.deadline;
        attr.period = task->sched.period;
    } else if (!sched_is_rt(task->sched.policy)) {
        attr.nice = task->sched.nice;
    }
    unlock(&pids_lock);
    return user_write(attr_addr, &attr, attr.size) ? _EFAULT : 0;
}

int_t sys_sched_get_priority_max(int_t policy) {
    STRACE("sched_get_priority_max(%d)", policy);
    if (!sched_policy_valid(policy))
        return _EINVAL;
    return sched_is_rt(policy) ? 99 : 0;
}

int_t sys_sched_get_priority_min(int_t policy) {
    STRACE("sched_get_priority_min(%d)", policy);
    if (!sched_policy_valid(policy))
        return _EINVAL;
    return sched_is_rt(policy) ? 1 : 0;
}

int_t sys_sched_rr_get_interval(pid_t_ pid, addr_t interval_addr) {
    STRACE("sched_rr_get_interval(%d, %#x)", pid, interval_addr);
    if (pid < 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = sched_find_task(pid);
    int policy = task != NULL ? task->sched.policy : 0;
    unlock(&pids_lock);
    if (task == NULL)
        return _ESRCH;
    // As Linux: the setting for round robin, no limit for FIFO, a few
    // milliseconds for everything else.
    int ms = policy == SCHED_RR_ ? atomic_load(&sched_rr_timeslice_ms) : policy == SCHED_FIFO_ ? 0 : 4;
    struct timespec_ interval = {.sec = ms / 1000, .nsec = ms % 1000 * 1000000};
    return user_put(interval_addr, interval) ? _EFAULT : 0;
}

#define IOPRIO_CLASS_NONE_ 0
#define IOPRIO_CLASS_RT_ 1
#define IOPRIO_CLASS_BE_ 2
#define IOPRIO_CLASS_IDLE_ 3
#define IOPRIO_CLASS(prio) ((prio) >> 13)
#define IOPRIO_LEVEL(prio) ((prio) & 7)

// The first argument counts from 1: process, process group, user.
int_t sys_ioprio_get(int_t which, int_t who) {
    STRACE("ioprio_get(%d, %d)", which, who);
    which--;
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    int res = _ESRCH;
    lock(&pids_lock);
    struct task *task;
    for_each_prio_task(id, task, which, who) {
        int prio = task->sched.ioprio;
        // The best one: a lower number, and none set counts as the middle.
        int rank = IOPRIO_CLASS(prio) == IOPRIO_CLASS_NONE_ ? IOPRIO_CLASS_BE_ << 13 | 4 : prio;
        int best = res < 0 || IOPRIO_CLASS(res) == IOPRIO_CLASS_NONE_ ? IOPRIO_CLASS_BE_ << 13 | 4 : res;
        if (res < 0 || rank < best)
            res = prio;
    }
    unlock(&pids_lock);
    return res;
}
int_t sys_ioprio_set(int_t which, int_t who, int_t ioprio) {
    STRACE("ioprio_set(%d, %d, %#x)", which, who, ioprio);
    switch (IOPRIO_CLASS(ioprio)) {
        case IOPRIO_CLASS_RT_:
            if (!superuser())
                return _EPERM;
            // fallthrough
        case IOPRIO_CLASS_BE_:
            if ((ioprio & 0x1fff) >= 8)
                return _EINVAL;
            break;
        case IOPRIO_CLASS_IDLE_:
            break;
        case IOPRIO_CLASS_NONE_:
            if (ioprio != 0)
                return _EINVAL;
            break;
        default:
            return _EINVAL;
    }
    which--;
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    int res = _ESRCH;
    lock(&pids_lock);
    struct task *task;
    for_each_prio_task(id, task, which, who) {
        if (!superuser() && task->uid != current->euid && task->uid != current->uid) {
            res = _EPERM;
            break;
        }
        task->sched.ioprio = ioprio;
        res = 0;
    }
    unlock(&pids_lock);
    return res;
}
