#ifndef RESOURCE_H
#define RESOURCE_H
#include "kernel/time.h"

typedef qword_t rlim_t_;
typedef dword_t rlim32_t_;
#define RLIM_INFINITY_ ((rlim_t_) -1)

struct rlimit_ {
    rlim_t_ cur;
    rlim_t_ max;
};

struct rlimit32_ {
    rlim32_t_ cur;
    rlim32_t_ max;
};

#define RLIMIT_CPU_ 0
#define RLIMIT_FSIZE_ 1
#define RLIMIT_DATA_ 2
#define RLIMIT_STACK_ 3
#define RLIMIT_CORE_ 4
#define RLIMIT_RSS_ 5
#define RLIMIT_NPROC_ 6
#define RLIMIT_NOFILE_ 7
#define RLIMIT_MEMLOCK_ 8
#define RLIMIT_AS_ 9
#define RLIMIT_LOCKS_ 10
#define RLIMIT_SIGPENDING_ 11
#define RLIMIT_MSGQUEUE_ 12
#define RLIMIT_NICE_ 13
#define RLIMIT_RTPRIO_ 14
#define RLIMIT_RTTIME_ 15
#define RLIMIT_NLIMITS_ 16

dword_t sys_getrlimit32(dword_t resource, addr_t rlim_addr);
dword_t sys_setrlimit32(dword_t resource, addr_t rlim_addr);
dword_t sys_getrlimit64(dword_t resource, addr_t rlim_addr);
dword_t sys_setrlimit64(dword_t resource, addr_t rlim_addr);
dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr);
dword_t sys_old_getrlimit32(dword_t resource, addr_t rlim_addr);

rlim_t_ rlimit(int resource);

#define SCHED_FIFO_ 1
#define SCHED_RR_ 2

// /proc/sys/fs/nr_open and /proc/sys/kernel/sched_rr_timeslice_ms
#define NR_OPEN_MAX (1024 * 1024)
#define RR_TIMESLICE_MS 100
extern _Atomic int nr_open;
extern _Atomic int sched_rr_timeslice_ms;

// struct rusage: the fourteen counters after the times are longs, 8 bytes
// each on a 64-bit guest (144 bytes in all on AArch64 Linux).
#ifdef GUEST_ARM64
typedef sqword_t rusage_long_;
#else
typedef dword_t rusage_long_;
#endif
struct rusage_ {
    struct timeval_ utime;
    struct timeval_ stime;
    rusage_long_ maxrss;
    rusage_long_ ixrss;
    rusage_long_ idrss;
    rusage_long_ isrss;
    rusage_long_ minflt;
    rusage_long_ majflt;
    rusage_long_ nswap;
    rusage_long_ inblock;
    rusage_long_ oublock;
    rusage_long_ msgsnd;
    rusage_long_ msgrcv;
    rusage_long_ nsignals;
    rusage_long_ nvcsw;
    rusage_long_ nivcsw;
};
#ifdef GUEST_ARM64
_Static_assert(sizeof(struct rusage_) == 144, "struct rusage on AArch64");
#endif

// CPU time, in nanoseconds: user and system apart as the host gives them.
struct cpu_time {
    uint64_t user;
    uint64_t system;
};
static inline void cpu_time_add(struct cpu_time *dst, struct cpu_time src) {
    dst->user += src.user;
    dst->system += src.system;
}
struct task;
struct tgroup;
// Every interface that reports CPU time (the CPU-time clocks, times,
// getrusage, wait4, the SIGCHLD siginfo, /proc/PID/stat) reads it here.
// The CPU time of one thread so far: each guest thread runs on a host
// thread of its own. For a thread other than the caller's, with pids_lock
// held.
struct cpu_time task_cpu_time(struct task *task);
// The CPU time of a process: its live threads' and what its threads that
// ended used. With pids_lock held, which the list of threads changes under.
struct cpu_time group_cpu_time(struct tgroup *group);
// With pids_lock held, as task leaves its process's list of threads (it
// ends, or is taken out): its time so far is added to what the process's
// ended threads used, and stays its time from then on.
void task_end_cpu_time(struct task *task);
// resident: the peak memory, in pages.
struct rusage_ rusage_from(struct cpu_time time, uint64_t resident);
// In clock ticks of 1/100 s (USER_HZ, AT_CLKTCK).
#define CLOCK_TICKS_PER_SEC_ 100
static inline clock_t_ clock_from_ns(uint64_t ns) {
    return (clock_t_) (ns / (1000000000 / CLOCK_TICKS_PER_SEC_));
}

#define RUSAGE_SELF_ 0
#define RUSAGE_CHILDREN_ -1
#define RUSAGE_THREAD_ 1
dword_t sys_getrusage(dword_t who, addr_t rusage_addr);

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr);
int_t sys_sched_setaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr);
int_t sys_getcpu(addr_t cpu_addr, addr_t node_addr, addr_t tcache_addr);
int_t sys_getpriority(int_t which, pid_t_ who);
int_t sys_setpriority(int_t which, pid_t_ who, int_t prio);

int_t sys_sched_getparam(pid_t_ pid, addr_t param_addr);
int64_t sys_sched_setparam(pid_t_ pid, addr_t param_addr);
int_t sys_sched_getscheduler(pid_t_ pid);
int64_t sys_sched_setscheduler(pid_t_ pid, int_t policy, addr_t param_addr);
int_t sys_sched_setattr(pid_t_ pid, addr_t attr_addr, dword_t flags);
int_t sys_sched_getattr(pid_t_ pid, addr_t attr_addr, dword_t size, dword_t flags);
int_t sys_sched_get_priority_max(int_t policy);
int_t sys_sched_get_priority_min(int_t policy);
int_t sys_sched_rr_get_interval(pid_t_ pid, addr_t interval_addr);

int_t sys_ioprio_set(int_t which, int_t who, int_t ioprio);
int_t sys_ioprio_get(int_t which, int_t who);

#endif
