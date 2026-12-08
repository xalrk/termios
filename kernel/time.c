#include "debug.h"
#include <time.h>
#include <signal.h>
#include <sched.h>
#include <pthread.h>
#include <sys/time.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/resource.h"
#include "kernel/time.h"
#include "fs/poll.h"

#define TIMER_ABSTIME_ (1 << 0)

static int clockid_to_real(uint_t clock, clockid_t *real) {
    switch (clock) {
        case CLOCK_REALTIME_:
        case CLOCK_REALTIME_COARSE_:
            *real = CLOCK_REALTIME; break;
        case CLOCK_MONOTONIC_:
        case CLOCK_MONOTONIC_RAW_:
        case CLOCK_MONOTONIC_COARSE_:
        case CLOCK_BOOTTIME_:
            *real = CLOCK_MONOTONIC; break;
        default: return _EINVAL;
    }
    return 0;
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
        if (!timespec_positive(spec->value))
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

// CPU-time clocks. Each guest thread runs on a host thread of its own, so
// a thread's clock is its host thread's, and a process's is the sum of its
// live threads' and what the threads that exited used (group->rusage).

static struct timespec timespec_from_rusage(struct rusage_ usage) {
    struct timespec ts = {
        .tv_sec = usage.utime.sec + usage.stime.sec,
        .tv_nsec = (usage.utime.usec + usage.stime.usec) * 1000,
    };
    while (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    return ts;
}

// The CPU time task's host thread has used. For another thread, with
// task->group->lock held: until cpu_time_counted is set (in do_exit, with
// that lock) its host thread is running.
static struct timespec task_cpu_time(struct task *task) {
    struct timespec ts = {0, 0};
    if (task == current) {
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return ts;
    }
    if (task->cpu_time_counted)
        return timespec_from_rusage(task->cpu_time);
    if (!__atomic_load_n(&task->started, __ATOMIC_ACQUIRE))
        return ts;
#ifdef __APPLE__
    // Not a new right: pthread_mach_thread_np's port is not released here.
    mach_port_t thread = pthread_mach_thread_np(task->thread);
    thread_basic_info_data_t info = {};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t) &info, &count) == KERN_SUCCESS) {
        ts.tv_sec = info.user_time.seconds + info.system_time.seconds;
        ts.tv_nsec = (long) (info.user_time.microseconds + info.system_time.microseconds) * 1000;
        while (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
    }
#else
    clockid_t clock;
    if (pthread_getcpuclockid(task->thread, &clock) == 0)
        clock_gettime(clock, &ts);
#endif
    return ts;
}

// Clock ids as Linux makes them for clock_getcpuclockid and
// pthread_getcpuclockid: ~pid << 3, bit 2 for a thread, the kind of time
// in the low two bits (all three are given the same time here).
#define CPUCLOCK_PID_(clock) ((pid_t_) ~((clock) >> 3))
#define CPUCLOCK_PERTHREAD_(clock) (((clock) & 4) != 0)
#define CPUCLOCK_WHICH_(clock) ((clock) & 3)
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
            *out = task_cpu_time(current);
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
    struct tgroup *group = task->group;
    lock(&group->lock);
    struct timespec ts;
    if (thread) {
        ts = task_cpu_time(task);
    } else {
        ts = timespec_from_rusage(group->rusage);
        struct task *other;
        list_for_each_entry(&group->threads, other, group_links) {
            if (!other->cpu_time_counted)
                ts = timespec_add(ts, task_cpu_time(other));
        }
    }
    unlock(&group->lock);
    unlock(&pids_lock);
    *out = ts;
    return 0;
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
        // CPU-time interval timers are not kept: turning one off (or
        // reading it) is fine, since none is ever set.
        if (old_spec != NULL)
            *old_spec = (struct timer_spec) {};
        if (timespec_is_zero(spec.value))
            return 0;
        FIXME("unimplemented setitimer %d", which);
        return _EINVAL;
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
    struct itimerval_ val;
    if (user_get(new_val_addr, val))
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
    if (err == _EINTR && rem_addr != 0 && user_put(rem_addr, rem_ts))
        return _EFAULT;
    return err == _ETIMEDOUT ? 0 : err;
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

