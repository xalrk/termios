#include "debug.h"
#include <time.h>
#include <signal.h>
#include <sched.h>
#include <pthread.h>
#include <sys/time.h>
#include "kernel/calls.h"
#include "platform/platform.h"
#include "kernel/errno.h"
#include "kernel/resource.h"
#include "kernel/time.h"
#include "fs/poll.h"

#define TIMER_ABSTIME_ (1 << 0)
#define TFD_TIMER_CANCEL_ON_SET_ (1 << 1)

static int clockid_to_real(uint_t clock, clockid_t *real) {
    switch (clock) {
        case CLOCK_REALTIME_:
        case CLOCK_REALTIME_COARSE_:
        case CLOCK_REALTIME_ALARM_:
        case CLOCK_TAI_: // no leap seconds were set, as on Linux after boot
            *real = CLOCK_REALTIME; break;
        case CLOCK_MONOTONIC_:
        case CLOCK_MONOTONIC_RAW_:
        case CLOCK_MONOTONIC_COARSE_:
        case CLOCK_BOOTTIME_:
        case CLOCK_BOOTTIME_ALARM_:
            *real = CLOCK_MONOTONIC; break;
        default: return _EINVAL;
    }
    return 0;
}

// Clocks that can be read but not waited on, as on Linux.
static bool clock_only_read(uint_t clock) {
    return clock == CLOCK_MONOTONIC_RAW_ || clock == CLOCK_REALTIME_COARSE_ || clock == CLOCK_MONOTONIC_COARSE_;
}

static bool clock_is_alarm(uint_t clock) {
    return clock == CLOCK_REALTIME_ALARM_ || clock == CLOCK_BOOTTIME_ALARM_;
}

static struct timer_spec timer_spec_to_real(struct itimerspec_ itspec) {
    struct timer_spec spec = {
        .value.tv_sec = itspec.value.sec,
        .value.tv_nsec = itspec.value.nsec,
        .interval.tv_sec = itspec.interval.sec,
        .interval.tv_nsec = itspec.interval.nsec,
    };
    return spec;
};

// The value and interval of timer_settime and timerfd_settime, as Linux
// takes them: EINVAL for a negative time or nanoseconds out of range; a
// zero value disarms, with TIMER_ABSTIME too (it was 0 minus now, a time
// gone by, and the timer fired at once); an absolute time already gone by
// fires at once.
static int timer_spec_from_user(struct itimerspec_ itspec, int_t flags, clockid_t clockid,
        struct timer_spec *spec) {
    if (itspec.value.sec < 0 || itspec.value.nsec < 0 || itspec.value.nsec >= 1000000000 ||
            itspec.interval.sec < 0 || itspec.interval.nsec < 0 || itspec.interval.nsec >= 1000000000)
        return _EINVAL;
    *spec = timer_spec_to_real(itspec);
    if ((flags & TIMER_ABSTIME_) && !timespec_is_zero(spec->value)) {
        spec->value = timespec_subtract(spec->value, timespec_now(clockid));
        // One in the past stays negative: it runs out at once, and the
        // periods since then count.
        if (timespec_is_zero(spec->value))
            spec->value = (struct timespec) {0, 1};
    }
    return 0;
}

static struct itimerspec_ timer_spec_from_real(struct timer_spec spec) {
    struct itimerspec_ itspec = {
        .value.sec = spec.value.tv_sec,
        .value.nsec = spec.value.tv_nsec,
        .interval.sec = spec.interval.tv_sec,
        .interval.nsec = spec.interval.tv_nsec,
    };
    return itspec;
};

dword_t sys_time(addr_t time_out) {
    dword_t now = time(NULL);
    if (time_out != 0)
        if (user_put(time_out, now))
            return _EFAULT;
    return now;
}

dword_t sys_stime(addr_t UNUSED(time)) {
    return _EPERM;
}

// CPU-time clocks: a thread's time and a process's, as task_cpu_time and
// group_cpu_time (kernel/resource.c) give them, user and system together.

static struct timespec timespec_from_cpu_time(struct cpu_time time) {
    uint64_t ns = time.user + time.system;
    return (struct timespec) {
        .tv_sec = ns / 1000000000,
        .tv_nsec = ns % 1000000000,
    };
}

// Clock ids as Linux makes them for clock_getcpuclockid and
// pthread_getcpuclockid: ~pid << 3, bit 2 for a thread, the kind of time
// in the low two bits: user and system time (0), user time (1), or all
// the time run (2, the same as 0 here).
#define CPUCLOCK_PID_(clock) ((pid_t_) ~((clock) >> 3))
#define CPUCLOCK_PERTHREAD_(clock) (((clock) & 4) != 0)
#define CPUCLOCK_WHICH_(clock) ((clock) & 3)
#define CPUCLOCK_VIRT_ 1
#define CPUCLOCK_MAX_ 3

static bool clock_is_cpu(int_t clock) {
    return clock < 0 || clock == CLOCK_PROCESS_CPUTIME_ID_ || clock == CLOCK_THREAD_CPUTIME_ID_;
}

// A CPU-time clock's time: the calling thread's or process's, or (a clock id
// from clock_getcpuclockid or pthread_getcpuclockid) a thread of the calling
// process or any process. _EINVAL for a clock that names no such thread or
// process; out may be NULL to check the clock only (clock_getres).
static int cpu_clock_get(int_t clock, struct timespec *out) {
    if (clock == CLOCK_THREAD_CPUTIME_ID_) {
        if (out != NULL)
            *out = timespec_from_cpu_time(task_cpu_time(current));
        return 0;
    }
    lock(&pids_lock);
    struct task *task;
    bool thread = false;
    if (clock == CLOCK_PROCESS_CPUTIME_ID_) {
        task = current;
    } else {
        if (CPUCLOCK_WHICH_(clock) >= CPUCLOCK_MAX_) {
            unlock(&pids_lock);
            return _EINVAL;
        }
        thread = CPUCLOCK_PERTHREAD_(clock);
        pid_t_ id = CPUCLOCK_PID_(clock);
        task = id == 0 ? current : pid_get_task_zombie(id);
        // A thread's clock is readable from its own process only.
        if (task == NULL || (thread && task->group != current->group)) {
            unlock(&pids_lock);
            return _EINVAL;
        }
    }
    if (out == NULL) {
        unlock(&pids_lock);
        return 0;
    }
    struct cpu_time time = thread ? task_cpu_time(task) : group_cpu_time(task->group);
    unlock(&pids_lock);
    if (clock < 0 && CPUCLOCK_WHICH_(clock) == CPUCLOCK_VIRT_)
        time.system = 0;
    *out = timespec_from_cpu_time(time);
    return 0;
}

