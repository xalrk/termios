#ifndef TIME_H
#define TIME_H
#include "misc.h"

dword_t sys_time(addr_t time_out);
dword_t sys_stime(addr_t time);
#define CLOCK_REALTIME_ 0
#define CLOCK_MONOTONIC_ 1
#define CLOCK_PROCESS_CPUTIME_ID_ 2
#define CLOCK_THREAD_CPUTIME_ID_ 3
#define CLOCK_MONOTONIC_RAW_ 4
#define CLOCK_REALTIME_COARSE_ 5
#define CLOCK_MONOTONIC_COARSE_ 6
#define CLOCK_BOOTTIME_ 7
#define CLOCK_REALTIME_ALARM_ 8
#define CLOCK_BOOTTIME_ALARM_ 9
#define CLOCK_TAI_ 11
dword_t sys_clock_gettime(dword_t clock, addr_t tp);
dword_t sys_clock_settime(dword_t clock, addr_t tp);
dword_t sys_clock_getres(dword_t clock, addr_t res_addr);

#ifdef GUEST_ARM64
struct timeval_ {
    time_t_ sec;
    sqword_t usec;
};
struct timespec_ {
    time_t_ sec;
    sqword_t nsec;
};
#else
struct timeval_ {
    dword_t sec;
    dword_t usec;
};
struct timespec_ {
    dword_t sec;
    dword_t nsec;
};
#endif
struct timezone_ {
    dword_t minuteswest;
    dword_t dsttime;
};

static inline struct timespec convert_timespec(struct timespec_ t) {
    struct timespec ts;
    ts.tv_sec = t.sec;
    ts.tv_nsec = t.nsec;
    return ts;
}

static inline struct timespec convert_timeval(struct timeval_ t) {
    struct timespec ts;
    ts.tv_sec = t.sec;
    ts.tv_nsec = t.usec * 1000;
    return ts;
}

#define ITIMER_REAL_ 0
#define ITIMER_VIRTUAL_ 1
#define ITIMER_PROF_ 2
struct itimerval_ {
    struct timeval_ interval;
    struct timeval_ value;
};

struct itimerspec_ {
    struct timespec_ interval;
    struct timespec_ value;
};

struct tms_ {
    clock_t_ tms_utime;  /* user time */
    clock_t_ tms_stime;  /* system time */
    clock_t_ tms_cutime; /* user time of children */
    clock_t_ tms_cstime; /* system time of children */
};
#ifdef GUEST_ARM64
_Static_assert(sizeof(struct tms_) == 32, "struct tms on AArch64");
#endif

struct tgroup;
struct posix_timer;
// Stops one of a process's POSIX timers, if it is set.
void posix_timer_free(struct posix_timer *timer);
// execve: the new program starts without the old one's POSIX timers.
void posix_timers_exec(struct tgroup *group);
// A timer's signal was taken off the queue: how many periods it stands for
// besides its own (si_overrun). Sighand lock held.
int posix_timer_take_overrun(struct tgroup *group, int_t timer_id);
// Sets the timer behind RLIMIT_CPU by the limit, with pids_lock held. False
// when the timer's callback, which waits for pids_lock, is in the way: let go
// of the lock and try again.
bool cpu_limit_set(struct tgroup *group);
// Frees the timers on CPU time but the POSIX ones, with pids_lock held.
void cpu_timers_free(struct tgroup *group);

int_t sys_setitimer(int_t which, addr_t new_val, addr_t old_val);
int_t sys_getitimer(int_t which, addr_t val_addr);
uint_t sys_alarm(uint_t seconds);
int_t sys_timer_create(dword_t clock, addr_t sigevent_addr, addr_t timer_addr);
int_t sys_timer_settime(dword_t timer, int_t flags, addr_t new_value_addr, addr_t old_value_addr);
int_t sys_timer_gettime(dword_t timer_id, addr_t curr_value_addr);
int_t sys_timer_getoverrun(dword_t timer_id);
int_t sys_timer_delete(dword_t timer_id);
fd_t sys_timerfd_create(int_t clockid, int_t flags);
int_t sys_timerfd_settime(fd_t f, int_t flags, addr_t new_value_addr, addr_t old_value_addr);
int_t sys_timerfd_gettime(fd_t f, addr_t curr_value_addr);

int64_t sys_times(addr_t tbuf);
dword_t sys_nanosleep(addr_t req, addr_t rem);
dword_t sys_clock_nanosleep(dword_t clock, dword_t flags, addr_t req, addr_t rem);
dword_t sys_gettimeofday(addr_t tv, addr_t tz);
dword_t sys_settimeofday(addr_t tv, addr_t tz);


#endif