dword_t sys_clock_nanosleep(dword_t clock, dword_t flags, addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    STRACE("clock_nanosleep(%d, %d, {%lld, %lld}, 0x%x)", clock, flags,
           (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    clockid_t real_clock;
    if (clockid_to_real(clock, &real_clock) ||
            req_ts.sec < 0 || req_ts.nsec < 0 || req_ts.nsec >= 1000000000)
        return _EINVAL;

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

dword_t sys_times(addr_t tbuf) {
    STRACE("times(0x%x)", tbuf);
    if (tbuf) {
        struct tms_ tmp;
        struct rusage_ rusage = rusage_get_current();
        tmp.tms_utime = clock_from_timeval(rusage.utime);
        tmp.tms_stime = clock_from_timeval(rusage.stime);
        tmp.tms_cutime = tmp.tms_utime;
        tmp.tms_cstime = tmp.tms_stime;
        if (user_put(tbuf, tmp))
            return _EFAULT;
    }
    return 0;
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

static void posix_timer_callback(struct posix_timer *timer) {
    if (timer->tgroup == NULL)
        return;
    struct siginfo_ info = {
        .code = SI_TIMER_,
        .timer.timer = timer->timer_id,
        .timer.overrun = 0,
        .timer.value = timer->sig_value,
    };
    // This runs on the timer's thread under timer->lock. When its process
    // dies, exit_tgroup frees the timer while holding pids_lock, and
    // timer_free waits for timer->lock: never block on pids_lock here.
    // exit_tgroup clears tgroup first, and a callback that sees it gives up.
    const struct timespec pause = {0, 20 * 1000};
    while (trylock(&pids_lock) != 0) {
        if (__atomic_load_n(&timer->tgroup, __ATOMIC_ACQUIRE) == NULL)
            return;
        nanosleep(&pause, NULL);
    }
    if (timer->tgroup == NULL) {
        unlock(&pids_lock);
        return;
    }
    struct task *thread = pid_get_task(timer->thread_pid);
    // TODO: solve pid reuse. currently we have two ways of referring to a task: pid_t_ and struct task *. pids get reused. task struct pointers get freed on exit or reap. need a third option for cases like this, like a refcount layer.
    // The thread id may have been reused by another process since.
    if (thread != NULL && thread->group == timer->tgroup) {
        // SIGEV_THREAD_ID signals the thread, SIGEV_SIGNAL the process.
        if (timer->to_thread)
            send_signal(thread, timer->signal, info);
        else
            send_process_signal_locked(thread, timer->signal, info);
    }
    unlock(&pids_lock);
}

#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_ 1
#define SIGEV_THREAD_ID_ 4

int_t sys_timer_create(dword_t clock, addr_t sigevent_addr, addr_t timer_addr) {
    STRACE("timer_create(%d, %#x, %#x)", clock, sigevent_addr, timer_addr);
    clockid_t real_clockid;
    if (clockid_to_real(clock, &real_clockid))
        return _EINVAL;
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
    if (sigev.method != SIGEV_SIGNAL_ && sigev.method != SIGEV_NONE_ && sigev.method != SIGEV_THREAD_ID_)
        return _EINVAL;
    // A timer that sends a signal must name one iSH has (Linux: EINVAL
    // unless 1..SIGRTMAX; iSH's table stops at NUM_SIGS - 1). The stored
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
        if (group->posix_timers[timer_id].timer == NULL)
            break;
    }
    if (timer_id >= TIMERS_MAX) {
        unlock(&group->timers_lock);
        return _ENOMEM;
    }
    if (user_put(timer_addr, timer_id)) {
        unlock(&group->timers_lock);
        return _EFAULT;
    }

    struct posix_timer *timer = &group->posix_timers[timer_id];
    timer->timer_id = timer_id;
    timer->timer = timer_new(real_clockid, (timer_callback_t) posix_timer_callback, timer);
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
    return 0;
}

int_t sys_timer_settime(dword_t timer_id, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timer_settime(%d, %d, %#x, %#x)", timer_id, flags, new_value_addr, old_value_addr);
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;

    lock(&current->group->timers_lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (timer->timer == NULL) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    struct timer_spec spec;
    struct timer_spec old_spec;
    int err = timer_spec_from_user(value, flags, timer->timer->clockid, &spec);
    if (err < 0) {
        unlock(&current->group->timers_lock);
        return err;
    }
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
    if (pt->timer == NULL) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }

    struct timer_spec spec;
    spec.interval = pt->timer->interval;
    if (pt->timer->active) {
        struct timespec now = timespec_now(pt->timer->clockid);
        if (timespec_positive(timespec_subtract(pt->timer->end, now)))
            spec.value = timespec_subtract(pt->timer->end, now);
        else
            spec.value = (struct timespec) {0, 0};
    } else {
        spec.value = (struct timespec) {0, 0};
    }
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
    if (pt->timer == NULL) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    unlock(&current->group->timers_lock);
    return 0;
}

int_t sys_timer_delete(dword_t timer_id) {
    STRACE("timer_delete(%d)\n", timer_id);
    if (timer_id >= TIMERS_MAX)
        return _EINVAL;
    lock(&current->group->timers_lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (timer->timer == NULL) {
        unlock(&current->group->timers_lock);
        return _EINVAL;
    }
    timer_free(timer->timer);
    timer->timer = NULL;
    unlock(&current->group->timers_lock);
    return 0;
}

static struct fd_ops timerfd_ops;

static void timerfd_callback(struct fd *fd) {
    lock(&fd->lock);
    fd->timerfd.expirations++;
    notify(&fd->cond);
    unlock(&fd->lock);
    poll_wakeup(fd, POLL_READ);
}

fd_t sys_timerfd_create(int_t clockid, int_t flags) {
    STRACE("timerfd_create(%d, %#x)", clockid, flags);
    clockid_t real_clockid;
    if (clockid_to_real(clockid, &real_clockid)) return _EINVAL;

    struct fd *fd = adhoc_fd_create(&timerfd_ops);
    if (fd == NULL)
        return _ENOMEM;

    fd->timerfd.timer = timer_new(real_clockid, (timer_callback_t) timerfd_callback, fd);
    return f_install(fd, flags);
}

int_t sys_timerfd_settime(fd_t f, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timerfd_settime(%d, %d, %#x, %#x)", f, flags, new_value_addr, old_value_addr);
    if (flags & ~(TIMER_ABSTIME_))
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

    struct timer_spec spec;
    struct timer *timer = fd->timerfd.timer;
    lock(&timer->lock);
    spec.interval = timer->interval;
    if (timer->active) {
        struct timespec now = timespec_now(timer->clockid);
        struct timespec remaining = timespec_subtract(timer->end, now);
        if (timespec_positive(remaining))
            spec.value = remaining;
        else
            spec.value = (struct timespec) {0, 0};
    } else {
        spec.value = (struct timespec) {0, 0};
    }
    unlock(&timer->lock);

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
    .read = timerfd_read,
    .poll = timerfd_poll,
    .close = timerfd_close,
};