// --- Timers on CPU time ---
//
// The host tells how much CPU time was used, not when an amount is reached.
// So a timer on wall time looks again after the shortest time the rest could
// be used up in, and less and less often while the process sleeps.

struct cpu_timer {
    struct timer *wall;   // its lock guards all below but group
    struct tgroup *group; // NULL once it goes (pids_lock)
    pid_t_ thread;        // 0 for the whole process
    bool user_only;
    uint64_t end, interval; // ns of CPU time; end 0: not set
    uint64_t last;
    uint64_t pause;
    // Called with pids_lock and the wall timer's lock held.
    void (*fire)(void *data, uint64_t expirations);
    void *data;
};

#define CPU_TIMER_PAUSE_MIN 1000000   // 1 ms
#define CPU_TIMER_PAUSE_MAX 250000000 // 250 ms

// pids_lock held. *threads: how many can use CPU time at once. group is the
// timer's, read once: timer->group may be cleared meanwhile.
static uint64_t cpu_timer_now(struct cpu_timer *timer, struct tgroup *group, unsigned *threads) {
    struct cpu_time time;
    *threads = 1;
    if (timer->thread != 0) {
        struct task *task = pid_get_task(timer->thread);
        if (task == NULL || task->group != group)
            return timer->last;
        time = task_cpu_time(task);
    } else {
        time = group_cpu_time(group);
        *threads = list_size(&group->threads);
    }
    return time.user + (timer->user_only ? 0 : time.system);
}

static void cpu_timer_wait(struct cpu_timer *timer, uint64_t now, unsigned threads) {
    uint64_t wait = (timer->end - now) / (threads != 0 ? threads : 1);
    if (now - timer->last < timer->pause / 10) {
        timer->pause *= 2;
        if (timer->pause > CPU_TIMER_PAUSE_MAX)
            timer->pause = CPU_TIMER_PAUSE_MAX;
    } else {
        timer->pause = CPU_TIMER_PAUSE_MIN;
    }
    timer->last = now;
    if (wait < timer->pause)
        wait = timer->pause;
    timer_set_locked(timer->wall, (struct timer_spec) {.value = timespec_from_ns(wait)}, NULL);
}

// Locks pids_lock from a timer's callback, which runs under the timer's lock.
// When its process dies, exit_tgroup frees the timer while holding pids_lock,
// and timer_free waits for the timer's lock: never block on pids_lock here.
// exit_tgroup clears *group first, and a callback that sees it gives up
// (NULL). The group returned stays while pids_lock is held, though a timer
// being deleted may clear *group at any time.
static struct tgroup *timer_lock_pids(struct tgroup **group) {
    const struct timespec pause = {0, 20 * 1000};
    while (trylock(&pids_lock) != 0) {
        if (__atomic_load_n(group, __ATOMIC_ACQUIRE) == NULL)
            return NULL;
        nanosleep(&pause, NULL);
    }
    struct tgroup *found = __atomic_load_n(group, __ATOMIC_ACQUIRE);
    if (found == NULL)
        unlock(&pids_lock);
    return found;
}

static void cpu_timer_callback(struct cpu_timer *timer) {
    struct tgroup *group = timer_lock_pids(&timer->group);
    if (group == NULL)
        return;
    unsigned threads;
    uint64_t now = cpu_timer_now(timer, group, &threads);
    if (timer->end != 0 && now >= timer->end) {
        uint64_t expirations = 1;
        if (timer->interval != 0) {
            expirations += (now - timer->end) / timer->interval;
            timer->end += expirations * timer->interval;
        } else {
            timer->end = 0;
        }
        timer->fire(timer->data, expirations);
    }
    if (timer->end != 0)
        cpu_timer_wait(timer, now, threads);
    unlock(&pids_lock);
}

static struct cpu_timer *cpu_timer_new(struct tgroup *group, pid_t_ thread, bool user_only,
        void (*fire)(void *, uint64_t), void *data) {
    struct cpu_timer *timer = calloc(1, sizeof(*timer));
    if (timer == NULL)
        return NULL;
    timer->wall = timer_new(CLOCK_MONOTONIC, (timer_callback_t) cpu_timer_callback, timer);
    timer->group = group;
    timer->thread = thread;
    timer->user_only = user_only;
    timer->pause = CPU_TIMER_PAUSE_MIN;
    timer->fire = fire;
    timer->data = data;
    return timer;
}

static struct timer_spec cpu_timer_get_locked(struct cpu_timer *timer, uint64_t now) {
    struct timer_spec spec = {.interval = timespec_from_ns(timer->interval)};
    // About to fire, it does not read as if it were not set.
    if (timer->end != 0)
        spec.value = timespec_from_ns(timer->end > now ? timer->end - now : 1);
    return spec;
}

static uint64_t cpu_ns(struct timespec ts) {
    __int128 ns = timespec_ns(ts);
    return ns > INT64_MAX / 2 ? INT64_MAX / 2 : (uint64_t) ns;
}

// spec NULL only reads. absolute: the value is a time of the CPU clock. now
// and threads are cpu_timer_now's. The wall timer's lock is held.
static struct timer_spec cpu_timer_set_locked(struct cpu_timer *timer, const struct timer_spec *spec,
        bool absolute, uint64_t now, unsigned threads) {
    struct timer_spec old = cpu_timer_get_locked(timer, now);
    if (spec != NULL) {
        timer->interval = cpu_ns(spec->interval);
        timer->end = 0;
        if (!timespec_is_zero(spec->value)) {
            timer->end = cpu_ns(spec->value) + (absolute ? 0 : now);
            if (timer->end <= now)
                timer->end = now + 1;
            timer->last = now;
            timer->pause = CPU_TIMER_PAUSE_MIN;
            cpu_timer_wait(timer, now, threads);
        } else {
            timer_set_locked(timer->wall, (struct timer_spec) {}, NULL);
        }
    }
    return old;
}

