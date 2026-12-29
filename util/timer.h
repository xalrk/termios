#ifndef UTIL_TIMER_H
#define UTIL_TIMER_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <assert.h>
#include "util/sync.h"

static inline struct timespec timespec_now(clockid_t clockid) {
    assert(clockid == CLOCK_MONOTONIC || clockid == CLOCK_REALTIME);
    struct timespec now;
    clock_gettime(clockid, &now); // can't fail, according to posix spec
    return now;
}

static inline struct timespec timespec_add(struct timespec x, struct timespec y) {
    x.tv_sec += y.tv_sec;
    x.tv_nsec += y.tv_nsec;
    if (x.tv_nsec >= 1000000000) {
        x.tv_nsec -= 1000000000;
        x.tv_sec++;
    }
    return x;
}

// A time from now of this many seconds or more does not end (about 136
// years; Linux caps a deadline at about 292 years, which comes to the same).
// Added to the clock as it was, a larger one overflowed and ended at once:
// busybox's sleep infinity sleeps INT64_MAX seconds.
#define TIMESPEC_FOREVER_SEC ((time_t) 1 << 32)

static inline bool timespec_is_forever(struct timespec ts) {
    return ts.tv_sec >= TIMESPEC_FOREVER_SEC;
}

// x + y, where x is a clock's time and y a time from it: at most
// TIMESPEC_FOREVER_SEC from x, so that it cannot overflow.
static inline struct timespec timespec_add_capped(struct timespec x, struct timespec y) {
    if (timespec_is_forever(y))
        y = (struct timespec) {TIMESPEC_FOREVER_SEC, 0};
    return timespec_add(x, y);
}

static inline struct timespec timespec_subtract(struct timespec x, struct timespec y) {
    struct timespec result;
    if (x.tv_nsec < y.tv_nsec) {
        x.tv_sec -= 1;
        x.tv_nsec += 1000000000;
    }
    result.tv_sec = x.tv_sec - y.tv_sec;
    result.tv_nsec = x.tv_nsec - y.tv_nsec;
    return result;
}

static inline bool timespec_is_zero(struct timespec ts) {
    return ts.tv_sec == 0 && ts.tv_nsec == 0;
}

static inline bool timespec_positive(struct timespec ts) {
    return ts.tv_sec > 0 || (ts.tv_sec == 0 && ts.tv_nsec > 0);
}

static inline struct timespec timespec_normalize(struct timespec ts) {
    ts.tv_sec += ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    return ts;
}

static inline __int128 timespec_ns(struct timespec ts) {
    return (__int128) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static inline struct timespec timespec_from_ns(__int128 ns) {
    return (struct timespec) {.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
}

typedef void (*timer_callback_t)(void *data);
struct timer {
    clockid_t clockid;
    struct timespec start;
    struct timespec end;
    struct timespec interval;

    bool active;
    bool thread_running;
    pthread_t thread;
    timer_callback_t callback;
    void *data;
    lock_t lock;
    // What timer_set and timer_free wake the timer's thread with, with lock
    // held.
    cond_t cond;

    // How many periods the running callback stands for: more than one when
    // the timer's thread came late to an interval timer.
    uint64_t expirations;
    // Counts the calls of timer_set: the callback may set its own timer.
    unsigned sets;

    bool dead; // set by timer_free, the thread will free the timer if this is set when it finishes
};

struct timer *timer_new(clockid_t clockid, timer_callback_t callback, void *data);
void timer_free(struct timer *timer);
// If the timer's callback data is `from`, make it `to`. Waits for a callback
// that is running, so on return no fire uses `from` any more.
void timer_retarget(struct timer *timer, void *from, void *to);
// value is how long to wait until the next fire
// interval is how long after that to wait until the next fire (if non-zero)
// bizarre interface is based off setitimer, because this is going to be used
// to implement setitimer
struct timer_spec {
    struct timespec value;
    struct timespec interval;
};
// _EAGAIN if the host has no thread for it: the timer is then not set.
int timer_set(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec);
// The same with timer->lock held: the callback runs under that lock, so a
// caller can change what the callback works on (a timerfd's count) together
// with the timer, in the callback's lock order.
int timer_set_locked(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec);
// The time left and the interval: zero time left for a timer that is not
// set or has run out.
struct timer_spec timer_get(struct timer *timer);

#endif