static struct timer_spec cpu_timer_set(struct cpu_timer *timer, const struct timer_spec *spec, bool absolute) {
    unsigned threads;
    lock(&pids_lock);
    uint64_t now = cpu_timer_now(timer, timer->group, &threads);
    unlock(&pids_lock);
    lock(&timer->wall->lock);
    struct timer_spec old = cpu_timer_set_locked(timer, spec, absolute, now, threads);
    unlock(&timer->wall->lock);
    return old;
}

static void cpu_timer_free(struct cpu_timer *timer) {
    __atomic_store_n(&timer->group, NULL, __ATOMIC_RELEASE);
    // Waits for a callback that runs. The wall timer's thread may outlive
    // this, but does not call back again.
    timer_free(timer->wall);
    free(timer);
}

static void cpu_itimer_fire(struct tgroup *group, int sig) {
    send_process_signal_locked(group->leader, sig, (struct siginfo_) {.code = SI_KERNEL_});
}
static void itimer_virtual_fire(void *data, uint64_t UNUSED(expirations)) {
    cpu_itimer_fire(data, SIGVTALRM_);
}
static void itimer_prof_fire(void *data, uint64_t UNUSED(expirations)) {
    cpu_itimer_fire(data, SIGPROF_);
}

// SIGXCPU at the soft limit and each second after it, SIGKILL at the hard one.
static void cpu_limit_fire(void *data, uint64_t UNUSED(expirations)) {
    struct tgroup *group = data;
    rlim_t_ hard = __atomic_load_n(&group->limits[RLIMIT_CPU_].max, __ATOMIC_RELAXED);
    struct cpu_time time = group_cpu_time(group);
    bool over = hard != RLIM_INFINITY_ && (time.user + time.system) / 1000000000 >= hard;
    cpu_itimer_fire(group, over ? SIGKILL_ : SIGXCPU_);
}

bool cpu_limit_set(struct tgroup *group) {
    rlim_t_ soft = group->limits[RLIMIT_CPU_].cur;
    if (soft == RLIM_INFINITY_ && group->cpu_limit == NULL)
        return true;
    if (group->cpu_limit == NULL)
        group->cpu_limit = cpu_timer_new(group, 0, false, cpu_limit_fire, group);
    if (group->cpu_limit == NULL)
        return true;
    struct timer_spec spec = {.interval.tv_sec = 1};
    // Linux takes 0 for one second.
    if (soft != RLIM_INFINITY_)
        spec.value.tv_sec = soft == 0 ? 1 : soft > INT32_MAX ? INT32_MAX : soft;
    struct cpu_timer *timer = group->cpu_limit;
    if (trylock(&timer->wall->lock) != 0)
        return false;
    unsigned threads;
    uint64_t now = cpu_timer_now(timer, group, &threads);
    cpu_timer_set_locked(timer, &spec, true, now, threads);
    unlock(&timer->wall->lock);
    return true;
}

void cpu_timers_free(struct tgroup *group) {
    struct cpu_timer **timers[] = {&group->cpu_itimers[0], &group->cpu_itimers[1], &group->cpu_limit};
    for (int i = 0; i < 3; i++) {
        if (*timers[i] != NULL)
            cpu_timer_free(*timers[i]);
        *timers[i] = NULL;
    }
}

dword_t sys_clock_gettime(dword_t clock, addr_t tp) {
    STRACE("clock_gettime(%d, 0x%x)", clock, tp);

    struct timespec ts;
    if (clock_is_cpu((int_t) clock)) {
        int err = cpu_clock_get((int_t) clock, &ts);
        if (err < 0)
            return err;
    } else {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_gettime(clock_id, &ts);
        if (err < 0)
            return errno_map();
    }
    struct timespec_ t;
    t.sec = ts.tv_sec;
    t.nsec = ts.tv_nsec;
    if (user_put(tp, t))
        return _EFAULT;
    STRACE(" {%llds %lldns}", (long long)t.sec, (long long)t.nsec);
    return 0;
}

dword_t sys_clock_getres(dword_t clock, addr_t res_addr) {
    STRACE("clock_getres(%d, %#x)", clock, res_addr);
    struct timespec res;
    if (clock_is_cpu((int_t) clock)) {
        // A CPU-time clock counts in nanoseconds, as Linux reports it.
        int err = cpu_clock_get((int_t) clock, NULL);
        if (err < 0)
            return err;
        res = (struct timespec) {0, 1};
    } else {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_getres(clock_id, &res);
        if (err < 0)
            return errno_map();
    }
    if (res_addr == 0)
        return 0;
    struct timespec_ t;
    t.sec = res.tv_sec;
    t.nsec = res.tv_nsec;
    if (user_put(res_addr, t))
        return _EFAULT;
    return 0;
}

dword_t sys_clock_settime(dword_t UNUSED(clock), addr_t UNUSED(tp)) {
    return _EPERM;
}

static void itimer_notify(struct task *task) {
    // SI_KERNEL, as Linux's it_real_fn sends it: only a POSIX timer's
    // signal is SI_TIMER, with a timer id.
    struct siginfo_ info = {
        .code = SI_KERNEL_,
    };
    // SIGALRM is the process's (Linux's it_real_fn); task is a live thread
    // of it, the timer moved on when that thread exits (exit_tgroup).
    send_process_signal(task, SIGALRM_, info);
}

static int itimer_set(struct tgroup *group, int which, struct timer_spec spec, struct timer_spec *old_spec) {
    if (which == ITIMER_VIRTUAL_ || which == ITIMER_PROF_) {
        struct cpu_timer **timer = &group->cpu_itimers[which == ITIMER_PROF_];
        if (*timer == NULL) {
            if (old_spec != NULL)
                *old_spec = (struct timer_spec) {};
            if (timespec_is_zero(spec.value))
                return 0;
            *timer = cpu_timer_new(group, 0, which == ITIMER_VIRTUAL_,
                    which == ITIMER_VIRTUAL_ ? itimer_virtual_fire : itimer_prof_fire, group);
            if (*timer == NULL)
                return _ENOMEM;
        }
        struct timer_spec old = cpu_timer_set(*timer, &spec, false);
        if (old_spec != NULL)
            *old_spec = old;
        return 0;
    }
    if (which != ITIMER_REAL_)
        return _EINVAL;

    if (!group->itimer) {
        struct timer *timer = timer_new(CLOCK_REALTIME, (timer_callback_t) itimer_notify, current);
        if (IS_ERR(timer))
            return PTR_ERR(timer);
        group->itimer = timer;
    }

    return timer_set(group->itimer, spec, old_spec);
}

int_t sys_setitimer(int_t which, addr_t new_val_addr, addr_t old_val_addr) {
    // Linux takes a NULL new value for zero, which turns the timer off.
    struct itimerval_ val = {};
    if (new_val_addr != 0 && user_get(new_val_addr, val))
        return _EFAULT;
    STRACE("setitimer(%d, {%llds %lldus, %llds %lldus}, 0x%x)",
        which,
        (long long)val.value.sec, (long long)val.value.usec,
        (long long)val.interval.sec, (long long)val.interval.usec,
        old_val_addr);

    // As Linux's setitimer: a negative time, or microseconds out of range,
    // is EINVAL (they were taken as nanoseconds a thousand times over).
    if (val.value.sec < 0 || val.value.usec < 0 || val.value.usec >= 1000000 ||
            val.interval.sec < 0 || val.interval.usec < 0 || val.interval.usec >= 1000000)
        return _EINVAL;
    struct timer_spec spec = {
        .interval.tv_sec = val.interval.sec,
        .interval.tv_nsec = val.interval.usec * 1000,
        .value.tv_sec = val.value.sec,
        .value.tv_nsec = val.value.usec * 1000,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    lock(&group->timers_lock);
    int err = itimer_set(group, which, spec, &old_spec);
    unlock(&group->timers_lock);
    if (err < 0)
        return err;

    if (old_val_addr != 0) {
        struct itimerval_ old_val;
        old_val.interval.sec = old_spec.interval.tv_sec;
        old_val.interval.usec = old_spec.interval.tv_nsec / 1000;
        old_val.value.sec = old_spec.value.tv_sec;
        old_val.value.usec = old_spec.value.tv_nsec / 1000;
        if (user_put(old_val_addr, old_val))
            return _EFAULT;
    }

    return 0;
}

int_t sys_getitimer(int_t which, addr_t val_addr) {
    STRACE("getitimer(%d, %#llx)", which, (unsigned long long) val_addr);
    if (which != ITIMER_REAL_ && which != ITIMER_VIRTUAL_ && which != ITIMER_PROF_)
        return _EINVAL;
    struct timer_spec spec = {};
    struct tgroup *group = current->group;
    lock(&group->timers_lock);
    if (which == ITIMER_REAL_ && group->itimer != NULL)
        spec = timer_get(group->itimer);
    else if (which != ITIMER_REAL_ && group->cpu_itimers[which == ITIMER_PROF_] != NULL)
        spec = cpu_timer_set(group->cpu_itimers[which == ITIMER_PROF_], NULL, false);
    unlock(&group->timers_lock);
    struct itimerval_ val = {
        .interval.sec = spec.interval.tv_sec,
        .interval.usec = spec.interval.tv_nsec / 1000,
        .value.sec = spec.value.tv_sec,
        .value.usec = spec.value.tv_nsec / 1000,
    };
    // Time left rounds up, as on Linux: a running timer never reads 0.
    if (spec.value.tv_nsec % 1000 != 0) {
        val.value.usec++;
        if (val.value.usec == 1000000) {
            val.value.usec = 0;
            val.value.sec++;
        }
    }
    if (user_put(val_addr, val))
        return _EFAULT;
    return 0;
}

uint_t sys_alarm(uint_t seconds) {
    STRACE("alarm(%d)", seconds);
    struct timer_spec spec = {
        .value.tv_sec = seconds,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    lock(&group->timers_lock);
    int err = itimer_set(group, ITIMER_REAL_, spec, &old_spec);
    unlock(&group->timers_lock);
    if (err < 0)
        return err;

    // Round up, and make sure to not return 0 if old_spec is > 0
    seconds = old_spec.value.tv_sec;
    if (old_spec.value.tv_nsec >= 500000000)
        seconds++;
    if (seconds == 0 && !timespec_is_zero(old_spec.value))
        seconds = 1;
    return seconds;
}


// [T-ish-nanosleep-uninterruptible] A guest sleep must be interruptible by a
// guest signal.
//
// Both nanosleep paths used to call the HOST's nanosleep() directly. That is a
// host-level block: iSH's signal machinery cannot reach a thread parked inside
// it, so a SIGTERM sent to a sleeping task just sat in the pending queue until
// the host sleep ran to completion on its own. `sleep 8` therefore always slept
// the full 8 seconds no matter what was sent to it.
//
// What that broke, and why it looked like the posix-timer bug: GNU coreutils
// `timeout` arms its deadline with timer_create (fixed separately in
// e1d57948), then on expiry signals its child. With the timer fixed, `timeout
// 3 sleep 8` DOES fire at 3s and does return 124 -- but the child ignored the
// signal until its own 8s elapsed, so the observable behaviour ("the process is
// still alive at t=7") did not change at all. Two bugs in series; fixing only
// the first one shows no improvement, which is exactly what the field reports
// described.
//
// Wait on a private condition with a timeout instead. wait_for() returns
// _EINTR the moment a signal is pending, which is the behaviour nanosleep(2)
// is specified to have. `rem` matters: sleep(1) and friends resume with the
// remainder, so an interrupted sleep that reports a wrong remainder either
// returns early or loops forever.
static dword_t nanosleep_interruptible(struct timespec *req, addr_t rem_addr) {
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
        return errno_map();
    __int128 req_ns = (__int128) req->tv_sec * 1000000000 + req->tv_nsec;

    // Private cond/lock. Nothing ever notifies it deliberately, so the wait is
    // meant to end by timeout or by signal.
    cond_t sleep_cond = COND_INITIALIZER;
    lock_t sleep_lock;
    lock_init(&sleep_lock);
    cond_init(&sleep_cond);

    __int128 left_ns = req_ns;
    int err = _ETIMEDOUT;
    lock(&sleep_lock);
    // Loop until the deadline is actually reached. wait_for() returns 0 for a
    // wakeup that is neither a timeout nor a deliverable signal, and that is
    // reachable here, not just theoretical: deliver_signal() notifies
    // waiting_cond for EVERY signal, while is_signal_pending() masks out
    // BLOCKED ones — so a blocked signal (a shell blocking SIGCHLD around a
    // critical section, say) wakes this cond and reports 0. Returning success
    // on that would silently truncate the sleep, which is exactly the bug the
    // caller is relying on us not to have. Every other wait_for() caller in
    // the kernel loops for the same reason (eventfd.c:32, time.c timerfd,
    // exit.c) — this one must too.
    //
    // The timeout passed to wait_for is RELATIVE
    // (pthread_cond_timedwait_relative_np on Darwin), so it has to be
    // recomputed from the remaining time on each pass, never re-passed as the
    // original `req`.
    while (left_ns > 0) {
        struct timespec wait_ts = {
            .tv_sec = (time_t) (left_ns / 1000000000LL),
            .tv_nsec = (long) (left_ns % 1000000000LL),
        };
        err = wait_for(&sleep_cond, &sleep_lock, &wait_ts);

        // Re-measure BEFORE acting on the result: the _EINTR path reports
        // `left_ns` as the remainder, so it has to reflect time actually
        // elapsed. Breaking out first would hand back the full original
        // duration and make an interrupted sleep restart from scratch.
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            long long elapsed_ns = (long long) (now.tv_sec - start.tv_sec) * 1000000000LL
                                 + (long long) (now.tv_nsec - start.tv_nsec);
            left_ns = req_ns - elapsed_ns;
        } else {
            err = errno_map();
            break;
        }

        if (err == _EINTR)
            break;
        if (err == _ETIMEDOUT)
            break;   // the deadline is what expired; done regardless of drift
    }
    unlock(&sleep_lock);
    cond_destroy(&sleep_cond);
    pthread_mutex_destroy(&sleep_lock.m);

    // Only an interrupted sleep reports a remainder; a completed one reports
    // zero. Clamp: the signal can arrive after the deadline has already passed.
    struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
    if (err == _EINTR && left_ns > 0) {
        rem_ts.sec = left_ns / 1000000000LL;
        rem_ts.nsec = left_ns % 1000000000LL;
    }
    // What restart_syscall goes on with when no handler runs.
    if (err == _EINTR) {
        current->restart_sleep = true;
        current->restart_deadline = timespec_add_capped(start, *req);
        current->restart_rem_addr = rem_addr;
    }
    if (err == _EINTR && rem_addr != 0 && user_put(rem_addr, rem_ts))
        return _EFAULT;
    return err == _ETIMEDOUT ? 0 : err;
}

dword_t sys_restart_syscall(void) {
    STRACE("restart_syscall()");
    // Nothing to go on with (Linux's do_no_restart_syscall).
    if (!current->restart_sleep)
        return _EINTR;
    current->restart_sleep = false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct timespec left = timespec_subtract(current->restart_deadline, now);
    if (!timespec_positive(left))
        return 0;
    return nanosleep_interruptible(&left, current->restart_rem_addr);
}

dword_t sys_nanosleep(addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    STRACE("nanosleep({%lld, %lld}, 0x%x", (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    // Unlike the upstream <=50us yield policy, honour every positive sleep.
    // Validate before calculating the deadline (negative nsec is not a yield).
    if (req_ts.sec < 0 || req_ts.nsec < 0 || req_ts.nsec >= 1000000000)
        return _EINVAL;

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;
    // [T-ish-nanosleep-uninterruptible] interruptible; see the helper above.
    return nanosleep_interruptible(&req, rem_addr);
}

static struct timespec process_cpu_now(void) {
    lock(&pids_lock);
    struct cpu_time time = group_cpu_time(current->group);
    unlock(&pids_lock);
    uint64_t ns = time.user + time.system;
    return (struct timespec) {.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
}

// Sleeps until the process has used CPU time up to deadline. It is looked at
// again at the earliest it can be so far, with every processor at work.
static int sleep_process_cpu(struct timespec deadline, addr_t rem_addr) {
    for (;;) {
        struct timespec left = timespec_subtract(deadline, process_cpu_now());
        if (!timespec_positive(left))
            return 0;
        struct timespec step = {.tv_nsec = 50000000};
        if (left.tv_sec == 0) {
            step.tv_nsec = left.tv_nsec / PLATFORM_GUEST_CPU_COUNT;
            if (step.tv_nsec < 1000000)
                step.tv_nsec = 1000000;
            if (step.tv_nsec > 50000000)
                step.tv_nsec = 50000000;
        }
        int err = nanosleep_interruptible(&step, 0);
        if (err < 0) {
            // Not restarted: it would go on by the wall clock.
            current->restart_sleep = false;
            struct timespec_ rem = {.sec = left.tv_sec, .nsec = left.tv_nsec};
            return rem_addr != 0 && user_put(rem_addr, rem) ? _EFAULT : err;
        }
    }
}

dword_t sys_clock_nanosleep(dword_t clock, dword_t flags, addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    STRACE("clock_nanosleep(%d, %d, {%lld, %lld}, 0x%x)", clock, flags,
           (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    clockid_t real_clock;
    if (clock_only_read(clock) || clock == CLOCK_THREAD_CPUTIME_ID_)
        return _EOPNOTSUPP;
    bool process_cpu = clock == CLOCK_PROCESS_CPUTIME_ID_;
    if ((!process_cpu && clockid_to_real(clock, &real_clock)) ||
            req_ts.sec < 0 || req_ts.nsec < 0 || req_ts.nsec >= 1000000000)
        return _EINVAL;
    if (process_cpu) {
        struct timespec until = {.tv_sec = req_ts.sec, .tv_nsec = req_ts.nsec};
        if (flags & TIMER_ABSTIME_)
            return sleep_process_cpu(until, 0);
        return sleep_process_cpu(timespec_add_capped(process_cpu_now(), until), rem_addr);
    }

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;

    if (flags & TIMER_ABSTIME_) {
        // Convert absolute time to relative by subtracting current time
        struct timespec now;
        if (clock_gettime(real_clock, &now) < 0)
            return errno_map();
        req.tv_sec -= now.tv_sec;
        req.tv_nsec -= now.tv_nsec;
        if (req.tv_nsec < 0) {
            req.tv_sec--;
            req.tv_nsec += 1000000000;
        }
        if (req.tv_sec < 0)
            return 0; // Already past the target time
    }

    // [T-ish-nanosleep-uninterruptible] interruptible; see the helper above.
    // POSIX: with TIMER_ABSTIME the remainder is NOT written back (the caller
    // already knows the absolute deadline), so pass 0 to suppress it.
    return nanosleep_interruptible(&req, (flags & TIMER_ABSTIME_) ? 0 : rem_addr);
}

int64_t sys_times(addr_t tbuf) {
    STRACE("times(%#llx)", (unsigned long long) tbuf);
    if (tbuf) {
        lock(&pids_lock);
        struct cpu_time self = group_cpu_time(current->group);
        struct cpu_time children = current->group->children_cpu_time;
        unlock(&pids_lock);
        struct tms_ tms = {
            .tms_utime = clock_from_ns(self.user),
            .tms_stime = clock_from_ns(self.system),
            .tms_cutime = clock_from_ns(children.user),
            .tms_cstime = clock_from_ns(children.system),
        };
        if (user_put(tbuf, tms))
            return _EFAULT;
    }
    // As Linux: clock ticks since an arbitrary point (here the host's
    // monotonic clock's), which programs take differences of.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t) now.tv_sec * CLOCK_TICKS_PER_SEC_ + now.tv_nsec / (1000000000 / CLOCK_TICKS_PER_SEC_);
}

dword_t sys_gettimeofday(addr_t tv, addr_t tz) {
    STRACE("gettimeofday(0x%x, 0x%x)", tv, tz);
    struct timeval timeval;
    struct timezone timezone;
    if (gettimeofday(&timeval, &timezone) < 0) {
        return errno_map();
    }
    struct timeval_ tv_;
    struct timezone_ tz_;
    tv_.sec = timeval.tv_sec;
    tv_.usec = timeval.tv_usec;
    tz_.minuteswest = timezone.tz_minuteswest;
    tz_.dsttime = timezone.tz_dsttime;
    if ((tv && user_put(tv, tv_)) || (tz && user_put(tz, tz_))) {
        return _EFAULT;
    }
    return 0;
}

dword_t sys_settimeofday(addr_t UNUSED(tv), addr_t UNUSED(tz)) {
    return _EPERM;
}

// pids_lock held.
static void posix_timer_fire(void *data, uint64_t expirations) {
    struct posix_timer *timer = data;
    struct siginfo_ info = {
        .code = SI_TIMER_,
        .timer.timer = timer->timer_id,
        .timer.overrun = 0,
        .timer.value = timer->sig_value,
    };
    struct task *thread = pid_get_task(timer->thread_pid);
    // TODO: solve pid reuse. currently we have two ways of referring to a task: pid_t_ and struct task *. pids get reused. task struct pointers get freed on exit or reap. need a third option for cases like this, like a refcount layer.
    // The thread id may have been reused by another process since.
    if (thread == NULL || thread->group != timer->tgroup)
        return;
    // At most one signal of a timer is queued: the periods until it is taken
    // are its overrun.
    atomic_fetch_add(&timer->missed, expirations);
    if (signal_timer_queued(thread, timer->timer_id))
        return;
    // SIGEV_THREAD_ID signals the thread, SIGEV_SIGNAL the process.
    if (timer->to_thread)
        send_signal(thread, timer->signal, info);
    else
        send_process_signal_locked(thread, timer->signal, info);
}

static void posix_timer_callback(struct posix_timer *timer) {
    if (timer->tgroup == NULL || !timer_lock_pids(&timer->tgroup))
        return;
    posix_timer_fire(timer, timer->timer->expirations);
    unlock(&pids_lock);
}

int posix_timer_take_overrun(struct tgroup *group, int_t timer_id) {
    // The number may be a program's own (sigqueue).
    if (timer_id < 0 || timer_id >= TIMERS_MAX)
        return 0;
    struct posix_timer *timer = &group->posix_timers[timer_id];
    uint64_t missed = atomic_exchange(&timer->missed, 0);
    int overrun = missed == 0 ? 0 : missed - 1 > INT32_MAX ? INT32_MAX : (int) (missed - 1);
    atomic_store(&timer->overrun, overrun);
    return overrun;
}

static bool posix_timer_used(struct posix_timer *timer) {
    return timer->timer != NULL || timer->cpu_timer != NULL;
}

void posix_timer_free(struct posix_timer *timer) {
    __atomic_store_n(&timer->tgroup, NULL, __ATOMIC_RELEASE);
    if (timer->timer != NULL)
        timer_free(timer->timer);
    if (timer->cpu_timer != NULL)
        cpu_timer_free(timer->cpu_timer);
    timer->timer = NULL;
    timer->cpu_timer = NULL;
}

void posix_timers_exec(struct tgroup *group) {
    lock(&group->timers_lock);
    for (int i = 0; i < TIMERS_MAX; i++)
        posix_timer_free(&group->posix_timers[i]);
    unlock(&group->timers_lock);
}

#define SIGEV_THREAD_ID_ 4

int_t sys_timer_create(dword_t clock, addr_t sigevent_addr, addr_t timer_addr) {
    STRACE("timer_create(%d, %#x, %#x)", clock, sigevent_addr, timer_addr);
    clockid_t real_clockid = 0;
    bool cpu = clock_is_cpu((int_t) clock);
    // Other processes' time cannot be waited for.
    pid_t_ cpu_pid = 0;
    if (cpu) {
        int err = cpu_clock_get((int_t) clock, NULL);
        if (err < 0)
            return err;
        if ((int_t) clock < 0)
            cpu_pid = CPUCLOCK_PID_((int_t) clock);
        if (cpu_pid != 0 && !CPUCLOCK_PERTHREAD_((int_t) clock) && cpu_pid != current->tgid)
            return _EINVAL;
    } else if (clockid_to_real(clock, &real_clockid)) {
        return _EINVAL;
    } else if (clock_only_read(clock)) {
        return _EOPNOTSUPP;
    } else if (clock_is_alarm(clock) && !superuser()) {
        return _EPERM;
    }
    struct sigevent_ sigev;
    if (sigevent_addr == 0) {
        // NULL sigevent: POSIX/Linux default is SIGEV_SIGNAL delivering SIGALRM
        // to the process, with sival_int = timer id. musl's timer_create passes
        // NULL for the common `timer_create(clock, NULL, &id)` form (e.g.
        // coreutils `timeout`). iSH used to user_get(NULL) → EFAULT here, so
        // every such call failed spuriously.
        sigev = (struct sigevent_){0};
        sigev.method = SIGEV_SIGNAL_;
        sigev.signo = SIGALRM_;
    } else if (user_get(sigevent_addr, sigev)) {
        return _EFAULT;
    }
    // The C library makes the thread; to the kernel it is a signal.
    if (sigev.method == SIGEV_THREAD_)
        sigev.method = SIGEV_SIGNAL_;
    if (sigev.method != SIGEV_SIGNAL_ && sigev.method != SIGEV_NONE_ && sigev.method != SIGEV_THREAD_ID_)
        return _EINVAL;
    // A timer that sends a signal must name one iSH has (Linux: EINVAL
    // unless 1..SIGRTMAX). The stored
    // number is what posix_timer_callback hands to send_signal. SIGEV_NONE
    // sends nothing, so its number is not looked at.
    if (sigev.method != SIGEV_NONE_ && (sigev.signo < 1 || sigev.signo >= NUM_SIGS))
        return _EINVAL;

    if (sigev.method == SIGEV_THREAD_ID_) {
        // As Linux's good_sigevent(): the thread must be in this process.
        lock(&pids_lock);
        struct task *target = pid_get_task(sigev.tid);
        bool ours = target != NULL && target->group == current->group;
        unlock(&pids_lock);
        if (!ours)
            return _EINVAL;
    }

    struct tgroup *group = current->group;
    lock(&group->timers_lock);
    unsigned timer_id;
    for (timer_id = 0; timer_id < TIMERS_MAX; timer_id++) {
        if (!posix_timer_used(&group->posix_timers[timer_id]))
            break;
    }
    if (timer_id >= TIMERS_MAX) {
        unlock(&group->timers_lock);
        return _EAGAIN;
    }
    struct posix_timer *timer = &group->posix_timers[timer_id];
    timer->timer_id = timer_id;
    atomic_store(&timer->missed, 0);
    atomic_store(&timer->overrun, 0);
    if (cpu) {
        bool thread = clock == CLOCK_THREAD_CPUTIME_ID_ || ((int_t) clock < 0 && CPUCLOCK_PERTHREAD_((int_t) clock));
        bool user_only = (int_t) clock < 0 && CPUCLOCK_WHICH_((int_t) clock) == CPUCLOCK_VIRT_;
        timer->cpu_timer = cpu_timer_new(group, !thread ? 0 : cpu_pid != 0 ? cpu_pid : current->pid,
                user_only, posix_timer_fire, timer);
        if (timer->cpu_timer == NULL) {
            unlock(&group->timers_lock);
            return _EAGAIN;
        }
    } else {
        timer->timer = timer_new(real_clockid, (timer_callback_t) posix_timer_callback, timer);
    }
    timer->signal = sigev.signo;
    timer->sig_value = sigev.value;
    timer->tgroup = NULL;
    timer->to_thread = sigev.method == SIGEV_THREAD_ID_;
    if (sigev.method == SIGEV_SIGNAL_) {
        timer->tgroup = group;
        // SIGEV_SIGNAL means "signal the process". posix_timer_callback
        // resolves its target with pid_get_task(thread_pid), and pid 0 is
        // never a live task, so leaving this at 0 made the lookup return
        // NULL and the callback drop the signal -- the timer armed, the
        // clock expired, and nothing was ever delivered. Target the group
        // leader, which is what "the process" means here.
        timer->thread_pid = group->leader->pid;
    } else if (sigev.method == SIGEV_THREAD_ID_) {
        timer->tgroup = group;
        timer->thread_pid = sigev.tid;
    }
    unlock(&group->timers_lock);
    // Not with the lock held: the write can wait for the address space.
    if (user_put(timer_addr, timer_id)) {
        lock(&group->timers_lock);
        posix_timer_free(timer);
        unlock(&group->timers_lock);
        return _EFAULT;
    }
    return 0;
}

int_t sys_timer_settime(dword_t timer_id, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timer_settime(%d, %d, %#x, %#x)", timer_id, flags, new_value_addr, old_value_addr);
    if (new_value_addr == 0)
        return _EINVAL;
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;

    lock(&current->group->timers_lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (!posix_timer_used(timer)) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    struct timer_spec spec;
    struct timer_spec old_spec;
    // A CPU-time timer takes an absolute time itself.
    int err = timer->cpu_timer != NULL ? timer_spec_from_user(value, 0, CLOCK_MONOTONIC, &spec) :
        timer_spec_from_user(value, flags, timer->timer->clockid, &spec);
    if (err < 0) {
        unlock(&current->group->timers_lock);
        return err;
    }
    atomic_store(&timer->missed, 0);
    atomic_store(&timer->overrun, 0);
    if (timer->cpu_timer != NULL)
        old_spec = cpu_timer_set(timer->cpu_timer, &spec, flags & TIMER_ABSTIME_);
    else
        err = timer_set(timer->timer, spec, &old_spec);
    unlock(&current->group->timers_lock);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }
    return 0;
}

int_t sys_timer_gettime(dword_t timer_id, addr_t curr_value_addr) {
    STRACE("timer_gettime(%d, %#x)", timer_id, curr_value_addr);
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;

    lock(&current->group->timers_lock);
    struct posix_timer *pt = &current->group->posix_timers[timer_id];
    if (!posix_timer_used(pt)) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    struct timer_spec spec = pt->cpu_timer != NULL ?
        cpu_timer_set(pt->cpu_timer, NULL, false) : timer_get(pt->timer);
    unlock(&current->group->timers_lock);

    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

int_t sys_timer_getoverrun(dword_t timer_id) {
    STRACE("timer_getoverrun(%d)", timer_id);
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;

    lock(&current->group->timers_lock);
    struct posix_timer *pt = &current->group->posix_timers[timer_id];
    int_t res = posix_timer_used(pt) ? atomic_load(&pt->overrun) : _EINVAL;
    unlock(&current->group->timers_lock);
    return res;
}

int_t sys_timer_delete(dword_t timer_id) {
    STRACE("timer_delete(%d)\n", timer_id);
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;
    lock(&current->group->timers_lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (!posix_timer_used(timer)) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    posix_timer_free(timer);
    // It does not expire any more. A signal it left behind goes with it, as on
    // Linux since 6.13: a program that then unblocks the signal is not hit.
    signal_timer_discard((int_t) timer_id);
    unlock(&current->group->timers_lock);
    return 0;
}

static struct fd_ops timerfd_ops;

static void timerfd_callback(struct fd *fd) {
    lock(&fd->lock);
    fd->timerfd.expirations += fd->timerfd.timer->expirations;
    notify(&fd->cond);
    unlock(&fd->lock);
    poll_wakeup(fd, POLL_READ);
}

fd_t sys_timerfd_create(int_t clockid, int_t flags) {
    STRACE("timerfd_create(%d, %#x)", clockid, flags);
    clockid_t real_clockid;
    if ((flags & ~(O_NONBLOCK_ | O_CLOEXEC_)) || clock_only_read(clockid) || clockid == CLOCK_TAI_ ||
            clockid_to_real(clockid, &real_clockid))
        return _EINVAL;
    if (clock_is_alarm(clockid) && !superuser())
        return _EPERM;

    struct fd *fd = adhoc_fd_create_named(&timerfd_ops, "[timerfd]");
    if (fd == NULL)
        return _ENOMEM;

    fd->timerfd.timer = timer_new(real_clockid, (timer_callback_t) timerfd_callback, fd);
    return f_install(fd, flags);
}

int_t sys_timerfd_settime(fd_t f, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timerfd_settime(%d, %d, %#x, %#x)", f, flags, new_value_addr, old_value_addr);
    // The wall clock is never set from inside, so there is no change of it to
    // end a wait for (TFD_TIMER_CANCEL_ON_SET).
    if (flags & ~(TIMER_ABSTIME_ | TFD_TIMER_CANCEL_ON_SET_))
        return _EINVAL;
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    struct timer_spec spec;
    struct timer_spec old_spec;
    int err = timer_spec_from_user(value, flags, fd->timerfd.timer->clockid, &spec);
    if (err < 0)
        return err;

    // The timer's thread runs timerfd_callback, which takes fd->lock, with
    // timer->lock held: take them in that order. (fd->lock first, around
    // timer_set, deadlocked a timerfd set again while it fired.) As on
    // Linux, setting the timer drops the expirations not yet read.
    struct timer *timer = fd->timerfd.timer;
    lock(&timer->lock);
    lock(&fd->lock);
    fd->timerfd.expirations = 0;
    unlock(&fd->lock);
    err = timer_set_locked(timer, spec, &old_spec);
    unlock(&timer->lock);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }

    return 0;
}

int_t sys_timerfd_gettime(fd_t f, addr_t curr_value_addr) {
    STRACE("timerfd_gettime(%d, %#x)", f, curr_value_addr);
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;

    struct timer_spec spec = timer_get(fd->timerfd.timer);
    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

static ssize_t timerfd_read(struct fd *fd, void *buf, size_t bufsize) {
    if (bufsize < sizeof(uint64_t))
        return _EINVAL;
    lock(&fd->lock);
    while (fd->timerfd.expirations == 0) {
        if (fd->flags & O_NONBLOCK_) {
            unlock(&fd->lock);
            return _EAGAIN;
        }
        int err = wait_for(&fd->cond, &fd->lock, NULL);
        if (err < 0) {
            unlock(&fd->lock);
            return err;
        }
    }

    *(uint64_t *) buf = fd->timerfd.expirations;
    fd->timerfd.expirations = 0;
    unlock(&fd->lock);
    return sizeof(uint64_t);
}
static int timerfd_poll(struct fd *fd) {
    int res = 0;
    lock(&fd->lock);
    if (fd->timerfd.expirations != 0)
        res |= POLL_READ;
    unlock(&fd->lock);
    return res;
}
static int timerfd_close(struct fd *fd) {
    timer_free(fd->timerfd.timer);
    return 0;
}

static struct fd_ops timerfd_ops = {
    .poll_plain = true,
    .read = timerfd_read,
    .poll = timerfd_poll,
    .access = O_RDWR_,
    .stays = true,
    .close = timerfd_close,
};

struct timex_ {
    uint32_t modes;
    int64_t offset, freq, maxerror, esterror;
    int32_t status;
    int64_t constant, precision, tolerance;
    int64_t time_sec, time_usec;
    int64_t tick;
    int64_t ppsfreq, jitter;
    int32_t shift;
    int64_t stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t tai;
    int32_t pad[11];
};

// The host keeps its clock right by itself: it can be looked at, not steered.
int_t sys_clock_adjtime(dword_t clock, addr_t timex_addr) {
    STRACE("clock_adjtime(%d, %#llx)", clock, (unsigned long long) timex_addr);
    struct timex_ timex;
    if (user_get(timex_addr, timex))
        return _EFAULT;
    if (clock != CLOCK_REALTIME_)
        return clock > 11 ? _EINVAL : _EOPNOTSUPP;
    if (timex.modes == 0x8001) // ADJ_OFFSET_SINGLESHOT
        return superuser() ? _EINVAL : _EPERM;
    if (timex.modes != 0 && timex.modes != 0xa001) // ADJ_OFFSET_SS_READ
        return _EPERM;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    timex = (struct timex_) {
        .modes = timex.modes,
        .maxerror = 16000,
        .constant = 2,
        .precision = 1,
        .tolerance = 32768000,
        .time_sec = now.tv_sec,
        .time_usec = now.tv_nsec / 1000,
        .tick = 10000,
    };
    return user_put(timex_addr, timex) ? _EFAULT : 0; // TIME_OK
}

int_t sys_adjtimex(addr_t timex_addr) {
    return sys_clock_adjtime(CLOCK_REALTIME_, timex_addr);
}
